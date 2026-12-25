#include "Horizon.h"
#include "HardwareWrapper/HardwareVulkan/HardwareExecutorVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceAccess.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#if defined(_MSC_VER)
#include <crtdbg.h>
#endif

namespace
{
using Raster = RasterPipeline<>;

void expect(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

template<class Error>
bool throws(auto operation)
{
    try { operation(); }
    catch (const Error&) { return true; }
    return false;
}

void test_barrier_coalescing()
{
    // These handles are only keys in the CPU planner.
    std::array<ResourceManager::BufferHardwareWrap, 16> buffers{};
    for (auto& buffer : buffers) buffer.bufferHandle = reinterpret_cast<VkBuffer>(&buffer);
    for (bool includeScene : {false, true})
    {
        ResourceBarrierPlanner planner;
        ResourceBarriers barriers;
        ResourceAccessList writes, reads;
        for (size_t i = 0; i < 15; ++i) {
            writes.buffer(buffers[i], VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            reads.buffer(buffers[i], VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        }
        if (includeScene) {
            writes.buffer(buffers.back(), VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                          VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
            reads.buffer(buffers.back(), VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                         VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
        }
        ResourceManager::ImageHardwareWrap image{};
        image.imageHandle = reinterpret_cast<VkImage>(&image);
        reads.image(image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                    VK_IMAGE_LAYOUT_GENERAL, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1});
        planner.plan(writes, barriers, false);
        planner.plan(reads, barriers, false);
        expect(barriers.imageBarriers.size() == 1 && barriers.imageBarriers.front().image == image.imageHandle &&
               barriers.imageBarriers.front().oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
               barriers.imageBarriers.front().newLayout == VK_IMAGE_LAYOUT_GENERAL,
               "image transitions stay separate and do not count toward the memory barrier threshold");
        if (!includeScene) {
            expect(barriers.memoryBarriers.empty() && barriers.bufferBarriers.size() == 15,
                   "small batches retain individual buffer barriers");
            auto wholeBuffers = barriers;
            auto last = wholeBuffers.bufferBarriers.back();
            last.buffer = buffers.back().bufferHandle;
            wholeBuffers.bufferBarriers.push_back(last);
            wholeBuffers.coalesceMemoryBarriers();
            expect(wholeBuffers.bufferBarriers.empty() && wholeBuffers.memoryBarriers.size() == 1,
                   "a full batch of buffer dependencies needs no preexisting global barrier");

            barriers.memoryBarriers.push_back({VK_STRUCTURE_TYPE_MEMORY_BARRIER_2});
            const auto expectPreserved = [&](auto change) {
                auto guarded = barriers;
                change(guarded);
                guarded.coalesceMemoryBarriers();
                expect(guarded.bufferBarriers.size() == 15 && guarded.memoryBarriers.size() == 1,
                       "extended, ownership and partial-range barriers prevent coalescing");
            };
            expectPreserved([&](auto& b) { b.memoryBarriers.back().pNext = &image; });
            expectPreserved([&](auto& b) { b.bufferBarriers.back().pNext = &image; });
            expectPreserved([](auto& b) { b.bufferBarriers.back().srcQueueFamilyIndex = 0; });
            expectPreserved([](auto& b) { b.bufferBarriers.back().dstQueueFamilyIndex = 1; });
            expectPreserved([](auto& b) { b.bufferBarriers.back().offset = 4; });
            expectPreserved([](auto& b) { b.bufferBarriers.back().size = 4; });
            continue;
        }
        expect(barriers.memoryBarriers.size() == 1 && barriers.bufferBarriers.empty(),
               "sixteen mixed dependencies coalesce at a single command boundary");
        const auto& merged = barriers.memoryBarriers.front();
        expect(merged.srcStageMask == (VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR) &&
               merged.srcAccessMask == (VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR) &&
               merged.dstStageMask == (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) &&
               merged.dstAccessMask == (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT |
                                        VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR),
               "coalescing preserves all producer and consumer scopes");

        ResourceAccessList overwrite;
        overwrite.buffer(buffers[0], VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        planner.plan(overwrite, barriers, true);
        expect(barriers.bufferBarriers.size() == 1 && barriers.bufferBarriers.front().buffer == buffers[0].bufferHandle &&
               (barriers.bufferBarriers.front().srcAccessMask & VK_ACCESS_2_SHADER_READ_BIT),
               "a later overwrite still depends on the specific buffer's readers");
    }
}

void test_access_index()
{
    ResourceAccessList list;
    std::array<ResourceManager::BufferHardwareWrap, 257> buffers{};
    for (auto& buffer : buffers) buffer.bufferHandle = reinterpret_cast<VkBuffer>(&buffer);
    ResourceManager::ImageHardwareWrap first{}, alias{}, second{};
    first.imageHandle = alias.imageHandle = reinterpret_cast<VkImage>(&first);
    second.imageHandle = reinterpret_cast<VkImage>(&second);
    constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    constexpr auto read = VK_ACCESS_2_SHADER_READ_BIT;
    constexpr auto write = VK_ACCESS_2_SHADER_WRITE_BIT;
    constexpr VkImageSubresourceRange mip0{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    constexpr VkImageSubresourceRange mip1{VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0, 1};
    for (size_t count : {7, 8, 9, 257, 2, 65}) {
        list.clear();
        expect(!list.hasImages(), "the previous command must not leave image aliases behind");
        for (size_t i = 0; i < count; ++i) list.buffer(buffers[i], compute, read);
        for (size_t i = count; i > 0; --i)
            list.buffer(buffers[i - 1], VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        expect(list.uses.size() == count, "aliases must merge across index growth");
        for (size_t i = 0; i < count; ++i)
            expect(list.uses[i].buffer == buffers[i].bufferHandle &&
                   list.uses[i].stages == (compute | VK_PIPELINE_STAGE_2_TRANSFER_BIT) &&
                   list.uses[i].access == (read | VK_ACCESS_2_TRANSFER_WRITE_BIT),
                   "merging keeps insertion order and all access scopes");

        list.image(first, compute, read, VK_IMAGE_LAYOUT_GENERAL, mip0);
        list.image(alias, compute, write, VK_IMAGE_LAYOUT_GENERAL, mip0);
        list.image(second, compute, read, VK_IMAGE_LAYOUT_GENERAL, mip0);
        expect(list.hasImages() && list.uses.size() == count + 2 &&
               list.uses[count].access == (read | write) && list.singleImageUse(list.uses[count]),
               "equal ranges of the same image must merge across wrappers");
        list.image(alias, compute, read, VK_IMAGE_LAYOUT_GENERAL, mip1);
        expect(list.uses.size() == count + 3 && !list.singleImageUse(list.uses[count]) &&
               !list.singleImageUse(list.uses.back()) && list.singleImageUse(list.uses[count + 1]),
               "image lookup distinguishes views of one allocation from unrelated images");
        expect(throws<std::invalid_argument>([&] {
            list.image(alias, compute, read, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mip0);
        }), "indexed image aliases still reject conflicting layouts");
    }

    ResourceBarrierPlanner planner;
    ResourceBarriers barriers;
    list.clear();
    for (auto& buffer : buffers) list.buffer(buffer, compute, write);
    planner.plan(list, barriers, false);
    list.clear();
    for (size_t i = 0; i + 1 < buffers.size(); ++i) list.buffer(buffers[i], compute, read);
    list.buffer(buffers.back(), VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    planner.plan(list, barriers, false);
    expect(barriers.bufferBarriers.empty() && barriers.memoryBarriers.size() == 1 &&
           (barriers.memoryBarriers.front().dstStageMask & VK_PIPELINE_STAGE_2_TRANSFER_BIT) &&
           (barriers.memoryBarriers.front().dstAccessMask & VK_ACCESS_2_TRANSFER_READ_BIT),
           "dependencies after coalescing must still extend the merged barrier");
    list.clear();
    list.buffer(buffers.back(), compute, write);
    planner.plan(list, barriers, true);
    expect(barriers.bufferBarriers.size() == 1 &&
           (barriers.bufferBarriers.front().srcAccessMask & VK_ACCESS_2_TRANSFER_READ_BIT),
           "the last binding must retain its own access history after coalescing");

    // Grow the submission history across disjoint commands, then revisit
    // every handle through an alias. Readers and writers must stay distinct.
    ResourceBarrierPlanner growing;
    for (size_t first = 0; first < buffers.size(); first += 8) {
        list.clear();
        for (size_t i = first; i < buffers.size() && i < first + 8; ++i)
            list.buffer(buffers[i], compute, i % 2 ? read : write);
        growing.plan(list, barriers, false);
        expect(barriers.bufferBarriers.empty(), "different buffer handles never depend on each other");
    }
    ResourceManager::BufferHardwareWrap view{};
    for (size_t i = buffers.size(); i-- > 0;) {
        view.bufferHandle = buffers[i].bufferHandle;
        list.clear();
        list.buffer(view, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        growing.plan(list, barriers, i == 0);
        expect(barriers.bufferBarriers.size() == 1 && barriers.bufferBarriers.front().buffer == view.bufferHandle &&
               barriers.bufferBarriers.front().srcStageMask == compute &&
               barriers.bufferBarriers.front().srcAccessMask == (i % 2 ? read : write),
               "buffer history survives collisions and growth across commands");
    }
}

void test_queue_completion()
{
    DeviceManager::QueueUtils queue{}, other{};
    queue.timelineValue = std::make_shared<std::atomic_uint64_t>(99);
    auto alias = queue;
    expect(queue.hasCompleted(0) && !queue.hasCompleted(1), "reservations are not completions");
    std::thread observer([alias] { alias.observeCompletion(9); });
    queue.observeCompletion(3);
    observer.join();
    alias.observeCompletion(5);
    expect(queue.hasCompleted(9) && alias.hasCompleted(9) && !queue.hasCompleted(10),
           "completed values are monotonic and shared across physical queue aliases");
    expect(!other.hasCompleted(1), "queue completion is isolated from unrelated queues");
}

void test_cpu()
{
    HardwareExecutor::DeviceMemoryStats stats{};
    stats.blockBytes = 16;
    stats.allocationBytes = 24;
    expect(stats.unusedBytes() == 0, "concurrent memory samples must not underflow");
    test_queue_completion();
    test_access_index();
    test_barrier_coalescing();
    DeviceFeaturesChain original;
    DeviceFeaturesChain copy = original;
    expect(original.getChainHead()->pNext != copy.getChainHead()->pNext, "copied Vulkan features own their chain");
    original = copy;
    expect(original.getChainHead()->pNext != copy.getChainHead()->pNext, "assigned Vulkan features own their chain");

    HardwareBuffer empty;
    HardwareImage image;
    expect(!empty && !image, "default resources must be empty");
    ComputePipeline<> pendingCompute;
    expect(throws<std::runtime_error>([&] { (void)pendingCompute.dispatch(ktm::uvec3(1), {}); }),
           "a compute placeholder rejects dispatch before a shader is assigned");
    Raster pendingRaster;
    (void)pendingRaster.drawIndirect({});
    (void)pendingRaster.drawIndexedIndirect({});
    expect(throws<std::logic_error>([&] { (void)pendingRaster.drawIndirect({{}, {}, 1}); }),
           "a raster placeholder rejects nonempty draws before shaders are assigned");
    expect(throws<std::logic_error>([&] { (void)pendingRaster.drawIndexedIndirect({{}, {}, 1}); }),
           "a raster placeholder rejects nonempty indexed draws before shaders are assigned");
}

bool has_vulkan_14_device()
{
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_4)
        return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_4;
    VkInstanceCreateInfo create{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    create.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    coronaHardwareCheck(vkCreateInstance(&create, nullptr, &instance));
    volkLoadInstance(instance);
    uint32_t count = 0;
    coronaHardwareCheck(vkEnumeratePhysicalDevices(instance, &count, nullptr));
    std::vector<VkPhysicalDevice> devices(count);
    coronaHardwareCheck(vkEnumeratePhysicalDevices(instance, &count, devices.data()));
    bool supported = false;
    for (auto device : devices)
    {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(device, &properties);
        supported |= properties.apiVersion >= VK_API_VERSION_1_4;
    }
    vkDestroyInstance(instance, nullptr);
    return supported;
}

void test_present_retry()
{
    HardwareExecutor executor;
    auto& pending = HardwareBackendAccess::state(executor).pending;
    using Display = std::remove_cvref_t<decltype(*std::get<1>(pending.front()))>;
    struct RetryDisplay final : Display {
        using Display::Display;
        mutable int attempts{};
        void submit(HardwareExecutorVulkan& producer) const override {
            // Exercise the same boundary as a failed present after the GPU work was submitted.
            producer.commit();
            if (++attempts == 1) throw std::runtime_error("injected presentation failure");
        }
    };

    const std::array value{7u}, zero{0u}, sentinel{19u};
    HardwareBuffer source(value, HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer prefix(zero, HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer suffix(zero, HardwareBuffer::Usage::StorageBuffer);
    const auto display = std::make_shared<RetryDisplay>(nullptr, HardwareImage{});
    executor << source.copyTo(prefix);
    pending.emplace_back(display);
    executor << source.copyTo(suffix);

    bool failed = false;
    try { executor.commit(); } catch (const std::runtime_error&) { failed = true; }
    executor.wait();
    std::array<uint32_t, 1> result{};
    expect(failed && display->attempts == 1 && prefix.copyToData(result) && result == value &&
           suffix.copyToData(result) && result == zero,
           "failure during presentation leaves its prefix submitted and its suffix pending");

    expect(prefix.copyFromData(sentinel.data(), sizeof(sentinel)), "mark the submitted prefix before retry");
    executor.commit().wait();
    expect(display->attempts == 2 && prefix.copyToData(result) && result == sentinel &&
           suffix.copyToData(result) && result == value,
           "retry presents again and submits the suffix without repeating the prefix");
}

void check_device_memory_stats(VmaAllocator allocator)
{
    // Compare the fast counters with a full VMA walk before any submissions.
    const VkPhysicalDeviceMemoryProperties* properties{};
    vmaGetMemoryProperties(allocator, &properties);
    VmaTotalStatistics totals{};
    vmaCalculateStatistics(allocator, &totals);
    HardwareExecutor::DeviceMemoryStats expected{};
    for (uint32_t i = 0; i < properties->memoryHeapCount; ++i) {
        const auto& heap = properties->memoryHeaps[i];
        if (!(heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
        const auto& stats = totals.memoryHeap[i].statistics;
        expected.heapBytes += heap.size;
        expected.blockBytes += stats.blockBytes;
        expected.allocationBytes += stats.allocationBytes;
        expected.blockCount += stats.blockCount;
        expected.allocationCount += stats.allocationCount;
    }
    const auto actual = HardwareExecutor::deviceMemoryStats();
    expect(actual.driver.has_value() == getHardwareContext().getMainDevice()->deviceManager.getFeaturesUtils().memoryBudget,
           "driver estimates require the optional memory budget extension");
    expect(actual.heapBytes == expected.heapBytes && actual.blockBytes == expected.blockBytes &&
           actual.allocationBytes == expected.allocationBytes && actual.blockCount == expected.blockCount &&
           actual.allocationCount == expected.allocationCount &&
           actual.unusedBytes() == expected.blockBytes - expected.allocationBytes,
           "device-local statistics must match the allocator's device-local heaps");
}

void test_device_local_buffers()
{
    HardwareImage image(4, 4, HardwareImage::Format::RGBA8_UNORM);
    const auto allocator = ResourceManager::get(image)->allocationOwner->allocator;
    check_device_memory_stats(allocator);

    const auto device = getHardwareContext().getMainDevice();
    auto& manager = device->resourceManager;
    auto preferred = manager.createBuffer(64, 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false,
                                          ResourceManager::AllocationPolicy::PreferDedicated);
    VmaAllocationInfo2 info{};
    vmaGetAllocationInfo2(allocator, preferred.bufferAlloc, &info);
    manager.destroyBuffer(preferred);
    expect(info.allocationInfo.size >= 256 && !info.allocationInfo.pMappedData &&
           (!info.dedicatedMemory || info.allocationInfo.offset == 0),
           "the dedicated preference must preserve unmapped device storage and allow fallback");

    constexpr uint32_t words = 17, count = 8;
    std::array<HardwareBuffer, count> buffers;
    std::array<uint32_t, words * count> result{};
    auto output = HardwareBuffer::readback(sizeof(result));
    std::set<VkDeviceAddress> addresses;
    HardwareExecutor gpu;
    for (size_t i = 0; i < buffers.size(); ++i) {
        auto& buffer = buffers[i];
        buffer = HardwareBuffer::deviceLocal(words, sizeof(uint32_t), HardwareBuffer::Usage::StorageBuffer);
        expect(!buffer.getMappedData(), "device-local storage must not request a mapping");
        if (device->deviceManager.getFeaturesUtils().featuresChain.supportsBufferAddress()) {
            const auto address = ResourceManager::addressOf(buffer);
            expect(address && addresses.insert(address).second, "live buffers need distinct device addresses");
        }
        gpu << buffer.fill(static_cast<uint8_t>(i + 1));
    }
    check_device_memory_stats(allocator);
    for (size_t i = 0; i < buffers.size(); ++i)
        gpu << buffers[i].copyTo(output, 0, i * words * sizeof(uint32_t));
    gpu.commit().wait();
    expect(output.copyToData(result), "read back all device-local buffers");
    for (size_t i = 0; i < result.size(); ++i)
        expect(result[i] == 0x01010101u * (1 + i / words), "device-local buffer writes must stay isolated");
}

VKAPI_ATTR VkResult VKAPI_CALL reject_submit(VkQueue, uint32_t, const VkSubmitInfo2*, VkFence)
{
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

VKAPI_ATTR VkResult VKAPI_CALL fail_timeline_wait(VkDevice, const VkSemaphoreWaitInfo*, uint64_t)
{
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

void test_submission_lifetime()
{
    const auto context = getHardwareContext().getMainDevice();
    const auto device = context->deviceManager.getLogicalDevice();
    HardwareImage layers(1, 1, HardwareImage::Format::RGBA8_UNORM, HardwareImage::Usage::SampledImage, 3);
    const auto allocator = ResourceManager::get(layers)->allocationOwner->allocator;
    const auto allocations = [&] {
        VmaTotalStatistics stats{};
        vmaCalculateStatistics(allocator, &stats);
        return stats.total.statistics.allocationCount;
    };
    const auto slot = [&](const HardwareImage& view) {
        return context->resourceManager.storeSampledDescriptor(*ResourceManager::get(view));
    };

    // Finish A before blocking B so this also runs on a single physical queue.
    HardwareExecutor completed;
    auto buffer = HardwareBuffer::deviceLocal(1, 4, HardwareBuffer::Usage::StorageBuffer);
    auto view = layers[0];
    const auto available = slot(view);
    completed << buffer.fill(7) << buffer.copyTo(view);
    {
        std::cerr << "GPU: injecting a rejected submission before retry\n";
        struct RejectSubmission {
            PFN_vkQueueSubmit2 original = std::exchange(vkQueueSubmit2, reject_submit);
            ~RejectSubmission() { vkQueueSubmit2 = original; }
        } rejected;
        auto& state = HardwareBackendAccess::state(completed);
        std::weak_ptr<void> owner = std::get<RecordedCommand>(state.pending.front()).owner;
        expect(throws<std::runtime_error>([&] { completed.commit(); }) &&
               !state.backend.getSubmissionPoint() && state.backend.deferredReleaseQueue.empty() &&
               state.pending.size() == 2 && !owner.expired(),
               "a rejected submission restores commands without publishing a completion point");
    }
    completed.commit().wait();

    HardwareBuffer source(std::array{42u}, HardwareBuffer::Usage::StorageBuffer);
    std::array<std::unique_ptr<HardwareExecutor>, 2> blocked;
    std::array<std::weak_ptr<void>, 2> owners, dependencies;
    std::set<int32_t> heldSlots;
    {
        // Unblock all submissions before the executors unwind, even on a failed assertion.
        struct Gate {
            VkDevice device;
            VkSemaphore semaphore{};
            ~Gate() {
                if (!semaphore) return;
                VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
                signal.semaphore = semaphore;
                signal.value = 1;
                if (vkSignalSemaphore(device, &signal) != VK_SUCCESS || vkDeviceWaitIdle(device) != VK_SUCCESS)
                    std::abort();
                vkDestroySemaphore(device, semaphore, nullptr);
            }
        } gate{device};
        VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        info.pNext = &timeline;
        coronaHardwareCheck(vkCreateSemaphore(device, &info, nullptr, &gate.semaphore));
        VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        wait.semaphore = gate.semaphore;
        wait.value = 1;
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        const auto before = allocations();
        for (uint32_t i = 0; i < blocked.size(); ++i) {
            auto target = layers[i + 1];
            expect(heldSlots.insert(slot(target)).second, "a submitted view must keep its descriptor slot");
            blocked[i] = std::make_unique<HardwareExecutor>();
            auto& executor = *blocked[i];
            auto& state = HardwareBackendAccess::state(executor);
            state.backend.waitSemaphores.push_back(wait);
            executor << source.copyTo(target);
            owners[i] = std::get<RecordedCommand>(state.pending.front()).owner;
            auto dependency = std::make_shared<int>(42);
            dependencies[i] = dependency;
            executor.commit(std::move(dependency));
        }
        buffer = {};
        view = {};
        expect(allocations() + 1 == before, "a completed buffer must not wait for unrelated submissions");
        view = layers[0];
        expect(slot(view) == available, "completed views can reuse their slot during unrelated work");

        std::cerr << "GPU: injecting a failed wait and two executor teardown failures\n";
        {
            // Only this single-threaded test calls Volk during injection.
            struct WaitFailure {
                PFN_vkWaitSemaphores original = std::exchange(vkWaitSemaphores, fail_timeline_wait);
                ~WaitFailure() { vkWaitSemaphores = original; }
            } failure;
            expect(throws<std::runtime_error>([&] { blocked.front()->wait(); }) && !owners.front().expired(),
                   "an unsuccessful wait leaves the command alive");
            for (auto& executor : blocked) executor.reset();
        }
        context->collectCompletedSubmissions();
        for (size_t i = 0; i < owners.size(); ++i)
            expect(!owners[i].expired() && !dependencies[i].expired(),
                   "failed teardown must retain each in-flight command, view and host dependency");
    }
    completed.wait(); // Normal executor activity collects completed orphaned batches.
    for (size_t i = 0; i < owners.size(); ++i)
        expect(owners[i].expired() && dependencies[i].expired(),
               "orphaned commands must release after their own submissions complete");
    const auto first = layers[1], second = layers[2];
    expect(std::set{slot(first), slot(second)} == heldSlots, "completion returns both submitted view slots");
}

void test_resource_capabilities()
{
    using Format = HardwareImage::Format;
    using Usage = HardwareImage::Usage;
    const auto caps = ComputePipeline<>::capabilities();
    const auto capacity = caps.bindlessCapacity[RuntimeShaderLayout::sampledImageSet];
    auto& manager = getHardwareContext().getMainDevice()->resourceManager;
    for (uint32_t i = 0; i < RuntimeShaderLayout::tableCount; ++i)
        expect(caps.bindlessCapacity[i] && caps.bindlessCapacity[i] == manager.bindlessDescriptors[i].capacity,
               "reported capacity must match each allocated table");

    // Keep more than the former 10k limit live without allocating 10k separate images.
    const auto count = std::min(capacity, 10001u);
    std::vector<HardwareImage> views;
    std::vector<bool> seen(capacity);
    for (uint32_t i = 0; i < count;) {
        HardwareImage array(1, 1, Format::RGBA8_UNORM, Usage::SampledImage, 256);
        for (uint32_t layer = 0; layer < 256 && i < count; ++layer, ++i) {
            auto& view = views.emplace_back(array[layer]);
            const auto index = manager.storeSampledDescriptor(*ResourceManager::get(view));
            expect(uint32_t(index) < capacity && !seen[index], "sampled descriptors must occupy distinct in-range slots");
            seen[index] = true;
        }
    }
    expect(caps.deviceLocalMemoryBytes &&
           ComputePipeline<>::capabilities().deviceLocalMemoryBytes == caps.deviceLocalMemoryBytes,
           "creating images must not change the device-local heap total");
    expect(HardwareImage::supportsFormat(Format::RGBA8_UNORM, Usage::SampledImage, true) &&
           !HardwareImage::supportsFormat(Format::RGBA8_UINT, Usage::SampledImage, true) &&
           !HardwareImage::supportsFormat(Format::BC7_UNORM, Usage::StorageImage),
           "format support must distinguish linear sampling and storage");
    std::cout << "Device-local bytes " << caps.deviceLocalMemoryBytes << ", sampled views " << views.size() << '\n';
    for (const auto format : {Format::BC7_UNORM, Format::BC7_SRGB}) {
        if (!HardwareImage::supportsFormat(format, Usage::SampledImage, true)) continue;
        HardwareImage image(HardwareImage::CreateInfo{4, 4, format, Usage::SampledImage, 1, 1, false, true});
        std::array<uint32_t, 4> block{0x40, 42, 8, 15}, actual{};
        HardwareBuffer output(actual, HardwareBuffer::Usage::StorageBuffer);
        HardwareExecutor gpu;
        (gpu << image.copyFrom(block.data()) << image.copyTo(output)).commit().wait();
        expect(output.copyToData(actual) && block == actual, "BC7 block round trip");
    }
}

void test_padded_storage_buffer()
{
    const std::array<uint8_t, 7> input{1, 7, 9, 3, 0, 2, 8};
    constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;
    for (bool dedicated : {true, false}) {
        HardwareBuffer source(input, storage, dedicated);
        std::array<uint8_t, 8> result{};
        result.back() = 0xa5;
        HardwareBuffer output(result, storage, dedicated);
        expect(ResourceManager::get(source)->bufferAllocInfo.size >= result.size(),
               "storage allocation must include the final shader word");
        expect(!source.copyToData(result), "host reads must not expose storage padding");
        HardwareExecutor gpu;
        expect(throws<std::out_of_range>([&] { gpu << source.copyTo(output, 0, 0, result.size()); }),
               "GPU copies must reject a range that includes storage padding");
        (gpu << source.copyTo(output)).commit().wait();
        expect(output.copyToData(result) && std::ranges::equal(input, std::span(result).first(input.size())) &&
                   result.back() == 0xa5,
               "a whole-buffer copy must preserve the bytes beyond the logical source size");
    }
}

void test_compute_timestamps()
{
    using Pool = HardwareExecutor::TimestampPool;
    HardwareExecutor gpu;
    std::array<uint64_t, 3> ticks{};
    const Pool disabled(0);
    gpu << disabled.write(0);
    expect(!disabled.supported() && !disabled.read(ticks) && HardwareBackendAccess::state(gpu).pending.empty(),
           "an unavailable timestamp pool records no work");

    const Pool pool(3);
    if (!pool.supported()) return;
    expect(pool.periodNs() > 0 && pool.validMask() && throws<std::out_of_range>([&] { (void)pool.write(3); }),
           "timestamp capabilities and index bounds");
    auto buffer = HardwareBuffer::deviceLocal(1024, 4, HardwareBuffer::Usage::StorageBuffer);
    const auto first = pool.write(0);
    for (unsigned round = 0; round < 2; ++round) {
        gpu << first << buffer.fill(1) << pool.write(1);
        if (!round) gpu << pool.write(2);
        gpu.commit().wait();
        expect(pool.read(std::span(ticks).first(2)) &&
               ((ticks[1] - ticks[0]) & pool.validMask()) <= pool.validMask() / 2,
               "completed timestamps are ordered within a compute submission");
        expect(pool.read(ticks) == (round == 0), "reset must invalidate unused timestamps on reuse");
    }
    gpu << Pool(1).write(0);
    gpu.commit().wait(); // The queued command owns the pool until GPU completion.
}

void test_gpu()
{
    std::cerr << "GPU: initializing buffers\n";
    const std::array<uint32_t, 8> input{10, 20, 30, 40, 50, 60, 70, 80};
    const std::array<uint32_t, 8> zeros{};
    HardwareBuffer source(input, HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer destination(zeros, HardwareBuffer::Usage::StorageBuffer);
    HardwareExecutor executor;
    auto& backend = HardwareBackendAccess::state(executor).backend;
    auto& pending = HardwareBackendAccess::state(executor).pending;
    HardwareBuffer emptyBuffer;
    HardwareImage emptyImage;
    executor << emptyBuffer.copyTo(emptyBuffer) << emptyBuffer.copyTo(emptyImage)
             << emptyImage.copyTo(emptyImage) << emptyImage.copyTo(emptyBuffer) << emptyImage.copyFrom(nullptr);
    expect(pending.empty(), "empty resources and a null image upload record no GPU work");
    const auto emptyUpload = emptyBuffer.createDeviceLocal(HardwareBuffer::Usage::StorageBuffer, nullptr, 0, sizeof(uint32_t));
    executor << emptyUpload;
    expect(!emptyBuffer && emptyBuffer.getElementCount() == 0 &&
           emptyBuffer.getElementSize() == sizeof(uint32_t) && pending.empty(),
           "a zero-element device-local buffer preserves its dimensions without recording an upload");
    std::array<uint32_t, 8> output{};
    {
        HardwareBuffer intermediate(zeros, HardwareBuffer::Usage::StorageBuffer);
        executor << source.copyTo(intermediate);
        executor.wait().wait(nullptr).wait(&executor);
        expect(!backend.getSubmissionPoint() && pending.size() == 1,
               "waiting before the first commit leaves the copy queued");

        const auto expectCompletedCopy = [&](HardwareExecutor& waited, const auto& expected) {
            expect(&waited == &executor && backend.deferredReleaseQueue.empty() && pending.size() == 1 &&
                   intermediate.copyToData(output) && output == expected,
                   "a host wait completes the submitted copy and preserves the next queued copy");
        };
        executor.commit();
        executor << destination.copyTo(intermediate);
        expectCompletedCopy(executor.wait(), input);
        executor.commit();
        executor << source.copyTo(intermediate);
        expectCompletedCopy(executor.wait(nullptr), zeros);
        executor.commit();
        executor << destination.copyTo(intermediate);
        expectCompletedCopy(executor.wait(&executor), input);

        executor.commit();
        HardwareExecutor consumer;
        HardwareBuffer readback(input, HardwareBuffer::Usage::StorageBuffer);
        consumer.wait(&executor) << intermediate.copyTo(readback);
        expect(!backend.deferredReleaseQueue.empty() && !HardwareBackendAccess::state(consumer).backend.getSubmissionPoint(),
               "waiting on another executor leaves its submitted work retained and the consumer unsubmitted");
        consumer.commit().wait();
        expect(readback.copyToData(output) && output == zeros, "the consumer reads the producer's latest copy");
    }
    {
        HardwareDisplayer display;
        expect(!display.hasPresentedFrame(), "a fresh display has no presented frame");
        HardwareImage target(4, 2, HardwareImage::Format::RGBA8_UNORM);
        HardwareBuffer first(zeros, HardwareBuffer::Usage::StorageBuffer);
        HardwareBuffer second(input, HardwareBuffer::Usage::StorageBuffer);
        HardwareExecutor producer, consumer;
        const auto frame = display(target);
        {
            HardwareDisplayer moved(std::move(display));
            expect(!display.hasPresentedFrame() && !moved.hasPresentedFrame(),
                   "moving an unused display does not create a presented frame");
            producer << source.copyTo(target) << frame << target.copyTo(first)
                     << moved(emptyImage) << display(target) << target.copyFrom(zeros.data())
                     << frame << target.copyTo(second);
        }
        expect(!HardwareBackendAccess::state(producer).backend.getSubmissionPoint(),
               "enqueueing saved and immediate display commands does not submit");
        producer.commit();
        consumer.wait(&producer) << frame;
        consumer.commit();
        expect(HardwareBackendAccess::state(consumer).backend.getSubmissionPoint().value != 0,
               "a display-only commit publishes its dependency even when the frame is skipped");
        executor.wait(&consumer) << first.copyTo(destination);
        executor.commit().wait();
        expect(destination.copyToData(output) && output == input && second.copyToData(output) && output == zeros,
               "copies around skipped frames execute in order across replay and a display-only consumer commit");
    }
    std::cerr << "GPU: buffer copy/readback\n";
    {
        const auto copy = [&] {
            HardwareBuffer upload(input, HardwareBuffer::Usage::StorageBuffer);
            HardwareBuffer alias = upload;
            upload = destination;
            HardwareBuffer moved = std::move(alias);
            expect(!alias, "moving a buffer clears the source handle");
            return moved.copyTo(destination);
        }();
        executor << copy;
        HardwareExecutor moved(std::move(executor));
        moved.commit();
        executor = std::move(moved);
        executor.wait();
        expect(destination.copyToData(output.data(), sizeof(output)), "buffer readback");
        expect(output == input, "executor moves preserve queued copies and their submission");

        std::cerr << "GPU: deferred resource lifetime\n";
        expect(destination.copyFromData(zeros.data(), sizeof(zeros)), "clear destination before reusing copy");
        executor << copy;
    }
    executor.commit().wait();
    expect(destination.copyToData(output.data(), sizeof(output)) && output == input,
           "a reused copy retains its temporary source after all command handles are released");

    expect(destination.copyFromData(zeros.data(), sizeof(zeros)), "clear destination");
    executor << source.copyTo(destination, sizeof(uint32_t), 3 * sizeof(uint32_t), 2 * sizeof(uint32_t));
    executor.commit().wait();
    expect(destination.copyToData(output.data(), sizeof(output)), "partial copy readback");
    expect(output == std::array<uint32_t, 8>{0, 0, 0, 20, 30, 0, 0, 0}, "copy preserves byte offsets and size");

    executor << destination.copyTo(destination, 3 * sizeof(uint32_t), 0, 2 * sizeof(uint32_t));
    executor.commit().wait();
    expect(destination.copyToData(output.data(), sizeof(output)), "self copy readback");
    expect(output == std::array<uint32_t, 8>{20, 30, 0, 20, 30, 0, 0, 0}, "disjoint self copy must not deadlock");
    bool rejected = false;
    try { executor << source.copyTo(destination, 0, sizeof(output), sizeof(uint32_t)); }
    catch (const std::out_of_range&) { rejected = true; }
    expect(rejected, "out of bounds copy must be rejected before recording");

    std::cerr << "GPU: image mip/layer round trip\n";
    const std::array<uint32_t, 2> layers{0x11223344, 0x55667788};
    HardwareImage layered(1, 1, HardwareImage::Format::RGBA8_UINT, HardwareImage::Usage::SampledImage, 2);
    executor << layered.copyFrom(&layers[0], 0) << layered.copyFrom(&layers[1], 1);
    executor << layered.copyTo(destination, 0) << layered.copyTo(destination, 1, 0, sizeof(uint32_t));
    executor.commit().wait();
    std::array<uint32_t, 2> copiedLayers{};
    expect(destination.copyToData(copiedLayers.data(), sizeof(copiedLayers)) && copiedLayers == layers,
           "explicit uploads preserve both array layers in one submission");
    VkFormatProperties bc1{};
    vkGetPhysicalDeviceFormatProperties(getHardwareContext().getMainDevice()->deviceManager.getPhysicalDevice(),
                                        VK_FORMAT_BC1_RGB_UNORM_BLOCK, &bc1);
    if (bc1.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) {
        std::cerr << "GPU: BC1 upload/readback\n";
        const std::array<uint32_t, 4> blocks{1, 2, 3, 4};
        HardwareImage compressed(5, 3, HardwareImage::Format::BC1_RGB_UNORM);
        executor << compressed.copyFrom(blocks.data()) << compressed.copyTo(destination);
        executor.commit().wait();
        std::array<uint32_t, 4> copiedBlocks{};
        expect(destination.copyToData(copiedBlocks.data(), sizeof(copiedBlocks)) && copiedBlocks == blocks,
               "odd-sized BC1 upload rounds up to two whole blocks");
    }
    struct RetryCommand : CommandRecordVulkan {
        bool fail = true;
        ExecutorType getExecutorType() override { return ExecutorType::Graphics; }
        void resolveResourceUses(ResourceAccessList&) override {}
        void commitCommand(HardwareExecutorVulkan&) override {
            if (fail) throw std::runtime_error("injected recording failure");
        }
    };
    auto retry = std::make_shared<RetryCommand>();
    const auto previous = backend.getSubmissionPoint();
    const auto waitCount = backend.waitSemaphores.size();
    backend.wait(previous).record(retry.get(), retry);
    try { backend.commit(); } catch (const std::runtime_error&) {}
    expect(backend.commandList.size() == 1 && backend.getSubmissionPoint().queue == previous.queue &&
           backend.getSubmissionPoint().value == previous.value && backend.waitSemaphores.size() == waitCount,
           "failed recording preserves the previous completion point and does not duplicate waits");
    retry->fail = false;
    backend.commit();
    executor.wait();
    expect(backend.commandList.empty(), "retry consumes the recorded command");

    HardwareBuffer prefix(zeros, HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer suffix(zeros, HardwareBuffer::Usage::StorageBuffer);
    HardwareImage frame(4, 2, HardwareImage::Format::RGBA8_UNORM);
    executor << source.copyTo(prefix) << HardwareDisplayer{}(frame);
    retry->fail = true;
    pending.emplace_back(RecordedCommand{*retry, retry});
    executor << source.copyTo(suffix);
    bool failed = false;
    try { executor.commit(); } catch (const std::runtime_error&) { failed = true; }
    executor.wait();
    expect(failed && prefix.copyToData(output) && output == input && suffix.copyToData(output) && output == zeros,
           "a skipped frame submits its prefix even if recording the suffix fails");
    expect(prefix.copyFromData(zeros.data(), sizeof(zeros)), "reset the completed prefix before retry");
    retry->fail = false;
    executor.commit().wait();
    expect(prefix.copyToData(output) && output == zeros && suffix.copyToData(output) && output == input,
           "retry submits the suffix exactly once and leaves the completed prefix alone");

    HardwareImage::CreateInfo imageInfo(4, 4, HardwareImage::Format::RGBA8_UINT);
    imageInfo.arrayLayers = 2;
    imageInfo.mipLevels = 2;
    HardwareImage image(imageInfo);
    HardwareImage view;
    {
        HardwareImage imageCopy(imageInfo);
        executor << source.copyTo(image, sizeof(uint32_t), 0, 1);
        executor << image.copyTo(imageCopy, 0, 1, 1, 1);
        auto mip = imageCopy[1][1];
        view = mip;
        mip = imageCopy[0][1];
        executor << mip.copyFrom(zeros.data());
        executor.commit().wait();
    }
    const auto readView = view.copyTo(destination, 0, 0, 2 * sizeof(uint32_t));
    view = {};
    for (int run = 0; run < 2; ++run) {
        expect(destination.copyFromData(zeros.data(), sizeof(zeros)), "clear the destination before each view copy");
        executor << readView;
        executor.commit().wait();
        expect(destination.copyToData(output) && output == std::array<uint32_t, 8>{0, 0, 20, 30, 40, 50, 0, 0},
               "the saved copy retains the original layer and mip after all its image handles are released");
    }

    executor << image.copyFrom(input.data(), 0, 1) << image.copyTo(destination, 0, 1);
    executor.commit().wait();
    std::array<uint32_t, 4> mipPixels{};
    expect(destination.copyToData(mipPixels.data(), sizeof(mipPixels)) &&
           std::ranges::equal(mipPixels, std::span(input).first(mipPixels.size())),
           "staged upload retains its buffer and writes the selected image mip");
}
}

int main(int argc, char** argv)
{
#if defined(_MSC_VER) && defined(_DEBUG)
    // Report native assertions to CTest instead of opening an unattended dialog.
    _set_error_mode(_OUT_TO_STDERR);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
    try
    {
        const std::string_view mode = argc == 2 ? argv[1] : "";
        if (mode == "--gpu")
        {
            if (!has_vulkan_14_device())
            {
                std::cout << "SKIP: no Vulkan 1.4 loader/device\n";
                return 77;
            }
            test_device_local_buffers();
            test_submission_lifetime();
            test_resource_capabilities();
            test_padded_storage_buffer();
            test_compute_timestamps();
            test_gpu();
            test_present_retry();
        }
        else
            test_cpu();
        std::cout << "Hardware API checks passed\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
