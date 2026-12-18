#pragma once

#include <memory>

#include <ktm/ktm.h>

#include "Horizon.h"
#include "DeviceManager.h"
#include "HardwareWrapper/HardwareUtilsVulkan.h"

struct ResourceManager
{
    // Subviews retain the allocation and every cached VkImageView.
    struct ImageAllocation
    {
        VkDevice device{VK_NULL_HANDLE};
        VmaAllocator allocator{VK_NULL_HANDLE};
        VkImage image{VK_NULL_HANDLE};
        VmaAllocation allocation{VK_NULL_HANDLE};
        std::vector<VkImageView> views;
        uint32_t mipLevels{1};
        std::vector<VkImageLayout> layouts;
        ~ImageAllocation();
    };
    struct ExternalMemoryHandle
    {
#if _WIN32 || _WIN64
        HANDLE handle = nullptr;
#else
        int fd = -1;
#endif
    };

    using BufferHardwareWrap = HardwareBuffer::Impl;
    using ImageHardwareWrap = HardwareImage::Impl;

    static BufferHardwareWrap* get(const HardwareBuffer& buffer) { return buffer.impl_.get(); }
    static VkDeviceAddress addressOf(const HardwareBuffer& handle);
    static ImageHardwareWrap* get(const HardwareImage& image) { return image.impl_.get(); }

    struct BindlessDescriptorSet
    {
        VkDescriptorPool descriptorPool{VK_NULL_HANDLE};
        VkDescriptorSetLayout descriptorSetLayout{VK_NULL_HANDLE};
        VkDescriptorSet descriptorSet{VK_NULL_HANDLE};
        enum class Slot : uint8_t { Free, Automatic, Fixed, Retired };
        uint32_t capacity{0};
        uint32_t nextIndex{0};
        std::vector<Slot> slots;
        std::vector<uint32_t> freeIndices;
        std::vector<uint32_t> retiredIndices;
    };

    ResourceManager();
    ~ResourceManager();

    void initResourceManager(DeviceManager &device, VkInstance instance);
    void cleanUpResourceManager();

    // Image operations
    [[nodiscard]] ImageHardwareWrap createImage(ktm::uvec2 imageSize,
                                                VkFormat imageFormat,
                                                float pixelSize,
                                                VkImageUsageFlags imageUsage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                                uint32_t arrayLayers = 1,
                                                uint32_t mipLevels = 1,
                                                VkImageTiling tiling = VK_IMAGE_TILING_OPTIMAL, bool cube = false,
                                                uint32_t depth = 0);
    [[nodiscard]] VkImageView createImageView(ImageHardwareWrap &image, uint32_t layer = -1, uint32_t mipLevel = -1);
    void destroyImage(ImageHardwareWrap &image);

    // Buffer operations
    enum class MappedBuffer { Upload, Readback, Parameters };
    [[nodiscard]] BufferHardwareWrap createMappedBuffer(uint32_t bytes, MappedBuffer kind);
    [[nodiscard]] BufferHardwareWrap createPrivateDeviceBuffer(uint32_t count, uint32_t stride, VkBufferUsageFlags usage);
    [[nodiscard]] BufferHardwareWrap createBuffer(uint32_t elementCount,
                                                  uint32_t elementSize,
                                                  VkBufferUsageFlags usage,
                                                  bool hostVisibleMapped = true,
                                                  bool useDedicated = false,
                                                  bool privateUpload = false);
    // LastCommand is reserved for private allocations retained by every
    // recorded command that uses them until its submission completes.
    enum class BufferRetirement { QueueTimelines, LastCommand };
    void destroyBuffer(BufferHardwareWrap &buffer, BufferRetirement retirement = BufferRetirement::QueueTimelines);

    // External memory operations
    [[nodiscard]] ExternalMemoryHandle exportBufferMemory(
        BufferHardwareWrap& sourceBuffer, HardwareBuffer::VulkanImportInfo* info = nullptr);
    [[nodiscard]] BufferHardwareWrap importBufferMemory(const ExternalMemoryHandle &memHandle,
                                                        uint32_t elementCount,
                                                        uint32_t elementSize,
                                                        uint64_t allocSize,
                                                        VkBufferUsageFlags usage,
                                                        const HardwareBuffer::VulkanImportInfo* imported = nullptr);
    [[nodiscard]] BufferHardwareWrap importHostBuffer(void *hostPtr, uint64_t size);

    // Descriptor operations
    [[nodiscard]] int32_t storeDescriptor(ImageHardwareWrap &image);
    [[nodiscard]] int32_t storeDescriptor(BufferHardwareWrap &buffer);
    [[nodiscard]] bool storeDescriptorAt(ImageHardwareWrap &image, uint32_t descriptorIndex, bool sampled = false);
    int32_t storeSampledDescriptor(ImageHardwareWrap& image);
    [[nodiscard]] bool storeDescriptorAt(BufferHardwareWrap &buffer, uint32_t descriptorIndex);

    // Copy operations
    ResourceManager &copyBuffer(VkCommandBuffer &commandBuffer, BufferHardwareWrap &srcBuffer, BufferHardwareWrap &dstBuffer);

    ResourceManager &copyBufferToImage(VkCommandBuffer &commandBuffer, BufferHardwareWrap &buffer, ImageHardwareWrap &image, uint32_t mipLevel = 0, uint32_t layerCount = 1);
    ResourceManager &copyImageToBuffer(VkCommandBuffer &commandBuffer, ImageHardwareWrap &image, BufferHardwareWrap &buffer);

    void flushMapped(BufferHardwareWrap& buffer, size_t bytes);
    void writeMapped(BufferHardwareWrap& buffer, const void* data, size_t bytes);
    void copyBufferToHost(BufferHardwareWrap &buffer, void *cpuData, uint64_t size);

    // Layout transition
    void transitionImageLayout(VkCommandBuffer &commandBuffer,
                               ImageHardwareWrap &image,
                               VkImageLayout imageLayout,
                               VkPipelineStageFlags2 dstStageMask,
                               VkAccessFlags2 dstAccessMask);

    // Shader module
    [[nodiscard]] VkShaderModule createShaderModule(const std::vector<unsigned int> &code);


    [[nodiscard]] uint64_t deviceLocalMemoryBytes() const { return deviceMemorySize; }
    BindlessDescriptorSet bindlessDescriptors[RuntimeShaderLayout::tableCount];
    
  private:
    // Minimal deferred destruction: the GPU handles are captured here and freed
    // once every queue passed the recorded timeline. destroyBuffer/destroyImage
    // no longer block and never call vkDeviceWaitIdle.
    struct RetireQueue;
    std::unique_ptr<RetireQueue> retireQueue_;
    void captureQueueTimelines(std::vector<VkSemaphore> &semaphores,
                               std::vector<uint64_t> &values, bool skipCompleted = false);
    void reclaimRetiredResources(bool force = false);
    uint32_t allocateDescriptorIndex(uint32_t binding);
    void reserveDescriptorIndex(uint32_t binding, uint32_t index, int32_t automaticIndex);
    void retireDescriptorIndex(uint32_t binding, int32_t &index);
    void reclaimDescriptorIndices();
    struct DescriptorWait
    {
        VkSemaphore semaphore{VK_NULL_HANDLE};
        uint64_t value{0};
    };
    // Retired indices are reused only after all captured submissions complete.
    // CPU command records/callers must retain the resource while storing its index.
    std::vector<DescriptorWait> descriptorWaits;
    //enum class DescriptorBindingType : uint8_t
    //{
    //   Texture = 0,
    //   StorageBuffer = 1,
    //   StorageImage = 2,
    //   Uniform = 3
    //};

    //template <typename THandle>
    //struct BindingEntry
    //{
    //    THandle handle = static_cast<THandle>(VK_NULL_HANDLE);
    //    int bindingIndex = -1;
    //};

    void createVmaAllocator(VkInstance instance);
    void createTextureSampler();
    void createBindlessDescriptorSet();
    void createExternalBufferMemoryPool();
    
    void createDedicatedBuffer(const VkBufferCreateInfo &bufferInfo, const VmaAllocationCreateInfo &allocInfo, BufferHardwareWrap &resultBuffer);
    void createPooledBuffer(const VkBufferCreateInfo &bufferInfo, const VmaAllocationCreateInfo &allocInfo, BufferHardwareWrap &resultBuffer);
    void createNonExportableBuffer(const VkBufferCreateInfo &bufferInfo, const VmaAllocationCreateInfo &allocInfo, BufferHardwareWrap &resultBuffer);

    // uint32_t getMipLevelsCount(uint32_t texWidth, uint32_t texHeight) const;

    VmaAllocator vmaAllocator{VK_NULL_HANDLE};
    VmaPool exportBufferPool{VK_NULL_HANDLE};
    VkSampler textureSampler{VK_NULL_HANDLE};
    VkSampler linearSampler{VK_NULL_HANDLE};
    VkSampler mirroredSampler{VK_NULL_HANDLE}, mirroredLinearSampler{VK_NULL_HANDLE};

    const uint32_t textureBinding{RuntimeShaderLayout::sampledImageSet};
    const uint32_t storageBufferBinding{RuntimeShaderLayout::storageBufferSet};
    const uint32_t storageImageBinding{RuntimeShaderLayout::storageImageSet};

    uint64_t deviceMemorySize{0};
    uint64_t hostSharedMemorySize{0};
    uint64_t multiInstanceMemorySize{0};

    DeviceManager *device{nullptr};

    // 缓存的物理设备属性，避免重复查询
    std::vector<uint32_t> queueFamilies;
    VkPhysicalDeviceIDProperties deviceIds{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties cachedDeviceProperties{};
    VkPhysicalDeviceDescriptorIndexingProperties cachedIndexingProperties{};
};

struct HardwareBuffer::Impl
{
    uint32_t elementCount{0};
    uint32_t elementSize{0};

    VkBuffer bufferHandle{VK_NULL_HANDLE};
    VkDeviceAddress deviceAddress{};
    VkBufferUsageFlags bufferUsage{VK_BUFFER_USAGE_FLAG_BITS_MAX_ENUM};
    uint32_t uploadCapacity{}; // Nonzero only for pool-eligible private VkBuffers.

    VmaAllocation bufferAlloc{VK_NULL_HANDLE};
    VmaAllocationInfo bufferAllocInfo{};
    VkDeviceSize exportBufferBytes{}; // Nonzero only for exportable, dedicated allocations.
    bool hostImportedManualBind{false};
    bool privateAllocation{false};
    std::optional<VkSharingMode> externalSharing;

    int32_t bindlessIndex{-1};

    DeviceManager *device{nullptr};
    ResourceManager *resourceManager{nullptr};
};

struct HardwareImage::Impl
{
    Format format{};
    Usage usage{};
    std::shared_ptr<ResourceManager::ImageAllocation> allocationOwner;
    VkImageLayout imageLayout{VK_IMAGE_LAYOUT_UNDEFINED};
    float pixelSize{0};
    ktm::uvec2 imageSize{0, 0};
    uint32_t depth{};
    bool compressed{};

    VkExtent3D extent(uint32_t mip = 0) const
    {
        return {std::max(1u, imageSize.x >> mip), std::max(1u, imageSize.y >> mip), std::max(1u, depth >> mip)};
    }

    VkFormat imageFormat{VK_FORMAT_MAX_ENUM};
    VkImageUsageFlags imageUsage{VK_IMAGE_USAGE_FLAG_BITS_MAX_ENUM};
    VkImageAspectFlags aspectMask{VK_IMAGE_ASPECT_NONE};

    uint32_t arrayLayers{1};
    uint32_t mipLevels{1};
    uint32_t baseMipLevel{0};
    uint32_t baseArrayLayer{0};

    VkClearValue clearValue{};

    VkImage imageHandle{VK_NULL_HANDLE};

    VkImageView imageView{VK_NULL_HANDLE};
    std::unordered_map<uint64_t, VkImageView> allSubViews{};

    VmaAllocation imageAlloc{VK_NULL_HANDLE};
    VmaAllocationInfo imageAllocInfo{};

    int32_t bindlessIndex{-1};
    int32_t sampledIndex{-1};
    bool cube{};
    bool linearFiltering{};
    bool mirroredRepeat{};

    DeviceManager *device{nullptr};
    ResourceManager *resourceManager{nullptr};
};
