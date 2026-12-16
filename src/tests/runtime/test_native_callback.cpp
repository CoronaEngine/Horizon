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
        std::cerr << "native transfer: " << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

}// namespace

int main() {
    constexpr uint count = 257u;
    auto source = HardwareBuffer::deviceLocal(count, sizeof(uint), storage);
    auto destination = HardwareBuffer::deviceLocal(count, sizeof(uint), storage);
    auto result = HardwareBuffer::deviceLocal(count, sizeof(uint), storage);
    Kernel produce = [](BufferVar<uint> out, Uint seed) { Uint i = dispatch_id(); out.write(i, i + seed); };
    Kernel consume = [](BufferVar<uint> in, BufferVar<uint> out) {
        Uint i = dispatch_id(); out.write(i, in.read(i) * 3u);
    };
    const auto caps = ComputePipeline<>::capabilities();
    auto producer = compile_kernel(produce, caps, "native-copy-produce");
    auto consumer = compile_kernel(consume, caps, "native-copy-consume");
    ComputePipeline<> write(producer.variant().compute), consume_words(consumer.variant().compute);
    vector<uint> actual(count);
    for (bool handoff : {false, true}) {
        const uint seed = handoff ? 17u : 1u;
        HardwareExecutor first;
        {
            const auto args = producer.encode(count, source, seed);
            for (const auto &part : args.parts)
                first << write.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
        }
        if (handoff) first.commit();

        // In the first pass all commands share one submission on the caller.
        // In the second pass a worker takes over after the producer commit.
        auto task = std::async(handoff ? std::launch::async : std::launch::deferred, [&] {
            HardwareExecutor second;
            auto &gpu = handoff ? second : first;
            if (handoff) {
                HardwareBuffer first_word(sizeof(uint), storage);
                gpu.wait(&first);
                gpu << source.copyTo(first_word, 0, 0, sizeof(uint));
                gpu.commit().wait();
                uint value{};
                require(first_word.copyToData(&value, sizeof(value)) && value == seed,
                        "worker read a stale value from the producing executor");
            }
            {
                HardwareBuffer last_word(std::array<uint, 1>{99u}, storage);
                gpu << source.copyTo(destination)
                    << last_word.copyTo(destination, 0, (count - 1u) * sizeof(uint), sizeof(uint));
                const auto args = consumer.encode(count, destination, result);
                for (const auto &part : args.parts)
                    gpu << consume_words.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                                  args.arguments, args.address_offset, args.pointers);
            }
            HardwareBuffer readback(count, sizeof(uint), storage);
            gpu << result.copyTo(readback);
            gpu.commit().wait();
            require(readback.copyToData(actual), "consumer readback failed");
        });
        task.get();
        for (uint i = 0u; i < count; ++i)
            require(actual[i] == (i + 1u == count ? 99u : i + seed) * 3u,
                    "producer, native copy and consumer ran out of order");
    }

    // The main thread releases both sources after recording on a worker.
    // No application handles to either source remain when the worker commits.
    HardwareBuffer last_word(std::array<uint, 1>{101u}, storage);
    std::promise<void> recorded, released;
    auto pending = std::async(std::launch::async, [&] {
        HardwareExecutor gpu;
        gpu << HardwareBuffer(vector<uint>(count), storage).copyTo(destination)
            << source.copyTo(destination)
            << last_word.copyTo(destination, 0, (count - 1u) * sizeof(uint), sizeof(uint));
        recorded.set_value();
        require(released.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready,
                "worker timed out waiting for source release");
        gpu.commit().wait();
    });
    require(recorded.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready,
            "worker did not finish recording the copies");
    source = {};
    last_word = {};
    released.set_value();
    pending.get();

    HardwareExecutor reader;
    HardwareBuffer readback(count, sizeof(uint), storage);
    reader << destination.copyTo(readback);
    reader.commit().wait();
    require(readback.copyToData(actual), "terminal copy readback failed");
    for (uint i = 0u; i < count; ++i)
        require(actual[i] == (i + 1u == count ? 101u : i + 17u), "recorded copies lost their source buffers");
    std::cout << "native copy ordering, host handoff and retained source buffers passed" << std::endl;
}
