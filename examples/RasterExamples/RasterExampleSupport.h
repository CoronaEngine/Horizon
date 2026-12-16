// Common window, depth target and typed draws for the Baseline, Disney and
// DrawStress raster examples. OCARINA_RASTER_SNAPSHOT=<file.png> saves the
// third frame before presentation and exits.

#pragma once

#include "core/image/image.h"
#include "dsl/compiler/raster.h"
#include "Horizon.h"

#include <ktm/ktm.h>
#include <SDL3/SDL_events.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <vector>

namespace raster_example {

using ocarina::float4;

inline constexpr uint32_t width = 800;
inline constexpr uint32_t height = 600;

struct Host {
    explicit Host(void *native_window) : display(native_window, 3u, false) {}

    HardwareDisplayer display;
    HardwareImage color{width, height, HardwareImage::Format::RGBA8_SRGB};
    HardwareImage depth{width, height, HardwareImage::Format::D32_FLOAT, HardwareImage::Usage::DepthImage};
    HardwareExecutor gpu;
};

// Copy the same RGBA8 target used by the display blit on the snapshot frame.
inline void finish_frame(Host &host) {
    static const char *snapshot_path = std::getenv("OCARINA_RASTER_SNAPSHOT");
    static uint32_t frame_index = 0u;
    const bool capture = snapshot_path && ++frame_index == 3u;
    HardwareBuffer readback;
    if (capture) {
        readback = HardwareBuffer(width * height, sizeof(uint32_t), HardwareBuffer::Usage::StorageBuffer);
        host.gpu << host.color.copyTo(readback);
    }
    host.gpu << host.display(host.color);
    host.gpu.commit().wait();
    if (capture) {
        std::vector<uint32_t> pixels(size_t(width) * height);
        if (!readback.copyToData(pixels)) throw std::runtime_error("Raster snapshot readback failed");
        ocarina::Image::save_image(snapshot_path, ocarina::PixelStorage::BYTE4,
                                   ocarina::make_uint2(width, height), pixels.data());
        // Let the event loop unwind the example before destroying its window.
        SDL_Event quit{};
        quit.type = SDL_EVENT_QUIT;
        if (!SDL_PushEvent(&quit)) throw std::runtime_error("Failed to request shutdown after snapshot");
    }
}

// Right-handed projection with z in [0, w] and y down.
[[nodiscard]] inline ktm::fmat4x4 perspective_rh(float fov_y_degrees, float aspect,
                                                float near_z, float far_z) noexcept {
    const float top = near_z * ktm::tan(ktm::radians(fov_y_degrees) * 0.5f);
    const float right = top * aspect;
    ktm::fmat4x4 projection = ktm::frustum_rh(-right, right, top, -top, near_z, far_z);
    projection[1][1] *= -1.f; // Flip clip-space Y.
    return projection;
}

// Left-handed perspective used by the Disney and DrawStress examples.
[[nodiscard]] inline ktm::fmat4x4 perspective_lh(float fov_y_degrees, float aspect,
                                                float near_z, float far_z) noexcept {
    ktm::fmat4x4 projection = ktm::perspective_lh(ktm::radians(fov_y_degrees), aspect, near_z, far_z);
    projection[1][1] *= -1.f; // Flip clip-space Y.
    return projection;
}

[[nodiscard]] inline float4 to_clip(const ktm::fmat4x4 &transform, const ktm::fvec3 &position) noexcept {
    const ktm::fvec4 clip = transform * ktm::fvec4(position, 1.f);
    return ocarina::make_float4(clip.x, clip.y, clip.z, clip.w);
}
}// namespace raster_example
