#include "tests/backend_test.h"
#include "dsl/dsl.h"
#include "dsl/compiler/compute.h"
#include <Horizon.h>
#include <algorithm>
#include <cmath>
#include <future>
#include <iostream>

using namespace ocarina;

struct ParityRecord {
    float tag;
    float3 position;
    array<float, 2> weights;
};
OC_STRUCT(, ParityRecord, tag, position, weights) {};

struct NestedRecord {
    uint tag;
    array<float3, 2> points;
    float3x3 transform;
};
OC_STRUCT(, NestedRecord, tag, points, transform) {};

struct LargeParameterRecord {
    array<float4, 7> values;
    float3 point;
    float3x3 transform;
    uint tag;
};
OC_STRUCT(, LargeParameterRecord, values, point, transform, tag) {};

namespace {
constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;

void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}
bool close(float a, float b) { return std::abs(a - b) < 1e-4f; }

class ScopedParameterValidationDisabled {
    bool previous_{Env::valid_check()};

public:
    ScopedParameterValidationDisabled() { Env::set_valid_check(false); }
    ~ScopedParameterValidationDisabled() { Env::set_valid_check(previous_); }
    ScopedParameterValidationDisabled(const ScopedParameterValidationDisabled &) = delete;
    ScopedParameterValidationDisabled &operator=(const ScopedParameterValidationDisabled &) = delete;
};

size_t parameter_extent(const Function &function) {
    size_t extent = 0u;
    for (const Variable &arg : function.arguments()) {
        const Type *type = arg.type();
        bool buffer = type->tag() == Type::Tag::BUFFER || type->tag() == Type::Tag::BYTE_BUFFER;
        size_t alignment = buffer ? alignof(BufferDesc<>) : type->alignment();
        size_t size = buffer ? sizeof(BufferDesc<>) : type->size();
        require(alignment != 0u, "parameter extent encountered an unsupported resource type");
        extent = mem_offset(extent, alignment) + size;
    }
    function.for_each_captured_resource([&](const CapturedResource &resource) {
        const auto &block = resource.block();
        extent = mem_offset(extent, block.alignment) + block.size;
    });
    return extent;
}

void test_argument_lifetimes() {
    HardwareExecutor gpu;
    HardwareBuffer output(1, sizeof(uint), storage);
    const array<uint, 3> values{101u, 203u, 307u};
    HardwareBuffer input(values, storage);
    try {
        (void)Buffer<uint>{input, 2u, 2u};
        require(false, "an out-of-bounds subview was accepted");
    } catch (const std::out_of_range &) {}
    {
        Buffer<uint> a{input, 0u, 1u}, b{input, 1u, 1u};
        Kernel read = [&](BufferVar<uint> result) {
            result.write(0u, a.read(0u) + b.read(0u));
        };
        auto program = compile_kernel(read, ComputePipeline<>::capabilities(), "retained-buffer-slices");
        const auto *variant = program.static_variant();
        require(variant && variant == &program.variant(), "preparation selected a different static variant");
        const ComputePipeline<> pipeline(variant->compute);
        pipeline.prepare();
        input = {};
        const auto args = program.encode(1u, output);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
    }
    uint result{};
    gpu.commit().wait();
    require(output.copyToData(&result, sizeof(result)), "failed to read output");
    require(result == values[0] + values[1], "two captured subviews aliased or lost their buffer");
}

void test_command_order_and_byte_fill() {
    HardwareBuffer bytes, readback(17u, storage);
    vector<uchar> host(17u, 0x11u);
    HardwareExecutor gpu;
    gpu << bytes.createDeviceLocal(storage, host.data(), host.size(), sizeof(uchar))
        << bytes.fill(0xabu, 0u, 13u)
        << bytes.copyTo(readback);
    gpu.commit().wait();
    require(readback.copyToData(host), "failed to read readback");
    for (uint i = 0; i < 17u; ++i)
        require(host[i] == (i < 13u ? 0xabu : 0x11u), "byte fill corrupted its tail");
    gpu << bytes.fill(0x5cu, 3u, 6u) << bytes.fill(0x9au, 15u)
        << bytes.fill(0u, 0u, 0u) << readback.copyTo(bytes, 0u, 0u, 0u)
        << bytes.copyTo(readback, 0u, 0u, 3u) << bytes.copyTo(readback, 3u, 3u)
        << bytes.copyTo(readback, 17u);
    gpu.commit().wait();
    auto expected = host;
    std::fill_n(expected.begin() + 3, 6, 0x5cu);
    std::fill(expected.begin() + 15, expected.end(), 0x9au);
    require(readback.copyToData(host) && host == expected, "byte fill or copy ignored its range");
    try {
        gpu << bytes.fill(0u, 16u, 2u);
        require(false, "out-of-range byte fill was accepted");
    } catch (const std::out_of_range &) {}

    auto output = HardwareBuffer::deviceLocal(1u, sizeof(uint), storage);
    Kernel kernel = [](BufferVar<uint> out, Uint value) { out.write(0u, value); };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-command-order");
    const ComputePipeline<> pipeline(shader.variant().compute);
    auto preparing = std::async(std::launch::async, [&pipeline] { pipeline.prepare(); });
    array<uint, 7> results{};
    HardwareBuffer staging(results, storage);
    for (uint i = 0; i < results.size(); ++i) {
        const auto args = shader.encode(1u, output, 101u + i);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu << output.copyTo(staging, 0u, i * sizeof(uint), sizeof(uint));
    }
    gpu.commit().wait();
    preparing.get();
    pipeline.prepare();
    require(staging.copyToData(results), "failed to read the command-order results");
    for (uint i = 0; i < results.size(); ++i)
        require(results[i] == 101u + i, "queued dispatch reused another dispatch's arguments");
}

void test_views_and_record_layout() {
    vector<ParityRecord> records(4u);
    for (uint i = 0; i < records.size(); ++i)
        records[i] = {float(i + 1), make_float3(float(i + 2), float(i + 3), float(i + 4)),
                      {float(i + 5), float(i + 6)}};
    HardwareExecutor gpu;
    HardwareBuffer input(records, storage);
    HardwareBuffer output(2u, sizeof(float4), storage);
    BindlessArray bindless;
    auto slot = bindless.emplace(Buffer<ParityRecord>{input, 1u, 2u});

    Kernel kernel = [&bindless, slot](BufferVar<ParityRecord> view, BufferVar<float4> out) {
        Uint i = dispatch_id();
        Var<ParityRecord> a = view.read(i);
        Var<ParityRecord> b = bindless.buffer_var<ParityRecord>(slot).read(i);
        out.write(i, make_float4(a.tag, a.position.y, b.position.z, b.weights[1]));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-record-layout");
    const ComputePipeline<> pipeline(shader.variant().compute);
    array<float4, 2> host{};
    const auto args = shader.encode(2u, Buffer<ParityRecord>{input, 1u, 2u}, output);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(output.copyToData(host), "failed to read output");
    for (uint i = 0; i < host.size(); ++i) {
        auto expected = records[i + 1];
        require(close(host[i].x, expected.tag) && close(host[i].y, expected.position.y) &&
                    close(host[i].z, expected.position.z) && close(host[i].w, expected.weights[1]),
                "buffer view or record layout differs from the host");
    }
    auto second_slot = bindless.emplace(Buffer<ParityRecord>{input, 2u, 1u});
    require(second_slot == 1u, "bindless insertion did not append");
    bindless.remove_buffer(slot);
    require(bindless.buffer_num() == 1u, "bindless removal did not compact slots");
    const auto view = bindless.byte_buffer_view(0u);
    require(view.offset_in_byte() == 2u * sizeof(ParityRecord), "bindless removal moved the wrong slot");
    ParityRecord selected{};
    HardwareBuffer record_bytes(sizeof(selected), storage);
    gpu << input.copyTo(record_bytes, view.offset_in_byte(), 0u, view.size_in_byte());
    gpu.commit().wait();
    require(record_bytes.copyToData(&selected, sizeof(selected)), "failed to read record_bytes");
    require(close(selected.tag, records[2].tag) && close(selected.position.z, records[2].position.z),
            "transfer from a bindless buffer view ignored its interior offset");
}

void test_configured_dispatch() {
    HardwareBuffer output(17u * 9u, sizeof(uint4), storage);
    HardwareBuffer linear(17u * 9u, sizeof(uint), storage);
    Kernel kernel = [](BufferVar<uint4> out, BufferVar<uint> linear) {
        // This expression never reaches a statement. The explicit 4x4 grid must
        // survive even though the dispatch would need only 3x3 workgroups.
        (void)Function::current()->call_builtin(Type::of<bool>(), CallOp::TRACE_OCCLUSION, {});
        out.write(dispatch_id(), make_uint4(block_idx().x, block_idx().y, thread_idx().x, thread_idx().y));
        linear.write(dispatch_id(), thread_id());
    };
    kernel.function()->configure(make_uint3(4u, 4u, 1u), make_uint3(8u, 4u, 1u));
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-configured-dispatch");
    const ComputePipeline<> pipeline(shader.variant().compute);
    require(shader.execution_mode() == ShaderExecutionMode::Compute, "discarded trace changed the execution mode");
    vector<uint4> host(17u * 9u);
    vector<uint> linear_host(17u * 9u);
    HardwareExecutor gpu;
    const auto args = shader.encode(make_uint2(17u, 9u), output, linear);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(output.copyToData(host), "failed to read output");
    require(linear.copyToData(linear_host), "failed to read linear");
    for (uint y = 0; y < 9u; ++y)
        for (uint x = 0; x < 17u; ++x) {
            auto v = host[y * 17u + x];
            require(v.x == x / 8u && v.y == y / 4u && v.z == x % 8u && v.w == y % 4u,
                    "configured workgroup dimensions were ignored");
            require(linear_host[y * 17u + x] == 32u * (x / 8u + (y / 4u) * 4u) + (y % 4u) * 8u + x % 8u,
                    "thread id ignored the configured grid dimensions");
        }
}

void test_nested_storage_layout() {
    array<NestedRecord, 2> records{};
    for (uint i = 0; i < records.size(); ++i) {
        records[i].tag = 7u + i;
        records[i].points = {make_float3(float(i + 1), 2.f, 3.f), make_float3(4.f, 5.f, float(i + 6))};
        records[i].transform = float3x3(make_float3(1.f, 2.f, 3.f), make_float3(4.f, 5.f, 6.f),
                                         make_float3(7.f, 8.f, float(i + 9)));
    }
    HardwareBuffer input(records, storage);
    HardwareBuffer output(2u, sizeof(NestedRecord), storage);
    BindlessArray bindless;
    auto slot = bindless.emplace(input);
    Kernel kernel = [&bindless, slot](BufferVar<NestedRecord> in, BufferVar<NestedRecord> out) {
        Uint i = dispatch_id();
        Var<NestedRecord> record = bindless.buffer_var<NestedRecord>(slot).read(i);
        record.points[0] = in.read(i).points[1];
        out.write(i, record);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-nested-layout");
    const ComputePipeline<> pipeline(shader.variant().compute);
    array<NestedRecord, 2> host{};
    HardwareExecutor gpu;
    const auto args = shader.encode(2u, input, output);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(output.copyToData(host), "failed to read output");
    for (uint i = 0; i < records.size(); ++i) {
        require(host[i].tag == records[i].tag, "nested record tag layout differs");
        for (uint j = 0; j < 3u; ++j) {
            require(close(host[i].points[0][j], records[i].points[1][j]) &&
                        close(host[i].points[1][j], records[i].points[1][j]),
                    "nested float3 array stride differs");
            for (uint k = 0; k < 3u; ++k)
                require(close(host[i].transform[j][k], records[i].transform[j][k]),
                        "nested matrix stride differs");
        }
    }
}

void test_matrix_algebra() {
    float3x3 matrix(make_float3(2.f, 1.f, 0.f), make_float3(0.f, 3.f, 1.f), make_float3(1.f, 0.f, 4.f));
    HardwareBuffer output(3u, sizeof(float3), storage);
    Kernel kernel = [](Var<float3x3> m, BufferVar<float3> out) {
        Float3 v = make_float3(2.f, 3.f, 5.f);
        out.write(0u, m * v);
        out.write(1u, inverse(m) * (m * v));
        out.write(2u, transpose(m) * v);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-matrix-algebra");
    const ComputePipeline<> pipeline(shader.variant().compute);
    array<float3, 3> host{};
    HardwareExecutor gpu;
    const auto args = shader.encode(1u, matrix, output);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(output.copyToData(host), "failed to read output");
    auto v = make_float3(2.f, 3.f, 5.f);
    array<float3, 3> expected{matrix * v, v, transpose(matrix) * v};
    for (uint i = 0; i < host.size(); ++i)
        for (uint j = 0; j < 3u; ++j)
            require(close(host[i][j], expected[i][j]), "matrix algebra differs from the host");
}

void test_small_parameter_snapshot() {
    ScopedParameterValidationDisabled validation_scope;
    constexpr uint dispatches = 3u;
    static constexpr uint rows = 5u;
    HardwareBuffer output_buffer(dispatches * rows, sizeof(uint4), storage);
    Buffer<uint4> output{output_buffer};
    // The explicit arguments occupy 64 bytes, followed by the 24-byte captured
    // buffer descriptor. Narrow values share words; float3 retains host padding.
    Kernel kernel = [&output](Uint row, Bool flag, Half h, Int signed_value,
                              Float scalar, Ulong wide, Bool3 flags, Half3 halves, Float3 point) {
        Uint base = row * rows;
        output.write(base, make_uint4(cast<uint>(flag), as<uint>(cast<float>(h)),
                                     as<uint>(scalar), as<uint>(signed_value)));
        output.write(base + 1u, make_uint4(cast<uint>(wide), cast<uint>(wide >> ulong(32u)), row, 0x2468ace0u));
        output.write(base + 2u, make_uint4(cast<uint>(flags.x), cast<uint>(flags.y),
                                          cast<uint>(flags.z), 0x13579bdfu));
        output.write(base + 3u, make_uint4(as<uint>(cast<float>(halves.x)),
                                          as<uint>(cast<float>(halves.y)),
                                          as<uint>(cast<float>(halves.z)), 0u));
        output.write(base + 4u, make_uint4(as<uint>(point.x), as<uint>(point.y), as<uint>(point.z), 1u));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-small-parameter-snapshot");
    const ComputePipeline<> pipeline(shader.variant().compute);
    require(kernel.function()->captured_resources().size() == 1u && parameter_extent(*kernel.function()) == 88u,
            "small parameter test must use the 88-byte inline ABI including its captured output");
    array<uint4, dispatches * rows> host{}, expected{};
    HardwareExecutor gpu;
    for (uint i = 0; i < dispatches; ++i) {
        bool flag = i % 2u != 0u;
        half h = half(float(i) - 1.5f);
        int signed_value = -1234567 - int(i);
        float scalar = float(i) + 0.25f;
        ulong wide = 0xfedcba9876543210ull + ulong(i) * 0x100000001ull;
        bool3 flags = make_bool3(flag, !flag, i == 2u);
        half3 halves = make_half3(half(-2.5f - float(i)), half(0.125f + float(i)), half(6.75f + float(i)));
        float3 point = make_float3(-3.25f - float(i), 0.5f + float(i), 17.25f + float(i));
        uint base = i * rows;
        expected[base] = make_uint4(uint(flag), as<uint>(float(h)), as<uint>(scalar), as<uint>(signed_value));
        expected[base + 1u] = make_uint4(uint(wide), uint(wide >> 32u), i, 0x2468ace0u);
        expected[base + 2u] = make_uint4(uint(flags.x), uint(flags.y), uint(flags.z), 0x13579bdfu);
        expected[base + 3u] = make_uint4(as<uint>(float(halves.x)), as<uint>(float(halves.y)),
                                        as<uint>(float(halves.z)), 0u);
        expected[base + 4u] = make_uint4(as<uint>(point.x), as<uint>(point.y), as<uint>(point.z), 1u);
        const auto args = shader.encode(1u, i, flag, h, signed_value, scalar, wide, flags, halves, point);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
    }
    // All host parameter temporaries have expired before this one submission.
    gpu.commit().wait();
    require(output_buffer.copyToData(host), "failed to read output_buffer");
    for (uint i = 0; i < host.size(); ++i)
        for (uint j = 0; j < 4u; ++j)
            require(host[i][j] == expected[i][j], "small parameter ABI or captured-resource snapshot differs");
}

void test_parameter_inline_boundary() {
    ScopedParameterValidationDisabled validation_scope;
    constexpr uint dispatches = 3u;
    static constexpr uint rows = 5u;
    // Buffer: [0,24), matrix: [32,80), float3: [80,96), three
    // scalars: [96,108).
    static_assert(mem_offset(sizeof(BufferDesc<float4>), alignof(float3x3)) +
                      sizeof(float3x3) + sizeof(float3) + 3u * sizeof(uint) == 108u);
    HardwareBuffer output(dispatches * rows, sizeof(float4), storage);
    Kernel kernel = [](BufferVar<float4> out, Var<float3x3> matrix, Float3 point,
                       Uint row, Float bias, Uint tag) {
        Uint base = row * rows;
        out.write(base, make_float4(matrix[0], bias));
        out.write(base + 1u, make_float4(matrix[1], cast<float>(tag)));
        out.write(base + 2u, make_float4(matrix[2], cast<float>(row)));
        out.write(base + 3u, make_float4(point, 1.f));
        out.write(base + 4u, make_float4(matrix * point + bias, cast<float>(tag)));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-108-byte-parameters");
    const ComputePipeline<> pipeline(shader.variant().compute);
    require(kernel.function()->captured_resources().empty() && parameter_extent(*kernel.function()) == 108u,
            "parameter boundary test must use exactly 108 bytes without diagnostic captures");
    array<float4, dispatches * rows> host{}, expected{};
    HardwareExecutor gpu;
    for (uint i = 0; i < dispatches; ++i) {
        float f = float(i);
        float3x3 matrix(make_float3(2.f + f, -1.f, 0.5f), make_float3(0.25f, 3.f + f, 1.f),
                       make_float3(-2.f, 0.75f, 4.f + f));
        float3 point = make_float3(1.5f + f, -2.f - f, 0.25f + f);
        float bias = f + 0.125f;
        uint tag = 701u + i;
        uint base = i * rows;
        expected[base] = make_float4(matrix[0], bias);
        expected[base + 1u] = make_float4(matrix[1], float(tag));
        expected[base + 2u] = make_float4(matrix[2], f);
        expected[base + 3u] = make_float4(point, 1.f);
        expected[base + 4u] = make_float4(matrix * point + bias, float(tag));
        const auto args = shader.encode(1u, output, matrix, point, i, bias, tag);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    require(output.copyToData(host), "failed to read output");
    for (uint i = 0; i < host.size(); ++i)
        for (uint j = 0; j < 4u; ++j)
            require(close(host[i][j], expected[i][j]), "108-byte parameter boundary or padded matrix snapshot differs");
}

void test_narrow_indirect_tail() {
    ScopedParameterValidationDisabled validation_scope;
    HardwareBuffer output(2u, sizeof(float4), storage);
    Kernel kernel = [](BufferVar<float4> out, Var<float3x3> matrix, Float3 point, Bool flag) {
        out.write(cast<uint>(flag), make_float4(matrix * point, cast<float>(flag)));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-indirect-byte-tail");
    const ComputePipeline<> pipeline(shader.variant().compute);
    require(parameter_extent(*kernel.function()) == 97u, "expected one byte beyond the inline limit");
    const auto matrix = make_float3x3(make_float3(1.f, 0.f, 0.f), make_float3(0.f, 1.f, 0.f),
                                     make_float3(0.f, 0.f, 1.f));
    const auto point = make_float3(2.f, 3.f, 4.f);
    array<float4, 2> result{};
    HardwareExecutor gpu;
    gpu << output.fill(0xcdu);
    for (bool flag : {false, true}) {
        const auto args = shader.encode(1u, output, matrix, point, flag);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    require(output.copyToData(result), "failed to read output");
    for (uint i = 0; i < 2; ++i)
        require(result[i].x == 2.f && result[i].y == 3.f && result[i].z == 4.f && result[i].w == float(i),
                "last narrow indirect argument or its enclosing word was corrupted");
}

void test_large_parameter_snapshot() {
    ScopedParameterValidationDisabled validation_scope;
    constexpr uint dispatches = 3u;
    static constexpr uint rows = 11u;
    static_assert(sizeof(LargeParameterRecord) > 108u);
    HardwareBuffer output(dispatches * rows, sizeof(float4), storage);
    Kernel kernel = [](Var<LargeParameterRecord> record, Uint row, BufferVar<float4> out) {
        Uint base = row * rows;
        for (uint i = 0; i < 7u; ++i) out.write(base + i, record.values[i]);
        for (uint i = 0; i < 3u; ++i) out.write(base + 7u + i, make_float4(record.transform[i], cast<float>(row)));
        out.write(base + 10u, make_float4(record.point, cast<float>(record.tag)));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-large-parameter-snapshot");
    const ComputePipeline<> pipeline(shader.variant().compute);
    require(kernel.function()->captured_resources().empty() && parameter_extent(*kernel.function()) > 108u,
            "large parameter test must exceed the inline ABI without diagnostic captures");
    array<float4, dispatches * rows> host{}, expected{};
    HardwareExecutor gpu;
    for (uint i = 0; i < dispatches; ++i) {
        LargeParameterRecord record{};
        uint base = i * rows;
        for (uint j = 0; j < 7u; ++j) {
            float f = float(100u * i + 4u * j);
            record.values[j] = make_float4(f + 0.25f, -f - 1.5f, f + 2.75f, -f - 3.125f);
            expected[base + j] = record.values[j];
        }
        record.point = make_float3(float(i) + 1.25f, float(i) - 2.5f, float(i) + 3.75f);
        record.transform = float3x3(make_float3(1.f + float(i), 2.f, 3.f),
                                    make_float3(4.f, 5.f + float(i), 6.f),
                                    make_float3(7.f, 8.f, 9.f + float(i)));
        record.tag = 901u + i;
        for (uint j = 0; j < 3u; ++j)
            expected[base + 7u + j] = make_float4(record.transform[j], float(i));
        expected[base + 10u] = make_float4(record.point, float(record.tag));
        const auto args = shader.encode(1u, record, i, output);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    require(output.copyToData(host), "failed to read output");
    for (uint i = 0; i < host.size(); ++i)
        for (uint j = 0; j < 4u; ++j)
            require(close(host[i][j], expected[i][j]), "large parameter fallback or array/matrix snapshot differs");
}

void test_float_atomics() {
    array<float, 2> host{17.f, 0.f};

    Kernel kernel = [](BufferVar<float> value) { value.atomic(0u).fetch_add(0.5f); };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-float-atomic");
    const ComputePipeline<> pipeline(shader.variant().compute);
    HardwareExecutor gpu;
    HardwareBuffer counter(host, storage);
    const auto args = shader.encode(128u, Buffer<float>{counter, 1u, 1u});
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(counter.copyToData(host), "failed to read counter");
    require(close(host[0], 17.f) && close(host[1], 64.f), "float atomic or buffer view offset differs");
}

void test_texture_formats() {
    HardwareImage bytes(2, 1, HardwareImage::Format::RGBA8_UNORM, HardwareImage::Usage::SampledStorageImage);
    HardwareImage integers(HardwareImage::CreateInfo{.width = 2, .height = 1, .format = HardwareImage::Format::RGBA32_UINT,
        .usage = HardwareImage::Usage::SampledStorageImage, .depth = 1});
    HardwareBuffer output(2u, sizeof(float4), storage);
    HardwareBuffer integer_output(2u, sizeof(uint4), storage);
    Kernel kernel = [](Texture2DVar byte_tex, Texture3DVar uint_tex, BufferVar<float4> out, BufferVar<uint4> uint_out) {
        Uint i = dispatch_id();
        byte_tex.write(make_uint2(i, 0u), make_float4(0.25f, 0.5f, 0.75f, 1.f));
        uint_tex.write(make_uint3(i, 0u, 0u), make_uint4(0xf0000000u + i, 2u, 3u, 4u));
        out.write(i, byte_tex.read<float4>(make_uint2(i, 0u)));
        uint_out.write(i, uint_tex.read<uint4>(make_uint3(i, 0u, 0u)));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-texture-formats");
    const ComputePipeline<> pipeline(shader.variant().compute);
    array<float4, 2> samples{};
    array<uint4, 2> uint_pixels{};
    array<uint4, 2> uint_read{};
    HardwareExecutor gpu;
    const auto args = shader.encode(2u, bytes, integers, output, integer_output);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    HardwareBuffer texels(integers.transferByteSize(), storage);
    gpu << integers.copyTo(texels);
    gpu.commit().wait();
    require(output.copyToData(samples), "failed to read output");
    require(texels.copyToData(uint_pixels), "failed to read texels");
    require(integer_output.copyToData(uint_read), "failed to read integer_output");
    for (uint i = 0; i < 2u; ++i) {
        require(close(samples[i].x, 63.f / 255.f) && close(samples[i].y, 127.f / 255.f) &&
                    close(samples[i].z, 191.f / 255.f) && close(samples[i].w, 1.f),
                "normalized byte texture conversion differs");
        require(uint_pixels[i].x == 0xf0000000u + i && uint_pixels[i].y == 2u &&
                    uint_pixels[i].z == 3u && uint_pixels[i].w == 4u,
                "integer texture lost bits or the depth-one 3D view is invalid");
        require(uint_read[i].x == uint_pixels[i].x && uint_read[i].y == uint_pixels[i].y &&
                    uint_read[i].z == uint_pixels[i].z && uint_read[i].w == uint_pixels[i].w,
                "integer surface read differs from host download");
    }
}

void test_texture_transfer_order(HardwareImage::CreateInfo info) {
    HardwareImage first(info), second(info);
    const uint count = info.width * info.height * std::max(1u, info.depth);
    vector<uint4> a(count), b(count), first_host(count), second_host(count);
    vector<uint4> overwritten(count, make_uint4(0x5a5a5a5au, 0x5a5a5a5au, 0x5a5a5a5au, 0x5a5a5a5au));
    for (uint i = 0; i < count; ++i) {
        a[i] = make_uint4(0x12340000u + i, i * 3u + 7u, 0xf0000000u - i, i ^ 0x13579bdfu);
        b[i] = make_uint4(~a[i].x, ~a[i].y, ~a[i].z, ~a[i].w);
    }
    auto require_pixels = [&](const vector<uint4> &actual, const vector<uint4> &expected, const char *message) {
        for (uint i = 0; i < count; ++i)
            for (uint channel = 0; channel < 4u; ++channel)
                require(actual[i][channel] == expected[i][channel], message);
    };
    HardwareExecutor gpu;

    HardwareBuffer first_readback(first.transferByteSize(), storage);
    HardwareBuffer second_readback(second.transferByteSize(), storage);
    // Both writes share one commit and must retain their submission order.
    gpu << first.copyFrom(a.data()) << first.copyFrom(b.data());
    gpu << first.copyTo(first_readback);
    gpu.commit().wait();
    require(first_readback.copyToData(first_host), "failed to read first_readback");
    require_pixels(first_host, b, "consecutive texture uploads were reordered");

    HardwareBuffer source_a, source_b;
    gpu << source_a.createDeviceLocal(storage, a.data(), count, sizeof(uint4))
        << source_b.createDeviceLocal(storage, b.data(), count, sizeof(uint4));
    gpu << source_a.copyTo(first) << source_b.copyTo(first);
    gpu << first.copyTo(first_readback);
    gpu.commit().wait();
    require(first_readback.copyToData(first_host), "failed to read first_readback");
    require_pixels(first_host, b, "consecutive buffer-to-texture writes were reordered");

    // The first transfer must finish reading source_a before the byte fill.
    // No readback or host callback separates these GPU transfer commands.
    gpu << source_a.copyTo(first);
    gpu << source_a.fill(0x5au);
    gpu << source_a.copyTo(second);
    gpu << first.copyTo(first_readback) << second.copyTo(second_readback);
    gpu.commit().wait();
    require(first_readback.copyToData(first_host), "failed to read first_readback");
    require(second_readback.copyToData(second_host), "failed to read second_readback");
    require_pixels(first_host, a, "buffer-to-texture read was overtaken by a source-buffer overwrite");
    require_pixels(second_host, overwritten, "buffer-to-texture read missed the preceding source-buffer overwrite");

    // Copying an image also reads a source that a later upload may overwrite.
    gpu << first.copyFrom(a.data()) << first.copyTo(second) << first.copyFrom(b.data());
    gpu << first.copyTo(first_readback) << second.copyTo(second_readback);
    gpu.commit().wait();
    require(first_readback.copyToData(first_host), "failed to read first_readback");
    require(second_readback.copyToData(second_host), "failed to read second_readback");
    require_pixels(first_host, b, "texture upload after an image copy lost its result");
    require_pixels(second_host, a, "image copy was overtaken by a source-image overwrite");

    info.format = HardwareImage::Format::RGBA32_FLOAT;
    HardwareImage floats(info);
    gpu << first.copyTo(floats) << floats.copyTo(second_readback);
    gpu.commit().wait();
    require(second_readback.copyToData(second_host), "failed to read cross-format copy");
    require_pixels(second_host, b, "cross-format image copy changed the underlying bits");

    HardwareImage narrow(1, 1, HardwareImage::Format::R32_UINT);
    try {
        gpu << first.copyTo(narrow);
        require(false, "image copy accepted incompatible texel sizes");
    } catch (const std::invalid_argument &) {}
    try {
        gpu << first.copyTo(second, 0, 0, 1);
        require(false, "image copy accepted an invalid source mip");
    } catch (const std::out_of_range &) {}
}

void test_nonuniform_bindless_textures() {
    HardwareImage a(1, 1, HardwareImage::Format::RGBA32_FLOAT);
    HardwareImage b(2, 1, HardwareImage::Format::RGBA32_FLOAT);
    float4 color_a = make_float4(1.f, 2.f, 3.f, 4.f);
    array<float4, 2> color_b{make_float4(5.f, 6.f, 7.f, 8.f), make_float4(5.f, 6.f, 7.f, 8.f)};
    BindlessArray bindless;
    bindless.emplace(Texture2D{a});
    bindless.emplace(Texture2D{b});
    try {
        bindless.emplace(Texture2D{});
        require(false, "accepted an unbound bindless texture slot");
    } catch (const std::invalid_argument &) {}
    require(bindless.texture2d_num() == 2u, "invalid insertion changed the slot count");
    HardwareBuffer output(64u, sizeof(float4), storage);
    Kernel kernel = [&bindless](BufferVar<float4> out) {
        Uint i = dispatch_id();
        auto sampled = bindless.tex2d_var(i % 2u).sample(4u, make_float2(0.5f));
        out.write(i, make_float4(sampled[0], sampled[1], sampled[2], sampled[3]));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-parity-nonuniform-textures");
    try {
        bindless.set_texture2d(1u, Texture2D{});
        require(false, "accepted an unbound texture replacement");
    } catch (const std::invalid_argument &) {}
    const ComputePipeline<> pipeline(shader.variant().compute);
    array<float4, 64> host{};
    HardwareExecutor gpu;
    gpu << a.copyFrom(&color_a) << b.copyFrom(color_b.data());
    const auto args = shader.encode(64u, output);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(output.copyToData(host), "failed to read output");
    for (uint i = 0; i < host.size(); ++i)
        for (uint j = 0; j < 4u; ++j)
            require(close(host[i][j], (i % 2u ? color_b[0] : color_a)[j]),
                    "nonuniform bindless texture selection differs");
}

void test_diagnostics_lifetime() {
    std::weak_ptr<const void> previous;
    for (uint i = 0; i < 2u; ++i) {
        HardwareBuffer words(std::array<uint, 16>{}, storage);
        Env::printer().init(words);
        require(previous.expired(), "global printer retained its previous parameter block");
        previous = Env::printer().buffer().memory_block().owner;
        require(!previous.expired(), "global printer did not retain its current binding");
    }
    Env::destroy_instance();
    require(previous.expired(), "diagnostics cleanup retained the last printer binding");
}
}

int main() {
    test_argument_lifetimes();
    test_command_order_and_byte_fill();
    test_views_and_record_layout();
    test_configured_dispatch();
    test_nested_storage_layout();
    test_matrix_algebra();
    test_small_parameter_snapshot();
    test_parameter_inline_boundary();
    test_narrow_indirect_tail();
    test_large_parameter_snapshot();
    test_float_atomics();
    test_texture_formats();
    test_texture_transfer_order({33, 17, HardwareImage::Format::RGBA32_UINT});
    test_texture_transfer_order({.width = 17, .height = 9, .format = HardwareImage::Format::RGBA32_UINT, .depth = 3});
    test_nonuniform_bindless_textures();
    test_diagnostics_lifetime();
    std::cout << "backend parity regression checks passed" << std::endl;
}
