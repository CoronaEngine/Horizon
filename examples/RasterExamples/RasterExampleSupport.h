//
// Shared plumbing for the raster-API example variants (Baseline, Disney,
// DrawStress).
//
// The raster ABI currently exposes per-vertex attributes and one varying, so
// these examples transform their vertices to clip space and bake the shading on
// the host, then hand the result to the vertex kernel as attributes. That keeps
// the examples focused on the raster pipeline itself (vertex/fragment kernels,
// depth, swapchain presentation) while the missing pieces (per-draw uniform
// data, texture sampling, instancing) stay explicit follow-ups.
//
// OCARINA_RASTER_SNAPSHOT=<file.png> renders a few frames, saves the presented
// image and exits, so the examples can be verified without a display.
//

#pragma once

#include "core/image/image.h"
#include "dsl/dsl.h"
#include "rhi/context.h"
#include "rhi/raster_pipeline.h"
#include "rhi/swapchain.h"

#include <ktm/ktm.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace raster_example {

using ocarina::Buffer;
using ocarina::Device;
using ocarina::Float4;
using ocarina::Kernel;
using ocarina::RasterPipeline;
using ocarina::Stream;
using ocarina::Swapchain;
using ocarina::Texture2D;
using ocarina::float4;

inline constexpr uint32_t width = 800;
inline constexpr uint32_t height = 600;

// Device, queue, presentation images and depth target for the example window.
class Host {
public:
    explicit Host(void *native_window)
        : device(ocarina::RHIContext::instance().create_device()),
          stream(device.create_stream()),
          swapchain(device.create_swapchain(swapchain_desc(native_window))),
          depth(device.create_texture2d(ocarina::make_uint2(width, height),
                                        ocarina::PixelStorage::D32F,
                                        ocarina::TextureUsageFlags::DepthStencil,
                                        "raster_depth")) {}

    Device device;
    Stream stream;
    Swapchain swapchain;
    Texture2D depth;

private:
    static ocarina::SwapchainDesc swapchain_desc(void *native_window) noexcept {
        ocarina::SwapchainDesc desc;
        desc.size = ocarina::make_uint2(width, height);
        desc.window_handle = reinterpret_cast<uint64_t>(native_window);
        return desc;
    }
};

// Two float4 per vertex: clip-space position and the colour baked on the host.
// The vertex kernel's parameter list (Float4, Float4) makes this the ABI.
[[nodiscard]] inline auto vertex_kernel() {
    return ocarina::Kernel{[](Float4 clip, Float4 color) -> Float4 {
        ocarina::position() = clip;
        return color;
    }};
}

[[nodiscard]] inline auto fragment_kernel() {
    return ocarina::Kernel{[](Float4 color) { ocarina::target() = color; }};
}

// Saves the presented frame when OCARINA_RASTER_SNAPSHOT is set; otherwise
// presents normally. The caller has already committed its draw commands.
inline void finish_frame(Host &host) {
    static const char *snapshot_path = std::getenv("OCARINA_RASTER_SNAPSHOT");
    static uint32_t frame_index = 0u;
    if (snapshot_path == nullptr) {
        host.swapchain.end_frame(host.stream);
        return;
    }
    if (++frame_index < 3u) {
        host.swapchain.end_frame(host.stream);
        return;
    }
    std::vector<uint32_t> pixels(size_t(width) * height);
    host.stream.wait();
    host.swapchain.readback(pixels.data());
    host.swapchain.present();
    // Swapchain back buffers are BGRA on Windows; Image writes RGBA bytes, so
    // swap red and blue to keep the snapshot identical to the presented frame.
    auto *bytes = reinterpret_cast<uint8_t *>(pixels.data());
    for (size_t i = 0; i + 3u < pixels.size() * 4u; i += 4u) std::swap(bytes[i], bytes[i + 2u]);
    ocarina::Image image(ocarina::PixelStorage::BYTE4,
                         reinterpret_cast<const std::byte *>(pixels.data()),
                         ocarina::make_uint2(width, height));
    image.save(snapshot_path);
    std::exit(EXIT_SUCCESS);
}

// Uploads the vertices, records one draw and presents the frame.
inline void render(Host &host, const RasterPipeline &pipeline,
                   Buffer<float4> &vertices, const std::vector<float4> &data,
                   const Buffer<uint32_t> &indices, uint32_t index_count) {
    host.stream << vertices.upload(data.data());
    const Texture2D &target = host.swapchain.begin_frame(host.stream);
    host.stream << pipeline.draw(target, host.depth, vertices, indices, index_count)
                << ocarina::commit();
    finish_frame(host);
}

// Draws already-uploaded geometry (static scenes).
inline void present(Host &host, const RasterPipeline &pipeline,
                    const Buffer<float4> &vertices,
                    const Buffer<uint32_t> &indices, uint32_t index_count) {
    const Texture2D &target = host.swapchain.begin_frame(host.stream);
    host.stream << pipeline.draw(target, host.depth, vertices, indices, index_count)
                << ocarina::commit();
    finish_frame(host);
}

// Right-handed perspective for Vulkan clip space: z in [0, w] and y down.
[[nodiscard]] inline ktm::fmat4x4 perspective_rh(float fov_y_degrees, float aspect,
                                                float near_z, float far_z) noexcept {
    const float top = near_z * ktm::tan(ktm::radians(fov_y_degrees) * 0.5f);
    const float right = top * aspect;
    ktm::fmat4x4 projection = ktm::frustum_rh(-right, right, top, -top, near_z, far_z);
    projection[1][1] *= -1.f; // Vulkan clip-space Y.
    return projection;
}

// Left-handed perspective used by the Disney and DrawStress examples.
[[nodiscard]] inline ktm::fmat4x4 perspective_lh(float fov_y_degrees, float aspect,
                                                float near_z, float far_z) noexcept {
    ktm::fmat4x4 projection = ktm::perspective_lh(ktm::radians(fov_y_degrees), aspect, near_z, far_z);
    projection[1][1] *= -1.f; // Vulkan clip-space Y.
    return projection;
}

[[nodiscard]] inline float4 to_clip(const ktm::fmat4x4 &transform, const ktm::fvec3 &position) noexcept {
    const ktm::fvec4 clip = transform * ktm::fvec4(position, 1.f);
    return ocarina::make_float4(clip.x, clip.y, clip.z, clip.w);
}
}// namespace raster_example
