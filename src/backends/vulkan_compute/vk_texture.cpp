//
//

#include "vk_texture.h"
#include "vk_compute_device.h"

namespace ocarina {

// ── Format mapping ────────────────────────────────────────────────────────────

VkFormat pixel_storage_to_vk_format(PixelStorage ps) noexcept {
    switch (ps) {
        case PixelStorage::BYTE1:   return VK_FORMAT_R8_UNORM;
        case PixelStorage::BYTE2:   return VK_FORMAT_R8G8_UNORM;
        case PixelStorage::BYTE4:   return VK_FORMAT_R8G8B8A8_UNORM;
    case PixelStorage::BYTE4_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
        case PixelStorage::UINT1:    return VK_FORMAT_R32_UINT;
        case PixelStorage::UINT2:    return VK_FORMAT_R32G32_UINT;
        case PixelStorage::UINT4:    return VK_FORMAT_R32G32B32A32_UINT;
        case PixelStorage::FLOAT1:  return VK_FORMAT_R32_SFLOAT;
        case PixelStorage::FLOAT2:  return VK_FORMAT_R32G32_SFLOAT;
        case PixelStorage::FLOAT4:  return VK_FORMAT_R32G32B32A32_SFLOAT;
        case PixelStorage::UNORM1:  return VK_FORMAT_R8_UNORM;
        case PixelStorage::UNORM2:  return VK_FORMAT_R8G8_UNORM;
        case PixelStorage::HALF1:   return VK_FORMAT_R16_SFLOAT;
        case PixelStorage::HALF4:   return VK_FORMAT_R16G16B16A16_SFLOAT;
        case PixelStorage::USHORT1: return VK_FORMAT_R16_UINT;
        case PixelStorage::RGB10A2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case PixelStorage::SNORM4:  return VK_FORMAT_R8G8B8A8_SNORM;
        case PixelStorage::BC7_UNORM: return VK_FORMAT_BC7_UNORM_BLOCK;
        case PixelStorage::BC7_SRGB:  return VK_FORMAT_BC7_SRGB_BLOCK;
        case PixelStorage::D32F:      return VK_FORMAT_D32_SFLOAT;
        default:                    return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

uint32_t pixel_storage_bytes(PixelStorage ps) noexcept {
    switch (ps) {
        case PixelStorage::BYTE1:  return 1;
        case PixelStorage::BYTE2:  return 2;
        case PixelStorage::BYTE4:  return 4;
    case PixelStorage::BYTE4_SRGB: return 4;
        case PixelStorage::UINT1:   return 4;
        case PixelStorage::UINT2:   return 8;
        case PixelStorage::UINT4:   return 16;
        case PixelStorage::FLOAT1: return 4;
        case PixelStorage::FLOAT2: return 8;
        case PixelStorage::FLOAT4: return 16;
        case PixelStorage::UNORM1: return 1;
        case PixelStorage::UNORM2: return 2;
        case PixelStorage::HALF1: return 2;
        case PixelStorage::HALF4: return 8;
        case PixelStorage::USHORT1: return 2;
        case PixelStorage::RGB10A2: return 4;
        case PixelStorage::SNORM4: return 4;
        case PixelStorage::BC7_UNORM:
        case PixelStorage::BC7_SRGB: return 16; // One 4x4 texel block.
        case PixelStorage::D32F: return 4;
        default:                   return 4;
    }
}

// ── VkTexture base ────────────────────────────────────────────────────────────

VkTexture::VkTexture(VulkanComputeDevice *device, uint3 res,
                     PixelStorage ps, uint level_num)
    : device_(device), res_(res), level_num_(level_num) {
    OC_ERROR_IF(is_block_compressed(ps) && !device_->supports_bc7_textures(),
                "This Vulkan device does not support sampled, filterable BC7 textures");
    descriptor_.pixel_storage = ps;
    vk_format_ = pixel_storage_to_vk_format(ps);
}

void VkTexture::register_descriptors(bool is_3d) noexcept {
    is_3d_ = is_3d;
    sample_slot_ = device_->allocate_texture_slot(is_3d);
    storage_slot_ = is_block_compressed(descriptor_.pixel_storage) ? 0u : sample_slot_;
    descriptor_.texture = sample_slot_;
    descriptor_.surface = storage_slot_;

    VkDescriptorImageInfo sample_info{};
    sample_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    sample_info.imageView   = image_.view;
    sample_info.sampler     = device_->sampler(0);

    VkDescriptorImageInfo storage_info{};
    storage_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    storage_info.imageView   = image_.storage_view != VK_NULL_HANDLE
                                   ? image_.storage_view : image_.view;

    VkWriteDescriptorSet writes[3]{};
    writes[0].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet          = device_->global_desc_set();
    writes[0].dstBinding      = is_3d ? 2 : 0;
    writes[0].dstArrayElement = sample_slot_;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    writes[0].pImageInfo      = &sample_info;
    if (is_block_compressed(descriptor_.pixel_storage)) {
        vkUpdateDescriptorSets(device_->logical_device(), 1u, writes, 0, nullptr);
        return;
    }

    writes[1].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet          = device_->global_desc_set();
    bool unsigned_format = (descriptor_.pixel_storage >= PixelStorage::UINT1 &&
                            descriptor_.pixel_storage <= PixelStorage::UINT4) ||
                           descriptor_.pixel_storage == PixelStorage::USHORT1;
    writes[1].dstBinding = unsigned_format ? (is_3d ? 6 : 5) : (is_3d ? 3 : 1);
    writes[1].dstArrayElement = storage_slot_;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[1].pImageInfo      = &storage_info;

    uint32_t write_count = 2;
    VkDescriptorImageInfo uint_storage_info{};
    // Only legacy BYTE/FLOAT resources expose byte-reinterpreting uint aliases.
    // Native typed formats are accessed through their actual float/uint type.
    bool legacy_alias = descriptor_.pixel_storage <= PixelStorage::BYTE4 ||
                        (descriptor_.pixel_storage >= PixelStorage::FLOAT1 &&
                         descriptor_.pixel_storage <= PixelStorage::FLOAT4);
    if (legacy_alias) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = image_.image;
        view.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
        switch (descriptor_.pixel_storage) {
            case PixelStorage::BYTE1: view.format = VK_FORMAT_R8_UINT; break;
            case PixelStorage::BYTE2: view.format = VK_FORMAT_R8G8_UINT; break;
            case PixelStorage::BYTE4: view.format = VK_FORMAT_R8G8B8A8_UINT; break;
            case PixelStorage::FLOAT1: view.format = VK_FORMAT_R32_UINT; break;
            case PixelStorage::FLOAT2: view.format = VK_FORMAT_R32G32_UINT; break;
            case PixelStorage::FLOAT4: view.format = VK_FORMAT_R32G32B32A32_UINT; break;
            default: OC_ERROR("Unsupported Vulkan integer surface view format"); break;
        }
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        OC_VK_CHECK(vkCreateImageView(device_->logical_device(), &view, nullptr, &uint_storage_view_));
        uint_storage_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        uint_storage_info.imageView = uint_storage_view_;
        writes[2] = writes[1];
        writes[2].dstBinding = is_3d ? 6 : 5;
        writes[2].pImageInfo = &uint_storage_info;
        write_count = 3;
    }
    vkUpdateDescriptorSets(device_->logical_device(), write_count, writes, 0, nullptr);
}

VkTexture::~VkTexture() {
    if (registered_) device_->release_texture_slot(sample_slot_, is_3d_);
    if (uint_storage_view_ != VK_NULL_HANDLE)
        vkDestroyImageView(device_->logical_device(), uint_storage_view_, nullptr);
    if (owned_) device_->free_image(image_);
}

// ── VkTexture2D ───────────────────────────────────────────────────────────────

VkTexture2D::VkTexture2D(VulkanComputeDevice *device, uint3 res,
                         PixelStorage ps, uint level_num)
    : VkTexture2D(device, res, ps, level_num, TextureUsageFlags::None) {
}

VkTexture2D::VkTexture2D(VulkanComputeDevice *device, uint3 res,
                         PixelStorage ps, uint level_num,
                         TextureUsageFlags usage_flags)
    : VkTexture(device, res, ps, level_num) {
    const bool depth = (static_cast<uint32_t>(usage_flags) & static_cast<uint32_t>(TextureUsageFlags::DepthStencil)) != 0u;
    VkFormat fmt = pixel_storage_to_vk_format(ps);
    VkImageUsageFlags usage =
        VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!is_block_compressed(ps) && !depth) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (static_cast<uint32_t>(usage_flags) & static_cast<uint32_t>(TextureUsageFlags::RenderTarget))
        usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (depth) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    image_ = device_->allocate_image({res.x, res.y, 1u}, fmt, level_num, usage, "tex2d", false,
                                     depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
    if (depth) {
        // Depth attachments cannot be sampled or written through the bindless
        // tables, so they do not consume a descriptor slot.
        registered_ = false;
    } else {
        register_descriptors(false);
    }
}

VkTexture2D::VkTexture2D(VulkanComputeDevice *device, NonOwning, VkImage image,
                         VkImageView view, uint3 res, VkFormat format)
    : VkTexture(device) {
    res_ = res;
    level_num_ = 1u;
    owned_ = false;
    registered_ = false;
    presentable_ = true;
    image_.image = image;
    image_.view = view;
    descriptor_.pixel_storage = PixelStorage::BYTE4;
    vk_format_ = format;
}

VkTexture2D::VkTexture2D(VulkanComputeDevice *device, uint external_handle)
    : VkTexture(device) {
    OC_NOT_IMPLEMENT_ERROR(VkTexture2D_external);
}

// ── VkTexture3D ───────────────────────────────────────────────────────────────

VkTexture3D::VkTexture3D(VulkanComputeDevice *device, uint3 res,
                         PixelStorage ps, uint level_num)
    : VkTexture(device, res, ps, level_num) {
    VkFormat fmt = pixel_storage_to_vk_format(ps);
    const bool compressed = is_block_compressed(ps);
    OC_ERROR_IF(compressed && res.z != 1u, "BC7 logical Texture3D requires depth one");
    VkImageUsageFlags usage =
        VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!compressed) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    image_ = device_->allocate_image(res, fmt, level_num, usage, "tex3d", !compressed);
    register_descriptors(!compressed);
}

}// namespace ocarina
