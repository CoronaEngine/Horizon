#include <Horizon.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace {
constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;

void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "host-transfer-order: " << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

void require_invalid(auto operation, const char *message) {
    try {
        operation();
    } catch (const std::invalid_argument &) {
        return;
    }
    require(false, message);
}

void test_upload_reuse() {
    constexpr uint32_t bytes = 512;
    std::array<uint8_t, bytes + 1> data{};
    data.fill(0x3c);
    auto seed = HardwareBuffer::upload(257, data.data());
    const auto address = seed.getMappedData();
    seed = {};

    auto result = HardwareBuffer::readback(bytes);
    auto larger = HardwareBuffer::upload(bytes + 1, data.data());
    require(result.getMappedData() != address && larger.getMappedData() != address,
            "an incompatible allocation consumed a cached upload");
    data.fill(0x75);
    auto staged = HardwareBuffer::upload(bytes, data.data());
    require(staged.getMappedData() == address, "same-class uploads did not reuse their mapping");
    auto replay = staged.copyTo(result);
    staged = {};
    data.fill(0xad);
    auto delayed = HardwareBuffer::upload(bytes, data.data());
    require(delayed.getMappedData() != address, "reused an upload retained by an unqueued copy");
    HardwareExecutor gpu;
    gpu << replay;
    gpu.commit().wait();
    auto retained = HardwareBuffer::upload(bytes, data.data());
    require(retained.getMappedData() != address, "a wait invalidated a replayable upload");
    gpu << result.fill(0) << std::move(replay);
    gpu.commit();
    auto pending = HardwareBuffer::upload(bytes, data.data());
    require(pending.getMappedData() != address, "reused a submitted upload before completion");
    gpu.wait();
    std::array<uint8_t, bytes> actual{};
    require(result.copyToData(actual) && std::ranges::all_of(actual, [](auto b) { return b == 0x75; }),
            "replaying a pooled upload lost the original snapshot");

    // Reusing the larger backing store must not expose its padding to copies.
    constexpr uint32_t logical = 260;
    auto smaller = HardwareBuffer::upload(logical, data.data());
    require(smaller.getMappedData() == address, "completed upload did not return to the pool");
    require(smaller.getElementCount() == 1 && smaller.getElementSize() == logical &&
                !smaller.copyFromData(data.data(), logical + 1) && !smaller.copyToData(actual),
            "host access exceeded the logical size of a pooled upload");
    try {
        gpu << smaller.copyTo(result, 0, 0, logical + 4);
        require(false, "a buffer copy read pooled padding");
    } catch (const std::out_of_range &) {}
    HardwareImage image(66u, 1u, HardwareImage::Format::RGBA8_UINT);
    try {
        gpu << smaller.copyTo(image);
        require(false, "an image copy read pooled padding");
    } catch (const std::out_of_range &) {}
    gpu << result.fill(0) << smaller.copyTo(result);
    gpu.commit().wait();
    require(result.copyToData(actual), "pooled upload readback failed");
    for (size_t i = 0; i < actual.size(); ++i)
        require(actual[i] == (i < logical ? 0xad : 0), "a pooled upload changed the requested range");
}

void test_concurrent_uploads() {
    constexpr uint32_t count = 8;
    std::array<std::future<HardwareBuffer>, count> workers;
    for (uint32_t i = 0; i < count; ++i) {
        workers[i] = std::async(std::launch::async, [i] {
            HardwareBuffer staged;
            for (uint32_t j = 0; j < 32; ++j) {
                const auto value = 100 * i + j;
                staged = HardwareBuffer::upload(sizeof(value), &value);
            }
            return staged;
        });
    }
    HardwareExecutor gpu;
    auto result = HardwareBuffer::readback(count * sizeof(uint32_t));
    for (uint32_t i = 0; i < count; ++i)
        gpu << workers[i].get().copyTo(result, 0, i * sizeof(uint32_t));
    gpu.commit().wait();
    std::array<uint32_t, count> words{};
    require(result.copyToData(words), "concurrent upload readback failed");
    for (uint32_t i = 0; i < count; ++i)
        require(words[i] == 100 * i + 31, "concurrent uploads shared an active slot");
}

void test_private_transfers() {
    constexpr uint32_t word = sizeof(uint32_t);
    constexpr std::array expected{0x12345678u, 0xabcdef12u, 0x87654321u};
    constexpr uint32_t bytes = expected.size() * word;
    require_invalid([] { (void)HardwareBuffer::upload(word, nullptr); }, "accepted a null upload");
    require_invalid([&] { (void)HardwareBuffer::upload(0, expected.data()); }, "accepted an empty upload");
    require_invalid([] { (void)HardwareBuffer::readback(0); }, "accepted an empty readback");

    HardwareExecutor gpu;
    auto device = HardwareBuffer::privateDeviceLocal(5, word, storage);
    require(device.getElementCount() == 5 && device.getElementSize() == word,
            "private device buffer lost its dimensions");
    require_invalid([&] { (void)device.exportBufferMemory(); }, "exported a private device buffer");
    (void)device.storeReadWriteDescriptor();
    auto result = HardwareBuffer::readback(bytes);
    {
        auto source = expected;
        auto staged = HardwareBuffer::upload(bytes, source.data());
        source.fill(0);
        require(staged.getMappedData() && result.getMappedData(), "private transfer is not mapped");
        require_invalid([&] { (void)staged.exportBufferMemory(); }, "exported a private upload");
        require_invalid([&] { (void)result.exportBufferMemory(); }, "exported a private readback");
        require_invalid([&] { (void)staged.storeReadDescriptor(); }, "bound an upload to a shader");
        require_invalid([&] { (void)result.storeWriteDescriptor(); }, "bound a readback to a shader");
        require_invalid([&] { gpu << device.copyTo(staged, 0, 0, bytes); }, "copied into an upload");
        require_invalid([&] { gpu << result.copyTo(device); }, "copied from a readback");
        gpu << staged.copyTo(device, 0, word, bytes);
    }
    // Only the queued command retains the upload. Use a nonzero device offset.
    gpu << device.copyTo(result, word, 0, bytes);
    gpu.commit().wait();
    auto actual = expected;
    actual.fill(0);
    require(result.copyToData(actual) && actual == expected, "private transfer lost its snapshot");

    HardwareBuffer initialized;
    auto initial = expected;
    gpu << initialized.createDeviceLocal(storage, initial.data(), initial.size(), word);
    initial.fill(0);
    gpu << initialized.copyTo(result);
    gpu.commit().wait();
    actual.fill(0);
    require(initialized.getElementCount() == expected.size() && initialized.getElementSize() == word &&
                result.copyToData(actual) && actual == expected, "device-local initialization lost its layout or bytes");

    // The same transfer-only mappings must also work with image copy commands.
    HardwareImage image(3u, 1u, HardwareImage::Format::RGBA8_UINT);
    result = HardwareBuffer::readback(bytes);
    gpu << HardwareBuffer::upload(bytes, expected.data()).copyTo(image) << image.copyTo(result);
    gpu.commit().wait();
    actual.fill(0);
    require(result.copyToData(actual) && actual == expected, "private image transfer changed the pixels");
}

template<typename Resource, typename T>
void test_async_upload_snapshot(const Resource &destination, const std::vector<T> &expected, const char *label) {
    std::vector<T> source(expected.size());
    std::vector<T> result(expected.size());
    std::promise<void> ready, populated;
    auto pending = std::async(std::launch::async, [&] {
        HardwareExecutor gpu;
        HardwareBuffer readback(static_cast<uint32_t>(result.size()), sizeof(T), storage);
        ready.set_value();
        require(populated.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready,
                "worker did not receive the host data");
        if constexpr (std::is_same_v<Resource, HardwareImage>) gpu << destination.copyFrom(source.data());
        else gpu << HardwareBuffer(source, storage).copyTo(destination);
        // Both paths must have captured the bytes before this host overwrite.
        std::fill(source.begin(), source.end(), T{});
        gpu << destination.copyTo(readback);
        gpu.commit().wait();
        require(readback.copyToData(result), "snapshot readback failed");
    });
    require(ready.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready,
            "upload worker did not start");
    source = expected;
    populated.set_value();
    pending.get();
    require(result == expected, label);
}

template<typename Resource, typename T>
void test_download_upload(const Resource &source, const Resource &destination,
                          std::vector<T> expected, const char *label) {
    // The destination still holds the first test's forward sequence.
    // A skipped upload must not be able to pass by reading those old bytes.
    std::reverse(expected.begin(), expected.end());
    HardwareExecutor producer;
    if constexpr (std::is_same_v<Resource, HardwareImage>) producer << source.copyFrom(expected.data());
    else producer << HardwareBuffer(expected, storage).copyTo(source);
    producer.commit();
    auto pending = std::async(std::launch::async, [&] {
        HardwareExecutor gpu;
        HardwareBuffer readback(static_cast<uint32_t>(expected.size()), sizeof(T), storage);
        gpu.wait(&producer);
        gpu << source.copyTo(readback);
        gpu.commit().wait();
        std::vector<T> intermediate(expected.size());
        require(readback.copyToData(intermediate) && intermediate == expected,
                "cross-executor download returned stale bytes");

        if constexpr (std::is_same_v<Resource, HardwareImage>) gpu << destination.copyFrom(intermediate.data());
        else gpu << HardwareBuffer(intermediate, storage).copyTo(destination);
        std::fill(intermediate.begin(), intermediate.end(), T{});
        HardwareBuffer final_readback(static_cast<uint32_t>(expected.size()), sizeof(T), storage);
        gpu << destination.copyTo(final_readback);
        gpu.commit().wait();
        require(final_readback.copyToData(intermediate), "round-trip readback failed");
        require(intermediate == expected, label);
    });
    pending.get();
}

using Pixel = std::array<uint32_t, 4>;

std::vector<Pixel> texture_pixels(uint32_t count) {
    std::vector<Pixel> pixels(count);
    for (uint32_t i = 0; i < count; ++i)
        pixels[i] = {0xf0000000u + i, 17u + i * 3u, 101u + i * 7u, 0xffffffffu - i};
    return pixels;
}

}// namespace

int main() {
    test_upload_reuse();
    test_concurrent_uploads();
    test_private_transfers();
    {
        constexpr uint32_t count = 17u;
        std::vector<uint32_t> values(count);
        for (uint32_t i = 0; i < count; ++i) values[i] = 0x12340000u + i * 13u;
        auto a = HardwareBuffer::deviceLocal(count, sizeof(uint32_t), storage);
        auto b = HardwareBuffer::deviceLocal(count, sizeof(uint32_t), storage);
        test_async_upload_snapshot(b, values, "buffer upload lost its host snapshot");
        test_download_upload(a, b, values, "buffer host round trip changed the downloaded bytes");
    }
    {
        auto values = texture_pixels(6u);
        HardwareImage a(3u, 2u, HardwareImage::Format::RGBA32_UINT);
        HardwareImage b(3u, 2u, HardwareImage::Format::RGBA32_UINT);
        test_async_upload_snapshot(b, values, "2D texture upload lost its host snapshot");
        test_download_upload(a, b, values, "2D texture host round trip changed the downloaded bytes");
    }
    {
        auto values = texture_pixels(12u);
        const HardwareImage::CreateInfo volume{
            .width = 2u, .height = 3u, .format = HardwareImage::Format::RGBA32_UINT, .depth = 2u};
        HardwareImage a(volume), b(volume);
        test_async_upload_snapshot(b, values, "3D texture upload lost its host snapshot");
        test_download_upload(a, b, values, "3D texture host round trip changed the downloaded bytes");
    }
    std::cout << "host transfer order regression checks passed" << std::endl;
    return EXIT_SUCCESS;
}
