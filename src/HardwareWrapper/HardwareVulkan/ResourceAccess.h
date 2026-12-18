#pragma once

#include "ResourceManager.h"
#include <map>
#include <optional>
#include <tuple>

// Whole-buffer tracking is deliberately conservative. Images are tracked by
// allocation, aspect, mip and layer, so different wrappers cannot hide aliases.
struct ResolvedResourceUse
{
    VkBuffer buffer{};
    ResourceManager::ImageHardwareWrap* image{};
    VkImageSubresourceRange range{};
    VkPipelineStageFlags2 stages{};
    VkAccessFlags2 access{};
    VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
    bool hostMapped{};
};

struct ResourceAccessList
{
    std::vector<ResolvedResourceUse> uses;
    void clear();
    bool hasImages() const { return imageCount != 0; }
    size_t bufferCount() const { return uses.size() - imageCount; }
    bool singleImageUse(const ResolvedResourceUse& use) const;
    void buffer(ResourceManager::BufferHardwareWrap& value, VkPipelineStageFlags2 stages, VkAccessFlags2 access);
    void image(ResourceManager::ImageHardwareWrap& value, VkPipelineStageFlags2 stages, VkAccessFlags2 access,
               VkImageLayout layout, VkImageSubresourceRange range);
private:
    // Index into uses, plus one so zero marks an empty slot. No deletions
    // within a command. Both arrays retain their capacity across commands.
    std::vector<size_t> slots;
    size_t imageCount{};
    size_t bucket(const ResolvedResourceUse& use) const;
    void add(const ResolvedResourceUse& use);
};

struct ResourceBarriers
{
    std::vector<VkMemoryBarrier2> memoryBarriers;
    std::vector<VkBufferMemoryBarrier2> bufferBarriers;
    std::vector<VkImageMemoryBarrier2> imageBarriers;
    void coalesceMemoryBarriers();
    void clear()
    {
        memoryBarriers.clear();
        bufferBarriers.clear();
        imageBarriers.clear();
    }
};

class ResourceBarrierPlanner
{
public:
    void plan(const ResourceAccessList& accesses, ResourceBarriers& result, bool finalCommand);
    void recordHostReadBarrier(VkCommandBuffer commandBuffer) const;

private:
    struct AccessState
    {
        VkPipelineStageFlags2 writerStages{}, readerStages{}, visibleReadStages{};
        VkAccessFlags2 writerAccess{}, readerAccess{};
    };
    // A submission only adds keys. Keep histories contiguous instead of
    // allocating and freeing one hash node per bindless buffer every frame.
    struct BufferHistory {
        VkBuffer handle;
        AccessState state;
    };
    std::vector<BufferHistory> buffers;
    std::vector<size_t> bufferSlots; // Index plus one. Zero is an empty slot.
    void reserveBuffers(size_t count);
    AccessState& bufferState(VkBuffer handle);
    using ImageKey = std::tuple<VkImage, VkImageAspectFlags, uint32_t, uint32_t>;
    std::map<ImageKey, AccessState> images;
    // Initial reads of a multi-mip/layer texture apply until a subresource gets its own history.
    struct InitialImageRead {
        VkImageSubresourceRange range;
        AccessState state;
    };
    std::optional<std::unordered_map<VkImage, InitialImageRead>> initialImageReads;
    VkPipelineStageFlags2 mappedWriteStages{};
    bool boundary{true};
    static bool dependency(AccessState& state, VkPipelineStageFlags2 stages, VkAccessFlags2 access,
                           VkPipelineStageFlags2& sourceStages, VkAccessFlags2& sourceAccess);
};

VkImageSubresourceRange imageViewRange(const ResourceManager::ImageHardwareWrap& image);
VkImageLayout imageSubresourceLayout(const ResourceManager::ImageHardwareWrap& image, uint32_t mip, uint32_t layer);
void setImageSubresourceLayout(ResourceManager::ImageHardwareWrap& image, const VkImageSubresourceRange& range, VkImageLayout layout);

// Recording may throw before queue submission; do not publish layouts for GPU
// commands that were never submitted.
struct ResourceLayoutJournal {
    bool committed{false};
    std::map<ResourceManager::ImageAllocation*, std::vector<VkImageLayout>> allocations;
    std::map<ResourceManager::ImageHardwareWrap*, VkImageLayout> wrappers;
    void capture(const ResourceAccessList& accesses);
    ~ResourceLayoutJournal();
};
