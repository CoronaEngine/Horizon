#include "tests/backend_test.h"
#include <algorithm>
#include <cstdlib>
#include <iostream>

#include "core/stl.h"
#include "dsl/dsl.h"

using namespace ocarina;

namespace {

void log_value_mismatch(const char *label, uint index, int actual, int expected) {
    std::cerr << "  FAIL [" << label << "] at index " << index
              << " expected=" << expected
              << " actual=" << actual
              << std::endl;
}

int verify_vector_equals(const char *label, const vector<int> &actual, const vector<int> &expected) {
    int failures = 0;
    if (actual.size() != expected.size()) {
        std::cerr << "  FAIL [" << label << "] size mismatch expected=" << expected.size()
                  << " actual=" << actual.size() << std::endl;
        return 1;
    }
    for (uint index = 0; index < actual.size(); ++index) {
        if (actual[index] != expected[index]) {
            log_value_mismatch(label, index, actual[index], expected[index]);
            ++failures;
        }
    }
    return failures;
}

int verify_permutation(const char *label, const vector<int> &actual, int start_value) {
    vector<int> sorted = actual;
    std::sort(sorted.begin(), sorted.end());
    int failures = 0;
    for (uint index = 0; index < sorted.size(); ++index) {
        int expected = start_value + static_cast<int>(index);
        if (sorted[index] != expected) {
            log_value_mismatch(label, index, sorted[index], expected);
            ++failures;
        }
    }
    return failures;
}

int verify_scalar(const char *label, int actual, int expected) {
    if (actual == expected) {
        return 0;
    }
    std::cerr << "  FAIL [" << label << "] expected=" << expected
              << " actual=" << actual
              << std::endl;
    return 1;
}

int test_buffer_fetch_add(HardwareExecutor &gpu) {
    std::cout << "=== test_buffer_fetch_add ===" << std::endl;
    constexpr uint count = 128u;
    HardwareBuffer counter(1u, sizeof(int), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer old_values(count, sizeof(int), HardwareBuffer::Usage::StorageBuffer);

    int counter_init = 0;
    int host_counter = -1;
    vector<int> host_old_values(count, -1);
    if (!counter.copyFromData(&counter_init, sizeof(counter_init))) throw std::runtime_error("Failed to initialize counter");

    Kernel kernel = [&](BufferVar<int> dst_counter, BufferVar<int> dst_old_values, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Int old_value = dst_counter.atomic(0u).fetch_add(1);
            dst_old_values.write(index, old_value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_atomic_buffer_fetch_add");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, counter, old_values, count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!counter.copyToData(&host_counter, sizeof(host_counter))) throw std::runtime_error("Failed to read counter");
    if (!old_values.copyToData(host_old_values)) throw std::runtime_error("Failed to read old_values");

    int failures = 0;
    failures += verify_scalar("buffer_fetch_add_counter", host_counter, static_cast<int>(count));
    failures += verify_permutation("buffer_fetch_add_old_values", host_old_values, 0);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_buffer_fetch_sub(HardwareExecutor &gpu) {
    std::cout << "=== test_buffer_fetch_sub ===" << std::endl;
    constexpr uint count = 96u;
    HardwareBuffer counter(1u, sizeof(int), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer old_values(count, sizeof(int), HardwareBuffer::Usage::StorageBuffer);

    int counter_init = static_cast<int>(count * 2u);
    int host_counter = -1;
    vector<int> host_old_values(count, -1);
    if (!counter.copyFromData(&counter_init, sizeof(counter_init))) throw std::runtime_error("Failed to initialize counter");

    Kernel kernel = [&](BufferVar<int> dst_counter, BufferVar<int> dst_old_values, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Int old_value = dst_counter.atomic(0u).fetch_sub(1);
            dst_old_values.write(index, old_value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_atomic_buffer_fetch_sub");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, counter, old_values, count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!counter.copyToData(&host_counter, sizeof(host_counter))) throw std::runtime_error("Failed to read counter");
    if (!old_values.copyToData(host_old_values)) throw std::runtime_error("Failed to read old_values");

    int failures = 0;
    failures += verify_scalar("buffer_fetch_sub_counter", host_counter, static_cast<int>(count));
    failures += verify_permutation("buffer_fetch_sub_old_values", host_old_values, static_cast<int>(count + 1u));
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_buffer_exchange(HardwareExecutor &gpu) {
    std::cout << "=== test_buffer_exchange ===" << std::endl;
    constexpr uint count = 64u;
    HardwareBuffer values(count, sizeof(int), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer old_values(count, sizeof(int), HardwareBuffer::Usage::StorageBuffer);

    vector<int> host_initial(count, 0);
    vector<int> host_values(count, -1);
    vector<int> host_old_values(count, -1);
    vector<int> expected_final(count, 0);
    for (uint index = 0; index < count; ++index) {
        host_initial[index] = static_cast<int>(index * 7u + 3u);
        expected_final[index] = 1000 + static_cast<int>(index);
    }
    if (!values.copyFromData(host_initial.data(), std::span{host_initial}.size_bytes()))
        throw std::runtime_error("Failed to initialize values");

    Kernel kernel = [&](BufferVar<int> dst_values, BufferVar<int> dst_old_values, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Int new_value = 1000 + cast<int>(index);
            Int old_value = dst_values.atomic(index).exchange(new_value);
            dst_old_values.write(index, old_value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_atomic_buffer_exchange");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, values, old_values, count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!values.copyToData(host_values)) throw std::runtime_error("Failed to read values");
    if (!old_values.copyToData(host_old_values)) throw std::runtime_error("Failed to read old_values");

    int failures = 0;
    failures += verify_vector_equals("buffer_exchange_old_values", host_old_values, host_initial);
    failures += verify_vector_equals("buffer_exchange_final_values", host_values, expected_final);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_atomic_cas(HardwareExecutor &gpu) {
    std::cout << "=== test_atomic_cas ===" << std::endl;
    constexpr uint count = 64u;
    HardwareBuffer values(count, sizeof(int), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer success_old_values(count, sizeof(int), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer failed_old_values(count, sizeof(int), HardwareBuffer::Usage::StorageBuffer);

    vector<int> host_initial(count, 0);
    vector<int> host_values(count, -1);
    vector<int> host_success_old_values(count, -1);
    vector<int> host_failed_old_values(count, -1);
    vector<int> expected_final(count, 0);
    vector<int> expected_failed_old_values(count, 0);
    for (uint index = 0; index < count; ++index) {
        host_initial[index] = static_cast<int>(index);
        expected_final[index] = static_cast<int>(index + 100u);
        expected_failed_old_values[index] = expected_final[index];
    }
    if (!values.copyFromData(host_initial.data(), std::span{host_initial}.size_bytes()))
        throw std::runtime_error("Failed to initialize values");

    Kernel kernel = [&](BufferVar<int> dst_values,
                        BufferVar<int> dst_success_old_values,
                        BufferVar<int> dst_failed_old_values,
                        Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Int compare_value = cast<int>(index);
            Int expected_value = compare_value + 100;
            Int success_old_value = atomic_CAS(dst_values.at(index), compare_value, expected_value);
            Int failed_old_value = atomic_CAS(dst_values.at(index), compare_value, compare_value + 200);
            dst_success_old_values.write(index, success_old_value);
            dst_failed_old_values.write(index, failed_old_value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_atomic_cas");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, values, success_old_values, failed_old_values, count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!values.copyToData(host_values)) throw std::runtime_error("Failed to read values");
    if (!success_old_values.copyToData(host_success_old_values)) throw std::runtime_error("Failed to read success_old_values");
    if (!failed_old_values.copyToData(host_failed_old_values)) throw std::runtime_error("Failed to read failed_old_values");

    int failures = 0;
    failures += verify_vector_equals("atomic_cas_success_old_values", host_success_old_values, host_initial);
    failures += verify_vector_equals("atomic_cas_failed_old_values", host_failed_old_values, expected_failed_old_values);
    failures += verify_vector_equals("atomic_cas_final_values", host_values, expected_final);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_byte_buffer_fetch_add(HardwareExecutor &gpu) {
    std::cout << "=== test_byte_buffer_fetch_add ===" << std::endl;
    constexpr uint count = 128u;
    HardwareBuffer counter(sizeof(int), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer old_values(count, sizeof(int), HardwareBuffer::Usage::StorageBuffer);

    int counter_init = 0;
    int host_counter = -1;
    vector<int> host_old_values(count, -1);
    if (!counter.copyFromData(&counter_init, sizeof(counter_init))) throw std::runtime_error("Failed to initialize counter");

    Kernel kernel = [&](ByteBufferVar dst_counter, BufferVar<int> dst_old_values, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Int old_value = dst_counter.atomic<int>(0u).fetch_add(1);
            dst_old_values.write(index, old_value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_atomic_byte_buffer_fetch_add");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, counter, old_values, count); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!counter.copyToData(&host_counter, sizeof(host_counter))) throw std::runtime_error("Failed to read counter");
    if (!old_values.copyToData(host_old_values)) throw std::runtime_error("Failed to read old_values");

    int failures = 0;
    failures += verify_scalar("byte_buffer_fetch_add_counter", host_counter, static_cast<int>(count));
    failures += verify_permutation("byte_buffer_fetch_add_old_values", host_old_values, 0);
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

}// namespace

int main() {
    HardwareExecutor gpu;

    int total_failures = 0;
    total_failures += test_buffer_fetch_add(gpu);
    total_failures += test_buffer_fetch_sub(gpu);
    total_failures += test_buffer_exchange(gpu);
    total_failures += test_atomic_cas(gpu);
    total_failures += test_byte_buffer_fetch_add(gpu);

    if (total_failures != 0) {
        std::cerr << "[test-atomic] failed with " << total_failures << " mismatches" << std::endl;
        return EXIT_FAILURE;
    }
    std::cout << "[test-atomic] all checks passed" << std::endl;
    return EXIT_SUCCESS;
}
