//
// Swapchain resource creation.
//

#include "swapchain.h"

namespace ocarina {

Swapchain::Swapchain(Device::Impl *device, const SwapchainDesc &desc) noexcept
    : RHIResource(device, Tag::SWAPCHAIN, device->create_swapchain(desc)) {}

}// namespace ocarina
