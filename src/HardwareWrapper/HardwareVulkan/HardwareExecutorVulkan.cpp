#include "HardwareExecutorVulkan.h"
#include "HardwareWrapper/SubmissionTrace.h"

#include "horizon/core/logging.h"
#include "ResourceAccess.h"
#include <algorithm>
#include <mutex>

horizon::SubmissionObserver horizon::exchangeSubmissionObserver(SubmissionObserver observer) noexcept
{
    return detail::submissionObserver.exchange(observer, std::memory_order_acq_rel);
}

namespace {
VkSemaphoreSubmitInfo timelineSubmitInfo(VkSemaphore semaphore, uint64_t value)
{
    VkSemaphoreSubmitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    info.semaphore = semaphore;
    info.value = value;
    info.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    return info;
}

void addSemaphore(std::vector<VkSemaphoreSubmitInfo>& infos, VkSemaphoreSubmitInfo info)
{
    if (!info.semaphore) return;
    for (auto& existing : infos)
        if (existing.semaphore == info.semaphore)
        {
            existing.value = std::max(existing.value, info.value);
            existing.stageMask |= info.stageMask;
            return;
        }
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    info.pNext = nullptr;
    infos.push_back(info);
}

}

VkResult SubmissionPoint::wait(uint64_t timeout) const noexcept
{
    if (!*this || queue->hasCompleted(value)) return VK_SUCCESS;
    auto& device = *queue->deviceManager;
    VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    info.semaphoreCount = 1;
    info.pSemaphores = &queue->timelineSemaphore;
    info.pValues = &value;
    const auto result = horizon::detail::observeSubmission(horizon::SubmissionEvent::Kind::Wait,
        reinterpret_cast<std::uintptr_t>(queue->vkQueue),
        [&] { return vkWaitSemaphores(device.getLogicalDevice(), &info, timeout); });
    if (result == VK_SUCCESS) queue->observeCompletion(value);
    if (result == VK_ERROR_DEVICE_LOST) device.markDeviceLost();
    return result;
}

bool SubmissionPoint::completed() const noexcept
{
    if (!*this || queue->hasCompleted(value)) return true;
    auto& device = *queue->deviceManager;
    uint64_t observed{};
    const auto result = vkGetSemaphoreCounterValue(device.getLogicalDevice(), queue->timelineSemaphore, &observed);
    if (result == VK_ERROR_DEVICE_LOST) device.markDeviceLost();
    if (result != VK_SUCCESS) return false;
    queue->observeCompletion(observed);
    return observed >= value;
}

HardwareExecutorVulkan::~HardwareExecutorVulkan()
{
    if (deferredReleaseQueue.empty()) return;
    const auto result = lastSubmission.wait();
    if (result != VK_SUCCESS)
    {
        // Keep the full batches, including pools and pipelines. No allocation
        // or exception construction is needed to transfer ownership.
        hardwareContext->adoptSubmissions(deferredReleaseQueue);
        std::fprintf(stderr, "Executor wait failed (%d), device retained pending submissions.\n",
                     static_cast<int>(result));
        return;
    }
    deferredReleaseQueue.clear();
    hardwareContext->collectCompletedSubmissions();
}

void HardwareExecutorVulkan::cleanupCompletedResources()
{
    hardwareContext->collectCompletedSubmissions();
    while (!deferredReleaseQueue.empty() && deferredReleaseQueue.front().point.completed())
        deferredReleaseQueue.pop_front();
}

void HardwareExecutorVulkan::waitForAllDeferredResources()
{
    // Queue order and explicit cross-queue waits link this executor's submissions.
    coronaHardwareCheck(lastSubmission.wait());
    deferredReleaseQueue.clear();
    hardwareContext->collectCompletedSubmissions();
}

// ========== 获取延迟释放统计信息 ==========
HardwareExecutorVulkan::DeferredReleaseStats HardwareExecutorVulkan::getDeferredReleaseStats() const
{
    DeferredReleaseStats stats;
    stats.currentPending = deferredReleaseQueue.size();

    if (deferredReleaseQueue.empty())
    {
        return stats;
    }

    // 统计不同的 semaphore 数量
    std::unordered_set<VkSemaphore> uniqueSemaphores;
    uint64_t minTimeline = UINT64_MAX;
    uint64_t maxTimeline = 0;

    for (const auto &entry : deferredReleaseQueue)
    {
        uniqueSemaphores.insert(entry.point.queue->timelineSemaphore);
        minTimeline = std::min(minTimeline, entry.point.value);
        maxTimeline = std::max(maxTimeline, entry.point.value);
    }

    stats.totalSemaphores = uniqueSemaphores.size();
    stats.oldestTimeline = minTimeline;
    stats.newestTimeline = maxTimeline;

    return stats;
}

HardwareExecutorVulkan &HardwareExecutorVulkan::commit(bool submitPendingWaits)
{
    if (commandList.empty() && !(submitPendingWaits && !pendingWaits.empty())) return *this;
    auto& device = hardwareContext->deviceManager;
    cleanupCompletedResources();
    std::vector<VkSemaphoreSubmitInfo> waits, signals;
    waits.reserve(waitSemaphores.size() + pendingWaits.size() + 2);
    signals.reserve(signalSemaphores.size() + 1);
    for (auto info : waitSemaphores) addSemaphore(waits, info);
    for (auto info : signalSemaphores) addSemaphore(signals, info);
    for (const auto point : pendingWaits)
    {
        const auto producer = point.queue->deviceManager->getLogicalDevice();
        if (producer == device.getLogicalDevice())
            addSemaphore(waits, timelineSubmitInfo(point.queue->timelineSemaphore, point.value));
        else
        {
            // A queue timeline belongs to its device. Wait there before the other GPU uses the shared host buffer.
            coronaHardwareCheck(point.wait(5'000'000'000ULL));
        }
    }
    // Graphics submissions already form a single ordered chain. Keep it on one physical
    // queue rather than making each render and blit hand off to another queue.
    using Type = CommandRecordVulkan::ExecutorType;
    Type type = Type::Transfer;
    bool needsCompute = false;
    for (const auto& command : commandList)
    {
        if (command.type == Type::Graphics) type = Type::Graphics;
        if (command.type == Type::Compute) {
            needsCompute = true;
            if (type != Type::Graphics) type = Type::Compute;
        }
    }
    auto* queues = &device.graphicsQueues;
    size_t index = 0;
    if (type == Type::Compute && !device.computeQueues.empty())
    {
        queues = &device.computeQueues;
        index = device.currentComputeQueueIndex.fetch_add(1) % queues->size();
    }
    else if (type == Type::Transfer && !device.transferQueues.empty())
    {
        queues = &device.transferQueues;
        index = device.currentTransferQueueIndex.fetch_add(1) % queues->size();
    }
    if (needsCompute && queues == &device.graphicsQueues) {
        const auto capable = std::ranges::find_if(*queues, [&](const auto& queue) {
            return (device.queueFamilies[queue.queueFamilyIndex].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
        });
        if (capable == queues->end()) throw std::runtime_error("Submission requires a compute-capable graphics queue");
        index = static_cast<size_t>(capable - queues->begin());
    }
    auto& queue = queues->at(index);
    if (lastSubmission && lastSubmission.queue != &queue)
        addSemaphore(waits, timelineSubmitInfo(lastSubmission.queue->timelineSemaphore, lastSubmission.value));
    std::lock_guard lock(*queue.queueMutex);
    const uint64_t previous = queue.timelineValue->load(std::memory_order_acquire);
    if (previous == UINT64_MAX)
        throw std::runtime_error("Queue timeline is exhausted");
    const uint64_t signalValue = previous + 1;
    // Re-record only after the previous use of THIS command buffer has completed.
    if (previous >= queue.commandBuffers.size())
    {
        const uint64_t recycleValue = signalValue - queue.commandBuffers.size();
        coronaHardwareCheck(SubmissionPoint{&queue, recycleValue}.wait());
    }

    currentRecordQueue = &queue;
    const auto cb = queue.commandBuffer = queue.commandBuffers[previous % queue.commandBuffers.size()];
    coronaHardwareCheck(vkResetCommandBuffer(cb, 0));
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    coronaHardwareCheck(vkBeginCommandBuffer(cb, &begin));

    ResourceLayoutJournal layouts;
    ResourceBarrierPlanner planner;
    ResourceAccessList accesses;
    ResourceBarriers barriers;
    for (auto& recorded : commandList)
    {
        accesses.clear();
        recorded.command->resolveResourceUses(accesses);
        layouts.capture(accesses);
        planner.plan(accesses, barriers, &recorded == &commandList.back());
        if (!barriers.memoryBarriers.empty() || !barriers.bufferBarriers.empty() || !barriers.imageBarriers.empty())
        {
            VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dependency.memoryBarrierCount = static_cast<uint32_t>(barriers.memoryBarriers.size());
            dependency.pMemoryBarriers = barriers.memoryBarriers.data();
            dependency.bufferMemoryBarrierCount = static_cast<uint32_t>(barriers.bufferBarriers.size());
            dependency.pBufferMemoryBarriers = barriers.bufferBarriers.data();
            dependency.imageMemoryBarrierCount = static_cast<uint32_t>(barriers.imageBarriers.size());
            dependency.pImageMemoryBarriers = barriers.imageBarriers.data();
            vkCmdPipelineBarrier2(cb, &dependency);
        }
        recorded.command->commitCommand(*this);
    }
    planner.recordHostReadBarrier(cb);
    coronaHardwareCheck(vkEndCommandBuffer(cb));

    // A future wait or a larger external signal on our private timeline would
    // break the correspondence between command-buffer slots and completion values.
    if (std::ranges::any_of(waits, [&](const auto& i) { return i.semaphore == queue.timelineSemaphore && i.value > previous; }) ||
        std::ranges::any_of(signals, [&](const auto& i) { return i.semaphore == queue.timelineSemaphore && i.value > signalValue; }))
        throw std::invalid_argument("Conflicting queue timeline value");
    addSemaphore(signals, timelineSubmitInfo(queue.timelineSemaphore, signalValue));
    VkCommandBufferSubmitInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    command.commandBuffer = cb;
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.waitSemaphoreInfoCount = static_cast<uint32_t>(waits.size());
    submit.pWaitSemaphoreInfos = waits.data();
    submit.signalSemaphoreInfoCount = static_cast<uint32_t>(signals.size());
    submit.pSignalSemaphoreInfos = signals.data();
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &command;

    // Reserve the ownership node before Vulkan can accept the submission.
    // On rejection commandList stays intact for commit() to restore and retry.
    auto& batch = deferredReleaseQueue.emplace_back();
    batch.submissionOwner = submissionOwner;
    const auto result = horizon::detail::observeSubmission(horizon::SubmissionEvent::Kind::Submit,
        reinterpret_cast<std::uintptr_t>(queue.vkQueue),
        [&] { return vkQueueSubmit2(queue.vkQueue, 1, &submit, VK_NULL_HANDLE); });
    if (result != VK_SUCCESS)
    {
        deferredReleaseQueue.pop_back();
        if (result == VK_ERROR_DEVICE_LOST) device.markDeviceLost();
        coronaHardwareCheck(result);
    }
    layouts.committed = true;
    queue.timelineValue->store(signalValue, std::memory_order_release);
    lastSubmission = {&queue, signalValue};
    batch.point = lastSubmission;
    batch.commands.swap(commandList);
    pendingWaits.clear();
    waitSemaphores.clear();
    signalSemaphores.clear();
    return *this;
}
