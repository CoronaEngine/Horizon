//
// Vulkan swapchain: presents raster output to a native window.
//

#pragma once

#include "rhi/swapchain.h"
#include "util.h"
#include <vulkan/vulkan.h>

namespace ocarina {

class VulkanComputeDevice;

class VkSwapchain final : public Swapchain::Impl {
public:
    VkSwapchain(VulkanComputeDevice *device, const SwapchainDesc &desc);
    ~VkSwapchain() noexcept override;

    void acquire() noexcept override;
    [[nodiscard]] const Texture2D &image() const noexcept override;
    void present() noexcept override;
    void readback(void *destination) noexcept override;
    [[nodiscard]] uint2 size() const noexcept override { return size_; }

private:
    VulkanComputeDevice *device_{};
    VkSurfaceKHR surface_{VK_NULL_HANDLE};
    VkSwapchainKHR swapchain_{VK_NULL_HANDLE};
    VkFormat format_{VK_FORMAT_B8G8R8A8_UNORM};
    VkColorSpaceKHR color_space_{VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    uint2 size_{};
    vector<VkImage> images_;
    vector<VkImageView> views_;
    vector<Texture2D> textures_;
    uint32_t current_{0u};
    VkFence acquire_fence_{VK_NULL_HANDLE};
};

}// namespace ocarina
