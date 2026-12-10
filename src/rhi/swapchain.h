//
// Swapchain: presents raster output directly to a native window.
//
// The Ocarina RHI is compute-first and has no present surface of its own, so a
// windowed application creates one explicitly:
//
//     Swapchain swapchain = device.create_swapchain({uint2{800, 600}, window_handle});
//     for (;;) {
//         const Texture2D &frame = swapchain.begin_frame(stream);
//         stream << pipeline.draw(frame, depth, ...) << ocarina::commit();
//         swapchain.end_frame(stream);   // waits for the frame, then presents
//     }
//
#pragma once

#include "core/header.h"
#include "core/stl.h"
#include "device.h"
#include "graphics_descriptions.h"
#include "resources/texture.h"

namespace ocarina {

class OC_RHI_API Swapchain : public RHIResource {
public:
    class Impl {
    public:
        virtual ~Impl() = default;
        // Acquire the next image; blocks until one is available.
        virtual void acquire() noexcept = 0;
        // Image of the most recent acquire(). Valid until the next acquire().
        [[nodiscard]] virtual const Texture2D &image() const noexcept = 0;
        // Show the image. The caller submits and waits for the draw first.
        virtual void present() noexcept = 0;
        // Copy the acquired image to host memory (screenshots, verification).
        // Must be called after the draw completed and before present().
        virtual void readback(void *destination) noexcept = 0;
        [[nodiscard]] virtual uint2 size() const noexcept = 0;
    };

    using RHIResource::RHIResource;

    Swapchain() = default;
    Swapchain(Device::Impl *device, const SwapchainDesc &desc) noexcept;

    [[nodiscard]] Impl *impl() noexcept { return reinterpret_cast<Impl *>(handle_); }
    [[nodiscard]] const Impl *impl() const noexcept { return reinterpret_cast<const Impl *>(handle_); }

    void acquire() noexcept { impl()->acquire(); }
    [[nodiscard]] const Texture2D &image() const noexcept { return impl()->image(); }
    void present() noexcept { impl()->present(); }

    // Frame helpers so a frame cannot be presented before its work completed:
    // begin_frame acquires the next image and returns it, end_frame waits for the
    // queued commands and presents. The stream passed to begin_frame is kept for
    // symmetry with end_frame and for backends that pipeline acquisitions.
    [[nodiscard]] const Texture2D &begin_frame(Stream &stream) noexcept;
    void end_frame(Stream &stream) noexcept;
    void readback(void *destination) noexcept { impl()->readback(destination); }
    [[nodiscard]] uint2 size() const noexcept { return impl()->size(); }
};

}// namespace ocarina
