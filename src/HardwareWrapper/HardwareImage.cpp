#include "Horizon.h"
#include "HardwareWrapper/HardwareContext.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include <bit>

struct ImageFormatInfo
{
    VkFormat vkFormat;
    float pixelSize;
    bool isCompressed;
};

ImageFormatInfo convertImageFormat(HardwareImage::Format format)
{
    using enum HardwareImage::Format;
    switch (format)
    {
    // Uncompressed formats
    case R8_UINT: return {VK_FORMAT_R8_UINT, 1, false};
    case RG8_UINT: return {VK_FORMAT_R8G8_UINT, 2, false};
    case R8_UNORM: return {VK_FORMAT_R8_UNORM, 1, false};
    case RG8_UNORM: return {VK_FORMAT_R8G8_UNORM, 2, false};
    case RGBA8_SNORM: return {VK_FORMAT_R8G8B8A8_SNORM, 4, false};
    case R16_UINT: return {VK_FORMAT_R16_UINT, 2, false};
    case RG16_UINT: return {VK_FORMAT_R16G16_UINT, 4, false};
    case R16_UNORM: return {VK_FORMAT_R16_UNORM, 2, false};
    case RG16_UNORM: return {VK_FORMAT_R16G16_UNORM, 4, false};
    case RGBA16_UNORM: return {VK_FORMAT_R16G16B16A16_UNORM, 8, false};
    case R32_UINT: return {VK_FORMAT_R32_UINT, 4, false};
    case RG32_UINT: return {VK_FORMAT_R32G32_UINT, 8, false};
    case R16_FLOAT: return {VK_FORMAT_R16_SFLOAT, 2, false};
    case RG16_FLOAT: return {VK_FORMAT_R16G16_SFLOAT, 4, false};
    case RGB10A2_UNORM: return {VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4, false};
    case R11G11B10_FLOAT: return {VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4, false};
    case RGBA8_UNORM: return {VK_FORMAT_R8G8B8A8_UNORM, 4, false};
    case R32_FLOAT: return {VK_FORMAT_R32_SFLOAT, 4, false};
    case BC7_UNORM: return {VK_FORMAT_BC7_UNORM_BLOCK, 1, true};
    case BC7_SRGB: return {VK_FORMAT_BC7_SRGB_BLOCK, 1, true};
    case RGBA8_UINT:
        return {VK_FORMAT_R8G8B8A8_UINT, 4, false};
    case RGBA8_SINT:
        return {VK_FORMAT_R8G8B8A8_SINT, 4, false};
    case BGRA8_SRGB:
        return {VK_FORMAT_B8G8R8A8_SRGB, 4, false};
    case RGBA8_SRGB:
        return {VK_FORMAT_R8G8B8A8_SRGB, 4, false};
    case RGBA16_UINT:
        return {VK_FORMAT_R16G16B16A16_UINT, 8, false};
    case RGBA16_SINT:
        return {VK_FORMAT_R16G16B16A16_SINT, 8, false};
    case RGBA16_FLOAT:
        return {VK_FORMAT_R16G16B16A16_SFLOAT, 8, false};
    case RGBA32_UINT:
        return {VK_FORMAT_R32G32B32A32_UINT, 16, false};
    case RGBA32_SINT:
        return {VK_FORMAT_R32G32B32A32_SINT, 16, false};
    case RGBA32_FLOAT:
        return {VK_FORMAT_R32G32B32A32_SFLOAT, 16, false};
    case RG32_FLOAT:
        return {VK_FORMAT_R32G32_SFLOAT, 8, false};
    case D16_UNORM:
        return {VK_FORMAT_D16_UNORM, 2, false};
    case D32_FLOAT:
        return {VK_FORMAT_D32_SFLOAT, 4, false};

    // BC compressed formats - Desktop
    case BC1_RGB_UNORM:
        return {VK_FORMAT_BC1_RGB_UNORM_BLOCK, 0.5f, true};
    case BC1_RGB_SRGB:
        return {VK_FORMAT_BC1_RGB_SRGB_BLOCK, 0.5f, true};
    case BC2_RGBA_UNORM:
        return {VK_FORMAT_BC2_UNORM_BLOCK, 1.0f, true};
    case BC2_RGBA_SRGB:
        return {VK_FORMAT_BC2_SRGB_BLOCK, 1.0f, true};
    case BC3_RGBA_UNORM:
        return {VK_FORMAT_BC3_UNORM_BLOCK, 1.0f, true};
    case BC3_RGBA_SRGB:
        return {VK_FORMAT_BC3_SRGB_BLOCK, 1.0f, true};
    case BC4_R_UNORM:
        return {VK_FORMAT_BC4_UNORM_BLOCK, 0.5f, true};
    case BC4_R_SNORM:
        return {VK_FORMAT_BC4_SNORM_BLOCK, 0.5f, true};
    case BC5_RG_UNORM:
        return {VK_FORMAT_BC5_UNORM_BLOCK, 1.0f, true};
    case BC5_RG_SNORM:
        return {VK_FORMAT_BC5_SNORM_BLOCK, 1.0f, true};

    // ASTC compressed formats - Mobile
    case ASTC_4x4_UNORM:
        return {VK_FORMAT_ASTC_4x4_UNORM_BLOCK, 1.0f, true};
    case ASTC_4x4_SRGB:
        return {VK_FORMAT_ASTC_4x4_SRGB_BLOCK, 1.0f, true};

    default:
        return {VK_FORMAT_UNDEFINED, 0, false};
    }
}

VkImageUsageFlags convertImageUsage(HardwareImage::Usage usage, bool isCompressed)
{
    using enum HardwareImage::Usage;
    // 所有图像默认支持传输
    VkImageUsageFlags vkUsage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    switch (usage)
    {
    case SampledImage:
        vkUsage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        // 压缩纹理不支持作为 Render Target
        if (!isCompressed)
        {
            vkUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        }
        break;

    case SampledStorageImage:
        vkUsage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        [[fallthrough]];
    case StorageImage:
        // 修正：压缩纹理不支持 STORAGE_BIT (imageLoad/Store)
        // 如果强行请求 Storage 且是压缩格式，为了安全降级为 Sampled
        if (!isCompressed)
        {
            vkUsage |= VK_IMAGE_USAGE_STORAGE_BIT;
            vkUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        }
        else
        {
            // 压缩格式无法作为 Storage，降级以避免 Crash
            vkUsage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        }
        break;

    case DepthImage:
        vkUsage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        break;
    default:
        break;
    }

    return vkUsage;
}

namespace {
uint32_t uploadByteCount(const ResourceManager::ImageHardwareWrap& image, uint32_t mip)
{
    const auto [width, height, depth] = image.extent(mip);
    const uint64_t columns = image.compressed ? (uint64_t(width) + 3) / 4 : width;
    const uint64_t rows = image.compressed ? (uint64_t(height) + 3) / 4 : height;
    const auto blockBytes = static_cast<uint32_t>(image.pixelSize * (image.compressed ? 16 : 1));
    if (!blockBytes || columns * rows > UINT32_MAX / blockBytes / depth)
        throw std::length_error("Image upload exceeds the supported staging buffer size");
    return static_cast<uint32_t>(columns * rows * blockBytes * depth);
}

void releaseImage(ResourceManager::ImageHardwareWrap* image)
{
    image->resourceManager->destroyImage(*image);
    delete image;
}
}

bool HardwareImage::supportsFormat(Format format, Usage usage, bool linearFiltering)
{
    const auto [vkFormat, bytes, compressed] = convertImageFormat(format);
    if (vkFormat == VK_FORMAT_UNDEFINED || usage < Usage::SampledImage || usage > Usage::SampledStorageImage)
        return false;
    const auto& device = getHardwareContext().getMainDevice()->deviceManager;
    if (compressed) {
        const auto& features = device.getFeaturesUtils().featuresChain.core();
        const bool astc = format == Format::ASTC_4x4_UNORM || format == Format::ASTC_4x4_SRGB;
        if (usage != Usage::SampledImage || !(astc ? features.textureCompressionASTC_LDR : features.textureCompressionBC))
            return false;
    }
    VkFormatProperties props{};
    vkGetPhysicalDeviceFormatProperties(device.getPhysicalDevice(), vkFormat, &props);
    VkFormatFeatureFlags required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if (linearFiltering) required |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if (usage == Usage::DepthImage) required |= VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else if (!compressed) required |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    if (usage == Usage::StorageImage || usage == Usage::SampledStorageImage)
        required |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    return (props.optimalTilingFeatures & required) == required;
}

HardwareImage::HardwareImage(const CreateInfo& createInfo)
{
    if (!createInfo.width || !createInfo.height)
        throw std::invalid_argument("Image extent must be nonzero");
    if (createInfo.arrayLayers <= 0 || createInfo.mipLevels <= 0 ||
        static_cast<unsigned>(createInfo.mipLevels) > std::bit_width(std::max({createInfo.width, createInfo.height, createInfo.depth})))
        throw std::invalid_argument("Invalid image layer or mip count");
    if (createInfo.cube && (createInfo.width != createInfo.height || createInfo.arrayLayers != 6))
        throw std::invalid_argument("A cubemap requires six square faces");
    const auto [vkFormat, pixelSize, isCompressed] = convertImageFormat(createInfo.format);
    if (vkFormat == VK_FORMAT_UNDEFINED) throw std::invalid_argument("Unknown image format");
    auto usage = convertImageUsage(createInfo.usage, isCompressed);
    if (createInfo.depth) {
        if (createInfo.cube || createInfo.arrayLayers != 1 || createInfo.usage == Usage::DepthImage)
            throw std::invalid_argument("A 3D volume requires one color layer and cannot be a cubemap");
        usage &= ~VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }
    auto& manager = getHardwareContext().getMainDevice()->resourceManager;
    impl_.reset(new Impl(manager.createImage(
        ktm::uvec2(createInfo.width, createInfo.height), vkFormat, pixelSize,
        usage, createInfo.arrayLayers, createInfo.mipLevels,
        VK_IMAGE_TILING_OPTIMAL, createInfo.cube, createInfo.depth)), releaseImage);
    impl_->format = createInfo.format;
    // Allocation flags may include internal transfer and sampling capabilities.
    impl_->usage = isCompressed ? Usage::SampledImage : createInfo.usage;
    impl_->compressed = isCompressed;
    impl_->linearFiltering = createInfo.linearFiltering;
    impl_->mirroredRepeat = createInfo.mirroredRepeat;
}

HardwareImage::HardwareImage(uint32_t width, uint32_t height, Format format, Usage usage, int arrayLayers)
    : HardwareImage(CreateInfo{width, height, format, usage, arrayLayers}) {}

HardwareImage HardwareImage::operator[](uint32_t index)
{
    HardwareImage result;
    if (!impl_) return result;
    auto* parent = impl_.get();
    result.impl_.reset(new Impl{.resourceManager = parent->resourceManager}, releaseImage);
    auto* view = result.impl_.get();
    view->device = parent->device;
    view->format = parent->format;
    view->usage = parent->usage;
    view->imageFormat = parent->imageFormat;
    view->linearFiltering = parent->linearFiltering;
    view->mirroredRepeat = parent->mirroredRepeat;
    view->pixelSize = parent->pixelSize;
    view->compressed = parent->compressed;
    view->imageLayout = parent->imageLayout;
    view->aspectMask = parent->aspectMask;
    view->clearValue = parent->clearValue;
    view->imageUsage = parent->imageUsage;
    view->imageHandle = parent->imageHandle;
    view->imageAlloc = parent->imageAlloc;
    view->imageAllocInfo = parent->imageAllocInfo;
    view->allocationOwner = parent->allocationOwner;
    view->baseMipLevel = parent->baseMipLevel;
    view->baseArrayLayer = parent->baseArrayLayer;
    if (parent->arrayLayers == 1)
    {
        if (index >= parent->mipLevels) throw std::out_of_range("Image mip view exceeds its parent");
        view->baseMipLevel += index;
        view->imageView = parent->resourceManager->createImageView(*parent, 0, index);
        const auto extent = parent->extent(index);
        view->imageSize = ktm::uvec2(extent.width, extent.height);
        view->depth = parent->depth ? extent.depth : 0;
        view->arrayLayers = 1;
        view->mipLevels = 1;
    }
    else if (parent->arrayLayers > 1)
    {
        if (index >= parent->arrayLayers) throw std::out_of_range("Image layer view exceeds its parent");
        view->baseArrayLayer += index;
        view->imageView = parent->resourceManager->createImageView(*parent, index, static_cast<uint32_t>(-1));
        view->imageSize = parent->imageSize;
        view->arrayLayers = 1;
        view->mipLevels = parent->mipLevels;
    }
    return result;
}

HardwareImage::CreateInfo HardwareImage::viewInfo() const
{
    if (!*this) throw std::logic_error("Empty image view");
    const auto& v = *impl_;
    return {v.imageSize.x, v.imageSize.y, v.format, v.usage, int(v.arrayLayers), int(v.mipLevels),
            v.cube, v.linearFiltering, v.depth, v.mirroredRepeat};
}

uint32_t HardwareImage::transferByteSize(uint32_t mip) const
{
    if (!*this || mip >= impl_->mipLevels) throw std::out_of_range("Invalid image transfer mip");
    return uploadByteCount(*impl_, mip);
}

HardwareImage::operator bool() const
{
    return impl_ && impl_->imageHandle != VK_NULL_HANDLE;
}

void HardwareImage::setClearColor(float r, float g, float b, float a)
{
    if (impl_) impl_->clearValue.color = {{r, g, b, a}};
}

HardwareExecutor::Command HardwareImage::copyFrom(const void *inputData, uint32_t imageLayer, uint32_t imageMip) const
{
    if (!inputData || !*this) return HardwareExecutor::Command(nullptr);
    if (imageMip >= impl_->mipLevels) return HardwareExecutor::Command(nullptr);
    HardwareBuffer stagingBuffer(uploadByteCount(*impl_, imageMip), HardwareBuffer::Usage::StorageBuffer, inputData);
    return stagingBuffer.copyTo(*this, 0, imageLayer, imageMip);
}
