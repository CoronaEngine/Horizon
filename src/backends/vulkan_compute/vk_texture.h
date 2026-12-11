//
//

#pragma once

#include "core/stl.h"
#include "rhi/resources/texture.h"
#include "util.h"
#include <vulkan/vulkan.h>

namespace ocarina {

class VulkanComputeDevice;

// ── VkFormat helpers ─────────────────────────────────────────────────────────
[[nodiscard]] VkFormat pixel_storage_to_vk_format(PixelStorage ps) noexcept;
[[nodiscard]] uint32_t pixel_storage_bytes(PixelStorage ps) noexcept;

// ── Shared base ──────────────────────────────────────────────────────────────

class VkTexture : public Texture::Impl {
protected:
    mutable TextureDesc descriptor_{};
    VulkanComputeDevice *device_{};
    uint32_t            level_num_{1u};
    uint3               res_{};
    VkImageAllocation   image_{};
    VkImageView uint_storage_view_{};
    VkFormat            vk_format_{VK_FORMAT_UNDEFINED};

    // Descriptor-array slot indices written into TextureDesc.
    uint32_t sample_slot_{0u};
    uint32_t storage_slot_{0u};
    bool is_3d_{};
    // Attachments that cannot be sampled (depth) skip descriptor registration.
    bool registered_{true};
    // Swapchain images are owned by their swapchain, not by this wrapper.
    bool owned_{true};
    bool presentable_{false};

    explicit VkTexture(VulkanComputeDevice *device) : device_(device) {}
    VkTexture(VulkanComputeDevice *device, uint3 res, PixelStorage ps, uint level_num);

    void register_descriptors(bool is_3d) noexcept;

public:
    [[nodiscard]] uint3 resolution() const noexcept override { return res_; }
    [[nodiscard]] const TextureDesc &descriptor() const noexcept override { return descriptor_; }
    [[nodiscard]] handle_ty tex_handle() const noexcept override { return descriptor_.texture; }
    [[nodiscard]] const void *handle_ptr() const noexcept override { return &descriptor_; }
    [[nodiscard]] handle_ty array_handle() const noexcept override { return reinterpret_cast<handle_ty>(image_.image); }
    [[nodiscard]] PixelStorage pixel_storage() const noexcept override { return descriptor_.pixel_storage; }
    // Real image format; differs from pixel_storage() for wrapped images such as
    // swapchain back buffers, which may be BGRA.
    [[nodiscard]] VkFormat vk_format() const noexcept { return vk_format_; }
    [[nodiscard]] size_t data_size() const noexcept override { return sizeof(TextureDesc); }
    [[nodiscard]] size_t data_alignment() const noexcept override { return alignof(TextureDesc); }
    [[nodiscard]] size_t max_member_size() const noexcept override { return sizeof(handle_ty); }
    [[nodiscard]] bool is_external() const noexcept override { return false; }

    // True when this texture wraps a swapchain image: the raster backend then
    // transitions it to PRESENT_SRC_KHR instead of GENERAL.
    [[nodiscard]] bool presentable() const noexcept { return presentable_; }
    [[nodiscard]] VkImage vk_image() const noexcept { return image_.image; }
    [[nodiscard]] VkImageView vk_view() const noexcept { return image_.view; }
    [[nodiscard]] VkImageView vk_storage_view() const noexcept { return image_.storage_view; }

    ~VkTexture() override;
};

class VkTexture2D final : public VkTexture {
public:
    // Wraps an existing image owned by someone else (swapchain images).
    struct NonOwning {};
    VkTexture2D(VulkanComputeDevice *device, NonOwning, VkImage image, VkImageView view, uint3 res,
                 VkFormat format);

    VkTexture2D(VulkanComputeDevice *device, uint3 res, PixelStorage ps, uint level_num);
    // Render-target variant: adds the attachment usage bits of `usage`.
    VkTexture2D(VulkanComputeDevice *device, uint3 res, PixelStorage ps, uint level_num,
                TextureUsageFlags usage);
    VkTexture2D(VulkanComputeDevice *device, uint external_handle); // interop
};

class VkTexture3D final : public VkTexture {
public:
    VkTexture3D(VulkanComputeDevice *device, uint3 res, PixelStorage ps, uint level_num);
};

}// namespace ocarina
