//
// Swapchain resource creation.
//

#include "swapchain.h"

#include "resources/stream.h"

namespace ocarina {

Swapchain::Swapchain(Device::Impl *device, const SwapchainDesc &desc) noexcept
    : RHIResource(device, Tag::SWAPCHAIN, device->create_swapchain(desc)) {}

const Texture2D &Swapchain::begin_frame(Stream &stream) noexcept {
    // Acquisition already waits for the image fence, which covers the previous
    // frame that used it; the stream is accepted for API symmetry.
    (void)stream;
    acquire();
    return image();
}

void Swapchain::end_frame(Stream &stream) noexcept {
    // The presentation engine reads the image, so the frame must have completed.
    stream.wait();
    present();
}

}// namespace ocarina
