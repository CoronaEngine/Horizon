#include "Horizon.h"
#include "HardwareWrapper/HardwareVulkan/HardwareExecutorVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceAccess.h"
#include "HardwareWrapper/HardwareVulkan/ResourceCommand.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include <optional>

struct HardwareExecutor::TimestampPool::State
{
    VkDevice device{};
    VkQueryPool pool{};
    uint32_t capacity{};
    double period{};
    uint64_t mask{};

    ~State()
    {
        if (pool) vkDestroyQueryPool(device, pool, nullptr);
    }
};

struct HardwareExecutor::TimestampPool::Marker final : HardwareExecutor::Command::Impl, CommandRecordVulkan
{
    std::shared_ptr<State> state;
    uint32_t index;

    Marker(std::shared_ptr<State> state, uint32_t index) : state(std::move(state)), index(index) {}

    Entry queueEntry(std::shared_ptr<Impl> owner) override { return RecordedCommand(*this, std::move(owner)); }
    ExecutorType getExecutorType() override { return ExecutorType::Compute; }
    void resolveResourceUses(ResourceAccessList&) override {}
    void commitCommand(HardwareExecutorVulkan& executor) override
    {
        const auto cmd = executor.currentRecordQueue->commandBuffer;
        if (index == 0) vkCmdResetQueryPool(cmd, state->pool, 0, state->capacity);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, state->pool, index);
    }
};

HardwareExecutor::TimestampPool::TimestampPool(uint32_t capacity)
{
    if (!capacity) return;
    const auto& device = getHardwareContext().getMainDevice()->deviceManager;
    const auto bits = device.computeTimestampBits();
    const auto period = device.getFeaturesUtils().supportedProperties.properties.limits.timestampPeriod;
    if (!bits || !period || !vkCmdWriteTimestamp2) return;

    auto state = std::make_shared<State>();
    state->device = device.getLogicalDevice();
    state->capacity = capacity;
    state->period = period;
    state->mask = UINT64_MAX >> (64 - bits);
    VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = capacity;
    VkQueryPool pool{};
    if (vkCreateQueryPool(state->device, &info, nullptr, &pool) != VK_SUCCESS) return;
    state->pool = pool;
    state_ = std::move(state);
}

HardwareExecutor::Command HardwareExecutor::TimestampPool::write(uint32_t index) const
{
    if (!state_) return Command(nullptr);
    if (index >= state_->capacity) throw std::out_of_range("Timestamp index exceeds pool capacity");
    return Command(std::make_shared<Marker>(state_, index));
}

bool HardwareExecutor::TimestampPool::read(std::span<uint64_t> ticks) const
{
    if (!state_ || ticks.empty() || ticks.size() > state_->capacity) return false;
    return vkGetQueryPoolResults(state_->device, state_->pool, 0, static_cast<uint32_t>(ticks.size()),
                                 ticks.size_bytes(), ticks.data(), sizeof(uint64_t),
                                 VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
}

double HardwareExecutor::TimestampPool::periodNs() const { return state_ ? state_->period : 0.; }
uint64_t HardwareExecutor::TimestampPool::validMask() const { return state_ ? state_->mask : 0; }

struct HardwareExecutor::Command::Impl::FillBuffer final : HardwareExecutor::Command::Impl, CommandRecordVulkan
{
    HardwareBuffer dst, edges;
    uint64_t offset, size;
    uint32_t pattern;

    FillBuffer(const HardwareBuffer& buffer, uint8_t value, uint64_t offset, uint64_t size)
        : dst(buffer), offset(offset), size(size), pattern(value * 0x01010101u)
    {
        if (!(ResourceManager::get(dst)->bufferUsage & VK_BUFFER_USAGE_TRANSFER_DST_BIT))
            throw std::invalid_argument("Buffer fill requires transfer destination usage");
        if ((offset | size) % 4)
            edges = HardwareBuffer(sizeof(pattern), HardwareBuffer::Usage::StorageBuffer, &pattern);
    }

    Entry queueEntry(std::shared_ptr<Impl> owner) override { return RecordedCommand(*this, std::move(owner)); }
    ExecutorType getExecutorType() override { return ExecutorType::Transfer; }
    void resolveResourceUses(ResourceAccessList& result) override
    {
        if (edges) result.buffer(*ResourceManager::get(edges), VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        result.buffer(*ResourceManager::get(dst), VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    void commitCommand(HardwareExecutorVulkan& executor) override
    {
        const auto cmd = executor.currentRecordQueue->commandBuffer;
        const auto target = ResourceManager::get(dst)->bufferHandle;
        // Fill whole words on the GPU. Both unaligned ends share one staged word.
        const auto head = std::min(size, (4 - offset % 4) % 4);
        const auto tail = (size - head) % 4;
        const auto body = size - head - tail;
        if (body) vkCmdFillBuffer(cmd, target, offset + head, body, pattern);
        if (edges) {
            VkBufferCopy regions[2];
            uint32_t count = 0;
            if (head) regions[count++] = {0, offset, head};
            if (tail) regions[count++] = {0, offset + head + body, tail};
            vkCmdCopyBuffer(cmd, ResourceManager::get(edges)->bufferHandle, target, count, regions);
        }
    }
};

HardwareExecutor::Command HardwareBuffer::fill(uint8_t value, uint64_t offset, uint64_t size) const
{
    if (!size) return HardwareExecutor::Command(nullptr);
    const auto capacity = getElementCount() * getElementSize();
    if (offset > capacity || (size != UINT64_MAX && size > capacity - offset))
        throw std::out_of_range("Buffer fill range exceeds the buffer size");
    if (size == UINT64_MAX) size = capacity - offset;
    if (!size) return HardwareExecutor::Command(nullptr);
    return HardwareExecutor::Command(std::make_shared<HardwareExecutor::Command::Impl::FillBuffer>(*this, value, offset, size));
}

// ================= Buffer 到 Buffer 拷贝命令实现 =================
struct HardwareExecutor::Command::Impl::BufferToBuffer final : HardwareExecutor::Command::Impl
{
    HardwareBuffer srcBuffer;
    HardwareBuffer dstBuffer;
    uint64_t srcOffset{0};
    uint64_t dstOffset{0};
    uint64_t size{0};

    std::optional<CopyBufferCommand> command;

    BufferToBuffer(const HardwareBuffer &src, const HardwareBuffer &dst)
        : srcBuffer(src), dstBuffer(dst)
    {
    }

    Entry queueEntry(std::shared_ptr<Impl> owner) override
    {
        if (!command) {
            auto* src = ResourceManager::get(srcBuffer);
            auto* dst = ResourceManager::get(dstBuffer);
            if (!src || !dst) return RecordedCommand{};
            command.emplace(*src, *dst, srcOffset, dstOffset, size);
        }
        if (!command->size) return RecordedCommand{};
        return RecordedCommand(*command, std::move(owner));
    }
};

// ================= Buffer 到 Image 拷贝命令实现 =================
struct HardwareExecutor::Command::Impl::BufferToImage final : HardwareExecutor::Command::Impl
{
    HardwareBuffer srcBuffer;
    HardwareImage dstImage;
    uint64_t bufferOffset{0};
    uint32_t imageLayer{0};
    uint32_t imageMip{0};

    std::optional<CopyBufferToImageCommand> command;

    BufferToImage(const HardwareBuffer &src, const HardwareImage &dst)
        : srcBuffer(src), dstImage(dst)
    {
    }

    Entry queueEntry(std::shared_ptr<Impl> owner) override
    {
        if (!command) {
            auto* src = ResourceManager::get(srcBuffer);
            auto* dst = ResourceManager::get(dstImage);
            if (!src || !dst) return RecordedCommand{};
            command.emplace(*src, *dst, imageMip, imageLayer, bufferOffset, 1);
        }
        return RecordedCommand(*command, std::move(owner));
    }
};

HardwareExecutor::Command HardwareBuffer::copyTo(const HardwareBuffer& dst, uint64_t srcOffset,
                                                 uint64_t dstOffset, uint64_t size) const
{
    if (!size) return HardwareExecutor::Command(nullptr);
    auto copy = std::make_shared<HardwareExecutor::Command::Impl::BufferToBuffer>(*this, dst);
    copy->srcOffset = srcOffset;
    copy->dstOffset = dstOffset;
    copy->size = size;
    return HardwareExecutor::Command(std::move(copy));
}

HardwareExecutor::Command HardwareBuffer::copyTo(const HardwareImage& dst, uint64_t bufferOffset,
                                                 uint32_t imageLayer, uint32_t imageMip) const
{
    auto copy = std::make_shared<HardwareExecutor::Command::Impl::BufferToImage>(*this, dst);
    copy->bufferOffset = bufferOffset;
    copy->imageLayer = imageLayer;
    copy->imageMip = imageMip;
    return HardwareExecutor::Command(std::move(copy));
}

// ================= Image 到 Image 拷贝命令实现 =================
struct HardwareExecutor::Command::Impl::ImageToImage final : HardwareExecutor::Command::Impl
{
    HardwareImage srcImage;
    HardwareImage dstImage;
    uint32_t srcLayer{0};
    uint32_t dstLayer{0};
    uint32_t srcMip{0};
    uint32_t dstMip{0};

    std::optional<CopyImageCommand> command;

    ImageToImage(const HardwareImage &src, const HardwareImage &dst)
        : srcImage(src), dstImage(dst)
    {
    }

    Entry queueEntry(std::shared_ptr<Impl> owner) override
    {
        if (!command) {
            auto* src = ResourceManager::get(srcImage);
            auto* dst = ResourceManager::get(dstImage);
            if (!src || !dst) return RecordedCommand{};
            if (src == dst)
                throw std::invalid_argument("Image copies require distinct source and destination images");
            command.emplace(*src, *dst, srcLayer, dstLayer, srcMip, dstMip);
        }
        return RecordedCommand(*command, std::move(owner));
    }
};

HardwareExecutor::Command HardwareImage::copyTo(const HardwareImage& dst, uint32_t srcLayer, uint32_t dstLayer,
                                                uint32_t srcMip, uint32_t dstMip) const
{
    auto copy = std::make_shared<HardwareExecutor::Command::Impl::ImageToImage>(*this, dst);
    copy->srcLayer = srcLayer;
    copy->dstLayer = dstLayer;
    copy->srcMip = srcMip;
    copy->dstMip = dstMip;
    return HardwareExecutor::Command(std::move(copy));
}

// ================= Image 到 Buffer 拷贝命令实现 =================
struct HardwareExecutor::Command::Impl::ImageToBuffer final : HardwareExecutor::Command::Impl
{
    HardwareImage srcImage;
    HardwareBuffer dstBuffer;
    uint32_t imageLayer{0};
    uint32_t imageMip{0};
    uint64_t bufferOffset{0};

    std::optional<CopyImageToBufferCommand> command;

    ImageToBuffer(const HardwareImage &src, const HardwareBuffer &dst)
        : srcImage(src), dstBuffer(dst)
    {
    }

    Entry queueEntry(std::shared_ptr<Impl> owner) override
    {
        if (!command) {
            auto* src = ResourceManager::get(srcImage);
            auto* dst = ResourceManager::get(dstBuffer);
            if (!src || !dst) return RecordedCommand{};
            command.emplace(*src, *dst, imageMip, imageLayer, bufferOffset, 1);
        }
        return RecordedCommand(*command, std::move(owner));
    }
};

HardwareExecutor::Command HardwareImage::copyTo(const HardwareBuffer& dst, uint32_t imageLayer,
                                                uint32_t imageMip, uint64_t bufferOffset) const
{
    auto copy = std::make_shared<HardwareExecutor::Command::Impl::ImageToBuffer>(*this, dst);
    copy->imageLayer = imageLayer;
    copy->imageMip = imageMip;
    copy->bufferOffset = bufferOffset;
    return HardwareExecutor::Command(std::move(copy));
}
