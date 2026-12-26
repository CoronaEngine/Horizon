#include "dsl/compiler/compute.h"
#include <Horizon.h>

#include <array>
#include <chrono>
#include <future>
#include <cstdlib>
#include <iostream>

using namespace ocarina;

namespace {
constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;

void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

void test_interleaved_executors_on_two_host_threads() {
    auto a = HardwareBuffer::deviceLocal(1u, sizeof(uint), storage);
    auto b = HardwareBuffer::deviceLocal(1u, sizeof(uint), storage);
    HardwareBuffer first_readback(sizeof(uint), storage), second_readback(sizeof(uint), storage);
    Kernel kernel = [](BufferVar<uint> output, Uint value) { output.write(0u, value); };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "stream-order-interleaved");
    ComputePipeline<> pipeline(shader.variant().compute);
    HardwareExecutor first, second;
    std::promise<void> entered, resume;
    {
        const auto args = shader.encode(1u, a, 11u);
        for (const auto &part : args.parts)
            first << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                       args.arguments, args.address_offset, args.pointers);
        first << a.copyTo(first_readback);
    }
    first.commit();
    auto pending = std::async(std::launch::async, [&] {
        first.wait();
        uint value{};
        require(first_readback.copyToData(&value, sizeof(value)) && value == 11u,
                "worker observed stale data from the first submission");
        entered.set_value();
        require(resume.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready,
                "second executor did not finish while the worker was paused");
        const auto args = shader.encode(1u, a, 29u);
        for (const auto &part : args.parts)
            first << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                       args.arguments, args.address_offset, args.pointers);
        first << a.copyTo(first_readback);
        first.commit().wait();
        require(first_readback.copyToData(&value, sizeof(value)) && value == 29u,
                "first executor did not resume correctly");
    });
    require(entered.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready,
            "worker did not reach the interleaving point");
    for (uint expected : {37u, 53u}) {
        const auto args = shader.encode(1u, b, expected);
        for (const auto &part : args.parts)
            second << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
        second << b.copyTo(second_readback);
        second.commit().wait();
        uint value{};
        require(second_readback.copyToData(&value, sizeof(value)) && value == expected,
                "second executor returned stale data while the worker was paused");
    }
    resume.set_value();
    pending.get();
}

void test_staged_transfers_and_wait_without_commit() {
    constexpr uint count = 19u;
    auto input = HardwareBuffer::deviceLocal(1u, sizeof(uint), storage);
    auto output = HardwareBuffer::deviceLocal(1u, sizeof(uint), storage);
    Kernel kernel = [](BufferVar<uint> input, BufferVar<uint> output, Uint addend) {
        output.write(0u, input.read(0u) + addend);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "stream-order-transfer-parameters");
    ComputePipeline<> pipeline(shader.variant().compute);
    HardwareExecutor gpu;
    HardwareBuffer readback(count, sizeof(uint), storage);
    for (uint i = 0u; i < count; ++i) {
        const uint value = 1000u + i * 7u;
        gpu << HardwareBuffer(sizeof(value), storage, &value).copyTo(input);
        const auto args = shader.encode(1u, input, output, 3u * i);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu << output.copyTo(readback, 0, i * sizeof(uint), sizeof(uint));
        if (i % 4u == 3u) gpu.commit();
    }
    gpu.commit();
    auto complete = std::async(std::launch::async, [&] {
        gpu.wait();
        array<uint, count> results{};
        require(readback.copyToData(results), "asynchronous readback failed");
        for (uint i = 0u; i < count; ++i)
            require(results[i] == 1000u + i * 10u, "in-flight dispatch or transfer data was reused");
    });
    complete.get();

    // wait() must leave the 97-addend command queued. A separate executor
    // should still see only the 71-addend result until the second commit.
    for (uint addend : {71u, 97u}) {
        const auto args = shader.encode(1u, input, output, addend);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        if (addend == 71u) gpu.commit();
    }
    gpu.wait();
    constexpr uint last_input = 1000u + (count - 1u) * 7u;
    HardwareExecutor observer;
    HardwareBuffer observed(sizeof(uint), storage);
    observer << output.copyTo(observed);
    observer.commit().wait();
    uint result{};
    require(observed.copyToData(&result, sizeof(result)) && result == last_input + 71u,
            "wait flushed the next dispatch before commit");
    gpu << output.copyTo(observed);
    gpu.commit().wait();
    require(observed.copyToData(&result, sizeof(result)) && result == last_input + 97u,
            "queued dispatch was lost across wait");
}

void test_worker_waits_after_submitted_handles_are_released() {
    HardwareExecutor gpu;
    HardwareBuffer readback(sizeof(uint), storage);
    {
        auto resource = HardwareBuffer::deviceLocal(1u, sizeof(uint), storage);
        Kernel kernel = [](BufferVar<uint> output) { output.write(0u, 0x1234abcdu); };
        auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "stream-order-resource-release");
        ComputePipeline<> pipeline(shader.variant().compute);
        const auto args = shader.encode(1u, resource);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu << resource.copyTo(readback);
        gpu.commit();
    }
    auto complete = std::async(std::launch::async, [&] {
        gpu.wait();
        uint value{};
        require(readback.copyToData(&value, sizeof(value)), "worker could not read submitted result");
        return value;
    });
    require(complete.get() == 0x1234abcdu, "submitted commands lost resources after host release");
}

void test_worker_records_before_caller_submits() {
    HardwareExecutor gpu;
    HardwareBuffer readback(sizeof(uint), storage);
    auto recorded = std::async(std::launch::async, [&] {
        auto output = HardwareBuffer::deviceLocal(1u, sizeof(uint), storage);
        Kernel kernel = [](BufferVar<uint> output, Uint value) { output.write(0u, value); };
        auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "stream-order-retained-shader");
        ComputePipeline<> pipeline(shader.variant().compute);
        const auto args = shader.encode(1u, output, 0x7654abcdu);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu << output.copyTo(readback);
    });
    // The worker's program, pipeline, output and encoded arguments have all
    // gone out of scope before the caller submits the recorded commands.
    recorded.get();
    gpu.commit().wait();
    uint result{};
    require(readback.copyToData(&result, sizeof(result)) && result == 0x7654abcdu,
            "commands lost their pipeline, arguments or buffer before submission");
}

void test_many_commits_and_gpu_batch_reuse() {
    constexpr uint dispatch_count = 320u;
    constexpr array<uint, 3> checkpoints{95u, 223u, 319u};
    constexpr uint total = dispatch_count + checkpoints.size();
    auto output = HardwareBuffer::deviceLocal(total, sizeof(uint), storage);
    auto input = HardwareBuffer::deviceLocal(1u, sizeof(uint), storage);
    Kernel write_kernel = [](BufferVar<uint> output, Uint index, Uint value) {
        output.write(index, value);
    };
    Kernel copy_kernel = [](BufferVar<uint> input, BufferVar<uint> output, Uint index) {
        output.write(index, input.read(0u));
    };
    const auto caps = ComputePipeline<>::capabilities();
    auto write_shader = compile_kernel(write_kernel, caps, "stream-order-many-commit-parameters");
    auto copy_shader = compile_kernel(copy_kernel, caps, "stream-order-many-commit-host-upload");
    ComputePipeline<> write_pipeline(write_shader.variant().compute), copy_pipeline(copy_shader.variant().compute);
    HardwareExecutor gpu, exchange;
    HardwareBuffer snapshot(sizeof(uint), storage);
    uint checkpoint = 0u;
    for (uint i = 0u; i < dispatch_count; ++i) {
        const auto write_args = write_shader.encode(1u, output, i, 0x12000000u + i * 17u);
        for (const auto &part : write_args.parts)
            gpu << write_pipeline.dispatch(part.groups, part.push, write_args.bindings, write_args.uniform,
                                           write_args.arguments, write_args.address_offset, write_args.pointers);
        gpu.commit();
        if (checkpoint == checkpoints.size() || i != checkpoints[checkpoint]) continue;

        // The worker must consume this exact submission. The next producer
        // commit depends on the worker's upload and dispatch, not a CPU wait.
        exchange.wait(&gpu);
        exchange << output.copyTo(snapshot, i * sizeof(uint), 0, sizeof(uint));
        exchange.commit();
        auto worker = std::async(std::launch::async, [&, i, index = checkpoint] {
            exchange.wait();
            uint value{};
            require(snapshot.copyToData(&value, sizeof(value)) && value == 0x12000000u + i * 17u,
                    "worker observed the wrong checkpoint");
            const uint upload = 0xa5000000u + index * 23u;
            exchange << HardwareBuffer(sizeof(upload), storage, &upload).copyTo(input);
            const auto copy_args = copy_shader.encode(1u, input, output, dispatch_count + index);
            for (const auto &part : copy_args.parts)
                exchange << copy_pipeline.dispatch(part.groups, part.push, copy_args.bindings, copy_args.uniform,
                                                   copy_args.arguments, copy_args.address_offset, copy_args.pointers);
            exchange.commit();
        });
        worker.get();
        gpu.wait(&exchange);
        ++checkpoint;
    }
    HardwareBuffer readback(total, sizeof(uint), storage);
    gpu << output.copyTo(readback);
    gpu.commit().wait();
    array<uint, total> results{};
    require(readback.copyToData(results), "many-commit readback failed");
    require(checkpoint == checkpoints.size(), "missing host checkpoint");
    for (uint i = 0u; i < dispatch_count; ++i)
        require(results[i] == 0x12000000u + i * 17u,
                "many asynchronous commits reused in-flight dispatch parameters");
    for (uint i = 0u; i < checkpoints.size(); ++i)
        require(results[dispatch_count + i] == 0xa5000000u + i * 23u,
                "producer failed to observe the worker's upload and dispatch");

    auto reused = HardwareBuffer::deviceLocal(4u, sizeof(uint), storage);
    array<uint, 4> expected{};
    for (uint i = 0u; i < 96u; ++i) {
        uint index = i % 4u;
        expected[index] = 0xbeef0000u + i;
        const auto write_args = write_shader.encode(1u, reused, index, expected[index]);
        for (const auto &part : write_args.parts)
            gpu << write_pipeline.dispatch(part.groups, part.push, write_args.bindings, write_args.uniform,
                                           write_args.arguments, write_args.address_offset, write_args.pointers);
        gpu.commit().wait();
    }
    array<uint, 4> reused_results{};
    gpu << reused.copyTo(readback);
    gpu.commit().wait();
    require(readback.copyToData(reused_results), "batch reuse readback failed");
    for (uint i = 0u; i < expected.size(); ++i)
        require(reused_results[i] == expected[i], "synchronous batch reuse corrupted GPU output");
}

void test_retained_generations_without_submission_boundary() {
    constexpr uint count = 37u;
    HardwareBuffer readback(2u * count, sizeof(uint), storage);
    HardwareExecutor gpu;
    {
        auto output = HardwareBuffer::deviceLocal(2u * count, sizeof(uint), storage);
        Kernel fill_kernel = [](BufferVar<uint> buffer, Uint value) {
            buffer.write(dispatch_id(), value + dispatch_id());
        };
        Kernel read_kernel = [](BufferVar<uint> input, BufferVar<uint> output, Uint offset) {
            output.write(offset + dispatch_id(), input.read(dispatch_id()));
        };
        // Different arithmetic gives each reader a distinct shader-cache entry.
        Kernel second_read_kernel = [](BufferVar<uint> input, BufferVar<uint> output, Uint offset) {
            output.write(offset + dispatch_id(), input.read(dispatch_id()) + 7u);
        };
        const auto caps = ComputePipeline<>::capabilities();
        auto fill = compile_kernel(fill_kernel, caps, "stream-order-retain-fill");
        auto first_read = compile_kernel(read_kernel, caps, "stream-order-retain-read-A");
        auto second_read = compile_kernel(second_read_kernel, caps, "stream-order-retain-read-B");
        ComputePipeline<> fill_pipeline(fill.variant().compute);
        for (uint pass = 0u; pass < 2u; ++pass) {
            const uint size = (pass + 1u) * count;
            auto generation = HardwareBuffer::deviceLocal(size, sizeof(uint), storage);
            const auto fill_args = fill.encode(size, generation, 1100u * (pass + 1u));
            for (const auto &part : fill_args.parts)
                gpu << fill_pipeline.dispatch(part.groups, part.push, fill_args.bindings, fill_args.uniform,
                                              fill_args.arguments, fill_args.address_offset, fill_args.pointers);
            const auto &reader = pass == 0u ? first_read : second_read;
            ComputePipeline<> read_pipeline(reader.variant().compute);
            const auto read_args = reader.encode(count, generation, output, pass * count);
            for (const auto &part : read_args.parts)
                gpu << read_pipeline.dispatch(part.groups, part.push, read_args.bindings, read_args.uniform,
                                              read_args.arguments, read_args.address_offset, read_args.pointers);
            // Only the recorded commands still own this generation on the next pass.
        }
        gpu << output.copyTo(readback);
    }
    gpu.commit().wait();
    array<uint, count * 2u> results{};
    require(readback.copyToData(results), "generation readback failed");
    for (uint i = 0u; i < count; ++i) {
        require(results[i] == 1100u + i, "old generation was freed or overwritten before its GPU reader");
        require(results[count + i] == 2207u + i, "replacement generation did not survive its GPU reader");
    }
}

void test_retained_lifetime_on_executor_destruction() {
    HardwareBuffer readback(sizeof(uint), storage);
    {
        HardwareExecutor gpu;
        {
            auto output = HardwareBuffer::deviceLocal(1u, sizeof(uint), storage);
            Kernel kernel = [](BufferVar<uint> output) { output.write(0u, 0x1234a5a5u); };
            auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "stream-order-retain-executor-destruction");
            ComputePipeline<> pipeline(shader.variant().compute);
            const auto args = shader.encode(1u, output);
            for (const auto &part : args.parts)
                gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                         args.arguments, args.address_offset, args.pointers);
            gpu << output.copyTo(readback);
        }
        gpu.commit();
    }
    // Read immediately after destruction, without a second executor or explicit wait.
    uint result{};
    require(readback.copyToData(&result, sizeof(result)) && result == 0x1234a5a5u,
            "executor destruction did not finish the retained GPU batch");
}

} // namespace

int main() {
    test_interleaved_executors_on_two_host_threads();
    test_staged_transfers_and_wait_without_commit();
    test_worker_waits_after_submitted_handles_are_released();
    test_worker_records_before_caller_submits();
    test_many_commits_and_gpu_batch_reuse();
    test_retained_generations_without_submission_boundary();
    test_retained_lifetime_on_executor_destruction();
    std::cout << "stream order regression checks passed" << std::endl;
}
