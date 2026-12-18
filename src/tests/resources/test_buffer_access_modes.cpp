#include <cmath>
#include <cstdlib>
#include <iostream>

#include "core/stl.h"
#include "dsl/dsl.h"
#include "math/base.h"
#include "dsl/compiler/compute.h"

using namespace ocarina;

namespace {

[[nodiscard]] bool close_float(float lhs, float rhs, float eps = 1e-5f) {
    return std::abs(lhs - rhs) <= eps;
}

[[nodiscard]] bool equal_float4(float4 lhs, float4 rhs, float eps = 1e-5f) {
    return close_float(lhs.x, rhs.x, eps) &&
           close_float(lhs.y, rhs.y, eps) &&
           close_float(lhs.z, rhs.z, eps) &&
           close_float(lhs.w, rhs.w, eps);
}

[[nodiscard]] float4 make_input(uint index) {
    float value = static_cast<float>(index * 3u);
    return make_float4(value + 1.f, value + 2.f, value + 3.f, value + 4.f);
}

[[nodiscard]] float4 transform_value(float4 value) {
    return value + make_float4(10.f, 20.f, 30.f, 40.f);
}

void log_mismatch(const char *label, uint index, float4 actual, float4 expected) {
    std::cerr << "  FAIL [" << label << "] at index " << index
              << " expected=(" << expected.x << ", " << expected.y << ", " << expected.z << ", " << expected.w << ")"
              << " actual=(" << actual.x << ", " << actual.y << ", " << actual.z << ", " << actual.w << ")"
              << std::endl;
}

int verify_output(const char *label, const vector<float4> &actual, const vector<float4> &input) {
    int failures = 0;
    for (uint index = 0; index < input.size(); ++index) {
        float4 expected = transform_value(input[index]);
        if (!equal_float4(actual[index], expected)) {
            log_mismatch(label, index, actual[index], expected);
            ++failures;
        }
    }
    return failures;
}

int test_buffer_param(HardwareExecutor &gpu) {
    std::cout << "=== test_buffer_param ===" << std::endl;
    constexpr uint count = 32u;
    HardwareBuffer src(count, sizeof(float4), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer dst(count, sizeof(float4), HardwareBuffer::Usage::StorageBuffer);
    vector<float4> host_src(count);
    vector<float4> host_dst(count, make_float4(0.f));
    for (uint index = 0; index < count; ++index) {
        host_src[index] = make_input(index);
    }
    if (!src.copyFromData(host_src.data(), std::span{host_src}.size_bytes()))
        throw std::runtime_error("Failed to initialize src");

    Kernel kernel = [&](BufferVar<float4> input, BufferVar<float4> output, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Float4 value = input.read(index);
            output.write(index, value + make_float4(10.f, 20.f, 30.f, 40.f));
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_buffer_param");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, src, dst, count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!dst.copyToData(host_dst)) throw std::runtime_error("Failed to read dst");

    int failures = verify_output("buffer_param", host_dst, host_src);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_buffer_capture(HardwareExecutor &gpu) {
    std::cout << "=== test_buffer_capture ===" << std::endl;
    constexpr uint count = 32u;
    HardwareBuffer src(count, sizeof(float4), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer dst(count, sizeof(float4), HardwareBuffer::Usage::StorageBuffer);
    vector<float4> host_src(count);
    vector<float4> host_dst(count, make_float4(0.f));
    for (uint index = 0; index < count; ++index) {
        host_src[index] = make_input(index + 100u);
    }
    if (!src.copyFromData(host_src.data(), std::span{host_src}.size_bytes()))
        throw std::runtime_error("Failed to initialize src");

    Buffer<float4> input{src}, output{dst};
    Kernel kernel = [&]() {
        Uint index = dispatch_id();
        $if(index < count) {
            Float4 value = input.read(index);
            output.write(index, value + make_float4(10.f, 20.f, 30.f, 40.f));
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_buffer_capture");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!dst.copyToData(host_dst)) throw std::runtime_error("Failed to read dst");

    int failures = verify_output("buffer_capture", host_dst, host_src);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_bindless_buffer_capture(HardwareExecutor &gpu) {
    std::cout << "=== test_bindless_buffer_capture ===" << std::endl;
    constexpr uint count = 32u;
    HardwareBuffer src(count, sizeof(float4), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer dst(count, sizeof(float4), HardwareBuffer::Usage::StorageBuffer);
    vector<float4> host_src(count);
    vector<float4> host_dst(count, make_float4(0.f));
    for (uint index = 0; index < count; ++index) {
        host_src[index] = make_input(index + 200u);
    }
    if (!src.copyFromData(host_src.data(), std::span{host_src}.size_bytes()))
        throw std::runtime_error("Failed to initialize src");

    BindlessArray bindless;
    uint src_slot = bindless.emplace(src);
    uint dst_slot = bindless.emplace(dst);

    Kernel kernel = [&](Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Float4 value = bindless.buffer_var<float4>(src_slot).read(index);
            bindless.buffer_var<float4>(dst_slot).write(index, value + make_float4(10.f, 20.f, 30.f, 40.f));
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_bindless_buffer_capture");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!dst.copyToData(host_dst)) throw std::runtime_error("Failed to read dst");

    int failures = verify_output("bindless_buffer_capture", host_dst, host_src);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_bindless_buffer_param(HardwareExecutor &gpu) {
    std::cout << "=== test_bindless_buffer_param ===" << std::endl;
    constexpr uint count = 32u;
    HardwareBuffer src(count, sizeof(float4), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer dst(count, sizeof(float4), HardwareBuffer::Usage::StorageBuffer);
    vector<float4> host_src(count);
    vector<float4> host_dst(count, make_float4(0.f));
    for (uint index = 0; index < count; ++index) {
        host_src[index] = make_input(index + 300u);
    }
    if (!src.copyFromData(host_src.data(), std::span{host_src}.size_bytes()))
        throw std::runtime_error("Failed to initialize src");

    BindlessArray bindless;
    (void)bindless.emplace(src);
    (void)bindless.emplace(dst);

    Kernel kernel = [&](BindlessArrayVar ba, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Float4 value = ba.buffer_var<float4>(0u).read(index);
            ba.buffer_var<float4>(1u).write(index, value + make_float4(10.f, 20.f, 30.f, 40.f));
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_bindless_buffer_param");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, bindless, count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!dst.copyToData(host_dst)) throw std::runtime_error("Failed to read dst");

    int failures = verify_output("bindless_buffer_param", host_dst, host_src);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_argument_bounds() {
    // Both descriptions refer to bytes. Neither native count is the shader's uint count.
    HardwareBuffer single(4u * sizeof(uint), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer bytes(4u * sizeof(uint), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    int failures = 0;
    for (const auto &storage : {single, bytes}) {
        Buffer<uint> all{storage};
        auto middle = all.view(1u, 2u);
        failures += all.size() != 4u || middle.offset_in_byte() != sizeof(uint);
        failures += middle.view(0u, 0u).size() != 0u || middle.view(2u).size() != 0u;
        failures += ByteBuffer{middle}.size() != 2u * sizeof(uint);
        try {
            (void)middle.view(2u, 1u);
            ++failures;
        } catch (const std::out_of_range &) {}
        try {
            (void)Buffer<uint>{storage, SIZE_MAX, 1u};
            ++failures;
        } catch (const std::out_of_range &) {}
    }
    HardwareBuffer partial(sizeof(uint) + 1u, sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    try {
        (void)Buffer<uint>{partial};
        ++failures;
    } catch (const std::invalid_argument &) {}
    return failures;
}

int test_buffer_from_subview(HardwareExecutor &gpu) {
    const array<uint, 8> input{11u, 17u, 23u, 31u, 43u, 59u, 71u, 89u};
    HardwareBuffer owner(input, HardwareBuffer::Usage::StorageBuffer);
    Buffer<uint> alias{owner, 3u, 3u};
    HardwareBuffer output(3u, sizeof(uint), HardwareBuffer::Usage::StorageBuffer);
    Kernel kernel = [](BufferVar<uint> in, BufferVar<uint> out) {
        Uint i = dispatch_id();
        out.write(i, in.read(i));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "buffer-from-subview");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    array<uint, 3> downloaded{}, actual{};
    HardwareBuffer owner_readback(alias.size_in_byte(), HardwareBuffer::Usage::StorageBuffer);
    gpu << owner.copyTo(owner_readback, alias.offset_in_byte(), 0, alias.size_in_byte());
    for (const auto args = shader.encode(3u, alias, output); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!output.copyToData(actual)) throw std::runtime_error("Failed to read output");
    if (!owner_readback.copyToData(downloaded)) throw std::runtime_error("Failed to read owner");
    int failures = 0;
    for (uint i = 0; i < 3u; ++i) failures += downloaded[i] != input[3u + i] || actual[i] != input[3u + i];
    return failures;
}

int test_deferred_bindless_views(HardwareExecutor &gpu, uint padding) {
    const array<uint, 4> input{7u, 13u, 19u, 23u};
    array<uint, 3> actual{};
    HardwareBuffer output(static_cast<uint32_t>(actual.size()), sizeof(uint), HardwareBuffer::Usage::StorageBuffer);
    BindlessArray bindless;
    {
        HardwareBuffer source(input, HardwareBuffer::Usage::StorageBuffer);
        // Exercise both the inline and shared address tables, including aliases.
        for (uint i = 0; i < padding; ++i) bindless.emplace(source);
        const auto slot = bindless.emplace(Buffer<uint>{source, 1u, 1u});
        try {
            const auto desc = source.storeReadDescriptor();
            (void)HardwareExecutor::Descriptor::bufferTable(std::vector<std::byte>(16), {{desc, 4}, {desc, 0}});
            return 1;
        } catch (const std::invalid_argument &) {}
        // Check the index before validating a replacement. A rejected update
        // must leave the original descriptor and view available for dispatch.
        const auto transfer = HardwareBuffer::readback(sizeof(uint));
        try {
            bindless.set_buffer(slot + 1u, transfer);
            return 1;
        } catch (const std::out_of_range &) {}
        try {
            bindless.set_buffer(slot, transfer);
            return 1;
        } catch (const std::invalid_argument &) {}
        Kernel kernel = [&](BufferVar<uint> out, Uint index) {
            out.write(index, bindless.buffer_var<uint>(slot).read(0u));
        };
        auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "bindless-buffer-view-lifetime");
        const ComputePipeline<> shader_pipeline(shader.variant().compute);
        for (const auto args = shader.encode(1u, output, 2u); const auto &part : args.parts) {
            gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                            args.arguments, args.address_offset, args.pointers);
        }
        gpu.commit();
        // Reuse the first snapshot and replace its view while the first
        // submission still owns it. Neither dispatch may see the new offset.
        auto original = shader.encode(1u, output, 0u);
        // A retained table declares indirect accesses without patching any
        // parameter block, even if its descriptor dies before submission.
        original.bindings.push_back({HardwareExecutor::Descriptor::bufferTable(
                                         std::vector<std::byte>(8), {{source.storeReadDescriptor(), 0}}),
                                     ComputePipeline<>::Target::KeepAlive, UINT32_MAX});
        bindless.set_buffer(slot, Buffer<uint>{source, 3u, 1u});
        // Encoding freezes the old version, even if its upload happens later.
        for (const auto &part : original.parts) {
            gpu << shader_pipeline.dispatch(part.groups, part.push, original.bindings, original.uniform,
                                            original.arguments, original.address_offset, original.pointers);
        }
        for (const auto args = shader.encode(1u, output, 1u); const auto &part : args.parts) {
            gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                            args.arguments, args.address_offset, args.pointers);
        }
        bindless.remove_buffer(slot);
        try {
            (void)shader.encode(1u, output, 0u);
            return 1;
        } catch (const std::invalid_argument &) {
            // Already recorded commands keep their original bindings.
        }
    }
    // Both slot versions and the source buffer must survive until submission completes.
    gpu.commit().wait();
    if (!output.copyToData(actual)) throw std::runtime_error("Failed to read output");
    return actual[0] != input[1] || actual[1] != input[3] || actual[2] != input[1];
}

}// namespace

int main() {
    HardwareExecutor gpu;

    int total_failures = 0;
    total_failures += test_argument_bounds();
    total_failures += test_buffer_param(gpu);
    total_failures += test_buffer_capture(gpu);
    total_failures += test_bindless_buffer_capture(gpu);
    total_failures += test_bindless_buffer_param(gpu);
    total_failures += test_buffer_from_subview(gpu);
    total_failures += test_deferred_bindless_views(gpu, 0u);
    total_failures += test_deferred_bindless_views(gpu, 31u);

    if (total_failures != 0) {
        std::cerr << "[test-buffer-access-modes] failed with " << total_failures << " mismatches" << std::endl;
        return EXIT_FAILURE;
    }
    std::cout << "[test-buffer-access-modes] all checks passed" << std::endl;
    return EXIT_SUCCESS;
}
