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
    float value = static_cast<float>(index * 4u);
    return make_float4(value + 2.f, value + 4.f, value + 6.f, value + 8.f);
}

[[nodiscard]] float4 transform_value(float4 value) {
    return value * 2.f + make_float4(1.f, 3.f, 5.f, 7.f);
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

int test_bytebuffer_param(HardwareExecutor &gpu) {
    std::cout << "=== test_bytebuffer_param ===" << std::endl;
    constexpr uint count = 24u;
    HardwareBuffer src(count * sizeof(float4), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer dst(count * sizeof(float4), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    vector<float4> host_src(count);
    vector<float4> host_dst(count, make_float4(0.f));
    for (uint index = 0; index < count; ++index) {
        host_src[index] = make_input(index);
    }
    if (!src.copyFromData(host_src.data(), std::span{host_src}.size_bytes()))
        throw std::runtime_error("Failed to initialize src");

    Kernel kernel = [&](ByteBufferVar input, ByteBufferVar output, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Uint offset = index * static_cast<uint>(sizeof(float4));
            Float4 value = input.load_as<float4>(offset);
            output.store(offset, value * 2.f + make_float4(1.f, 3.f, 5.f, 7.f));
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_bytebuffer_param");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, src, dst, count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!dst.copyToData(host_dst)) throw std::runtime_error("Failed to read dst");

    int failures = verify_output("bytebuffer_param", host_dst, host_src);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_bytebuffer_capture(HardwareExecutor &gpu) {
    std::cout << "=== test_bytebuffer_capture ===" << std::endl;
    constexpr uint count = 24u;
    HardwareBuffer src(count * sizeof(float4), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer dst(count * sizeof(float4), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    vector<float4> host_src(count);
    vector<float4> host_dst(count, make_float4(0.f));
    for (uint index = 0; index < count; ++index) {
        host_src[index] = make_input(index + 50u);
    }
    if (!src.copyFromData(host_src.data(), std::span{host_src}.size_bytes()))
        throw std::runtime_error("Failed to initialize src");

    ByteBuffer input{src}, output{dst};
    Kernel kernel = [&]() {
        Uint index = dispatch_id();
        $if(index < count) {
            Uint offset = index * static_cast<uint>(sizeof(float4));
            Float4 value = input.load_as<float4>(offset);
            output.store(offset, value * 2.f + make_float4(1.f, 3.f, 5.f, 7.f));
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_bytebuffer_capture");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!dst.copyToData(host_dst)) throw std::runtime_error("Failed to read dst");

    int failures = verify_output("bytebuffer_capture", host_dst, host_src);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_bindless_bytebuffer_capture(HardwareExecutor &gpu) {
    std::cout << "=== test_bindless_bytebuffer_capture ===" << std::endl;
    constexpr uint count = 24u;
    HardwareBuffer src(count * sizeof(float4), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer dst(count * sizeof(float4), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    vector<float4> host_src(count);
    vector<float4> host_dst(count, make_float4(0.f));
    for (uint index = 0; index < count; ++index) {
        host_src[index] = make_input(index + 100u);
    }
    if (!src.copyFromData(host_src.data(), std::span{host_src}.size_bytes()))
        throw std::runtime_error("Failed to initialize src");

    BindlessArray bindless;
    uint src_slot = bindless.emplace(src);
    uint dst_slot = bindless.emplace(dst);

    Kernel kernel = [&](Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Uint offset = index * static_cast<uint>(sizeof(float4));
            Float4 value = bindless.byte_buffer_var(src_slot).load_as<float4>(offset);
            bindless.byte_buffer_var(dst_slot).store(offset, value * 2.f + make_float4(1.f, 3.f, 5.f, 7.f));
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_bindless_bytebuffer_capture");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!dst.copyToData(host_dst)) throw std::runtime_error("Failed to read dst");

    int failures = verify_output("bindless_bytebuffer_capture", host_dst, host_src);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_bindless_bytebuffer_param(HardwareExecutor &gpu) {
    std::cout << "=== test_bindless_bytebuffer_param ===" << std::endl;
    constexpr uint count = 24u;
    HardwareBuffer src(count * sizeof(float4), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer dst(count * sizeof(float4), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    vector<float4> host_src(count);
    vector<float4> host_dst(count, make_float4(0.f));
    for (uint index = 0; index < count; ++index) {
        host_src[index] = make_input(index + 150u);
    }
    if (!src.copyFromData(host_src.data(), std::span{host_src}.size_bytes()))
        throw std::runtime_error("Failed to initialize src");

    BindlessArray bindless;
    (void)bindless.emplace(src);
    (void)bindless.emplace(dst);

    Kernel kernel = [&](BindlessArrayVar ba, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Uint offset = index * static_cast<uint>(sizeof(float4));
            Float4 value = ba.byte_buffer_var(0u).load_as<float4>(offset);
            ba.byte_buffer_var(1u).store(offset, value * 2.f + make_float4(1.f, 3.f, 5.f, 7.f));
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_bindless_bytebuffer_param");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, bindless, count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!dst.copyToData(host_dst)) throw std::runtime_error("Failed to read dst");

    int failures = verify_output("bindless_bytebuffer_param", host_dst, host_src);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_bytebuffer_copy_views(HardwareExecutor &gpu) {
    const array<uchar, 8> input{1u, 3u, 5u, 7u, 9u, 11u, 13u, 15u};
    array<uchar, 8> actual{};
    HardwareBuffer src(input, HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer dst(actual, HardwareBuffer::Usage::StorageBuffer);
    const auto source = ByteBuffer{src}.view(3u, 3u);
    const auto target = ByteBuffer{dst}.view(1u, 4u).view(1u, 3u);
    gpu << src.copyTo(dst, source.offset(), target.offset(), source.size())
        << src.copyTo(dst, 1u, 6u, 2u);
    gpu.commit().wait();
    if (!dst.copyToData(actual)) throw std::runtime_error("Failed to read dst");
    const array<uchar, 8> expected{0u, 0u, 7u, 9u, 11u, 0u, 3u, 5u};
    return !std::equal(expected.begin(), expected.end(), actual.begin());
}

}// namespace

int main() {
    HardwareExecutor gpu;

    int total_failures = 0;
    total_failures += test_bytebuffer_copy_views(gpu);
    total_failures += test_bytebuffer_param(gpu);
    total_failures += test_bytebuffer_capture(gpu);
    total_failures += test_bindless_bytebuffer_capture(gpu);
    total_failures += test_bindless_bytebuffer_param(gpu);

    if (total_failures != 0) {
        std::cerr << "[test-bytebuffer-access-modes] failed with " << total_failures << " mismatches" << std::endl;
        return EXIT_FAILURE;
    }
    std::cout << "[test-bytebuffer-access-modes] all checks passed" << std::endl;
    return EXIT_SUCCESS;
}
