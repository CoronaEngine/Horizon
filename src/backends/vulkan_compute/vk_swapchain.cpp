//
// Vulkan swapchain implementation: surface creation, image wrapping, acquire
// and present.
//

#if defined(_WIN32) && !defined(VK_USE_PLATFORM_WIN32_KHR)
#define VK_USE_PLATFORM_WIN32_KHR
#endif

#include "vk_swapchain.h"
#include "vk_compute_device.h"
#include "vk_texture.h"

#include <algorithm>
#include <cstring>

namespace ocarina {

namespace {

VkSurfaceKHR create_surface(VkInstance instance, uint64_t window_handle) noexcept {
    OC_ERROR_IF(window_handle == 0u, "A swapchain requires a native window handle");
#if defined(_WIN32)
    VkWin32SurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    info.hinstance = GetModuleHandleW(nullptr);
    info.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(window_handle));
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    OC_VK_CHECK(vkCreateWin32SurfaceKHR(instance, &info, nullptr, &surface));
    return surface;
#else
    (void)instance;
    OC_ERROR("Swapchain presentation is only implemented for Win32");
    return VK_NULL_HANDLE;
#endif
}

VkPresentModeKHR choose_present_mode(VkPhysicalDevice phys, VkSurfaceKHR surface, bool vsync) noexcept {
    uint32_t count = 0u;
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &count, nullptr);
    vector<VkPresentModeKHR> modes(count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &count, modes.data());
    const auto has = [&](VkPresentModeKHR mode) {
        return std::find(modes.begin(), modes.end(), mode) != modes.end();
    };
    if (vsync) return has(VK_PRESENT_MODE_FIFO_KHR) ? VK_PRESENT_MODE_FIFO_KHR : modes.front();
    if (has(VK_PRESENT_MODE_IMMEDIATE_KHR)) return VK_PRESENT_MODE_IMMEDIATE_KHR;
    if (has(VK_PRESENT_MODE_MAILBOX_KHR)) return VK_PRESENT_MODE_MAILBOX_KHR;
    return VK_PRESENT_MODE_FIFO_KHR;
}

} // namespace

VkSwapchain::VkSwapchain(VulkanComputeDevice *device, const SwapchainDesc &desc)
    : device_(device) {
    const VkPhysicalDevice phys = device->physical_device();
    const VkDevice logical = device->logical_device();
    surface_ = create_surface(device->instance(), desc.window_handle);

    VkBool32 present_supported = VK_FALSE;
    OC_VK_CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(phys, device->queue_family(), surface_,
                                                     &present_supported));
    OC_ERROR_IF(!present_supported, "The selected queue family cannot present to this surface");

    // Prefer an sRGB 8-bit format so window output matches the offscreen path.
    uint32_t format_count = 0u;
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface_, &format_count, nullptr);
    vector<VkSurfaceFormatKHR> formats(format_count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface_, &format_count, formats.data());
    OC_ERROR_IF(formats.empty(), "The presentation surface exposes no formats");
    format_ = formats.front().format;
    color_space_ = formats.front().colorSpace;
    for (const auto &candidate : formats) {
        if (candidate.format == VK_FORMAT_B8G8R8A8_SRGB) {
            format_ = candidate.format;
            color_space_ = candidate.colorSpace;
            break;
        }
        if (candidate.format == VK_FORMAT_R8G8B8A8_SRGB) {
            format_ = candidate.format;
            color_space_ = candidate.colorSpace;
        }
    }

    VkSurfaceCapabilitiesKHR caps{};
    OC_VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface_, &caps));
    size_ = desc.size;
    if (caps.currentExtent.width != UINT32_MAX) {
        size_ = uint2{caps.currentExtent.width, caps.currentExtent.height};
    } else {
        size_.x = std::clamp(size_.x, caps.minImageExtent.width, caps.maxImageExtent.width);
        size_.y = std::clamp(size_.y, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    OC_ERROR_IF(size_.x == 0u || size_.y == 0u, "Swapchain extent must be nonzero");

    uint32_t image_count = std::max(desc.image_count, caps.minImageCount);
    if (caps.maxImageCount != 0u) image_count = std::min(image_count, caps.maxImageCount);

    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = surface_;
    info.minImageCount = image_count;
    info.imageFormat = format_;
    info.imageColorSpace = color_space_;
    info.imageExtent = {size_.x, size_.y};
    info.imageArrayLayers = 1u;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = choose_present_mode(phys, surface_, desc.vsync);
    info.clipped = VK_TRUE;
    info.oldSwapchain = VK_NULL_HANDLE;
    OC_VK_CHECK(vkCreateSwapchainKHR(logical, &info, nullptr, &swapchain_));

    uint32_t count = 0u;
    vkGetSwapchainImagesKHR(logical, swapchain_, &count, nullptr);
    images_.resize(count);
    vkGetSwapchainImagesKHR(logical, swapchain_, &count, images_.data());
    OC_ERROR_IF(images_.empty(), "Swapchain creation returned no images");

    views_.resize(images_.size(), VK_NULL_HANDLE);
    textures_.reserve(images_.size());
    for (size_t index = 0u; index < images_.size(); ++index) {
        VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view_info.image = images_[index];
        view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_info.format = format_;
        view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        OC_VK_CHECK(vkCreateImageView(logical, &view_info, nullptr, &views_[index]));

        auto *texture = new VkTexture2D(device, VkTexture2D::NonOwning{}, images_[index],
                                        views_[index], make_uint3(size_.x, size_.y, 1u), format_);
        textures_.emplace_back(device, reinterpret_cast<handle_ty>(texture),
                               PixelStorage::BYTE4);
    }

    VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    OC_VK_CHECK(vkCreateFence(logical, &fence_info, nullptr, &acquire_fence_));
}

VkSwapchain::~VkSwapchain() noexcept {
    const VkDevice logical = device_->logical_device();
    // Texture wrappers first: destroying a Texture2D releases its wrapper but
    // never the swapchain image itself.
    textures_.clear();
    for (VkImageView view : views_) {
        if (view != VK_NULL_HANDLE) vkDestroyImageView(logical, view, nullptr);
    }
    views_.clear();
    if (acquire_fence_ != VK_NULL_HANDLE) vkDestroyFence(logical, acquire_fence_, nullptr);
    if (swapchain_ != VK_NULL_HANDLE) vkDestroySwapchainKHR(logical, swapchain_, nullptr);
    if (surface_ != VK_NULL_HANDLE) vkDestroySurfaceKHR(device_->instance(), surface_, nullptr);
}

void VkSwapchain::acquire() noexcept {
    const VkDevice logical = device_->logical_device();
    OC_VK_CHECK(vkResetFences(logical, 1u, &acquire_fence_));
    const VkResult result = vkAcquireNextImageKHR(logical, swapchain_, UINT64_MAX,
                                                  VK_NULL_HANDLE, acquire_fence_, &current_);
    OC_ERROR_IF(result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR,
                "vkAcquireNextImageKHR failed: ", vk_result_string(result));
    OC_VK_CHECK(vkWaitForFences(logical, 1u, &acquire_fence_, VK_TRUE, UINT64_MAX));
}

const Texture2D &VkSwapchain::image() const noexcept {
    return textures_[current_];
}

void VkSwapchain::readback(void *destination) noexcept {
    OC_ERROR_IF(destination == nullptr, "A swapchain readback needs a host destination");
    const VkImage image = images_[current_];
    const size_t bytes = static_cast<size_t>(size_.x) * size_.y * 4u;
    auto staging = device_->allocate_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true,
                                            "swapchain_readback");
    const auto barrier = [&](VkCommandBuffer cb, VkImageLayout old_layout,
                             VkImageLayout new_layout, VkAccessFlags src_access,
                             VkAccessFlags dst_access, VkPipelineStageFlags src_stage,
                             VkPipelineStageFlags dst_stage) {
        VkImageMemoryBarrier info{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        info.oldLayout = old_layout;
        info.newLayout = new_layout;
        info.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        info.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        info.image = image;
        info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        info.srcAccessMask = src_access;
        info.dstAccessMask = dst_access;
        vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &info);
    };
    device_->immediate_submit([&](VkCommandBuffer cb) {
        barrier(cb, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                0u, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        region.imageExtent = {size_.x, size_.y, 1u};
        vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               staging.buffer, 1, &region);
        barrier(cb, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_ACCESS_TRANSFER_WRITE_BIT, 0u,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    });
    void *mapped = nullptr;
    OC_VK_CHECK(vmaMapMemory(device_->vma_allocator(), staging.alloc, &mapped));
    OC_VK_CHECK(vmaInvalidateAllocation(device_->vma_allocator(), staging.alloc, 0, bytes));
    std::memcpy(destination, mapped, bytes);
    vmaUnmapMemory(device_->vma_allocator(), staging.alloc);
    device_->free_buffer(staging);
}

void VkSwapchain::present() noexcept {
    VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    info.swapchainCount = 1u;
    info.pSwapchains = &swapchain_;
    info.pImageIndices = &current_;
    // The caller submits and waits for the draw first, so the queue is idle and
    // no wait semaphore is required here.
    const VkResult result = vkQueuePresentKHR(device_->compute_queue(), &info);
    OC_ERROR_IF(result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR,
                "vkQueuePresentKHR failed: ", vk_result_string(result));
}

}// namespace ocarina
