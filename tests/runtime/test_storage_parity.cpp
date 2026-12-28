#include "tests/backend_test.h"
#include "generator/slang/shader_parameters.h"
#include "tests/codegen/slang_diagnostic_source.h"
#include "dsl/dsl.h"
#include "dsl/compiler/compute.h"
#include <Horizon.h>
#include <cmath>
#include <bit>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <string_view>

using namespace ocarina;

struct StorageRecord {
    uint tag;
    array<float3, 2> points;
    float3x3 transform;
};
OC_STRUCT(, StorageRecord, tag, points, transform) {};

struct VectorStorageRecord {
    uint tag;
    float4 color;
    float2 uv;
    uint enabled;
    array<float, 3> point;
    uint guard;
};
OC_STRUCT(, VectorStorageRecord, tag, color, uv, enabled, point, guard) {};

struct NestedVectorPrefix {
    uint tag;
    float value;
    uint2 unsigned_pair;
};
OC_STRUCT(, NestedVectorPrefix, tag, value, unsigned_pair) {};
struct NestedIntegerStorageRecord {
    NestedVectorPrefix prefix;
    int2 signed_pair;
    uint2 unsigned_pair;
    int4 signed_quad;
    uint4 unsigned_quad;
};
OC_STRUCT(, NestedIntegerStorageRecord, prefix, signed_pair, unsigned_pair, signed_quad, unsigned_quad) {};
static_assert(sizeof(NestedIntegerStorageRecord) == 64u);

namespace {
constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;

void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

void test_nested_writes() {
    constexpr uint count = 6;
    array<StorageRecord, count> initial{};
    for (uint i = 0; i < count; ++i) {
        initial[i].tag = 10u + i;
        initial[i].points = {make_float3(1.f, 2.f, 3.f), make_float3(4.f, 5.f, 6.f)};
        initial[i].transform = float3x3(make_float3(11.f, 12.f, 13.f), make_float3(14.f, 15.f, 16.f),
                                           make_float3(17.f, 18.f, 19.f));
    }
    HardwareBuffer typed(initial, storage);
    HardwareBuffer bytes(sizeof(initial), storage, initial.data());
    HardwareBuffer indirect(sizeof(initial), storage, initial.data());
    BindlessArray bindless;
    auto slot = bindless.emplace(ByteBuffer{indirect, sizeof(StorageRecord), 4u * sizeof(StorageRecord)});
    Kernel kernel = [&bindless, slot](BufferVar<StorageRecord> out, ByteBufferVar raw) {
        Uint i = dispatch_id();
        Uint point = i % 2u;
        Uint column = i % 3u;
        Uint row = (i + 1u) % 3u;
        Uint offset = i * uint(sizeof(StorageRecord));
        out[i].tag = 100u + i;
        out[i].points[point].y = cast<float>(20u + i);
        out[i].points[point].xz() = out[i].points[point].zx();
        out[i].transform[column][row] = cast<float>(30u + i);
        raw.load_as<StorageRecord>(offset).tag = 100u + i;
        raw.load_as<StorageRecord>(offset).points[point].y = cast<float>(20u + i);
        raw.load_as<StorageRecord>(offset).points[point].xz() = raw.load_as<StorageRecord>(offset).points[point].zx();
        raw.load_as<StorageRecord>(offset).transform[column][row] = cast<float>(30u + i);
        auto buffer = bindless.byte_buffer_var(slot);
        buffer.load_as<StorageRecord>(offset).tag = 100u + i;
        buffer.load_as<StorageRecord>(offset).points[point].y = cast<float>(20u + i);
        buffer.load_as<StorageRecord>(offset).points[point].xz() = buffer.load_as<StorageRecord>(offset).points[point].zx();
        buffer.load_as<StorageRecord>(offset).transform[column][row] = cast<float>(30u + i);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "storage-parity-nested-writes");
    const ComputePipeline<> pipeline(shader.variant().compute);
    array<StorageRecord, count> typed_host{}, bytes_host{}, indirect_host{};
    HardwareExecutor gpu;
    const auto args = shader.encode(4u, Buffer<StorageRecord>{typed, 1u, 4u},
                                    ByteBuffer{bytes, sizeof(StorageRecord), 4u * sizeof(StorageRecord)});
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(typed.copyToData(typed_host), "failed to read typed");
    require(bytes.copyToData(bytes_host), "failed to read bytes");
    require(indirect.copyToData(indirect_host), "failed to read indirect");
    auto expected = initial;
    for (uint i = 0; i < 4u; ++i) {
        expected[i + 1].tag = 100u + i;
        expected[i + 1].points[i % 2].y = float(20u + i);
        std::swap(expected[i + 1].points[i % 2].x, expected[i + 1].points[i % 2].z);
        expected[i + 1].transform[i % 3][(i + 1) % 3] = float(30u + i);
    }
    for (const auto *values : {typed_host.data(), bytes_host.data(), indirect_host.data()}) {
        for (uint i = 0; i < count; ++i) {
            if (values[i].tag != expected[i].tag) {
                const char *kind = values == typed_host.data() ? "typed" : values == bytes_host.data() ? "byte" : "bindless";
                std::cerr << "nested " << kind << " record=" << i << " tag=" << values[i].tag << " expected=" << expected[i].tag << std::endl;
            }
            require(values[i].tag == expected[i].tag, "nested scalar assignment or view offset differs");
            for (uint j = 0; j < 2; ++j)
                for (uint k = 0; k < 3; ++k)
                    require(values[i].points[j][k] == expected[i].points[j][k], "nested vector assignment changed another member");
            for (uint j = 0; j < 3; ++j)
                for (uint k = 0; k < 3; ++k)
                    require(values[i].transform[j][k] == expected[i].transform[j][k], "nested matrix assignment used the wrong column stride");
        }
    }
}

void test_vector_record_copies() {
    constexpr uint count = 4u;
    array<VectorStorageRecord, count> source{}, destination{}, expected{};
    std::memset(source.data(), 0xa5, sizeof(source));
    std::memset(destination.data(), 0xcd, sizeof(destination));
    std::memset(expected.data(), 0xcd, sizeof(expected));
    constexpr uint bits[]{0x00000000u, 0x80000000u, 0x7fc12345u, 0x00000001u};
    for (uint i = 0; i < count; ++i) {
        source[i].tag = 100u + i;
        for (uint j = 0; j < 4u; ++j) source[i].color[j] = std::bit_cast<float>(bits[(i + j) % 4u]);
        source[i].uv = make_float2(float(i) + .25f, -float(i) - .5f);
        source[i].enabled = i % 2u;
        source[i].point = {float(i) + 1.f, float(i) + 2.f, float(i) + 3.f};
        source[i].guard = 0x12345678u + i;
        expected[i].tag = source[i].tag;
        for (uint j = 0; j < 4u; ++j) expected[i].color[j] = source[i].color[j];
        for (uint j = 0; j < 2u; ++j) expected[i].uv[j] = source[i].uv[j];
        expected[i].enabled = source[i].enabled;
        for (uint j = 0; j < 3u; ++j) expected[i].point[j] = source[i].point[j];
        expected[i].guard = source[i].guard;
    }
    HardwareBuffer typed_source(source, storage);
    HardwareBuffer typed_destination(destination, storage);
    Kernel typed_kernel = [](BufferVar<VectorStorageRecord> in, BufferVar<VectorStorageRecord> out) {
        out.write(dispatch_id(), in.read(dispatch_id()));
    };
    auto typed_shader = compile_kernel(typed_kernel, ComputePipeline<>::capabilities(), "storage-parity-native-vector-record");
    const ComputePipeline<> typed_pipeline(typed_shader.variant().compute);
    array<VectorStorageRecord, count> typed_host{};
    HardwareExecutor gpu;
    const auto args = typed_shader.encode(count, typed_source, typed_destination);
    for (const auto &part : args.parts)
        gpu << typed_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                       args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(typed_destination.copyToData(typed_host), "failed to read typed_destination");
    require(std::memcmp(typed_host.data(), expected.data(), sizeof(expected)) == 0,
            "native vector record copy changed FP32 bits, padding or scalar fields");

    // A byte view may contain the same type at a root that is only word aligned.
    // Both direct and bindless accesses must preserve the original scalar path.
    for (uint prefix : {4u, 8u, 16u}) {
        const uint byte_count = prefix + uint(sizeof(source)) + 16u;
        vector<uchar> input(byte_count, 0xa5u), output(byte_count, 0xcdu), expected_bytes(byte_count, 0xcdu);
        std::memcpy(input.data() + prefix, source.data(), sizeof(source));
        std::memcpy(expected_bytes.data() + prefix, expected.data(), sizeof(expected));
        HardwareBuffer bytes_source(input, storage);
        HardwareBuffer bytes_destination(output, storage);
        HardwareBuffer indirect_destination(output, storage);
        BindlessArray bindless;
        auto source_slot = bindless.emplace(ByteBuffer{bytes_source, prefix, sizeof(source)});
        auto destination_slot = bindless.emplace(ByteBuffer{indirect_destination, prefix, sizeof(source)});
        Kernel bytes_kernel = [&bindless, source_slot, destination_slot](ByteBufferVar in, ByteBufferVar out) {
            Uint offset = dispatch_id() * uint(sizeof(VectorStorageRecord));
            out.store(offset, in.load_as<VectorStorageRecord>(offset));
            bindless.byte_buffer_var(destination_slot).store(offset,
                bindless.byte_buffer_var(source_slot).load_as<VectorStorageRecord>(offset));
        };
        auto bytes_shader = compile_kernel(bytes_kernel, ComputePipeline<>::capabilities(), "storage-parity-vector-record-byte-root-" + std::to_string(prefix));
        const ComputePipeline<> bytes_pipeline(bytes_shader.variant().compute);
        vector<uchar> direct_host(byte_count), indirect_host(byte_count);
        const auto args = bytes_shader.encode(count, ByteBuffer{bytes_source, prefix, sizeof(source)},
                                                   ByteBuffer{bytes_destination, prefix, sizeof(source)});
        for (const auto &part : args.parts)
            gpu << bytes_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                           args.arguments, args.address_offset, args.pointers);
        gpu.commit().wait();
        require(bytes_destination.copyToData(direct_host), "failed to read bytes_destination");
        require(indirect_destination.copyToData(indirect_host), "failed to read indirect_destination");
        require(direct_host == expected_bytes && indirect_host == expected_bytes,
                "vector record byte copy changed unaligned fields, padding, sentinels or FP32 payloads");
    }
}

void test_nested_integer_vector_copies() {
    constexpr uint count = 4u;
    array<NestedIntegerStorageRecord, count> initial{}, host{};
    for (uint i = 0u; i < count; ++i) {
        initial[i].prefix.tag = 0xfedc0000u + i;
        initial[i].prefix.value = std::bit_cast<float>(0x7fc12345u + i);
        initial[i].prefix.unsigned_pair = make_uint2(0x80000000u + i, 0xffffffffu - i);
        initial[i].signed_pair = make_int2(std::bit_cast<int>(0x80000000u + i), -int(i) - 1);
        initial[i].unsigned_pair = make_uint2(i, 0x7fffffffu - i);
        initial[i].signed_quad = make_int4(-1, 0, 2147483647, std::bit_cast<int>(0x80000000u));
        initial[i].unsigned_quad = make_uint4(0u, 0xffffffffu, 0x80000000u + i, 0x7fffffffu - i);
    }
    HardwareBuffer input(initial, storage);
    HardwareBuffer output(count, sizeof(NestedIntegerStorageRecord), storage);
    Kernel kernel = [](BufferVar<NestedIntegerStorageRecord> in, BufferVar<NestedIntegerStorageRecord> out) {
        out.write(dispatch_id(), in.read(dispatch_id()));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "storage-parity-nested-native-integer-vectors");
    const ComputePipeline<> pipeline(shader.variant().compute);
    HardwareExecutor gpu;
    const auto args = shader.encode(count, input, output);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(output.copyToData(host), "failed to read output");
    require(std::memcmp(host.data(), initial.data(), sizeof(initial)) == 0,
            "nested vector copying changed NaN payloads, nested offsets or int/uint vector bits");
}

template<uint N>
void test_bool_vectors() {
    using Value = Vector<bool, N>;
    array<Value, 6> initial{};
    for (uint i = 0; i < initial.size(); ++i)
        for (uint j = 0; j < N; ++j) initial[i][j] = ((i + j) % 2u) != 0;
    HardwareBuffer input(sizeof(initial), storage, initial.data());
    HardwareBuffer output(sizeof(initial), storage, initial.data());
    HardwareBuffer raw(sizeof(initial), storage, initial.data());
    BindlessArray bindless;
    auto slot = bindless.emplace(ByteBuffer{input, sizeof(Value), 4u * sizeof(Value)});
    Kernel kernel = [&bindless, slot](ByteBufferVar src, ByteBufferVar dst, ByteBufferVar bytes) {
        Uint i = dispatch_id();
        Uint offset = i * uint(sizeof(Value));
        dst.store(offset, src.load_as<Value>(offset));
        dst.load_as<Value>(offset)[i % N] = true;
        bytes.store(offset, bindless.byte_buffer_var(slot).load_as<Value>(offset));
        bytes.load_as<Value>(i * uint(sizeof(Value)))[i % N] = true;
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "storage-parity-bool" + std::to_string(N));
    const ComputePipeline<> pipeline(shader.variant().compute);
    array<Value, 6> typed_host{}, raw_host{};
    HardwareExecutor gpu;
    const auto args = shader.encode(4u, ByteBuffer{input, sizeof(Value), 4u * sizeof(Value)},
                                    ByteBuffer{output, sizeof(Value), 4u * sizeof(Value)},
                                    ByteBuffer{raw, sizeof(Value), 4u * sizeof(Value)});
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(output.copyToData(typed_host), "failed to read output");
    require(raw.copyToData(raw_host), "failed to read raw");
    for (uint i = 0; i < initial.size(); ++i)
        for (uint j = 0; j < N; ++j) {
            bool expected = (i >= 1u && i <= 4u && j == (i - 1u) % N) || initial[i][j];
            require(typed_host[i][j] == expected && raw_host[i][j] == expected,
                    "bool vector storage differs from its byte-sized host layout");
        }
}

void test_half_vectors() {
    array<half3, 6> halves{};
    for (uint i = 0; i < 6; ++i) {
        halves[i] = make_half3(half(1.f), half(2.f), half(3.f));
    }
    HardwareBuffer h(halves.size(), sizeof(half3), storage, halves.data());
    Kernel kernel = [](BufferVar<half3> h) {
        Uint i = dispatch_id();
        h[i][i % 3u] = cast<half>(cast<float>(i) + 0.5f);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "storage-parity-half-vectors");
    const ComputePipeline<> pipeline(shader.variant().compute);
    HardwareExecutor gpu;
    const auto args = shader.encode(4u, Buffer<half3>{h, 1u, 4u});
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(h.copyToData(halves.data(), halves.size() * sizeof(half3)), "failed to read half vectors");
    for (uint i = 0; i < 6; ++i)
        for (uint j = 0; j < 3; ++j) {
            bool changed = i >= 1u && i <= 4u && j == (i - 1u) % 3u;
            require(float(halves[i][j]) == (changed ? float(i - 1u) + .5f : float(j + 1u)), "half3 sub-element store changed adjacent values");
        }
}

void test_math_edges() {
    array<float, 8> inputs{0.f, -0.f, .5f, -.5f, 1.5f, -1.5f, 2.5f, -2.5f};
    HardwareBuffer input(inputs, storage);
    HardwareBuffer output(static_cast<uint>(inputs.size() + 1u), sizeof(float4), storage);
    HardwareBuffer integers(2u, sizeof(uint4), storage);
    Kernel kernel = [](BufferVar<float> in, BufferVar<float4> out, BufferVar<uint4> integers) {
        Uint i = dispatch_id();
        Float value = in.read(i);
        Half half_value = cast<half>(value);
        out.write(i, make_float4(sign(value), round(value), cast<float>(sign(half_value)), cast<float>(round(half_value))));
        $if(i == 0u) {
            out.write(8u, make_float4(fma(Float(1.000244140625f), Float(.999755859375f), Float(-1.f)),
                                    cast<float>(fma(Half(1.015625f), Half(.984375f), Half(-1.f))),
                                    cast<float>(sign(Int(0))), round(Float(8388609.f))));
            integers.write(0u, make_uint4(cast<uint>(sqr(Int(4097))), sqr(Uint(65535)),
                                          cast<uint>(sqr(Int(-4097))), sqr(Uint(4099))));
            integers.write(1u, sqr(make_uint4(Uint(4097u), Uint(65535u), Uint(4099u), Uint(65533u))));
        };
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "storage-parity-math-edges");
    const ComputePipeline<> pipeline(shader.variant().compute);
    array<float4, 9> host{};
    array<uint4, 2> integer_host{};
    HardwareExecutor gpu;
    const auto args = shader.encode(uint(inputs.size()), input, output, integers);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(integers.copyToData(integer_host), "failed to read integers");
    require(output.copyToData(host), "failed to read output");
    for (uint i = 0; i < inputs.size(); ++i) {
        float expected_sign = inputs[i] >= 0.f ? 1.f : -1.f;
        require(host[i].x == expected_sign && host[i].z == expected_sign, "sign of signed zero differs from DSL");
        require(host[i].y == std::round(inputs[i]) && host[i].w == std::round(inputs[i]), "round must round halfway values away from zero");
        if (inputs[i] == 0.f)
            require(std::signbit(host[i].y) == std::signbit(inputs[i]), "round lost signed zero");
    }
    std::cout << "FMA_EDGE scalar_bits=" << std::bit_cast<uint>(host[8].x)
              << " half_bits=" << std::bit_cast<uint>(host[8].y) << std::endl;
    require(host[8].x == -0.000000059604644775390625f,
            "binary32 fma did not preserve fused multiplication and addition");
    require(host[8].y == -0.000244140625f,
            "half fma did not preserve fused multiplication and addition");
    require(host[8].z == 1.f && host[8].w == 8388609.f, "integer sign or large floating-point round differs");
    array<uint4, 2> expected_integers{make_uint4(4097u * 4097u, 65535u * 65535u, 4097u * 4097u, 4099u * 4099u),
                                    make_uint4(4097u * 4097u, 65535u * 65535u, 4099u * 4099u, 65533u * 65533u)};
    for (uint i = 0; i < 2; ++i)
        for (uint j = 0; j < 4; ++j)
            require(integer_host[i][j] == expected_integers[i][j], "integer square lost precision by converting through float");
}

void test_fma32_rounding() {
    // Compare bits, including signed zero and gradual underflow. A double
    // multiply/add is not an independent FMA oracle near binary32 midpoints.
    const array<uint, 21> edges{0u, 0x80000000u, 1u, 0x80000001u, 0x007fffffu, 0x807fffffu,
        0x00800000u, 0x80800000u, 0x00800001u, 0x3f000000u, 0xbf000000u,
        0x3f800000u, 0xbf800000u, 0x3f800001u, 0x3f7fffffu, 0x7f7fffffu,
        0xff7fffffu, 0x7f800000u, 0xff800000u, 0x7fc12345u, 0x7f812345u};
    vector<uint4> inputs;
    auto append = [&](uint a, uint b, uint c) { inputs.push_back(make_uint4(a, b, c, 0u)); };
    for (uint a : edges) for (uint b : edges) for (uint c : edges) append(a, b, c);
    append(0x4672dc00u, 0x3f800000u, 0u); // -3 * 15543 = -46629, aligned low bits carry
    append(0x41f1a751u, 0x3f800000u, 0u); // negative square at exponent 6
    // Exact squares on both sides of the fast-path precision and exponent
    // bounds, and carries at the ends of the nonpositive-square range.
    for (uint exponent = 1; exponent < 255; ++exponent)
        for (uint fraction : {0u, 0x1000u, 0x1001u, 0x7ff000u, 0x7fffffu}) {
            const uint x = (exponent << 23u) | fraction;
            append(x, x, 0u);
            append(x | 0x80000000u, x, 0x3f800001u);
        }
    append(0x7f7fffffu, 0x40000000u, 0xff7fffffu); // finite result after overflowing product
    append(0x3f800001u, 0x3f7ffffeu, 0xbf800000u);
    append(0x2b800001u, 0x2afffffeu, 0x97000000u); // deep cancellation needs a left shift

    uint state = 0x7a9b3c51u;
    auto random_bits = [&] { state ^= state << 13u; state ^= state >> 17u; state ^= state << 5u; return state; };
    for (uint i = 0u; i < 512u; ++i) {
        uint a = random_bits(), b = random_bits(), c = random_bits();
        append(a, b, c);
        if ((a & 0x7f800000u) != 0x7f800000u && (b & 0x7f800000u) != 0x7f800000u) {
            const float opposite_product = float(-double(std::bit_cast<float>(a)) * double(std::bit_cast<float>(b)));
            append(a, b, std::bit_cast<uint>(opposite_product));
        }
        uint exponent = 1u + random_bits() % 253u;
        a = (a & 0x807fffffu) | (exponent << 23u);
        c = std::bit_cast<uint>(float(std::ldexp(1.0, int(exponent) - 151)));
        c += random_bits() % 3u - 1u;
        append(a, 0x3f800000u, c | (random_bits() & 0x80000000u));
    }
    // (1+2^-k)*(1-2^-k)-1 has an exact residual of -2^-2k. Sweep
    // all scales through subnormal/zero rounding and every significand split.
    for (int power = -149; power <= 127; ++power) for (uint k = 1u; k <= 23u; ++k) {
        int power_a = power / 2, power_b = power - power_a;
        uint a = (uint(power_a + 127) << 23u) | (1u << (23u - k));
        uint b = (uint(power_b + 126) << 23u) | (0x800000u - (1u << (24u - k)));
        uint c = power >= -126 ? uint(power + 127) << 23u : 1u << uint(power + 149);
        append(a, b, c ^ 0x80000000u);
        append(a ^ 0x80000000u, b, c);
    }
    // Random odd mantissas with a product one unit either side of an exactly
    // representable addend exercise cancellation beyond the symmetric family.
    for (uint pair = 0u; pair < 8u; ++pair) {
        uint mantissa_a = 0x800001u | (random_bits() & 0x7fffffu);
        uint inverse = mantissa_a;
        for (uint step = 0u; step < 5u; ++step) inverse *= 2u - mantissa_a * inverse;
        inverse &= 0xffffffu;
        bool positive_residual = inverse >= 0x800000u;
        uint mantissa_b = positive_residual ? inverse : (0x1000000u - inverse);
        uint64_t product = uint64_t(mantissa_a) * uint64_t(mantissa_b);
        uint64_t addend = positive_residual ? product - 1u : product + 1u;
        for (int scale = -110; scale < -64; ++scale) {
            int power_a = scale / 2, power_b = scale - power_a;
            uint a = (uint(power_a + 127) << 23u) | (mantissa_a & 0x7fffffu);
            uint b = (uint(power_b + 127) << 23u) | (mantissa_b & 0x7fffffu);
            uint c = std::bit_cast<uint>(float(-std::ldexp(double(addend), scale - 46)));
            append(a, b, c);
            append(a ^ 0x80000000u, b, c ^ 0x80000000u);
            append(a, b ^ 0x80000000u, c ^ 0x80000000u);
            append(a ^ 0x80000000u, b ^ 0x80000000u, c);
        }
    }
    static constexpr uint rows = 4u;
    HardwareBuffer source(inputs, storage);
    HardwareBuffer destination(static_cast<uint>(inputs.size() * rows), sizeof(uint4), storage);
    Kernel kernel = [](BufferVar<uint4> in, BufferVar<uint4> out) {
        Uint i = dispatch_id();
        Uint4 bits = in.read(i);
        Float a = as<float>(bits.x), b = as<float>(bits.y), c = as<float>(bits.z);
        Float4 left = as<float4>(make_uint4(bits.x, bits.y, bits.z, bits.x ^ 0x80000000u));
        Float4 right = as<float4>(make_uint4(bits.y, bits.z, bits.x, bits.y));
        Float4 addend = as<float4>(make_uint4(bits.z, bits.x, bits.y, bits.z));
        out.write(i * rows, make_uint4(as<uint>(fma(a, b, c)), 0u, 0u, 0u));
        out.write(i * rows + 1u, as<uint4>(fma(left, right, addend)));
        Float2x2 matrix_a = make_float2x2(left.x, left.y, left.z, left.w);
        Float2x2 matrix_b = make_float2x2(right.x, right.y, right.z, right.w);
        Float2x2 matrix_c = make_float2x2(addend.x, addend.y, addend.z, addend.w);
        auto result = fma(matrix_a, matrix_b, matrix_c);
        out.write(i * rows + 2u, as<uint4>(make_float4(result[0u], result[1u])));
        Float neg = -3.f * abs(a);
        Uint square = as<uint>(fma(a, a, c));
        Uint add = as<uint>(fma(neg, neg, -neg));
        out.write(i * rows + 3u, make_uint4(square, add, as<uint>(neg), 0u));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "storage-parity-fma32-rne",
                                 {.float32_fma_mode = Float32FmaMode::Software});
    const ComputePipeline<> pipeline(shader.variant().compute);
    vector<uint4> actual(inputs.size() * rows);
    HardwareExecutor gpu;
    const auto args = shader.encode(uint(inputs.size()), source, destination);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(destination.copyToData(actual), "failed to read destination");
    uint failures = 0u;
    auto check = [&](uint result, uint a, uint b, uint c, uint index, const char *shape) {
        uint expected = std::bit_cast<uint>(std::fma(std::bit_cast<float>(a), std::bit_cast<float>(b), std::bit_cast<float>(c)));
        if (result == expected || ((result & 0x7fffffffu) > 0x7f800000u && (expected & 0x7fffffffu) > 0x7f800000u)) return;
        if (failures++ < 16u)
            std::cerr << "FMA32_RNE shape=" << shape << " row=" << index << " a=" << a << " b=" << b << " c=" << c
                      << " actual=" << result << " expected=" << expected << std::endl;
    };
    for (uint i = 0u; i < inputs.size(); ++i) {
        const auto v = inputs[i];
        check(actual[i * rows].x, v.x, v.y, v.z, i, "scalar");
        const auto extra = actual[i * rows + 3u];
        check(extra.x, v.x, v.x, v.z, i, "square");
        check(extra.y, extra.z, extra.z, extra.z ^ 0x80000000u, i, "negative square");
        const uint4 a = make_uint4(v.x, v.y, v.z, v.x ^ 0x80000000u);
        const uint4 b = make_uint4(v.y, v.z, v.x, v.y), c = make_uint4(v.z, v.x, v.y, v.z);
        for (uint j = 0u; j < 4u; ++j) {
            check(actual[i * rows + 1u][j], a[j], b[j], c[j], i, "vector");
            check(actual[i * rows + 2u][j], a[j], b[j], c[j], i, "matrix");
        }
    }
    std::cout << "FMA32_RNE inputs=" << inputs.size() << " comparisons=" << inputs.size() * 11u << " mismatches=" << failures << std::endl;
    require(failures == 0u, "binary32 fma must round the exact product and sum once");
}

void check_fma32_spirv(const fs::path &path, bool expect_native) {
    constexpr uint header_words = 5u, op_execution_mode = 16u, op_fma_khr = 4427u;
    constexpr uint rounding_mode_rte = 4462u;
    const auto bytes = fs::file_size(path);
    require(bytes >= header_words * sizeof(uint) && bytes % sizeof(uint) == 0u,
            "invalid SPIR-V size for FP32 FMA mode test");
    vector<uint> words(bytes / sizeof(uint));
    std::ifstream input(path, std::ios::binary);
    require(bool(input.read(reinterpret_cast<char *>(words.data()), std::streamsize(bytes))) &&
            words.front() == 0x07230203u, "unable to read FP32 FMA SPIR-V");
    bool native = false, fp32_rte = false;
    for (size_t offset = header_words; offset < words.size();) {
        const uint count = words[offset] >> 16u, opcode = words[offset] & 0xffffu;
        require(count && count <= words.size() - offset, "malformed FP32 FMA SPIR-V instruction");
        native |= opcode == op_fma_khr;
        fp32_rte |= opcode == op_execution_mode && count == 4u &&
                    words[offset + 2u] == rounding_mode_rte && words[offset + 3u] == 32u;
        offset += count;
    }
    require(native == expect_native, "FP32 FMA mode selected the wrong instruction");
    require(!fp32_rte, "an FP32-only FMA shader must omit the RTE32 execution mode");
}

void test_fma32_modes(bool require_native) {
    // Cancellation and both midpoint directions with normal operands and results.
    constexpr size_t case_count = 4u;
    constexpr float half_ulp = 0x1p-24f;
    constexpr uint odd_midpoint_neighbor = 0x3f800001u;
    const array<float4, case_count> inputs{make_float4(4097.f, 4097.f, -16785408.f, 0.f),
        make_float4(1.000244140625f, .999755859375f, -1.f, 0.f),
        make_float4(1.f, 1.f, half_ulp, 0.f),
        make_float4(1.f, std::bit_cast<float>(odd_midpoint_neighbor), half_ulp, 0.f)};
    Kernel kernel = [](BufferVar<float4> in, BufferVar<uint> out) {
        Uint i = dispatch_id();
        Float4 v = in.read(i);
        out.write(i, as<uint>(fma(v.x, v.y, v.z)));
    };
    HardwareBuffer source(inputs, storage);
    HardwareBuffer destination(static_cast<uint>(inputs.size()), sizeof(uint), storage);
    HardwareExecutor gpu;
    auto verify = [&](const auto &shader, bool uses_native) {
        array<uint, case_count> actual{};
        const ComputePipeline<> pipeline(shader.variant().compute);
        const auto args = shader.encode(uint(inputs.size()), source, destination);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu.commit().wait();
        require(destination.copyToData(actual), "failed to read destination");
        for (size_t i = 0u; i < inputs.size(); ++i) {
            const auto v = inputs[i];
            const uint nearest_even = std::bit_cast<uint>(std::fma(v.x, v.y, v.z));
            // Both midpoint cases share the same odd neighbor.
            const bool native_alternative = uses_native && i >= 2u && actual[i] == odd_midpoint_neighbor;
            require(actual[i] == nearest_even || native_alternative,
                    "FP32 FMA rounded outside the permitted result");
        }
    };
    const auto cache = ShaderFiles::instance().cache_directory() / "slang_cache";
    auto new_module = [&](const fs::path &previous, const fs::path &also_previous = {}) {
        fs::path path;
        for (const auto &entry : fs::directory_iterator(cache)) {
            if (entry.path().extension() != ".spv" || entry.path() == previous || entry.path() == also_previous) continue;
            require(path.empty(), "expected exactly one new FP32 FMA SPIR-V cache entry");
            path = entry.path();
        }
        require(!path.empty(), "FP32 FMA mode did not produce a distinct SPIR-V cache entry");
        return path;
    };

    const bool has_native = ::ComputePipeline<>::capabilities().shaderFmaFloat32;
    const auto default_shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "storage-parity-fma32-default");
    require(default_shader.requested_options().float32_fma_mode == Float32FmaMode::Auto,
            "default FP32 FMA mode must select automatically");
    const auto default_module = new_module({});
    check_fma32_spirv(default_module, has_native);
    verify(default_shader, has_native);

    // Use the same description for both explicit modes to check cache separation.
    const auto software = compile_kernel(kernel, ComputePipeline<>::capabilities(), "storage-parity-fma32-modes",
                                         {.float32_fma_mode = Float32FmaMode::Software});
    require(software.requested_options().float32_fma_mode == Float32FmaMode::Software,
            "compiled shader did not retain the requested software FP32 FMA mode");
    const auto software_module = new_module(default_module);
    check_fma32_spirv(software_module, false);
    verify(software, false);

    if (!has_native && !require_native) {
        std::cout << "FMA32_MODES software=verified native=unavailable default=software" << std::endl;
        return;
    }
    const auto native = compile_kernel(kernel, ComputePipeline<>::capabilities(), "storage-parity-fma32-modes",
                                       {.float32_fma_mode = Float32FmaMode::Native});
    require(native.requested_options().float32_fma_mode == Float32FmaMode::Native,
            "compiled shader did not retain the requested native FP32 FMA mode");
    check_fma32_spirv(new_module(default_module, software_module), true);
    verify(native, true);
    std::cout << "FMA32_MODES software=verified native=verified default=native" << std::endl;
}

double fma_half_value(uint bits) {
    uint exponent = (bits >> 10u) & 31u, fraction = bits & 1023u;
    double value = exponent == 31u ? (fraction ? std::numeric_limits<double>::quiet_NaN() : std::numeric_limits<double>::infinity())
        : std::ldexp(double(exponent ? 1024u + fraction : fraction), exponent ? int(exponent) - 25 : -24);
    return std::copysign(value, (bits & 0x8000u) ? -1.0 : 1.0);
}

uint fma_half_reference(double value) {
    if (std::isnan(value)) return 0x7e00u;
    uint sign = std::signbit(value) ? 0x8000u : 0u;
    double magnitude = std::abs(value);
    if (magnitude >= 65520.0) return sign | 0x7c00u;
    if (magnitude == 0.0) return sign;
    int exponent = std::ilogb(magnitude), quantum = std::max(exponent - 10, -24);
    double units = std::ldexp(magnitude, -quantum);
    uint significand = uint(std::floor(units));
    double remainder = units - double(significand);
    if (remainder > 0.5 || (remainder == 0.5 && (significand & 1u))) ++significand;
    if (exponent < -14) return sign | significand;
    if (significand == 2048u) { significand = 1024u; ++exponent; }
    return sign | (uint(exponent + 15) << 10u) | (significand & 1023u);
}

void test_fma16_rounding() {
    // Binary64 retains every relevant bit of a binary16 product/addend near a
    // Half rounding boundary; this oracle never rounds through binary32.
    const array<uint, 23> edges{0u, 0x8000u, 1u, 0x8001u, 0x3ffu, 0x83ffu,
        0x400u, 0x8400u, 0x401u, 0x8401u, 0x3800u, 0xb800u, 0x3c00u, 0xbc00u,
        0x3c01u, 0x3bffu, 0x3e00u, 0x7bffu, 0xfbffu, 0x7c00u, 0xfc00u, 0x7e01u, 0x7c01u};
    vector<uint4> inputs;
    auto append = [&](uint a, uint b, uint c) { inputs.push_back(make_uint4(a, b, c, 0u)); };
    for (uint a : edges) for (uint b : edges) for (uint c : edges) append(a, b, c);
    // Exact Half midpoint nudged by a smaller addend that float32 RNE loses.
    append(0x3c01u, 0x3e00u, 0x8001u); append(0x3c01u, 0x3e00u, 1u);
    append(0xbc01u, 0x3e00u, 1u); append(0xbc01u, 0x3e00u, 0x8001u);
    for (uint bits = 0u; bits < 65536u; ++bits) {
        append(bits, 0x3e00u, 0x8001u);
        append(bits, 0x3800u, 1u);
    }
    uint state = 0xf16a2026u;
    auto random_bits = [&] { state ^= state << 13u; state ^= state >> 17u; state ^= state << 5u; return state & 0xffffu; };
    for (uint i = 0u; i < 4096u; ++i) {
        uint a = random_bits(), b = random_bits(), c = random_bits();
        if (i % 3u == 0u && (a & 0x7c00u) != 0x7c00u && (b & 0x7c00u) != 0x7c00u) {
            c = fma_half_reference(-fma_half_value(a) * fma_half_value(b));
            if ((c & 0x7c00u) != 0x7c00u) c = (c + random_bits() % 3u - 1u) & 0xffffu;
        }
        append(a, b, c);
    }
    static constexpr uint rows = 3u;
    HardwareBuffer source(inputs, storage);
    HardwareBuffer destination(static_cast<uint>(inputs.size() * rows), sizeof(uint4), storage);
    Kernel kernel = [](BufferVar<uint4> in, BufferVar<uint4> out) {
        Uint i = dispatch_id();
        Uint4 bits = in.read(i);
        Half a = as<half2>(bits.x).x, b = as<half2>(bits.y).x, c = as<half2>(bits.z).x;
        Half4 left = make_half4(a, b, c, as<half2>(bits.x ^ 0x8000u).x);
        Half4 right = make_half4(b, c, a, b), addend = make_half4(c, a, b, c);
        out.write(i * rows, make_uint4(as<uint>(make_half2(fma(a, b, c), Half(0.f))) & 0xffffu, 0u, 0u, 0u));
        Uint2 packed = as<uint2>(fma(left, right, addend));
        out.write(i * rows + 1u, make_uint4(packed.x & 0xffffu, packed.x >> 16u, packed.y & 0xffffu, packed.y >> 16u));
        Half2x2 matrix_a = make_half2x2(left.x, left.y, left.z, left.w);
        Half2x2 matrix_b = make_half2x2(right.x, right.y, right.z, right.w);
        Half2x2 matrix_c = make_half2x2(addend.x, addend.y, addend.z, addend.w);
        auto result = fma(matrix_a, matrix_b, matrix_c);
        Uint2 matrix_packed = as<uint2>(make_half4(result[0u], result[1u]));
        out.write(i * rows + 2u, make_uint4(matrix_packed.x & 0xffffu, matrix_packed.x >> 16u,
                                         matrix_packed.y & 0xffffu, matrix_packed.y >> 16u));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "storage-parity-fma16-rne");
    const ComputePipeline<> pipeline(shader.variant().compute);
    vector<uint4> actual(inputs.size() * rows);
    HardwareExecutor gpu;
    const auto args = shader.encode(uint(inputs.size()), source, destination);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(destination.copyToData(actual), "failed to read destination");
    uint failures = 0u;
    auto check = [&](uint result, uint a, uint b, uint c, uint index, const char *shape) {
        uint expected = fma_half_reference(std::fma(fma_half_value(a), fma_half_value(b), fma_half_value(c)));
        if (result == expected || ((result & 0x7fffu) > 0x7c00u && (expected & 0x7fffu) > 0x7c00u)) return;
        if (failures++ < 16u)
            std::cerr << "FMA16_RNE shape=" << shape << " row=" << index << " a=" << a << " b=" << b << " c=" << c
                      << " actual=" << result << " expected=" << expected << std::endl;
    };
    for (uint i = 0u; i < inputs.size(); ++i) {
        auto v = inputs[i];
        check(actual[i * rows].x, v.x, v.y, v.z, i, "scalar");
        const uint4 a = make_uint4(v.x, v.y, v.z, v.x ^ 0x8000u);
        const uint4 b = make_uint4(v.y, v.z, v.x, v.y), c = make_uint4(v.z, v.x, v.y, v.z);
        for (uint j = 0u; j < 4u; ++j) {
            check(actual[i * rows + 1u][j], a[j], b[j], c[j], i, "vector");
            check(actual[i * rows + 2u][j], a[j], b[j], c[j], i, "matrix");
        }
    }
    std::cout << "FMA16_RNE inputs=" << inputs.size() << " comparisons=" << inputs.size() * 9u << " mismatches=" << failures << std::endl;
    require(failures == 0u, "binary16 fma must round the exact product and sum once");
}

void test_64bit_buffer_metadata() {
    constexpr uint64_t large_size = (uint64_t(1) << 32u) + 17u;
    HardwareBuffer output(2u, sizeof(ulong), storage);
    Kernel kernel = [](BufferVar<uint> in, ByteBufferVar bytes, BufferVar<ulong> out) {
        out.write(0u, in.size<ulong>());
        out.write(1u, bytes.size<ulong>());
    };
    // Test the shader ABI in isolation. Both input addresses stay null.
    // Only their 64-bit size words are read, so no oversized view or
    // corresponding GPU allocation is needed.
    auto code = compile_kernel(kernel, ::ComputePipeline<>::capabilities(), "storage-parity-64bit-metadata");
    ::ComputePipeline<> pipeline(code.variant().compute);
    auto args = code.encode(1u, Buffer<uint>{}, ByteBuffer{}, output);
    require(args.parts.size() == 1u, "metadata probe needs a single workgroup");
    auto &part = args.parts.front();
    const ShaderParameterLayout layout{*kernel.function()};
    auto &bytes = layout.is_inline() ? part.push : args.arguments;
    const size_t first = layout.is_inline() ? ShaderParameterLayout::inline_offset : 0u;
    static_assert(sizeof(BufferDesc<uint>) == sizeof(ByteBufferDesc));
    static_assert(offsetof(BufferDesc<uint>, size) == offsetof(ByteBufferDesc, size));
    require(bytes.size() >= first + 2 * sizeof(ByteBufferDesc), "missing buffer descriptor metadata");
    for (size_t i = 0; i < 2; ++i) {
        const size_t offset = first + i * sizeof(ByteBufferDesc) + offsetof(ByteBufferDesc, size);
        std::memcpy(bytes.data() + offset, &large_size, sizeof(large_size));
    }
    HardwareExecutor gpu;
    gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                             args.arguments, args.address_offset, args.pointers);
    array<ulong, 2> host{};
    gpu.commit().wait();
    require(output.copyToData(host), "failed to read output");
    require(host[0] == large_size && host[1] == large_size, "buffer size was truncated to 32 bits");
}

void test_global_block_barrier() {
    constexpr uint count = 256;
    HardwareBuffer scratch(count, sizeof(uint), storage);
    HardwareBuffer output(count, sizeof(uint), storage);
    Kernel kernel = [](BufferVar<uint> scratch, BufferVar<uint> out) {
        Uint i = dispatch_id();
        scratch.write(i, i + 100u);
        synchronize_block();
        out.write(i, scratch.read((i / 64u) * 64u + (i + 1u) % 64u));
    };
    kernel.function()->configure(make_uint3(4u, 1u, 1u), make_uint3(64u, 1u, 1u));
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "storage-parity-global-block-barrier");
    const ComputePipeline<> pipeline(shader.variant().compute);
    array<uint, count> host{};
    HardwareExecutor gpu;
    const auto args = shader.encode(count, scratch, output);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    require(output.copyToData(host), "failed to read output");
    for (uint i = 0; i < count; ++i)
        require(host[i] == (i / 64u) * 64u + (i + 1u) % 64u + 100u,
                "block barrier did not make global buffer writes visible to other lanes");
}
}

int main(int argc, char **argv) {
    const bool require_native = argc == 2 && std::string_view(argv[1]) == "--require-native";
    require(argc == 1 || require_native, "usage: test-runtime-storage-parity [--require-native]");
    test::SlangDiagnosticSource cache{"storage-parity"};
    test_fma32_modes(require_native);
    if (require_native) return EXIT_SUCCESS;
    test_nested_writes();
    test_vector_record_copies();
    test_nested_integer_vector_copies();
    test_bool_vectors<2>();
    test_bool_vectors<3>();
    test_bool_vectors<4>();
    test_half_vectors();
    test_math_edges();
    test_fma32_rounding();
    test_fma16_rounding();
    test_64bit_buffer_metadata();
    test_global_block_barrier();
    std::cout << "storage and math parity checks passed" << std::endl;
}
