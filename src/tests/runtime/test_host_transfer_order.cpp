#include <Horizon.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <iostream>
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
