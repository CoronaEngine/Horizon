#include "ExampleOutput.h"

#include "core/image/image.h"
#include "math/base.h"
#include "math/half.h"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace ocarina_example {

const std::string &snapshot_path() {
    static const std::string path = [] {
        const char *value = std::getenv("OCARINA_SNAPSHOT");
        if (!value || !*value) value = std::getenv("OCARINA_RASTER_SNAPSHOT");
        return value ? value : "";
    }();
    return path;
}

Output::Output(void *native_window, HardwareImage::Format format, HardwareImage::Usage usage,
               uint32_t image_count, bool vsync)
    : color(width, height, format, usage) {
    if (native_window) display.emplace(native_window, image_count, vsync);
}

static std::vector<uint8_t> snapshot_pixels(const HardwareBuffer &readback, HardwareImage::Format format) {
    std::vector<uint8_t> pixels(size_t(width) * height * 4);
    if (format == HardwareImage::Format::RGBA16_FLOAT) {
        // Match the display blit's sRGB encoding for the linear Baseline image.
        std::vector<uint16_t> channels(pixels.size());
        if (!readback.copyToData(channels)) throw std::runtime_error("Snapshot readback failed");
        for (size_t i = 0; i < channels.size(); ++i) {
            float value = std::fmin(1.f, std::fmax(0.f, ocarina::half_to_float(channels[i])));
            if (i % 4 != 3) value = ocarina::linear_to_srgb(value);
            pixels[i] = static_cast<uint8_t>(std::lround(value * 255.f));
        }
    } else if (format == HardwareImage::Format::RGBA8_SRGB || format == HardwareImage::Format::RGBA8_UNORM) {
        if (!readback.copyToData(pixels)) throw std::runtime_error("Snapshot readback failed");
    } else {
        throw std::runtime_error("Unsupported snapshot image format");
    }
    return pixels;
}

void Output::finish_frame() {
    if (display) {
        gpu << (*display)(color);
        gpu.commit();
        return;
    }

    auto readback = HardwareBuffer::readback(color.transferByteSize());
    gpu << color.copyTo(readback);
    gpu.commit().wait();
    const auto pixels = snapshot_pixels(readback, color.viewInfo().format);
    const auto &path = snapshot_path();
    ocarina::Image::save_image(path, ocarina::PixelStorage::BYTE4, ocarina::make_uint2(width, height), pixels.data());
    if (!std::filesystem::is_regular_file(path) || std::filesystem::file_size(path) == 0)
        throw std::runtime_error("Could not save snapshot: " + path);
    std::cout << "Wrote " << path << '\n';
}

} // namespace ocarina_example
