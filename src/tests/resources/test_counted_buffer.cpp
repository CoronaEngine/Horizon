#include "dsl/compiler/compute.h"
#include "dsl/arguments/counted_buffer.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>

using namespace ocarina;

namespace {

constexpr auto usage = HardwareBuffer::Usage::StorageBuffer;
constexpr uint capacity = 257u;
constexpr uint attempts = capacity + 31u;
constexpr uint list_bytes = (capacity + 1u) * sizeof(uint);
constexpr uint sentinel = 0xdeadbeefu;

template<AccessMode mode, typename Argument>
void test_counted_buffer(HardwareExecutor &gpu, HardwareBuffer &storage, Argument argument, const char *path) {
    auto require = [path](bool condition, const char *message) {
        if (!condition) {
            std::cerr << path << " counted buffer " << message << std::endl;
            std::exit(EXIT_FAILURE);
        }
    };
    const CountedBuffer<uint, mode> layout{ByteBuffer{storage, 0, list_bytes}};
    require(layout.capacity() == capacity, "capacity includes the counter or misses a slot");
    constexpr auto counter_offset = capacity * sizeof(uint);
    HardwareBuffer zero(std::array{0u}, usage);
    HardwareBuffer guard(std::array{sentinel}, usage);
    HardwareBuffer slots(attempts, sizeof(uint), usage);
    HardwareBuffer observed(capacity, sizeof(uint), usage);
    HardwareBuffer readback(capacity + 2u, sizeof(uint), usage);
    std::array<uint, capacity + 2u> words{};
    gpu << guard.copyTo(storage, 0, list_bytes, sizeof(uint));

    Kernel append = [&](BufferVar<uint> indices, Uint base) {
        Uint i = dispatch_id();
        Uint value = base + i;
        CountedBuffer<uint, mode, decltype(argument())> list{argument()};
        indices.write(i, list.push_back(value));
    };
    Kernel read = [&](BufferVar<uint> values) {
        Uint i = dispatch_id();
        CountedBuffer<uint, mode, decltype(argument())> list{argument()};
        values.write(i, list.read(i));
    };
    auto writer = compile_kernel(append, ComputePipeline<>::capabilities(), "counted-buffer-append");
    const ComputePipeline<> writer_pipeline(writer.variant().compute);
    auto reader = compile_kernel(read, ComputePipeline<>::capabilities(), "counted-buffer-read");
    const ComputePipeline<> reader_pipeline(reader.variant().compute);

    std::array<uint, capacity> expected{};
    auto check_append = [&](uint count, uint base) {
        const uint accepted = count < capacity ? count : capacity;
        std::array<uint, attempts> indices{};
        std::array<uint, capacity> values{};
        for (const auto args = writer.encode(count, slots, base); const auto &part : args.parts) {
            gpu << writer_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                            args.arguments, args.address_offset, args.pointers);
        }
        for (const auto args = reader.encode(accepted, observed); const auto &part : args.parts) {
            gpu << reader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                            args.arguments, args.address_offset, args.pointers);
        }
        gpu << storage.copyTo(readback);
        gpu.commit().wait();
        require(slots.copyToData(indices.data(), count * sizeof(uint)), "slot readback failed");
        require(observed.copyToData(values.data(), accepted * sizeof(uint)), "value readback failed");
        require(readback.copyToData(words), "payload readback failed");
        require(words[capacity] == accepted, "incorrect count after append");
        require(words[capacity + 1u] == sentinel, "append overwrote the trailing sentinel");

        // Atomic slot allocation can occur in any order across invocations.
        std::array<bool, capacity> seen{};
        uint rejected = 0;
        for (uint i = 0; i < count; ++i) {
            uint slot = indices[i];
            if (slot == UINT32_MAX) {
                ++rejected;
                continue;
            }
            require(slot < accepted, "append returned an out-of-range slot");
            require(!seen[slot], "append returned a duplicate slot");
            seen[slot] = true;
            expected[slot] = base + i;
            require(values[slot] == expected[slot], "GPU read disagrees with append");
        }
        require(rejected == count - accepted, "unexpected number of rejected appends");
        require(std::equal(expected.begin(), expected.end(), words.begin()),
                "payload mismatch or overwrite outside the appended range");
    };

    gpu << zero.copyTo(storage, 0, counter_offset, sizeof(uint));
    check_append(capacity, 1000u);
    gpu << zero.copyTo(storage, 0, counter_offset, sizeof(uint));
    check_append(attempts, 3000u);
    gpu << zero.copyTo(storage, 0, counter_offset, sizeof(uint));
    gpu.commit().wait();
    gpu << storage.copyTo(readback);
    gpu.commit().wait();
    require(readback.copyToData(words) && words[capacity] == 0u, "immediate clear did not reset the counter");
    // Reuse the first slot and ensure clearing the counter preserved the tail.
    check_append(1u, 7000u);
    gpu << zero.copyTo(storage, 0, counter_offset, sizeof(uint));
    gpu << storage.copyTo(readback);
    gpu.commit().wait();
    require(readback.copyToData(words) && words[capacity] == 0u, "queued clear did not reset the counter");
}

}// namespace

int main() {
    HardwareExecutor gpu;
    auto storage = HardwareBuffer::deviceLocal(capacity + 2u, sizeof(uint), usage);
    ByteBuffer direct{storage, 0, list_bytes};
    test_counted_buffer<AOS>(gpu, storage, [&] { return direct; }, "direct AOS");

    BindlessArray table;
    const uint slot = static_cast<uint>(table.emplace(direct));
    test_counted_buffer<SOA>(gpu, storage, [&] { return table.byte_buffer_var(slot); }, "bindless SOA");
    std::cout << "counted buffer checks passed" << std::endl;
}
