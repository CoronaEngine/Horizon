#include "DescriptorCapacity.h"
#include "ResourceAccess.h"
#include "ResourceManager.h"

#include "HardwareWrapper/HardwareContext.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <numeric>
#include <thread>
#include <unordered_map>
#include <utility>

#define VK_NO_PROTOTYPES
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>

ResourceManager::ResourceManager() = default;

VkDeviceAddress ResourceManager::addressOf(const HardwareBuffer& handle)
{
    auto* buffer = get(handle);
    if (!handle || !(buffer->bufferUsage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) ||
        !buffer->device->getFeaturesUtils().featuresChain.supportsBufferAddress())
        throw std::invalid_argument("Buffer requires device-address support and usage");
    std::atomic_ref cached(buffer->deviceAddress);
    if (auto address = cached.load(std::memory_order_relaxed)) return address;
    VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    info.buffer = buffer->bufferHandle;
    const auto address = vkGetBufferDeviceAddress(buffer->device->getLogicalDevice(), &info);
    if (!address) throw std::runtime_error("Cannot resolve a buffer device address");
    cached.store(address, std::memory_order_relaxed);
    return address;
}

struct ResourceManager::RetireQueue
{
    static constexpr VkBufferUsageFlags parameterUsage =
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

    struct Entry
    {
        VkBuffer buffer{VK_NULL_HANDLE};
        VmaAllocation allocation{VK_NULL_HANDLE};
        bool hostImported{false};
        bool parameters{false};
        uint32_t uploadCapacity{};
        VkDeviceAddress uploadAddress{};
        std::shared_ptr<ImageAllocation> image;
        std::vector<VkSemaphore> semaphores;
        std::vector<uint64_t> values;
    };

    std::mutex mutex;
    // Automatic allocation also writes a fixed array slot. Protect the slot,
    // the wrapper's cached index and its publication as one operation.
    std::recursive_mutex descriptorMutex;
    std::condition_variable cv;
    std::vector<Entry> entries;
    std::vector<Entry> lost;
    std::jthread worker;
    std::atomic<bool> deviceLost{false};

    // Keep the VkBuffer, its persistent mapping and its address together. No
    // HardwareBuffer owner, logical range or descriptor survives a cache hit.
    struct Upload
    {
        VkBuffer buffer;
        VmaAllocation allocation;
        VmaAllocationInfo info;
        VkDeviceAddress address;
    };
    struct Bucket
    {
        std::array<Upload, 64> items;
        size_t count{};
        VkDeviceSize bytes{};
    };
    static constexpr uint32_t smallest = 256, largest = 4u << 20;
    static constexpr VkDeviceSize budget = 32u << 20;
    std::array<Bucket, std::bit_width(largest / smallest)> uploads[2];
    VkDeviceSize cachedBytes{};
    bool closed{};

    bool takeUpload(BufferHardwareWrap &buffer, bool parameters)
    {
        std::lock_guard lock(mutex);
        if (closed || deviceLost) throw std::runtime_error("Upload device unavailable");
        auto &bucket = uploads[parameters][std::countr_zero(buffer.uploadCapacity / smallest)];
        if (!bucket.count) return false;
        const auto &item = bucket.items[--bucket.count];
        bucket.bytes -= item.info.size;
        cachedBytes -= item.info.size;
        buffer.bufferHandle = item.buffer;
        buffer.bufferAlloc = item.allocation;
        buffer.bufferAllocInfo = item.info;
        buffer.deviceAddress = item.address;
        return true;
    }

    bool cacheUpload(const Entry &entry, const VmaAllocationInfo &info)
    {
        std::lock_guard lock(mutex);
        if (closed || deviceLost) return false;
        auto &bucket = uploads[entry.parameters][std::countr_zero(entry.uploadCapacity / smallest)];
        // Count VMA padding too. Bound each class so large, rare uploads
        // cannot consume the entire shared budget.
        if (bucket.count == bucket.items.size() || info.size > largest - bucket.bytes ||
            info.size > budget - cachedBytes) return false;
        bucket.items[bucket.count++] = {entry.buffer, entry.allocation, info, entry.uploadAddress};
        bucket.bytes += info.size;
        cachedBytes += info.size;
        return true;
    }

    void drainUploads(VmaAllocator allocator)
    {
        // The worker has stopped and the closed cache accepts no further entries.
        for (auto &kind : uploads)
            for (auto &bucket : kind)
                while (bucket.count) {
                    const auto &item = bucket.items[--bucket.count];
                    if (!deviceLost) vmaDestroyBuffer(allocator, item.buffer, item.allocation);
                }
    }
};

ResourceManager::ImageAllocation::~ImageAllocation()
{
    if (image == VK_NULL_HANDLE) return;
    // The retire queue releases the allocation only after the captured timelines
    // completed, so no device-wide wait is needed here.
    for (auto view : views) vkDestroyImageView(device, view, nullptr);
    vmaDestroyImage(allocator, image, allocation);
}

ResourceManager::~ResourceManager()
{
    cleanUpResourceManager();
}

void ResourceManager::initResourceManager(DeviceManager &device, VkInstance instance)
{
    this->device = &device;

    // 首先查询并缓存物理设备属性，避免后续重复查询
    cachedIndexingProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES_EXT;

    cachedIndexingProperties.pNext = &deviceIds;
    queueFamilies.resize(device.getQueueFamilyNumber());
    std::iota(queueFamilies.begin(), queueFamilies.end(), 0u);

    VkPhysicalDeviceProperties2 deviceProperties2{};
    deviceProperties2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    deviceProperties2.pNext = &cachedIndexingProperties;

    vkGetPhysicalDeviceProperties2(device.getPhysicalDevice(), &deviceProperties2);
    cachedDeviceProperties = deviceProperties2.properties;

    createVmaAllocator(instance);
    createTextureSampler();
    createBindlessDescriptorSet();
    createExternalBufferMemoryPool();

    if (!retireQueue_) {
        retireQueue_ = std::make_unique<RetireQueue>();
        retireQueue_->worker = std::jthread([this](std::stop_token token) {
            while (!token.stop_requested()) {
                reclaimRetiredResources(false);
                std::unique_lock lock(retireQueue_->mutex);
                retireQueue_->cv.wait_for(lock, std::chrono::milliseconds(2),
                                          [&token] { return token.stop_requested(); });
            }
        });
    }
}

void ResourceManager::cleanUpResourceManager()
{
    if (retireQueue_) {
        {
            std::lock_guard lock(retireQueue_->mutex);
            retireQueue_->closed = true;
        }
        retireQueue_->worker.request_stop();
        retireQueue_->cv.notify_all();
        retireQueue_->worker = std::jthread{};
    }

    if (!device || device->getLogicalDevice() == VK_NULL_HANDLE)
    {
        return;
    }

    VkDevice logicalDevice = device->getLogicalDevice();

    // 等待设备空闲
    if (vkDeviceWaitIdle(logicalDevice) == VK_ERROR_DEVICE_LOST && retireQueue_)
        retireQueue_->deviceLost = true;
    reclaimRetiredResources(true);
    if (retireQueue_) retireQueue_->drainUploads(vmaAllocator);

    // 清理bindless描述符相关资源
    for (auto &bindlessDesc : bindlessDescriptors)
    {
        if (bindlessDesc.descriptorPool != VK_NULL_HANDLE)
        {
            vkDestroyDescriptorPool(logicalDevice, bindlessDesc.descriptorPool, nullptr);
            bindlessDesc.descriptorPool = VK_NULL_HANDLE;
        }

        if (bindlessDesc.descriptorSetLayout != VK_NULL_HANDLE)
        {
            vkDestroyDescriptorSetLayout(logicalDevice, bindlessDesc.descriptorSetLayout, nullptr);
            bindlessDesc.descriptorSetLayout = VK_NULL_HANDLE;
        }
        bindlessDesc.descriptorSet = VK_NULL_HANDLE;
        bindlessDesc.capacity = bindlessDesc.nextIndex = 0;
        bindlessDesc.slots.clear();
        bindlessDesc.freeIndices.clear();
        bindlessDesc.retiredIndices.clear();
    }

    descriptorWaits.clear();

    // 清理纹理采样器
    if (textureSampler != VK_NULL_HANDLE)
    {
        vkDestroySampler(logicalDevice, textureSampler, nullptr);
        textureSampler = VK_NULL_HANDLE;
    }

    if (linearSampler) vkDestroySampler(logicalDevice, std::exchange(linearSampler, VK_NULL_HANDLE), nullptr);
    if (mirroredSampler) vkDestroySampler(logicalDevice, std::exchange(mirroredSampler, VK_NULL_HANDLE), nullptr);
    if (mirroredLinearSampler) vkDestroySampler(logicalDevice, std::exchange(mirroredLinearSampler, VK_NULL_HANDLE), nullptr);

    // 清理外部内存池（必须在 VMA allocator 之前销毁）
    // The loss path abandons GPU allocations in reclaimRetiredResources().
    // VMA must not tear down pools with those live allocations.
    const bool lost = retireQueue_ && retireQueue_->deviceLost;
    if (exportBufferPool != VK_NULL_HANDLE)
    {
        if (!lost) vmaDestroyPool(vmaAllocator, exportBufferPool);
        exportBufferPool = VK_NULL_HANDLE;
    }

    // 清理 VMA 分配器
    if (vmaAllocator != VK_NULL_HANDLE)
    {
        if (!lost) vmaDestroyAllocator(vmaAllocator);
        vmaAllocator = VK_NULL_HANDLE;
    }

    // 重置状态
    device = nullptr;
    deviceMemorySize = 0;
    hostSharedMemorySize = 0;
    multiInstanceMemorySize = 0;
    retireQueue_.reset();
}

void ResourceManager::createVmaAllocator(VkInstance instance)
{
    VmaAllocatorCreateInfo allocatorInfo{};
    allocatorInfo.vulkanApiVersion = VK_API_VERSION_1_4;
    allocatorInfo.physicalDevice = device->getPhysicalDevice();
    allocatorInfo.device = device->getLogicalDevice();
    allocatorInfo.instance = instance;

    VmaAllocatorCreateFlags flags = 0;

    // 启用 Buffer Device Address（Vulkan 1.2+）
    flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;

#if _WIN32 || _WIN64
    // Windows 平台启用外部内存支持
    flags |= VMA_ALLOCATOR_CREATE_KHR_EXTERNAL_MEMORY_WIN32_BIT;
#endif

    allocatorInfo.flags = flags;

    VmaVulkanFunctions vulkanFunctions{};
    vulkanFunctions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    vulkanFunctions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    allocatorInfo.pVulkanFunctions = &vulkanFunctions;

    coronaHardwareCheck(vmaCreateAllocator(&allocatorInfo, &vmaAllocator));

    const VkPhysicalDeviceMemoryProperties *memoryProperties = nullptr;
    vmaGetMemoryProperties(vmaAllocator, &memoryProperties);

    // 重置内存统计
    deviceMemorySize = 0;
    hostSharedMemorySize = 0;
    multiInstanceMemorySize = 0;

    for (uint32_t heapIndex = 0; heapIndex < memoryProperties->memoryHeapCount; ++heapIndex)
    {
        const VkMemoryHeap &heap = memoryProperties->memoryHeaps[heapIndex];

        if (heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
        {
            deviceMemorySize += heap.size;
        }
        else if (heap.flags & VK_MEMORY_HEAP_MULTI_INSTANCE_BIT)
        {
            multiInstanceMemorySize += heap.size;
        }
        else
        {
            hostSharedMemorySize += heap.size;
        }
    }

#ifdef CABBAGE_ENGINE_DEBUG
    const auto toGB = [](uint64_t bytes) -> double 
    {
        return bytes / 1073741824.0; // 1024^3
    };

    CFW_LOG_DEBUG("[ResourceManager] VMA Allocator created successfully:\n"
                  "  Device Memory:        {:.2f} GB\n"
                  "  Host Shared Memory:   {:.2f} GB\n"
                  "  Multi-Instance Memory: {:.2f} GB",
                  toGB(deviceMemorySize),
                  toGB(hostSharedMemorySize),
                  toGB(multiInstanceMemorySize));
#endif
}

void ResourceManager::createTextureSampler()
{
    VkSamplerCreateInfo samplerInfo{};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.anisotropyEnable = VK_FALSE;
    samplerInfo.maxAnisotropy = cachedDeviceProperties.limits.maxSamplerAnisotropy;
    samplerInfo.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
    samplerInfo.unnormalizedCoordinates = VK_FALSE;
    samplerInfo.compareEnable = VK_FALSE;
    samplerInfo.compareOp = VK_COMPARE_OP_ALWAYS;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.mipLodBias = 0.0f;
    samplerInfo.minLod = 0.0f;
    samplerInfo.maxLod = static_cast<float>(5.0);

    coronaHardwareCheck(vkCreateSampler(device->getLogicalDevice(), &samplerInfo, nullptr, &textureSampler));
    samplerInfo.magFilter = samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
    samplerInfo.anisotropyEnable = device->getFeaturesUtils().featuresChain.getChainHead()->features.samplerAnisotropy;
    coronaHardwareCheck(vkCreateSampler(device->getLogicalDevice(), &samplerInfo, nullptr, &linearSampler));
    // Mirrored texture sampling uses ordinary bilinear/trilinear taps. Anisotropic
    // footprints would change the EDSL result at the edges of a small texture.
    samplerInfo.addressModeU = samplerInfo.addressModeV = samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    samplerInfo.anisotropyEnable = VK_FALSE;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    coronaHardwareCheck(vkCreateSampler(device->getLogicalDevice(), &samplerInfo, nullptr, &mirroredLinearSampler));
    samplerInfo.magFilter = samplerInfo.minFilter = VK_FILTER_NEAREST;
    coronaHardwareCheck(vkCreateSampler(device->getLogicalDevice(), &samplerInfo, nullptr, &mirroredSampler));
}

void ResourceManager::createBindlessDescriptorSet()
{
    #ifdef CABBAGE_ENGINE_DEBUG
    // CFW_LOG_DEBUG("[ResourceManager] Descriptor Indexing Properties:\n"
    //               "  maxUpdateAfterBindDescriptorsInAllPools: {}\n"
    //               "  maxPerStageUpdateAfterBindResources: {}\n"
    //               "  maxPerStageDescriptorUpdateAfterBindUniformBuffers: {}\n"
    //               "  maxPerStageDescriptorUpdateAfterBindSampledImages: {}\n"
    //               "  maxPerStageDescriptorUpdateAfterBindStorageBuffers: {}\n"
    //               "  maxPerStageDescriptorUpdateAfterBindStorageImages: {}",
    //               cachedIndexingProperties.maxUpdateAfterBindDescriptorsInAllPools,
    //               cachedIndexingProperties.maxPerStageUpdateAfterBindResources,
    //               cachedIndexingProperties.maxPerStageDescriptorUpdateAfterBindUniformBuffers,
    //               cachedIndexingProperties.maxPerStageDescriptorUpdateAfterBindSampledImages,
    //               cachedIndexingProperties.maxPerStageDescriptorUpdateAfterBindStorageBuffers,
    //               cachedIndexingProperties.maxPerStageDescriptorUpdateAfterBindStorageImages);
#endif

    using Capacity = horizon::detail::DescriptorCapacity;
    constexpr uint32_t kMinRecommendedCapacity = 1024u;

    const auto [aggregateBudget, maxResourceCounts] =
        horizon::detail::calculateDescriptorCapacity(cachedIndexingProperties);
    constexpr VkDescriptorType kBindlessTypes[Capacity::tableCount] = {
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};

    static_assert(Capacity::preferred <= RuntimeShaderLayout::indexMask);
    // Keep per-set capacity calculations in lockstep with the public table order.
    static_assert(RuntimeShaderLayout::sampledImageSet == 0 &&
                  RuntimeShaderLayout::storageBufferSet == 1 &&
                  RuntimeShaderLayout::storageImageSet == 2 &&
                  Capacity::tableCount == RuntimeShaderLayout::tableCount);
    for (uint32_t capacity : maxResourceCounts)
    {
        if (capacity == 0u)
            throw std::runtime_error("Device reported a zero bindless descriptor capacity");
        if (capacity < kMinRecommendedCapacity)
            std::fprintf(stderr,
                         "[Horizon] bindless capacity %u is below the recommended minimum %u\n",
                         capacity, kMinRecommendedCapacity);
    }
    std::fprintf(stderr,
                 "[Horizon] bindless capacity: sampled=%u storage-buffer=%u storage-image=%u "
                 "(preferred=%u headroom=%u aggregateBudget=%llu)\n",
                 maxResourceCounts[0], maxResourceCounts[1], maxResourceCounts[2],
                 Capacity::preferred, Capacity::poolHeadroom,
                 static_cast<unsigned long long>(aggregateBudget));

    // Fixed-size bindings with PARTIALLY_BOUND behave like a variable descriptor
    // count for this single descriptor set, while keeping pool sizing exact and
    // avoiding the optional variable-count path that portability drivers
    // implement unevenly.
    constexpr VkDescriptorBindingFlags bindingFlags =
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;

    VkDevice logicalDevice = device->getLogicalDevice();

    for (uint32_t i = 0; i < Capacity::tableCount; ++i)
    {
        const uint32_t maxCount = maxResourceCounts[i];
        const VkDescriptorType descriptorType = kBindlessTypes[i];
        auto &table = bindlessDescriptors[i];
        table.capacity = table.nextIndex = maxCount;
        table.slots.assign(maxCount, BindlessDescriptorSet::Slot::Free);
        table.freeIndices.reserve(maxCount);
        table.retiredIndices.reserve(maxCount);

        // 创建描述符集布局（固定尺寸 + PARTIALLY_BOUND）
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = RuntimeShaderLayout::tableBinding;
        binding.descriptorType = descriptorType;
        binding.descriptorCount = maxCount;
        binding.stageFlags = VK_SHADER_STAGE_ALL;

        VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsInfo{};
        bindingFlagsInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
        bindingFlagsInfo.bindingCount = 1;
        bindingFlagsInfo.pBindingFlags = &bindingFlags;

        VkDescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layoutInfo.bindingCount = 1;
        layoutInfo.pBindings = &binding;
        layoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        layoutInfo.pNext = &bindingFlagsInfo;

        coronaHardwareCheck(vkCreateDescriptorSetLayout(logicalDevice, &layoutInfo, nullptr, &bindlessDescriptors[i].descriptorSetLayout));

        // 创建描述符池：按 headroom 超额供给，避免驱动内部记账差异
        VkDescriptorPoolSize poolSize{};
        poolSize.type = descriptorType;
        poolSize.descriptorCount = maxCount * Capacity::poolHeadroom;

        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        poolInfo.maxSets = 1;
        poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;

        coronaHardwareCheck(vkCreateDescriptorPool(logicalDevice, &poolInfo, nullptr, &bindlessDescriptors[i].descriptorPool));

        std::fprintf(stderr, "[Horizon] bindless[%u] type=%d layout=%u pool=%u\n",
                     static_cast<unsigned>(i), static_cast<int>(descriptorType),
                     maxCount, poolSize.descriptorCount);

        VkDescriptorSetAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocInfo.descriptorPool = bindlessDescriptors[i].descriptorPool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &bindlessDescriptors[i].descriptorSetLayout;
        allocInfo.pNext = nullptr;

        coronaHardwareCheck(vkAllocateDescriptorSets(logicalDevice, &allocInfo, &bindlessDescriptors[i].descriptorSet));
    }
    auto addQueues = [this](const auto &queues) {
        for (const auto &queue : queues)
            if (queue.timelineSemaphore != VK_NULL_HANDLE)
                descriptorWaits.push_back({queue.timelineSemaphore, 0});
    };
    addQueues(device->graphicsQueues);
    addQueues(device->computeQueues);
    addQueues(device->transferQueues);
}

static void setQueueFamilies(auto& info, std::span<const uint32_t> families)
{
    info.sharingMode = families.size() > 1 ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    info.queueFamilyIndexCount = static_cast<uint32_t>(families.size());
    info.pQueueFamilyIndices = families.data();
}

void ResourceManager::createExternalBufferMemoryPool()
{
#if _WIN32 || _WIN64
    constexpr VkExternalMemoryHandleTypeFlagsKHR EXTERNAL_MEMORY_HANDLE_TYPE = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
#elif __linux__
    constexpr VkExternalMemoryHandleTypeFlagsKHR EXTERNAL_MEMORY_HANDLE_TYPE = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
#elif __APPLE__
    constexpr VkExternalMemoryHandleTypeFlagsKHR EXTERNAL_MEMORY_HANDLE_TYPE = 0;
    // macOS 不支持外部内存，但保留代码结构
#endif

    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = 0x10000; // 64KB 测试大小
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    setQueueFamilies(bufferInfo, queueFamilies);

    // 配置外部内存支持
    VkExternalMemoryBufferCreateInfo externalMemoryInfo{};
    externalMemoryInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO_KHR;
    externalMemoryInfo.handleTypes = EXTERNAL_MEMORY_HANDLE_TYPE;
    bufferInfo.pNext = &externalMemoryInfo;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
    allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

    uint32_t memoryTypeIndex = VK_MAX_MEMORY_TYPES;
    VkResult findResult = vmaFindMemoryTypeIndexForBufferInfo(vmaAllocator, &bufferInfo, &allocInfo, &memoryTypeIndex);

    if (findResult != VK_SUCCESS)
    {
        // AMD iGPU 等设备：不存在同时支持 host-visible + exportable 的内存类型
        // 放弃池化，后续所有可导出 buffer 走 dedicated 路径
        CFW_LOG_WARNING("[ResourceManager] No host-visible exportable memory type found (result={}). "
                        "External buffer pool disabled, exportable buffers will use dedicated allocation.",
                        static_cast<int>(findResult));
        exportBufferPool = VK_NULL_HANDLE;
        return;
    }

    // VMA retains the allocation chain for the lifetime of the pool.
    static VkExportMemoryAllocateInfo exportMemoryInfo{
        VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr, EXTERNAL_MEMORY_HANDLE_TYPE};

    VmaPoolCreateInfo poolInfo{};
    poolInfo.memoryTypeIndex = memoryTypeIndex;
    poolInfo.pMemoryAllocateNext = &exportMemoryInfo;
    poolInfo.blockSize = 0;     // 使用 VMA 默认块大小（通常 256MB）
    poolInfo.minBlockCount = 0; // 按需分配，避免在某些设备上预分配失败
    poolInfo.maxBlockCount = 0; // 无限制，按需动态增长
    // poolInfo.flags = VMA_POOL_CREATE_IGNORE_BUFFER_IMAGE_GRANULARITY_BIT;

    VkResult poolResult = vmaCreatePool(vmaAllocator, &poolInfo, &exportBufferPool);
    if (poolResult != VK_SUCCESS)
    {
        CFW_LOG_WARNING("[ResourceManager] vmaCreatePool failed (result={}). "
                        "External buffer pool disabled.",
                        static_cast<int>(poolResult));
        exportBufferPool = VK_NULL_HANDLE;
        return;
    }

}

ResourceManager::ImageHardwareWrap ResourceManager::createImage(ktm::uvec2 imageSize,
                                                                VkFormat imageFormat,
                                                                float pixelSize,
                                                                VkImageUsageFlags imageUsage,
                                                                uint32_t arrayLayers,
                                                                uint32_t mipLevels,
                                                                VkImageTiling tiling, bool cube, uint32_t depth)
{
    ImageHardwareWrap resultImage{};
    resultImage.device = device;
    resultImage.resourceManager = this;
    resultImage.imageSize = imageSize;
    resultImage.depth = depth;
    resultImage.imageFormat = imageFormat;
    resultImage.pixelSize = pixelSize;
    resultImage.arrayLayers = arrayLayers;
    resultImage.mipLevels = mipLevels;
    resultImage.imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (imageUsage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
    {
        // 深度模板图像
        resultImage.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        resultImage.clearValue.depthStencil = {1.0f, 0};
    }
    else
    {
        // 颜色图像
        resultImage.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        resultImage.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    }

    // 确保包含基本传输和采样用途
    imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT;
    resultImage.imageUsage = imageUsage;

    if (imageSize.x == 0 || imageSize.y == 0)
    {
        // 无效尺寸，返回空图像
        return resultImage;
    }

    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    resultImage.cube = cube;
    imageInfo.imageType = depth ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    imageInfo.extent = resultImage.extent();
    imageInfo.mipLevels = mipLevels;
    imageInfo.arrayLayers = arrayLayers;
    imageInfo.format = imageFormat;
    imageInfo.tiling = tiling;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imageInfo.usage = imageUsage;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;

    setQueueFamilies(imageInfo, queueFamilies);

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE; // 优先使用设备本地内存

    resultImage.allocationOwner = std::make_shared<ImageAllocation>();
    coronaHardwareCheck(vmaCreateImage(vmaAllocator, &imageInfo, &allocInfo, &resultImage.imageHandle, &resultImage.imageAlloc, &resultImage.imageAllocInfo));
    resultImage.allocationOwner->device = device->getLogicalDevice();
    resultImage.allocationOwner->allocator = vmaAllocator;
    resultImage.allocationOwner->image = resultImage.imageHandle;
    resultImage.allocationOwner->allocation = resultImage.imageAlloc;
    resultImage.allocationOwner->mipLevels = mipLevels;
    resultImage.allocationOwner->layouts.assign(size_t(mipLevels) * arrayLayers, VK_IMAGE_LAYOUT_UNDEFINED);

    // 创建图像视图
    resultImage.imageView = createImageView(resultImage);

    return resultImage;
}

// VkImageView ResourceManager::createImageView(ImageHardwareWrap& image, uint32_t layer, uint32_t mipLevel) {
//     VkImageViewCreateInfo viewInfo{};
//     viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
//     viewInfo.image = image.imageHandle;
//     viewInfo.viewType = image.arrayLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
//     viewInfo.format = image.imageFormat;
//     viewInfo.subresourceRange.aspectMask = image.aspectMask;
//     viewInfo.flags = 0;
//
//     VkImageView imageView = VK_NULL_HANDLE;
//
//     // 返回完整的图像视图（所有 layers 和 mip levels）
//     if (layer == static_cast<uint32_t>(-1) && mipLevel == static_cast<uint32_t>(-1)) {
//         viewInfo.subresourceRange.baseMipLevel = 0;
//         viewInfo.subresourceRange.levelCount = image.mipLevels;
//         viewInfo.subresourceRange.baseArrayLayer = 0;
//         viewInfo.subresourceRange.layerCount = image.arrayLayers;
//
//         coronaHardwareCheck(vkCreateImageView(device->getLogicalDevice(), &viewInfo, nullptr, &imageView));
//         return imageView;
//     }
//
//     // 返回指定 layer 的所有 mipmap
//     if (layer != static_cast<uint32_t>(-1) && mipLevel == static_cast<uint32_t>(-1)) {
//
//         uint64_t cacheKey = (static_cast<uint64_t>(layer) << 32) | 0xFFFFFFFFULL;
//
//         if (image.allSubViews.contains(cacheKey)) {
//             return image.allSubViews[cacheKey];
//         }
//         else {
//             viewInfo.subresourceRange.baseMipLevel = 0;
//             viewInfo.subresourceRange.levelCount = image.mipLevels;
//             viewInfo.subresourceRange.baseArrayLayer = layer;
//             viewInfo.subresourceRange.layerCount = 1;
//             coronaHardwareCheck(vkCreateImageView(device->getLogicalDevice(), &viewInfo, nullptr, &imageView));
//             image.allSubViews[cacheKey] = imageView;
//             return imageView;
//         }
//     }
//
//     // 返回指定 layer 的指定 mipLevel
//     if (layer != static_cast<uint32_t>(-1) && mipLevel != static_cast<uint32_t>(-1)) {
//         // 先查询
//         uint64_t cacheKey = (static_cast<uint64_t>(layer) << 32) | static_cast<uint64_t>(mipLevel);
//
//         if (image.allSubViews.contains(cacheKey)) {
//             return image.allSubViews[cacheKey];
//         }
//
//         viewInfo.subresourceRange.baseMipLevel = mipLevel;
//         viewInfo.subresourceRange.levelCount = 1;
//         viewInfo.subresourceRange.baseArrayLayer = layer;
//         viewInfo.subresourceRange.layerCount = 1;
//         coronaHardwareCheck(vkCreateImageView(device->getLogicalDevice(), &viewInfo, nullptr, &imageView));
//         image.allSubViews[cacheKey] = imageView;
//         return imageView;
//     }
//
//     return VK_NULL_HANDLE;
// }

VkImageView ResourceManager::createImageView(ImageHardwareWrap &image, uint32_t layer, uint32_t mipLevel)
{
    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = image.imageHandle;
    viewInfo.viewType = image.arrayLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = image.imageFormat;
    viewInfo.subresourceRange.aspectMask = image.aspectMask;
    viewInfo.flags = 0;

    VkImageView imageView = VK_NULL_HANDLE;

    // layer 和 mipLevel 都为-1，表示完整的图像视图
    bool is_full_view = (layer == static_cast<uint32_t>(-1) && mipLevel == static_cast<uint32_t>(-1));
    // layer 有效，mipLevel 为-1，表示指定 layer 的所有 mipmap
    bool is_layer_view = (layer != static_cast<uint32_t>(-1) && mipLevel == static_cast<uint32_t>(-1));
    // layer 和 mipLevel 都有效，表示指定 layer 的指定 mipLevel
    bool is_layer_mip_view = (layer != static_cast<uint32_t>(-1) && mipLevel != static_cast<uint32_t>(-1));

    uint64_t cacheKey = (static_cast<uint64_t>(layer + 1) << 32) | static_cast<uint64_t>(mipLevel + 1);

    if (image.allSubViews.contains(cacheKey))
    {
        return image.allSubViews[cacheKey];
    }

    if (is_full_view)
    {
        if (image.cube) viewInfo.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
        viewInfo.subresourceRange.baseMipLevel = image.baseMipLevel;
        viewInfo.subresourceRange.levelCount = image.mipLevels;
        viewInfo.subresourceRange.baseArrayLayer = image.baseArrayLayer;
        viewInfo.subresourceRange.layerCount = image.arrayLayers;
    }
    else if (is_layer_view)
    {
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.subresourceRange.baseMipLevel = image.baseMipLevel;
        viewInfo.subresourceRange.levelCount = image.mipLevels;
        viewInfo.subresourceRange.baseArrayLayer = image.baseArrayLayer + layer;
        viewInfo.subresourceRange.layerCount = 1;
    }
    else if (is_layer_mip_view)
    {
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.subresourceRange.baseMipLevel = image.baseMipLevel + mipLevel;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = image.baseArrayLayer + layer;
        viewInfo.subresourceRange.layerCount = 1;
    }
    else
    {
        // One framebuffer mip across the layers of this wrapper.
        viewInfo.subresourceRange.baseMipLevel = image.baseMipLevel + mipLevel;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = image.baseArrayLayer;
        viewInfo.subresourceRange.layerCount = image.arrayLayers;
    }

    if (image.depth) viewInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
    coronaHardwareCheck(vkCreateImageView(device->getLogicalDevice(), &viewInfo, nullptr, &imageView));
    if (image.allocationOwner)
    {
        image.allocationOwner->views.push_back(imageView);
    }
    image.allSubViews[cacheKey] = imageView;
    return imageView;
}

void ResourceManager::destroyImage(ImageHardwareWrap &image)
{
    const uint32_t binding = (image.imageUsage & VK_IMAGE_USAGE_STORAGE_BIT) ? storageImageBinding : textureBinding;
    retireDescriptorIndex(binding, image.bindlessIndex);
    retireDescriptorIndex(textureBinding, image.sampledIndex);
    image.allSubViews.clear();
    image.imageView = VK_NULL_HANDLE;
    image.imageHandle = VK_NULL_HANDLE;
    image.imageAlloc = VK_NULL_HANDLE;

    // The final root/subview releases the shared image allocation. Hand the
    // shared owner to the retire queue so a busy queue cannot stall the caller.
    if (!retireQueue_ || !image.allocationOwner || device == nullptr ||
        device->getLogicalDevice() == VK_NULL_HANDLE) {
        image.allocationOwner.reset();
        return;
    }
    RetireQueue::Entry entry;
    entry.image = std::move(image.allocationOwner);
    captureQueueTimelines(entry.semaphores, entry.values);
    if (entry.semaphores.empty()) {
        entry.image.reset();
        return;
    }
    std::lock_guard lock(retireQueue_->mutex);
    retireQueue_->entries.push_back(std::move(entry));
}

ResourceManager::BufferHardwareWrap ResourceManager::createMappedBuffer(uint32_t bytes, MappedBuffer kind)
{
    const bool parameters = kind == MappedBuffer::Parameters;
    const bool readback = kind == MappedBuffer::Readback;
    BufferHardwareWrap buffer{};
    buffer.device = device;
    buffer.resourceManager = this;
    buffer.elementCount = 1;
    buffer.elementSize = bytes;
    if (!bytes) return buffer;
    buffer.bufferUsage = parameters ? RetireQueue::parameterUsage :
                         readback ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    buffer.privateAllocation = true;

    // Only the physical buffer is rounded. Copy validation, flushes and the
    // public view always use the caller's byte count, even when reusing a slot.
    const VkDeviceSize required = parameters ? (VkDeviceSize(bytes) + 3) & ~VkDeviceSize(3) : bytes;
    if (!readback && required <= RetireQueue::largest) {
        buffer.uploadCapacity = std::bit_ceil(std::max(bytes, RetireQueue::smallest));
        if (retireQueue_->takeUpload(buffer, parameters)) return buffer;
    }
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = buffer.uploadCapacity ? buffer.uploadCapacity : required;
    info.usage = buffer.bufferUsage;
    setQueueFamilies(info, queueFamilies);

    VmaAllocationCreateInfo allocation{};
    allocation.usage = parameters ? VMA_MEMORY_USAGE_AUTO : VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    allocation.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                       (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                 : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    if (parameters) allocation.flags |= VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;

    auto allocate = [&] {
        return vmaCreateBuffer(vmaAllocator, &info, &allocation, &buffer.bufferHandle,
                               &buffer.bufferAlloc, &buffer.bufferAllocInfo);
    };
    auto result = allocate();
    if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST && info.size != required) {
        // A request that fitted before pooling must still work under pressure.
        buffer.uploadCapacity = 0;
        info.size = required;
        result = allocate();
    }
    if (result == VK_ERROR_DEVICE_LOST) retireQueue_->deviceLost = true;
    else if (parameters && result != VK_SUCCESS)
        return createBuffer(1, bytes, buffer.bufferUsage, true, true);
    coronaHardwareCheck(result);
    if (parameters && buffer.uploadCapacity) {
        // Even without our exportable fallback, VMA may have selected a
        // dedicated allocation. Only keep private parameter suballocations.
        VmaAllocationInfo2 details{};
        vmaGetAllocationInfo2(vmaAllocator, buffer.bufferAlloc, &details);
        if (details.dedicatedMemory) buffer.uploadCapacity = 0;
    }
    return buffer;
}

static VkDeviceSize bufferAllocationSize(VkDeviceSize bytes, VkBufferUsageFlags usage)
{
    // A packed uint16 index stream may end halfway through a shader word.
    return (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) ? (bytes + 3) & ~VkDeviceSize(3) : bytes;
}

ResourceManager::BufferHardwareWrap ResourceManager::createPrivateDeviceBuffer(
    uint32_t count, uint32_t stride, VkBufferUsageFlags usage)
{
    BufferHardwareWrap buffer{};
    buffer.device = device;
    buffer.resourceManager = this;
    buffer.elementCount = count;
    buffer.elementSize = stride;
    buffer.bufferUsage = usage;
    buffer.privateAllocation = true;
    if (!count || !stride) return buffer;

    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = bufferAllocationSize(VkDeviceSize(count) * stride, usage);
    info.usage = usage;
    setQueueFamilies(info, queueFamilies);
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    createNonExportableBuffer(info, allocation, buffer);
    return buffer;
}

ResourceManager::BufferHardwareWrap ResourceManager::createBuffer(uint32_t elementCount,
                                                                  uint32_t elementSize,
                                                                  VkBufferUsageFlags usage,
                                                                  bool hostVisibleMapped,
                                                                  bool useDedicated,
                                                                  bool privateUpload)
{
    BufferHardwareWrap resultBuffer{};
    resultBuffer.device = device;
    resultBuffer.resourceManager = this;
    resultBuffer.elementCount = elementCount;
    resultBuffer.elementSize = elementSize;
    resultBuffer.bufferUsage = usage;

    const uint64_t totalSize = static_cast<uint64_t>(elementCount) * elementSize;
    if (totalSize == 0)
    {
        return resultBuffer;
    }

#if _WIN32 || _WIN64
    constexpr VkExternalMemoryHandleTypeFlagsKHR EXTERNAL_MEMORY_HANDLE_TYPE = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
#elif __linux__
    constexpr VkExternalMemoryHandleTypeFlagsKHR EXTERNAL_MEMORY_HANDLE_TYPE = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
#elif __APPLE__
    constexpr VkExternalMemoryHandleTypeFlagsKHR EXTERNAL_MEMORY_HANDLE_TYPE = 0;
#endif

    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = bufferAllocationSize(totalSize, usage);
    bufferInfo.usage = usage;

    setQueueFamilies(bufferInfo, queueFamilies);

    // 配置外部内存支持
    VkExternalMemoryBufferCreateInfo externalMemoryInfo{};
    externalMemoryInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO_KHR;
    externalMemoryInfo.handleTypes = EXTERNAL_MEMORY_HANDLE_TYPE;
    bufferInfo.pNext = &externalMemoryInfo;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = hostVisibleMapped ? VMA_MEMORY_USAGE_AUTO : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    if (hostVisibleMapped)
    {
        allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    }

    if (privateUpload)
    {
        // Exportable Win32 buffers can exclude the CPU-visible VRAM heap.
        // Let VMA suballocate the private upload within budget, including on UMA.
        auto privateInfo = bufferInfo;
        privateInfo.pNext = nullptr;
        auto mapped = allocInfo;
        mapped.flags |= VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
        if (vmaCreateBuffer(vmaAllocator, &privateInfo, &mapped, &resultBuffer.bufferHandle,
                            &resultBuffer.bufferAlloc, &resultBuffer.bufferAllocInfo) == VK_SUCCESS)
            return resultBuffer;
    }

    if (useDedicated)
    {
        // 强制使用专用内存
        createDedicatedBuffer(bufferInfo, allocInfo, resultBuffer);
    }
    else
    {
        // 查询外部缓冲区属性
        VkPhysicalDeviceExternalBufferInfo externalBufferInfo{};
        externalBufferInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
        externalBufferInfo.flags = bufferInfo.flags;
        externalBufferInfo.usage = bufferInfo.usage;
        externalBufferInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;

        VkExternalBufferProperties externalBufferProperties{};
        externalBufferProperties.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;

        vkGetPhysicalDeviceExternalBufferProperties(device->getPhysicalDevice(), &externalBufferInfo, &externalBufferProperties);

        const auto features = externalBufferProperties.externalMemoryProperties.externalMemoryFeatures;
        const bool exportable = (features & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0;
        const bool importable = (features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0;
        const bool dedicatedOnly = (features & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;

        if (!exportable || !importable)
        {
            // 回退到非导出缓冲区
            createNonExportableBuffer(bufferInfo, allocInfo, resultBuffer);
        }
        else if (dedicatedOnly || exportBufferPool == VK_NULL_HANDLE)
        {
            // 需要专用内存，或池不可用（AMD iGPU 等设备）
            createDedicatedBuffer(bufferInfo, allocInfo, resultBuffer);
        }
        else
        {
            // 使用内存池
            createPooledBuffer(bufferInfo, allocInfo, resultBuffer);
        }
    }

    return resultBuffer;
}

void ResourceManager::createDedicatedBuffer(const VkBufferCreateInfo &bufferInfo,
                                            const VmaAllocationCreateInfo &allocInfo,
                                            BufferHardwareWrap &resultBuffer)
{
#if _WIN32 || _WIN64
    constexpr VkExternalMemoryHandleTypeFlagsKHR EXTERNAL_MEMORY_HANDLE_TYPE = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
#elif __linux__
    constexpr VkExternalMemoryHandleTypeFlagsKHR EXTERNAL_MEMORY_HANDLE_TYPE = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
#elif __APPLE__
    constexpr VkExternalMemoryHandleTypeFlagsKHR EXTERNAL_MEMORY_HANDLE_TYPE = 0;
#endif

    VkExportMemoryAllocateInfo exportInfo{};
    exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    exportInfo.handleTypes = EXTERNAL_MEMORY_HANDLE_TYPE;

    VmaAllocationCreateInfo dedicatedAllocInfo = allocInfo;
    dedicatedAllocInfo.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;

    VkResult result = vmaCreateDedicatedBuffer(vmaAllocator,
                                               &bufferInfo,
                                               &dedicatedAllocInfo,
                                               &exportInfo,
                                               &resultBuffer.bufferHandle,
                                               &resultBuffer.bufferAlloc,
                                               &resultBuffer.bufferAllocInfo);

    if (result == VK_SUCCESS)
    {
        resultBuffer.exportBufferBytes = bufferInfo.size;
    }
    else
    {
        CFW_LOG_WARNING("[ResourceManager] Dedicated exportable buffer failed (result={}), "
                        "falling back to non-exportable buffer.",
                        static_cast<int>(result));

        VkBufferCreateInfo fallbackInfo = bufferInfo;
        fallbackInfo.pNext = nullptr;

        coronaHardwareCheck(vmaCreateBuffer(vmaAllocator,
                                            &fallbackInfo,
                                            &allocInfo,
                                            &resultBuffer.bufferHandle,
                                            &resultBuffer.bufferAlloc,
                                            &resultBuffer.bufferAllocInfo));
    }
}

void ResourceManager::createPooledBuffer(const VkBufferCreateInfo &bufferInfo,
                                         const VmaAllocationCreateInfo &allocInfo,
                                         BufferHardwareWrap &resultBuffer)
{
    VmaAllocationCreateInfo pooledAllocInfo = allocInfo;
    pooledAllocInfo.pool = exportBufferPool;

    coronaHardwareCheck(vmaCreateBuffer(vmaAllocator, &bufferInfo, &pooledAllocInfo, &resultBuffer.bufferHandle, &resultBuffer.bufferAlloc, &resultBuffer.bufferAllocInfo));
}

void ResourceManager::createNonExportableBuffer(const VkBufferCreateInfo &bufferInfo,
                                                const VmaAllocationCreateInfo &allocInfo,
                                                BufferHardwareWrap &resultBuffer)
{
    coronaHardwareCheck(vmaCreateBuffer(vmaAllocator, &bufferInfo, &allocInfo, &resultBuffer.bufferHandle, &resultBuffer.bufferAlloc, &resultBuffer.bufferAllocInfo));
}

void ResourceManager::destroyBuffer(BufferHardwareWrap &buffer, BufferRetirement retirement)
{
    if (buffer.bufferHandle == VK_NULL_HANDLE || vmaAllocator == VK_NULL_HANDLE) {
        retireDescriptorIndex(storageBufferBinding, buffer.bindlessIndex);
        return;
    }

    RetireQueue::Entry entry;
    entry.buffer = buffer.bufferHandle;
    entry.allocation = buffer.bufferAlloc;
    entry.hostImported = buffer.hostImportedManualBind;
    if (retirement == BufferRetirement::QueueTimelines && buffer.uploadCapacity &&
        buffer.privateAllocation && !entry.hostImported && !buffer.exportBufferBytes &&
        !buffer.externalSharing && buffer.bindlessIndex < 0 &&
        (buffer.bufferUsage == VK_BUFFER_USAGE_TRANSFER_SRC_BIT ||
         buffer.bufferUsage == RetireQueue::parameterUsage)) {
        entry.uploadCapacity = buffer.uploadCapacity;
        entry.parameters = buffer.bufferUsage == RetireQueue::parameterUsage;
        entry.uploadAddress = buffer.deviceAddress;
    }

    buffer.bufferHandle = VK_NULL_HANDLE;
    buffer.bufferAlloc = VK_NULL_HANDLE;
    buffer.elementCount = 0;
    buffer.hostImportedManualBind = false;
    retireDescriptorIndex(storageBufferBinding, buffer.bindlessIndex);

    if (retireQueue_ && retireQueue_->deviceLost) return;
    if (retirement == BufferRetirement::QueueTimelines && retireQueue_ && device &&
        device->getLogicalDevice() != VK_NULL_HANDLE) {
        // Pending and replayable commands hold the last owner. Its release
        // alone is not a fence (e.g. executor teardown after a failed wait).
        captureQueueTimelines(entry.semaphores, entry.values, entry.uploadCapacity != 0);
        if (entry.uploadCapacity && entry.semaphores.empty() &&
            retireQueue_->cacheUpload(entry, buffer.bufferAllocInfo)) return;
    }
    if (entry.semaphores.empty()) {
        if (retireQueue_ && retireQueue_->deviceLost) return;
        if (entry.hostImported) {
            vkDestroyBuffer(device->getLogicalDevice(), entry.buffer, nullptr);
            vmaFreeMemory(vmaAllocator, entry.allocation);
        } else {
            vmaDestroyBuffer(vmaAllocator, entry.buffer, entry.allocation);
        }
        return;
    }
    std::lock_guard lock(retireQueue_->mutex);
    retireQueue_->entries.push_back(std::move(entry));
}

void ResourceManager::captureQueueTimelines(std::vector<VkSemaphore> &semaphores,
                                             std::vector<uint64_t> &values, bool skipCompleted)
{
    if (device == nullptr) return;
    const auto add = [&](const std::vector<DeviceManager::QueueUtils> &queues) {
        for (const auto &queue : queues) {
            if (queue.timelineSemaphore != VK_NULL_HANDLE && queue.timelineValue) {
                const uint64_t value = queue.timelineValue->load(std::memory_order_acquire);
                if (value > 0 && !(skipCompleted && queue.hasCompleted(value))) {
                    semaphores.push_back(queue.timelineSemaphore);
                    values.push_back(value);
                }
            }
        }
    };
    add(device->graphicsQueues);
    add(device->computeQueues);
    add(device->transferQueues);
}

void ResourceManager::reclaimRetiredResources(bool force)
{
    if (!retireQueue_) return;
    std::vector<RetireQueue::Entry> ready;
    {
        std::lock_guard lock(retireQueue_->mutex);
        auto &entries = retireQueue_->entries;
        if (entries.empty()) return;
        bool lost = retireQueue_->deviceLost.load(std::memory_order_relaxed);
        // Retirement snapshots often cover the same queue values. A stale
        // observation can only defer reclamation until the next sweep.
        std::unordered_map<VkSemaphore, uint64_t> observed;
        auto pending = entries.begin();
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            bool done = force || lost;
            if (!done) {
                done = true;
                for (std::size_t index = 0; index < it->semaphores.size(); ++index) {
                    const auto semaphore = it->semaphores[index];
                    auto [value, first] = observed.try_emplace(semaphore, 0);
                    if (first) {
                        uint64_t completed = 0;
                        const VkResult result = vkGetSemaphoreCounterValue(
                            device->getLogicalDevice(), semaphore, &completed);
                        if (result == VK_ERROR_DEVICE_LOST) {
                            lost = true;
                            retireQueue_->deviceLost = true;
                            break;
                        }
                        if (result == VK_SUCCESS) value->second = completed;
                    }
                    if (value->second < it->values[index]) {
                        done = false;
                        break;
                    }
                }
            }
            if (done) {
                ready.push_back(std::move(*it));
            } else {
                if (pending != it) *pending = std::move(*it);
                ++pending;
            }
        }
        entries.erase(pending, entries.end());
    }
    const bool lost = retireQueue_->deviceLost.load(std::memory_order_relaxed);
    for (auto &entry : ready) {
        if (lost) {
            // Vulkan/VMA calls on a lost device can fault: leak the GPU side.
            // Disarm the shared owner before its last reference is released.
            if (entry.image) entry.image->image = VK_NULL_HANDLE;
            continue;
        }
        if (entry.buffer != VK_NULL_HANDLE) {
            if (!force && entry.uploadCapacity) {
                VmaAllocationInfo info{};
                vmaGetAllocationInfo(vmaAllocator, entry.allocation, &info);
                if (retireQueue_->cacheUpload(entry, info)) continue;
            }
            if (entry.hostImported) {
                vkDestroyBuffer(device->getLogicalDevice(), entry.buffer, nullptr);
                vmaFreeMemory(vmaAllocator, entry.allocation);
            } else {
                vmaDestroyBuffer(vmaAllocator, entry.buffer, entry.allocation);
            }
            continue;
        }
        entry.image.reset();
    }
}

ResourceManager::ExternalMemoryHandle ResourceManager::exportBufferMemory(
    BufferHardwareWrap& sourceBuffer, HardwareBuffer::VulkanImportInfo* info)
{
    // 验证源缓冲区有效性
    if (sourceBuffer.bufferHandle == VK_NULL_HANDLE || sourceBuffer.bufferAlloc == VK_NULL_HANDLE)
    {
        throw std::runtime_error(
            "Cannot export memory from invalid buffer: "
            "buffer handle or allocation is null");
    }

    ExternalMemoryHandle memHandle{};

#if _WIN32 || _WIN64
    if (info && !sourceBuffer.exportBufferBytes)
        throw std::invalid_argument("Buffer metadata requires a dedicated exportable allocation");
    coronaHardwareCheck(vmaGetMemoryWin32Handle2(vmaAllocator,
                                                 sourceBuffer.bufferAlloc,
                                                 VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
                                                 nullptr,
                                                 &memHandle.handle));

    if (memHandle.handle == nullptr || memHandle.handle == INVALID_HANDLE_VALUE)
    {
        throw std::runtime_error(
            "Exported memory handle is invalid: "
            "received null or invalid handle from VMA");
    }
    if (sourceBuffer.exportBufferBytes) {
        sourceBuffer.externalSharing = queueFamilies.size() > 1 ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        if (info) {
            const auto& allocation = sourceBuffer.bufferAllocInfo;
            *info = {sourceBuffer.exportBufferBytes, allocation.size, allocation.memoryType,
                     sourceBuffer.bufferUsage, queueFamilies};
            std::ranges::copy(deviceIds.deviceUUID, info->deviceUUID.begin());
            std::ranges::copy(deviceIds.driverUUID, info->driverUUID.begin());
        }
    }
#else
    throw std::runtime_error("External buffer export is only implemented on Windows.");
#endif

    return memHandle;
}

ResourceManager::BufferHardwareWrap ResourceManager::importBufferMemory(const ExternalMemoryHandle &memHandle,
                                                                        uint32_t elementCount,
                                                                        uint32_t elementSize,
                                                                        uint64_t allocSize,
                                                                        VkBufferUsageFlags bufferUsage,
                                                                        const HardwareBuffer::VulkanImportInfo* imported)
{
#if _WIN32 || _WIN64
    if (memHandle.handle == nullptr || memHandle.handle == INVALID_HANDLE_VALUE)
    {
        throw std::runtime_error("Cannot import buffer with invalid memory handle!");
    }

    constexpr VkExternalMemoryHandleTypeFlagBits EXTERNAL_MEMORY_HANDLE_TYPE =
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;

    BufferHardwareWrap importedBuffer{};
    importedBuffer.device = device;
    importedBuffer.resourceManager = this;
    importedBuffer.bufferUsage = bufferUsage;
    importedBuffer.elementCount = elementCount;
    importedBuffer.elementSize = elementSize;

    // allocSize 必须等于外部内存导出时的对齐分配大小
    if (allocSize == 0)
    {
        throw std::runtime_error("Import failed: allocSize == 0.");
    }
    const uint64_t logicalSize = static_cast<uint64_t>(elementCount) * elementSize;
    if (logicalSize > allocSize)
    {
        // 逻辑数据大小不应超过物理分配大小
        throw std::runtime_error("Import failed: logical data size exceeds external allocation size.");
    }

    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = imported ? imported->bufferBytes : allocSize;
    bufferInfo.usage = bufferUsage;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (imported) {
        if (!std::ranges::equal(imported->deviceUUID, deviceIds.deviceUUID) ||
            !std::ranges::equal(imported->driverUUID, deviceIds.driverUUID))
            throw std::invalid_argument("External buffer GPU or driver UUID mismatch");
        if (!logicalSize || logicalSize > bufferInfo.size || bufferInfo.size > allocSize || !bufferUsage ||
            imported->memoryTypeIndex >= 32 || imported->queueFamilies.size() > device->getQueueFamilyNumber())
            throw std::invalid_argument("Invalid external Vulkan buffer metadata");
        const auto families = imported->queueFamilies;
        for (size_t i = 0; i < families.size(); ++i) {
            if (families[i] >= device->getQueueFamilyNumber() ||
                std::ranges::find(families.first(i), families[i]) != families.first(i).end())
                throw std::invalid_argument("Invalid external buffer queue family");
        }
        setQueueFamilies(bufferInfo, families);
        importedBuffer.externalSharing = bufferInfo.sharingMode;
    }
    bufferInfo.pNext = nullptr;

    VkExternalMemoryBufferCreateInfo externalMemoryInfo{};
    externalMemoryInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
    externalMemoryInfo.handleTypes = EXTERNAL_MEMORY_HANDLE_TYPE;
    externalMemoryInfo.pNext = nullptr;
    bufferInfo.pNext = &externalMemoryInfo;

    if (imported) {
        VkDeviceBufferMemoryRequirements request{VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS};
        request.pCreateInfo = &bufferInfo;
        VkMemoryRequirements2 required{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        vkGetDeviceBufferMemoryRequirements(device->getLogicalDevice(), &request, &required);
        if (required.memoryRequirements.size != allocSize ||
            !(required.memoryRequirements.memoryTypeBits & (1u << imported->memoryTypeIndex)))
            throw std::invalid_argument("External allocation size or memory type does not match the buffer");
    }

    // 查询外部缓冲区特性
    VkPhysicalDeviceExternalBufferInfo extBufInfo{};
    extBufInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
    extBufInfo.usage = bufferInfo.usage;
    extBufInfo.handleType = EXTERNAL_MEMORY_HANDLE_TYPE;

    VkExternalBufferProperties extProps{};
    extProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
    vkGetPhysicalDeviceExternalBufferProperties(device->getPhysicalDevice(), &extBufInfo, &extProps);

    auto feats = extProps.externalMemoryProperties.externalMemoryFeatures;
    const bool importable = (feats & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0;
    const bool dedicatedOnly = (feats & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;

    if (!importable)
    {
        throw std::runtime_error("Import failed: buffer not importable (features=" + std::to_string(feats) + ").");
    }

    VkImportMemoryWin32HandleInfoKHR importInfo{};
    importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
    importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    importInfo.handle = memHandle.handle;
    importInfo.name = nullptr;

    // 使用专用 + 设备本地，不再请求映射
    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    allocInfo.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT; // dedicated
    if (imported) allocInfo.memoryTypeBits = 1u << imported->memoryTypeIndex;
    // 不添加 MAPPED / HOST flags，避免要求 Host 可见
    // 如果 extProps 表示需要 dedicatedOnly，则本路径满足

    coronaHardwareCheck(
        vmaCreateDedicatedBuffer(vmaAllocator,
                                 &bufferInfo,
                                 &allocInfo,
                                 &importInfo,
                                 &importedBuffer.bufferHandle,
                                 &importedBuffer.bufferAlloc,
                                 &importedBuffer.bufferAllocInfo));

    CFW_LOG_DEBUG(
        "[Import] External buffer memory imported. "
        "logicalSize={} allocSize={} dedicatedOnly={} feats=0x{:X}",
        logicalSize,
        allocSize,
        dedicatedOnly,
        feats);

    return importedBuffer;
#else
    throw std::runtime_error("External buffer import is only implemented on Windows.");
#endif
}

ResourceManager::BufferHardwareWrap ResourceManager::importHostBuffer(void *hostPtr, uint64_t size)
{
    if (hostPtr == nullptr)
    {
        throw std::invalid_argument("Cannot import host buffer: host pointer is null");
    }

    if (size == 0)
    {
        throw std::invalid_argument("Cannot import host buffer: size is zero");
    }

    BufferHardwareWrap bufferWrap{};
    bufferWrap.device = device;
    bufferWrap.resourceManager = this;
    bufferWrap.elementCount = static_cast<uint32_t>(size);
    bufferWrap.elementSize = 1;
    bufferWrap.bufferUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                             VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

    VkMemoryHostPointerPropertiesEXT hostPointerProps{};
    hostPointerProps.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;

    VkResult result = vkGetMemoryHostPointerPropertiesEXT(device->getLogicalDevice(),
                                                          VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                          hostPtr,
                                                          &hostPointerProps);

    if (result != VK_SUCCESS)
    {
        throw std::runtime_error("Failed to query host pointer properties: " + std::to_string(result) + ". The host pointer may not be compatible with this device.");
    }

    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = size;
    bufferInfo.usage = bufferWrap.bufferUsage;

    // Host-pointer import requires matching external handle type on the buffer.
    VkExternalMemoryBufferCreateInfo externalMemoryInfo{};
    externalMemoryInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
    externalMemoryInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    externalMemoryInfo.pNext = nullptr;
    bufferInfo.pNext = &externalMemoryInfo;

    setQueueFamilies(bufferInfo, queueFamilies);

    VkImportMemoryHostPointerInfoEXT importInfo{};
    importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
    importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    importInfo.pHostPointer = hostPtr;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_UNKNOWN;
    allocInfo.flags = 0;

    // 指定允许的内存类型（基于查询到的主机指针属性）
    allocInfo.requiredFlags = 0;
    allocInfo.preferredFlags = 0;
    allocInfo.memoryTypeBits = hostPointerProps.memoryTypeBits;

    coronaHardwareCheck(vkCreateBuffer(device->getLogicalDevice(), &bufferInfo, nullptr, &bufferWrap.bufferHandle));

    VkMemoryRequirements memReq{};
    vkGetBufferMemoryRequirements(device->getLogicalDevice(), bufferWrap.bufferHandle, &memReq);

    // 同时满足 host pointer 支持的类型和 buffer 的内存需求
    allocInfo.memoryTypeBits &= memReq.memoryTypeBits;
    if (allocInfo.memoryTypeBits == 0)
    {
        vkDestroyBuffer(device->getLogicalDevice(), bufferWrap.bufferHandle, nullptr);
        bufferWrap.bufferHandle = VK_NULL_HANDLE;
        throw std::runtime_error("Cannot import host buffer: no compatible memory type between host pointer and buffer requirements");
    }

    VkResult allocResult = vmaAllocateDedicatedMemory(vmaAllocator,
                                                      &memReq,
                                                      &allocInfo,
                                                      &importInfo,
                                                      &bufferWrap.bufferAlloc,
                                                      &bufferWrap.bufferAllocInfo);
    if (allocResult != VK_SUCCESS)
    {
        vkDestroyBuffer(device->getLogicalDevice(), bufferWrap.bufferHandle, nullptr);
        bufferWrap.bufferHandle = VK_NULL_HANDLE;
        coronaHardwareCheck(allocResult);
    }

    VkResult bindResult = vmaBindBufferMemory(vmaAllocator, bufferWrap.bufferAlloc, bufferWrap.bufferHandle);
    if (bindResult != VK_SUCCESS)
    {
        vmaFreeMemory(vmaAllocator, bufferWrap.bufferAlloc);
        bufferWrap.bufferAlloc = VK_NULL_HANDLE;
        vkDestroyBuffer(device->getLogicalDevice(), bufferWrap.bufferHandle, nullptr);
        bufferWrap.bufferHandle = VK_NULL_HANDLE;
        coronaHardwareCheck(bindResult);
    }

    bufferWrap.hostImportedManualBind = true;

    bufferWrap.bufferAllocInfo.size = size;
    return bufferWrap;
}

uint32_t ResourceManager::allocateDescriptorIndex(uint32_t binding)
{
    reclaimDescriptorIndices();
    auto &table = bindlessDescriptors[binding];
    using Slot = BindlessDescriptorSet::Slot;
    while (!table.freeIndices.empty())
    {
        const uint32_t index = table.freeIndices.back();
        table.freeIndices.pop_back();
        if (table.slots[index] == Slot::Free)
        {
            table.slots[index] = Slot::Automatic;
            return index;
        }
    }
    // Allocate from the high end; legacy explicit bindings normally use low slots.
    // The state check also handles fixed bindings reserved before reaching a slot.
    while (table.nextIndex > 0)
    {
        const uint32_t index = --table.nextIndex;
        if (table.slots[index] == Slot::Free)
        {
            table.slots[index] = Slot::Automatic;
            return index;
        }
    }
    throw std::runtime_error("Legacy bindless descriptor table exhausted (binding " + std::to_string(binding) + ")");
}

void ResourceManager::reserveDescriptorIndex(uint32_t binding, uint32_t index, int32_t automaticIndex)
{
    auto &table = bindlessDescriptors[binding];
    if (index >= table.capacity)
        throw std::out_of_range("Legacy descriptor index exceeds table capacity");
    using Slot = BindlessDescriptorSet::Slot;
    auto &slot = table.slots[index];
    if (automaticIndex >= 0 && index == static_cast<uint32_t>(automaticIndex) && slot == Slot::Automatic)
        return;
    if (slot == Slot::Automatic || slot == Slot::Retired)
        throw std::runtime_error("Legacy fixed descriptor binding conflicts with an automatic descriptor");
    slot = Slot::Fixed;
}

void ResourceManager::retireDescriptorIndex(uint32_t binding, int32_t &index)
{
    if (index < 0) return;
    std::lock_guard lock(retireQueue_->descriptorMutex);
    auto &table = bindlessDescriptors[binding];
    const uint32_t retired = static_cast<uint32_t>(std::exchange(index, -1));
    table.slots[retired] = BindlessDescriptorSet::Slot::Retired;
    table.retiredIndices.push_back(retired);
    // Shared image allocations can outlive a subview. Its descriptor must not be
    // overwritten while a submitted shader can still address it.
    auto capture = [this](const auto &queues) {
        for (const auto &queue : queues)
        {
            if (!queue.timelineValue) continue;
            for (auto &wait : descriptorWaits)
                if (wait.semaphore == queue.timelineSemaphore)
                    wait.value = std::max(wait.value, queue.timelineValue->load(std::memory_order_acquire));
        }
    };
    capture(device->graphicsQueues);
    capture(device->computeQueues);
    capture(device->transferQueues);
}

void ResourceManager::reclaimDescriptorIndices()
{
    bool pending = false;
    for (const auto &table : bindlessDescriptors)
        pending |= !table.retiredIndices.empty();
    if (!pending) return;
    for (const auto &wait : descriptorWaits)
    {
        if (!wait.value) continue;
        uint64_t completed = 0;
        coronaHardwareCheck(vkGetSemaphoreCounterValue(device->getLogicalDevice(), wait.semaphore, &completed));
        if (completed < wait.value) return;
    }
    for (auto &table : bindlessDescriptors)
    {
        for (uint32_t index : table.retiredIndices)
        {
            table.slots[index] = BindlessDescriptorSet::Slot::Free;
            table.freeIndices.push_back(index);
        }
        table.retiredIndices.clear();
    }
    for (auto &wait : descriptorWaits) wait.value = 0;
}

int32_t ResourceManager::storeDescriptor(ImageHardwareWrap &image)
{
    std::lock_guard lock(retireQueue_->descriptorMutex);
    if (image.bindlessIndex >= 0) return image.bindlessIndex;
    const uint32_t binding = (image.imageUsage & VK_IMAGE_USAGE_STORAGE_BIT) ? storageImageBinding : textureBinding;
    image.bindlessIndex = static_cast<int32_t>(allocateDescriptorIndex(binding));
    if (!storeDescriptorAt(image, static_cast<uint32_t>(image.bindlessIndex)))
        throw std::runtime_error("Cannot store image descriptor without an initialized device");

    return image.bindlessIndex;
}

int32_t ResourceManager::storeDescriptor(BufferHardwareWrap &buffer)
{
    std::lock_guard lock(retireQueue_->descriptorMutex);
    if (buffer.bindlessIndex >= 0) return buffer.bindlessIndex;
    if (!(buffer.bufferUsage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))
        throw std::invalid_argument("A storage buffer descriptor requires storage buffer usage");
    buffer.bindlessIndex = static_cast<int32_t>(allocateDescriptorIndex(storageBufferBinding));
    if (!storeDescriptorAt(buffer, static_cast<uint32_t>(buffer.bindlessIndex)))
        throw std::runtime_error("Cannot store buffer descriptor without an initialized device");

    return buffer.bindlessIndex;
}

int32_t ResourceManager::storeSampledDescriptor(ImageHardwareWrap& image)
{
    if (!(image.imageUsage & VK_IMAGE_USAGE_SAMPLED_BIT)) throw std::invalid_argument("Image is not sampleable");
    if (!(image.imageUsage & VK_IMAGE_USAGE_STORAGE_BIT)) return storeDescriptor(image);
    std::lock_guard lock(retireQueue_->descriptorMutex);
    if (image.sampledIndex >= 0) return image.sampledIndex;
    image.sampledIndex = static_cast<int32_t>(allocateDescriptorIndex(textureBinding));
    if (!storeDescriptorAt(image, static_cast<uint32_t>(image.sampledIndex), true))
        throw std::runtime_error("Could not store sampled image descriptor");
    return image.sampledIndex;
}

bool ResourceManager::storeDescriptorAt(ImageHardwareWrap &image, uint32_t descriptorIndex, bool sampled)
{
    if (!device || device->getLogicalDevice() == VK_NULL_HANDLE)
    {
        return false;
    }

    std::lock_guard lock(retireQueue_->descriptorMutex);
    VkDescriptorType descriptorType = !sampled && (image.imageUsage & VK_IMAGE_USAGE_STORAGE_BIT)
                                          ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                          : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;

    const uint32_t binding = descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? storageImageBinding : textureBinding;
    reserveDescriptorIndex(binding, descriptorIndex, sampled ? image.sampledIndex : image.bindlessIndex);

    VkDescriptorImageInfo imageInfo{};
    imageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    imageInfo.imageView = image.imageView;
    imageInfo.sampler = image.mirroredRepeat ? (image.linearFiltering ? mirroredLinearSampler : mirroredSampler)
                                             : (image.linearFiltering ? linearSampler : textureSampler);

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.descriptorType = descriptorType;
    write.descriptorCount = 1;
    write.dstArrayElement = descriptorIndex;
    write.pImageInfo = &imageInfo;

    if (descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
    {
        write.dstSet = bindlessDescriptors[textureBinding].descriptorSet;
        write.dstBinding = RuntimeShaderLayout::tableBinding;
    }
    else
    {
        write.dstSet = bindlessDescriptors[storageImageBinding].descriptorSet;
        write.dstBinding = RuntimeShaderLayout::tableBinding;
    }

    vkUpdateDescriptorSets(device->getLogicalDevice(), 1, &write, 0, nullptr);
    return true;
}

bool ResourceManager::storeDescriptorAt(BufferHardwareWrap &buffer, uint32_t descriptorIndex)
{
    if (!device || device->getLogicalDevice() == VK_NULL_HANDLE)
    {
        return false;
    }

    std::lock_guard lock(retireQueue_->descriptorMutex);
    reserveDescriptorIndex(storageBufferBinding, descriptorIndex, buffer.bindlessIndex);

    VkDescriptorBufferInfo bufferInfo{};
    bufferInfo.buffer = buffer.bufferHandle;
    bufferInfo.offset = 0;
    bufferInfo.range = VK_WHOLE_SIZE;

    VkWriteDescriptorSet writes{};
    writes.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes.descriptorCount = 1;
    writes.pBufferInfo = &bufferInfo;
    writes.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes.dstArrayElement = descriptorIndex;
    writes.dstSet = bindlessDescriptors[storageBufferBinding].descriptorSet;
    writes.dstBinding = RuntimeShaderLayout::tableBinding;

    vkUpdateDescriptorSets(device->getLogicalDevice(), 1, &writes, 0, nullptr);
    return true;
}

ResourceManager &ResourceManager::copyBuffer(VkCommandBuffer &commandBuffer,
                                             BufferHardwareWrap &srcBuffer,
                                             BufferHardwareWrap &dstBuffer)
{
    if (srcBuffer.bufferAllocInfo.size == dstBuffer.bufferAllocInfo.size)
    {
        VkBufferCopy copyRegion{};
        copyRegion.size = srcBuffer.bufferAllocInfo.size;
        vkCmdCopyBuffer(commandBuffer, srcBuffer.bufferHandle, dstBuffer.bufferHandle, 1, &copyRegion);
    }

    return *this;
}

// ResourceManager& ResourceManager::copyBufferToImage(VkCommandBuffer& commandBuffer,
//                                                     BufferHardwareWrap& buffer,
//                                                     ImageHardwareWrap& image,
//                                                     uint32_t mipLevel) {
//     if (mipLevel >= image.mipLevels) {
//         return *this;  // Invalid mip level
//     }
//
//     // 计算指定 mip level 的尺寸
//     uint32_t mipWidth = std::max(1u, image.imageSize.x >> mipLevel);
//     uint32_t mipHeight = std::max(1u, image.imageSize.y >> mipLevel);
//
//     VkBufferImageCopy region{};
//     region.bufferOffset = 0;
//     region.bufferRowLength = 0;
//     region.bufferImageHeight = 0;
//     region.imageSubresource.aspectMask = image.aspectMask;
//     region.imageSubresource.mipLevel = mipLevel; // 指定 mip level
//     region.imageSubresource.baseArrayLayer = 0;
//     region.imageSubresource.layerCount = image.arrayLayers;
//     region.imageOffset = {0, 0, 0};
//     region.imageExtent = {mipWidth, mipHeight, 1};
//
//     vkCmdCopyBufferToImage(commandBuffer,
//                            buffer.bufferHandle,
//                            image.imageHandle,
//                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
//                            1,
//                            &region);
//
//     return *this;
// }

ResourceManager &ResourceManager::copyBufferToImage(VkCommandBuffer &commandBuffer,
                                                    BufferHardwareWrap &buffer,
                                                    ImageHardwareWrap &image,
                                                    uint32_t mipLevel,
                                                    uint32_t layerCount)
{
    if (mipLevel >= image.mipLevels)
    {
        return *this; // Invalid mip level
    }

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = image.aspectMask;
    region.imageSubresource.mipLevel = image.baseMipLevel + mipLevel;
    region.imageSubresource.baseArrayLayer = image.baseArrayLayer;
    region.imageSubresource.layerCount = layerCount;
    region.imageOffset = {0, 0, 0};
    region.imageExtent = image.extent(mipLevel);

    vkCmdCopyBufferToImage(commandBuffer,
                           buffer.bufferHandle,
                           image.imageHandle,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1,
                           &region);

    return *this;
}

ResourceManager &ResourceManager::copyImageToBuffer(VkCommandBuffer &commandBuffer,
                                                    ImageHardwareWrap &image,
                                                    BufferHardwareWrap &buffer)
{
    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = image.aspectMask;
    region.imageSubresource.mipLevel = image.baseMipLevel;
    region.imageSubresource.baseArrayLayer = image.baseArrayLayer;
    region.imageSubresource.layerCount = image.arrayLayers;
    region.imageOffset = {0, 0, 0};
    region.imageExtent = image.extent();

    vkCmdCopyImageToBuffer(commandBuffer,
                           image.imageHandle,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           buffer.bufferHandle,
                           1,
                           &region);

    return *this;
}

void ResourceManager::copyBufferToHost(BufferHardwareWrap &buffer, void *cpuData, uint64_t size)
{
    if (buffer.bufferAllocInfo.pMappedData != nullptr)
    {
        coronaHardwareCheck(vmaInvalidateAllocation(vmaAllocator, buffer.bufferAlloc, 0, size));
        std::memcpy(cpuData, buffer.bufferAllocInfo.pMappedData, size);
    }
}

// Todo: 有待优化
void ResourceManager::transitionImageLayout(VkCommandBuffer& commandBuffer,
    ImageHardwareWrap& image, VkImageLayout newLayout,
    VkPipelineStageFlags2 dstStageMask, VkAccessFlags2 dstAccessMask)
{
    std::vector<VkImageMemoryBarrier2> barriers;
    const auto range = imageViewRange(image);
    for (uint32_t layer = range.baseArrayLayer; layer < range.baseArrayLayer + range.layerCount; ++layer)
        for (uint32_t mip = range.baseMipLevel; mip < range.baseMipLevel + range.levelCount; ++mip)
        {
            VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            barrier.dstStageMask = dstStageMask;
            barrier.dstAccessMask = dstAccessMask;
            barrier.oldLayout = imageSubresourceLayout(image, mip, layer);
            if (barrier.oldLayout == newLayout) continue;
            barrier.newLayout = newLayout;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = image.imageHandle;
            barrier.subresourceRange = {range.aspectMask, mip, 1, layer, 1};
            barriers.push_back(barrier);
        }
    setImageSubresourceLayout(image, range, newLayout);
    if (barriers.empty()) return;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.imageMemoryBarrierCount = static_cast<uint32_t>(barriers.size());
    dependency.pImageMemoryBarriers = barriers.data();
    vkCmdPipelineBarrier2(commandBuffer, &dependency);
}

VkShaderModule ResourceManager::createShaderModule(const std::vector<uint32_t> &code)
{
    VkShaderModuleCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    createInfo.codeSize = code.size() * sizeof(uint32_t);
    createInfo.pCode = code.data();

    VkShaderModule shaderModule;
    coronaHardwareCheck(vkCreateShaderModule(device->getLogicalDevice(), &createInfo, nullptr, &shaderModule));

    return shaderModule;
}

void ResourceManager::writeMapped(BufferHardwareWrap& buffer, const void* data, size_t bytes)
{
    std::memcpy(buffer.bufferAllocInfo.pMappedData, data, bytes);
    flushMapped(buffer, bytes);
}

void ResourceManager::flushMapped(BufferHardwareWrap& buffer, size_t bytes)
{
    if (buffer.bufferAlloc) coronaHardwareCheck(vmaFlushAllocation(vmaAllocator, buffer.bufferAlloc, 0, bytes));
}
