#include "ResourceAccess.h"
#include <algorithm>
#include <bit>
#include <cstddef>
#include <memory_resource>

namespace {
constexpr size_t memoryBarrierThreshold = 16;

// Vulkan handles may share many low bits due to alignment.
size_t handleBucket(uint64_t bits, size_t mask)
{
    bits = (bits ^ (bits >> 32)) * 0x9e3779b97f4a7c15ULL;
    return size_t(bits ^ (bits >> 32)) & mask;
}

// GENERAL is valid for both color output and shader access. An overlapping
// attachment and another concrete role still require feedback-loop support.
bool incompatibleImageUses(VkImageLayout a, VkAccessFlags2 accessA, VkImageLayout b, VkAccessFlags2 accessB)
{
    constexpr auto colorAccess = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    return a != b || bool(accessA & colorAccess) != bool(accessB & colorAccess);
}

constexpr VkAccessFlags2 writes = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
    VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_HOST_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
}

VkImageSubresourceRange imageViewRange(const ResourceManager::ImageHardwareWrap& image)
{
    return {image.aspectMask, image.baseMipLevel, image.mipLevels, image.baseArrayLayer, image.arrayLayers};
}

VkImageLayout imageSubresourceLayout(const ResourceManager::ImageHardwareWrap& image, uint32_t mip, uint32_t layer)
{
    if (image.allocationOwner && !image.allocationOwner->layouts.empty())
        return image.allocationOwner->layouts.at(size_t(layer) * image.allocationOwner->mipLevels + mip);
    return image.imageLayout;
}

void setImageSubresourceLayout(ResourceManager::ImageHardwareWrap& image, const VkImageSubresourceRange& range, VkImageLayout layout)
{
    image.imageLayout = layout; // Copy and display commands read the view's current layout.
    if (!image.allocationOwner || image.allocationOwner->layouts.empty()) return;
    for (uint32_t layer = range.baseArrayLayer; layer < range.baseArrayLayer + range.layerCount; ++layer)
        for (uint32_t mip = range.baseMipLevel; mip < range.baseMipLevel + range.levelCount; ++mip)
            image.allocationOwner->layouts.at(size_t(layer) * image.allocationOwner->mipLevels + mip) = layout;
}

void ResourceAccessList::clear()
{
    uses.clear();
    slots.clear();
    imageCount = 0;
}

size_t ResourceAccessList::bucket(const ResolvedResourceUse& use) const
{
    // Views of one image must probe from the same bucket, even when they
    // cover different ranges. Mix aligned handles before masking low bits.
    return handleBucket(use.image ? uint64_t(use.image->imageHandle) : uint64_t(use.buffer), slots.size() - 1);
}

void ResourceAccessList::add(const ResolvedResourceUse& use)
{
    const auto merge = [&](ResolvedResourceUse& previous) {
        if (use.image) {
            if (!previous.image || previous.image->imageHandle != use.image->imageHandle) return false;
            const auto& a = previous.range;
            const auto& b = use.range;
            if (a.aspectMask != b.aspectMask || a.baseMipLevel != b.baseMipLevel || a.levelCount != b.levelCount ||
                a.baseArrayLayer != b.baseArrayLayer || a.layerCount != b.layerCount) return false;
            if (incompatibleImageUses(previous.layout, previous.access, use.layout, use.access))
                throw std::invalid_argument("An invocation uses one image range with incompatible layouts");
        } else if (previous.image || previous.buffer != use.buffer) return false;
        previous.stages |= use.stages;
        previous.access |= use.access;
        previous.hostMapped |= use.hostMapped;
        return true;
    };

    size_t slot = 0;
    if (uses.size() < 8) {
        for (auto& previous : uses) if (merge(previous)) return;
    } else {
        if (uses.size() >= slots.size() / 2) {
            // BindingSnapshot reserves the expected table size before the
            // first insert. Unknown sizes (e.g. scene children) grow as needed.
            slots.clear();
            slots.resize(std::bit_ceil(2 * std::max(uses.capacity(), uses.size() + 1)));
            for (size_t i = 0; i < uses.size(); ++i) {
                size_t pos = bucket(uses[i]);
                while (slots[pos]) pos = (pos + 1) & (slots.size() - 1);
                slots[pos] = i + 1;
            }
        }
        slot = bucket(use);
        while (slots[slot]) {
            if (merge(uses[slots[slot] - 1])) return;
            slot = (slot + 1) & (slots.size() - 1);
        }
    }
    uses.push_back(use);
    if (!slots.empty()) slots[slot] = uses.size();
    if (use.image) ++imageCount;
}

bool ResourceAccessList::singleImageUse(const ResolvedResourceUse& use) const
{
    if (imageCount == 1) return true;
    const auto alias = [&](const auto& other) {
        return &other != &use && other.image && other.image->imageHandle == use.image->imageHandle;
    };
    if (slots.empty()) return std::none_of(uses.begin(), uses.end(), alias);
    for (size_t pos = bucket(use); slots[pos]; pos = (pos + 1) & (slots.size() - 1))
        if (alias(uses[slots[pos] - 1])) return false;
    return true;
}

void ResourceAccessList::buffer(ResourceManager::BufferHardwareWrap& value, VkPipelineStageFlags2 stages,
                                VkAccessFlags2 access)
{
    add({value.bufferHandle, nullptr, {}, stages, access, VK_IMAGE_LAYOUT_UNDEFINED,
         value.bufferAllocInfo.pMappedData != nullptr});
}

void ResourceAccessList::image(ResourceManager::ImageHardwareWrap& value, VkPipelineStageFlags2 stages,
                               VkAccessFlags2 access, VkImageLayout layout, VkImageSubresourceRange range)
{
    add({{}, &value, range, stages, access, layout});
}

void ResourceBarriers::coalesceMemoryBarriers()
{
    // Large bindless dispatches can produce hundreds of whole-buffer dependencies
    // at one command boundary. A global barrier covers their union, at the cost of
    // also synchronizing unrelated memory. Keep small batches resource-specific.
    if (memoryBarriers.size() + bufferBarriers.size() < memoryBarrierThreshold) return;

    VkMemoryBarrier2 merged{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    const auto include = [&](const auto& barrier) {
        merged.srcStageMask |= barrier.srcStageMask;
        merged.srcAccessMask |= barrier.srcAccessMask;
        merged.dstStageMask |= barrier.dstStageMask;
        merged.dstAccessMask |= barrier.dstAccessMask;
    };
    for (const auto& barrier : memoryBarriers) {
        if (barrier.pNext) return;
        include(barrier);
    }
    for (const auto& barrier : bufferBarriers) {
        if (barrier.pNext || barrier.srcQueueFamilyIndex != VK_QUEUE_FAMILY_IGNORED ||
            barrier.dstQueueFamilyIndex != VK_QUEUE_FAMILY_IGNORED ||
            barrier.offset != 0 || barrier.size != VK_WHOLE_SIZE) return;
        include(barrier);
    }
    memoryBarriers.assign(1, merged);
    bufferBarriers.clear();
}

void ResourceBarrierPlanner::recordHostReadBarrier(VkCommandBuffer commandBuffer) const
{
    if (!mappedWriteStages) return;
    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask = mappedWriteStages;
    barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(commandBuffer, &dependency);
}

bool ResourceBarrierPlanner::dependency(AccessState& state, VkPipelineStageFlags2 stages, VkAccessFlags2 access,
                                       VkPipelineStageFlags2& sourceStages, VkAccessFlags2& sourceAccess)
{
    if (access & writes)
    {
        sourceStages = state.writerStages | state.readerStages;
        sourceAccess = state.writerAccess | state.readerAccess;
        state = {stages, 0, 0, access, 0};
        return sourceStages != 0;
    }
    const bool visible = (state.visibleReadStages & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) ||
                         (stages & ~state.visibleReadStages) == 0;
    sourceStages = state.writerStages;
    sourceAccess = state.writerAccess;
    const bool needed = sourceStages && !visible;
    if (needed) state.visibleReadStages |= stages;
    state.readerStages |= stages;
    state.readerAccess |= access;
    return needed;
}

void ResourceBarrierPlanner::reserveBuffers(size_t count)
{
    if (count <= bufferSlots.size() / 2) return;
    const auto capacity = std::bit_ceil(std::max<size_t>(8, count));
    buffers.reserve(capacity);
    bufferSlots.assign(2 * capacity, 0);
    const auto mask = bufferSlots.size() - 1;
    for (size_t i = 0; i < buffers.size(); ++i) {
        auto pos = handleBucket(uint64_t(buffers[i].handle), mask);
        while (bufferSlots[pos]) pos = (pos + 1) & mask;
        bufferSlots[pos] = i + 1;
    }
}

ResourceBarrierPlanner::AccessState& ResourceBarrierPlanner::bufferState(VkBuffer handle)
{
    const auto mask = bufferSlots.size() - 1;
    auto pos = handleBucket(uint64_t(handle), mask);
    while (const auto index = bufferSlots[pos]) {
        auto& entry = buffers[index - 1];
        if (entry.handle == handle) return entry.state;
        pos = (pos + 1) & mask;
    }
    // Multiple commands can introduce disjoint sets. Grow on a miss only,
    // so repeated references to a full table don't force a rehash.
    if (buffers.size() == bufferSlots.size() / 2) {
        reserveBuffers(buffers.size() + 1);
        return bufferState(handle);
    }
    buffers.push_back({handle, {}});
    bufferSlots[pos] = buffers.size();
    return buffers.back().state;
}

void ResourceBarrierPlanner::plan(const ResourceAccessList& accesses, ResourceBarriers& result, bool finalCommand)
{
    result.clear();
    if (accesses.uses.empty()) return;
    // The first resource access also orders earlier submissions on this queue.
    const bool firstAccess = boundary;
    const bool isolated = firstAccess && finalCommand;
    if (!isolated) reserveBuffers(accesses.bufferCount());
    if (firstAccess)
    {
        VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        barrier.srcStageMask = barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.srcAccessMask = barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        if (finalCommand)
        {
            barrier.dstStageMask = 0;
            for (const auto& use : accesses.uses) barrier.dstStageMask |= use.stages;
        }
        result.memoryBarriers.push_back(barrier);
        boundary = false;
    }
    // Merge overlapping view aliases before querying history. A single command
    // cannot require two different layouts for the same image subresource.
    struct ImageUse {
        ResourceManager::ImageHardwareWrap* image;
        VkPipelineStageFlags2 stages;
        VkAccessFlags2 access;
        VkImageLayout layout;
    };
    // The per-command merge usually covers just a few attachments. Larger
    // sets spill to the heap and all nodes expire together after this plan.
    alignas(std::max_align_t) std::byte storage[1024];
    std::pmr::monotonic_buffer_resource scratch(storage, sizeof(storage), std::pmr::new_delete_resource());
    std::pmr::map<ImageKey, ImageUse> imageUses(&scratch);
    // Once a large bindless list has crossed the threshold, fold subsequent
    // whole-buffer dependencies into the global barrier as we encounter them.
    // Keep updating the per-buffer history for later commands.
    VkMemoryBarrier2* merged = nullptr;
    for (const auto& use : accesses.uses)
    {
        if (!use.image)
        {
            const auto stages = use.stages;
            const auto access = use.access;
            if (use.hostMapped && (access & writes)) mappedWriteStages |= stages;
            if (isolated) continue; // The boundary barrier covers all prior accesses.
            VkPipelineStageFlags2 sourceStages{};
            VkAccessFlags2 sourceAccess{};
            if (dependency(bufferState(use.buffer), stages, access, sourceStages, sourceAccess))
            {
                const auto acceleration = (access | sourceAccess) & (VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                                                                     VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
                const auto destination = access | ((acceleration || (access & writes)) ? 0 : VK_ACCESS_2_MEMORY_READ_BIT);
                if (merged) {
                    merged->srcStageMask |= sourceStages;
                    merged->srcAccessMask |= sourceAccess;
                    merged->dstStageMask |= stages;
                    merged->dstAccessMask |= destination;
                    continue;
                }
                if (acceleration) {
                    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
                    barrier.srcStageMask = sourceStages;
                    barrier.srcAccessMask = sourceAccess;
                    barrier.dstStageMask = stages;
                    barrier.dstAccessMask = access;
                    result.memoryBarriers.push_back(barrier);
                } else {
                    VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
                    barrier.srcStageMask = sourceStages;
                    barrier.srcAccessMask = sourceAccess;
                    barrier.dstStageMask = stages;
                    barrier.dstAccessMask = destination;
                    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    barrier.buffer = use.buffer;
                    barrier.size = VK_WHOLE_SIZE;
                    result.bufferBarriers.push_back(barrier);
                }
                if (result.memoryBarriers.size() + result.bufferBarriers.size() == memoryBarrierThreshold) {
                    result.coalesceMemoryBarriers();
                    if (result.memoryBarriers.size() == 1 && result.bufferBarriers.empty())
                        merged = &result.memoryBarriers.front();
                }
            }
            continue;
        }
        // The submission boundary already covers an isolated upload or blit.
        // Larger first reads (such as cubemaps) can also share one history entry.
        const auto access = use.access;
        if (firstAccess && (isolated || !(access & writes)) &&
            ((isolated && accesses.uses.size() <= 2) || use.range.levelCount > 1 || use.range.layerCount > 1) &&
            accesses.singleImageUse(use))
        {
            const auto layout = use.layout;
            bool unchanged = true;
            for (uint32_t layer = use.range.baseArrayLayer; unchanged && layer < use.range.baseArrayLayer + use.range.layerCount; ++layer)
                for (uint32_t mip = use.range.baseMipLevel; unchanged && mip < use.range.baseMipLevel + use.range.levelCount; ++mip)
                    unchanged = imageSubresourceLayout(*use.image, mip, layer) == layout;
            if (unchanged)
            {
                if (!isolated) {
                    if (!initialImageReads) initialImageReads.emplace();
                    auto& read = (*initialImageReads)[use.image->imageHandle];
                    read.range = use.range;
                    read.state.readerStages = use.stages;
                    read.state.readerAccess = access;
                }
                use.image->imageLayout = layout;
                continue;
            }
        }
        for (uint32_t layer = use.range.baseArrayLayer; layer < use.range.baseArrayLayer + use.range.layerCount; ++layer)
            for (uint32_t mip = use.range.baseMipLevel; mip < use.range.baseMipLevel + use.range.levelCount; ++mip)
            {
                ImageKey key{use.image->imageHandle, use.range.aspectMask, mip, layer};
                auto [entry, inserted] = imageUses.try_emplace(key, ImageUse{use.image, use.stages, use.access, use.layout});
                if (!inserted)
                {
                    if (incompatibleImageUses(entry->second.layout, entry->second.access, use.layout, use.access))
                        throw std::invalid_argument("Overlapping image views require incompatible invocation layouts");
                    entry->second.stages |= use.stages;
                    entry->second.access |= use.access;
                }
            }
    }
    for (auto& [key, use] : imageUses)
    {
        const auto [handle, aspect, mip, layer] = key;
        VkPipelineStageFlags2 sourceStages{};
        VkAccessFlags2 sourceAccess{};
        auto [history, inserted] = images.try_emplace(key);
        if (inserted && initialImageReads) {
            const auto initial = initialImageReads->find(handle);
            if (initial != initialImageReads->end()) {
                const auto& range = initial->second.range;
                if ((range.aspectMask & aspect) && mip - range.baseMipLevel < range.levelCount &&
                    layer - range.baseArrayLayer < range.layerCount)
                    history->second = initial->second.state;
            }
        }
        const bool hazard = dependency(history->second, use.stages, use.access, sourceStages, sourceAccess);
        const auto oldLayout = imageSubresourceLayout(*use.image, mip, layer);
        if (hazard || oldLayout != use.layout)
        {
            VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            barrier.srcStageMask = oldLayout != use.layout ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : sourceStages;
            barrier.srcAccessMask = oldLayout != use.layout ? VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT : sourceAccess;
            barrier.dstStageMask = use.stages;
            barrier.dstAccessMask = use.access | ((use.access & writes) ? 0 : VK_ACCESS_2_MEMORY_READ_BIT);
            if (oldLayout != use.layout)
            {
                // Layout transitions are writes themselves. Cover every later
                // stage, including a different read stage with no data hazard.
                barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            }
            barrier.oldLayout = oldLayout;
            barrier.newLayout = use.layout;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = handle;
            barrier.subresourceRange = {aspect, mip, 1, layer, 1};
            result.imageBarriers.push_back(barrier);
        }
        setImageSubresourceLayout(*use.image, {aspect, mip, 1, layer, 1}, use.layout);
    }
}

void ResourceLayoutJournal::capture(const ResourceAccessList& accesses)
{
    if (!accesses.hasImages()) return;
    for (const auto& use : accesses.uses) if (use.image) {
        wrappers.try_emplace(use.image, use.image->imageLayout);
        if (auto* owner = use.image->allocationOwner.get(); owner && !allocations.contains(owner))
            allocations.emplace(owner, owner->layouts);
    }
}
ResourceLayoutJournal::~ResourceLayoutJournal()
{
    if (committed) return;
    for (auto& [owner, layouts] : allocations) owner->layouts.swap(layouts);
    for (const auto& [image, layout] : wrappers) image->imageLayout = layout;
}
