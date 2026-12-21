#pragma once

#include "../ExampleOutput.h"

namespace raster_example {

using ocarina_example::height;
using ocarina_example::width;

struct Host : ocarina_example::Output {
    explicit Host(void *native_window)
        : Output(native_window, HardwareImage::Format::RGBA8_SRGB, HardwareImage::Usage::SampledImage, 3u, false) {}

    HardwareImage depth{width, height, HardwareImage::Format::D32_FLOAT, HardwareImage::Usage::DepthImage};
};

inline void finish_frame(Host &host) {
    host.finish_frame();
    // Keep the raster examples' synchronous reuse of their color and depth targets.
    if (host.display) host.gpu.wait();
}

} // namespace raster_example
