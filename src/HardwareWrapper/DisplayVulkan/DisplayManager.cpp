#include "DisplayManager.h"
#include "HardwareWrapper/SubmissionTrace.h"
#include "PresentTiming.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <filesystem>
#include <fstream>
#include <iomanip>

#include "HardwareWrapper/HardwareVulkan/ResourceAccess.h"
#include "HardwareWrapper/HardwareVulkan/ResourceCommand.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include <new>

#if defined(__APPLE__)
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#endif

namespace {
struct PresentProfileOutput
{
    std::mutex mutex;
    std::ofstream file;
    std::int64_t frequency{1000000000};

    explicit PresentProfileOutput(const char* path) : file(std::filesystem::u8path(path))
    {
        if (!file) throw std::runtime_error("Cannot open HORIZON_PRESENT_PROFILE output");
#ifdef _WIN32
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        frequency = value.QuadPart;
#endif
        file << "surface,stream,swapchain_generation,present_index,present_qpc,qpc_frequency,result,interval_ms,width,height\n"
             << std::setprecision(17);
        file.flush();
    }
};

std::shared_ptr<PresentProfileOutput> presentProfileOutput()
{
    static const auto output = []() -> std::shared_ptr<PresentProfileOutput> {
        const char* path = std::getenv("HORIZON_PRESENT_PROFILE");
        return path && *path ? std::make_shared<PresentProfileOutput>(path) : nullptr;
    }();
    return output;
}

struct PresentImageCommand final : CommandRecordVulkan
{
    ResourceManager::ImageHardwareWrap& source;
    VkImage target;
    ktm::uvec2 extent;

    PresentImageCommand(ResourceManager::ImageHardwareWrap& src, VkImage dst, ktm::uvec2 size)
        : source(src), target(dst), extent(size) {}

    ExecutorType getExecutorType() override { return ExecutorType::Graphics; }

    void resolveResourceUses(ResourceAccessList& uses) override
    {
        const auto descriptors = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        uses.image(source, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
            (source.imageUsage & descriptors) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            {source.aspectMask, source.baseMipLevel, 1, source.baseArrayLayer, 1});
    }

    void commitCommand(HardwareExecutorVulkan& executor) override
    {
        const VkCommandBuffer cb = executor.currentRecordQueue->commandBuffer;
        // The blit overwrites the entire acquired image. Chain its first transition to the acquire wait.
        VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = target;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(cb, &dependency);

        VkImageBlit region{};
        region.srcSubresource = {source.aspectMask, source.baseMipLevel, source.baseArrayLayer, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.srcOffsets[1] = {static_cast<int32_t>(source.imageSize.x), static_cast<int32_t>(source.imageSize.y), 1};
        region.dstOffsets[1] = {static_cast<int32_t>(extent.x), static_cast<int32_t>(extent.y), 1};
        vkCmdBlitImage(cb, source.imageHandle, source.imageLayout, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &region, source.imageSize == extent ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);

        barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
        barrier.dstAccessMask = VK_ACCESS_2_NONE;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier2(cb, &dependency);
    }
};
}

struct DisplayManager::PresentProfile
{
    std::shared_ptr<PresentProfileOutput> output;
    PresentTiming timing;
    std::uint64_t index{};
    std::uint64_t stream;

    explicit PresentProfile(std::shared_ptr<PresentProfileOutput> destination)
        : output(std::move(destination)), timing(output->frequency)
    {
        static std::atomic<std::uint64_t> nextStream{};
        stream = ++nextStream;
    }

    void record(void* surface, std::int64_t timestamp, VkResult result, ktm::uvec2 extent)
    {
        const auto interval = timing.record(timestamp, result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR);
        // File I/O stays outside the presentation queue's mutex.
        std::lock_guard lock(output->mutex);
        auto& file = output->file;
        file << reinterpret_cast<std::uintptr_t>(surface) << ',' << stream
             << ',' << timing.generation() << ',' << ++index << ',' << timestamp << ',' << output->frequency
             << ',' << static_cast<int>(result) << ',';
        if (interval) file << *interval;
        file << ',' << extent.x << ',' << extent.y << '\n';
        file.flush();
        if (!file) throw std::runtime_error("Cannot write HORIZON_PRESENT_PROFILE output");
    }
};

struct DisplayManager::CrossDeviceTransfer
{
    CrossDeviceTransfer() = default;
    CrossDeviceTransfer(const CrossDeviceTransfer&) = delete;
    CrossDeviceTransfer& operator=(const CrossDeviceTransfer&) = delete;

    ResourceManager::ImageHardwareWrap image{};
    ResourceManager::BufferHardwareWrap srcStaging{}, dstStaging{};
    size_t alignment{alignof(std::max_align_t)};
    void* hostBuffer{};

    ~CrossDeviceTransfer()
    {
        // Both imports must be released before their host allocation. A lost
        // device abandons its import, so keep the backing memory in that case.
        bool abandonedImport = false;
        for (auto* staging : {&srcStaging, &dstStaging})
        {
            if (!staging->bufferHandle) continue;
            if (staging->device->isDeviceLost())
            {
                abandonedImport = true;
                continue;
            }
            vkDestroyBuffer(staging->device->getLogicalDevice(), staging->bufferHandle, nullptr);
            vmaFreeMemory(staging->resourceManager->vmaAllocator, staging->bufferAlloc);
        }
        if (hostBuffer && !abandonedImport)
            ::operator delete(hostBuffer, std::align_val_t(alignment));
        if (image.resourceManager)
            image.resourceManager->destroyImage(image);
    }
};

DisplayManager::DisplayManager(uint32_t imageCount, bool vsync)
    : requestedImageCount(imageCount), vsync(vsync) {}

DisplayManager::~DisplayManager()
{
    try
    {
        cleanUpDisplayManager();
    }
    catch (const std::exception& error)
    {
        // There is no retry after destruction. Leave unconfirmed WSI handles
        // untouched. Submitted batches still own all transfer resources.
        CFW_LOG_ERROR("Cannot drain display during teardown: {}", error.what());
    }
}

void DisplayManager::cleanUpDisplayManager()
{
    VkDevice device = (displayDevice ? displayDevice->deviceManager.getLogicalDevice() : VK_NULL_HANDLE);

    if (device != VK_NULL_HANDLE)
    {
        // WSI owns the swapchain and its binary semaphores beyond the blit.
        // On a failed wait, retry cleanup before presenting another frame.
        displaySurface = nullptr;
        const auto status = displayDevice->deviceManager.waitIdle();
        if (status != VK_ERROR_DEVICE_LOST) coronaHardwareCheck(status);
    }
    displayDeviceExecutor.reset();

    // 按照正确的顺序清理资源
    cleanupSyncObjects();
    transfer.reset();
    swapChainImages.clear();

    // 清理交换链
    if (swapChain != VK_NULL_HANDLE && device != VK_NULL_HANDLE)
    {
        vkDestroySwapchainKHR(device, swapChain, nullptr);
        swapChain = VK_NULL_HANDLE;
    }

    // 清理 Surface（使用实例销毁）
    if (vkSurface != VK_NULL_HANDLE)
    {
        vkDestroySurfaceKHR(getHardwareContext().getVulkanInstance(), vkSurface, nullptr);
        vkSurface = VK_NULL_HANDLE;
    }

    // 清理状态
    presentQueue = nullptr;
    displayDevice.reset();
    displaySurface = nullptr;
    displaySize = {0, 0};
    currentFrame = 0;
}

void DisplayManager::cleanupSyncObjects()
{
    VkDevice device = displayDevice ? displayDevice->deviceManager.getLogicalDevice() : VK_NULL_HANDLE;
    if (device == VK_NULL_HANDLE)
        return;

    acquireConsumed.clear();

    for (auto &sem : imageAvailableSemaphores)
    {
        if (sem != VK_NULL_HANDLE)
        {
            vkDestroySemaphore(device, sem, nullptr);
        }
    }
    imageAvailableSemaphores.clear();

    for (auto &sem : renderFinishedSemaphores)
    {
        if (sem != VK_NULL_HANDLE)
        {
            vkDestroySemaphore(device, sem, nullptr);
        }
    }
    renderFinishedSemaphores.clear();
}

bool DisplayManager::initDisplayManager(void *surface)
{
    try
    {
        createVkSurface(surface);
        choosePresentDevice();

        if (!displayDevice || !presentQueue)
        {
            throw std::runtime_error("Failed to find suitable present device/queue");
        }

        createSwapChain();
        createSyncObjects();
        return true;
    }
    catch (const std::exception &e)
    {
        // 初始化失败时清理
        cleanUpDisplayManager();
        return false;
    }
}

void DisplayManager::createSyncObjects()
{
    const size_t imageCount = swapChainImages.size();
    if (imageCount == 0)
    {
        throw std::runtime_error("Cannot create sync objects: no swapchain images");
    }

    imageAvailableSemaphores.resize(imageCount);
    renderFinishedSemaphores.resize(imageCount);
    acquireConsumed.resize(imageCount);

    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    VkDevice device = displayDevice->deviceManager.getLogicalDevice();

    for (auto& semaphore : imageAvailableSemaphores)
        coronaHardwareCheck(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &semaphore));
    for (auto& semaphore : renderFinishedSemaphores)
        coronaHardwareCheck(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &semaphore));
}

void DisplayManager::createVkSurface(void *surface)
{
    if (surface == nullptr)
    {
        throw std::runtime_error("Surface pointer is null");
    }

#if _WIN32 || _WIN64
    VkWin32SurfaceCreateInfoKHR createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    createInfo.hwnd = static_cast<HWND>(surface);
    createInfo.hinstance = GetModuleHandle(nullptr);

    auto instance = getHardwareContext().getVulkanInstance();
    auto createSurface = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(
        vkGetInstanceProcAddr(instance, "vkCreateWin32SurfaceKHR"));
    if (!createSurface) throw std::runtime_error("VK_KHR_win32_surface is unavailable");
    coronaHardwareCheck(createSurface(instance,
                                                &createInfo,
                                                nullptr,
                                                &vkSurface));

#elif __APPLE__
    // 窗口表面需要 CAMetalLayer，缺少时补一层
    // （vkCreateMetalSurfaceEXT 通过 pLayer 传入）。
    NSView *metalView = (__bridge NSView *)surface;
    CAMetalLayer *metalLayer = (CAMetalLayer *)metalView.layer;
    if (![metalLayer isKindOfClass:[CAMetalLayer class]])
    {
        metalLayer = [CAMetalLayer layer];
        metalLayer.device = MTLCreateSystemDefaultDevice();
        metalLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        [metalView setWantsLayer:YES];
        [metalView setLayer:metalLayer];
    }

    VkMetalSurfaceCreateInfoEXT createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT;
    createInfo.pLayer = metalLayer;

    auto instance = getHardwareContext().getVulkanInstance();
    auto createSurface = reinterpret_cast<PFN_vkCreateMetalSurfaceEXT>(
        vkGetInstanceProcAddr(instance, "vkCreateMetalSurfaceEXT"));
    if (!createSurface) throw std::runtime_error("VK_EXT_metal_surface is unavailable");
    coronaHardwareCheck(createSurface(instance,
                                                &createInfo,
                                                nullptr,
                                                &vkSurface));
#elif __linux__
    // The engine passes the X11 window id as the opaque surface handle. The WSI
    // only needs the id, so this opens its own display connection and leaves
    // SDL's connection private to the window owner.
    static Display *x11Display = XOpenDisplay(nullptr);
    if (x11Display == nullptr)
    {
        throw std::runtime_error("Cannot open an X display for the presentation surface");
    }

    VkXlibSurfaceCreateInfoKHR createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
    createInfo.dpy = x11Display;
    createInfo.window = static_cast<Window>(reinterpret_cast<uintptr_t>(surface));

    auto instance = getHardwareContext().getVulkanInstance();
    auto createSurface = reinterpret_cast<PFN_vkCreateXlibSurfaceKHR>(
        vkGetInstanceProcAddr(instance, "vkCreateXlibSurfaceKHR"));
    if (!createSurface) throw std::runtime_error("VK_KHR_xlib_surface is unavailable");
    coronaHardwareCheck(createSurface(instance,
                                                &createInfo,
                                                nullptr,
                                                &vkSurface));
#endif
}

void DisplayManager::choosePresentDevice()
{
    const auto renderDevice = getHardwareContext().getMainDevice();
    for (const auto& device : getHardwareContext().getAllDevices())
    {
        const auto* queue = device->deviceManager.findPresentQueue(vkSurface, blitQueueFamily);
        if (!queue) continue;
        displayDevice = device;
        presentQueue = queue;
        if (device == renderDevice) break;
    }

    if (!displayDevice || !presentQueue)
    {
        throw std::runtime_error("Failed to find suitable present device");
    }

    if (displayDevice != renderDevice)
        displayDeviceExecutor = std::make_unique<HardwareExecutorVulkan>(displayDevice);
}

void DisplayManager::createSwapChain()
{
    VkSurfaceCapabilitiesKHR capabilities;
    VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
        displayDevice->deviceManager.getPhysicalDevice(), vkSurface, &capabilities);

    if (result != VK_SUCCESS)
    {
        throw std::runtime_error("Failed to get surface capabilities");
    }

    displaySize = ktm::uvec2{std::clamp(capabilities.currentExtent.width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width),
                             std::clamp(capabilities.currentExtent.height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height)};

    // 选择 Surface Format
    uint32_t formatCount;
    vkGetPhysicalDeviceSurfaceFormatsKHR(displayDevice->deviceManager.getPhysicalDevice(),
                                         vkSurface, &formatCount, nullptr);

    if (formatCount == 0)
    {
        throw std::runtime_error("No surface formats available");
    }

    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    vkGetPhysicalDeviceSurfaceFormatsKHR(displayDevice->deviceManager.getPhysicalDevice(),
                                         vkSurface, &formatCount, formats.data());

    surfaceFormat = formats[0];
    for (const auto &availableFormat : formats)
    {
        if (availableFormat.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) continue;
        // The blit handles channel order. Prefer an sRGB destination even
        // when the window system exposes only the BGRA variant.
        if (availableFormat.format == VK_FORMAT_B8G8R8A8_SRGB)
            surfaceFormat = availableFormat;
        if (availableFormat.format == VK_FORMAT_R8G8B8A8_SRGB)
        {
            surfaceFormat = availableFormat;
            break;
        }
    }

    // 选择 Present Mode
    //
    // FIFO (vsync) is the default: the engine presents from its own tick loop, and
    // MAILBOX -- the previous default -- lets a present land while the compositor is
    // reading the previous image, which shows up on X11 as a horizontal tear band
    // that wanders up and down. CORONA_VK_PRESENT_MODE=mailbox|immediate|fifo keeps
    // the old modes reachable for experiments.
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    VkPresentModeKHR preferredMode = vsync ? presentMode : VK_PRESENT_MODE_IMMEDIATE_KHR;
    if (const char *requested = std::getenv("CORONA_VK_PRESENT_MODE"))
    {
        if (std::strcmp(requested, "mailbox") == 0)
            preferredMode = VK_PRESENT_MODE_MAILBOX_KHR;
        else if (std::strcmp(requested, "immediate") == 0)
            preferredMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        else if (std::strcmp(requested, "fifo") == 0)
            preferredMode = VK_PRESENT_MODE_FIFO_KHR;
    }

    uint32_t presentModeCount;
    vkGetPhysicalDeviceSurfacePresentModesKHR(displayDevice->deviceManager.getPhysicalDevice(),
                                              vkSurface, &presentModeCount, nullptr);

    if (presentModeCount > 0)
    {
        std::vector<VkPresentModeKHR> presentModes(presentModeCount);
        vkGetPhysicalDeviceSurfacePresentModesKHR(displayDevice->deviceManager.getPhysicalDevice(),
                                                  vkSurface, &presentModeCount, presentModes.data());

        for (const auto &mode : presentModes)
        {
            if (!vsync && preferredMode == VK_PRESENT_MODE_IMMEDIATE_KHR && mode == VK_PRESENT_MODE_MAILBOX_KHR)
                presentMode = mode;
            if (mode == preferredMode)
            {
                presentMode = mode;
                break;
            }
        }
    }

    uint32_t imageCount = requestedImageCount ? std::max(requestedImageCount, capabilities.minImageCount)
                                             : capabilities.minImageCount + 1;
    if (capabilities.maxImageCount > 0 && imageCount > capabilities.maxImageCount)
    {
        imageCount = capabilities.maxImageCount;
    }

    VkSwapchainCreateInfoKHR createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    createInfo.surface = vkSurface;
    createInfo.minImageCount = imageCount;
    createInfo.imageFormat = surfaceFormat.format;
    createInfo.imageColorSpace = surfaceFormat.colorSpace;
    createInfo.imageExtent = {displaySize.x, displaySize.y};
    createInfo.imageArrayLayers = 1;
    createInfo.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);

    if ((capabilities.supportedUsageFlags & createInfo.imageUsage) != createInfo.imageUsage)
    {
        throw std::runtime_error("Swapchain does not support required image usage flags");
    }

    const uint32_t queueFamilies[] = {blitQueueFamily, presentQueue->queueFamilyIndex};
    createInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (queueFamilies[0] != queueFamilies[1])
    {
        createInfo.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        createInfo.queueFamilyIndexCount = 2;
        createInfo.pQueueFamilyIndices = queueFamilies;
    }

    createInfo.preTransform = capabilities.currentTransform;
    createInfo.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    createInfo.presentMode = presentMode;
    createInfo.clipped = VK_TRUE;
    createInfo.oldSwapchain = swapChain;

    VkSwapchainKHR replacement = VK_NULL_HANDLE;
    result = vkCreateSwapchainKHR(displayDevice->deviceManager.getLogicalDevice(),
                                  &createInfo, nullptr, &replacement);
    coronaHardwareCheck(result);
    if (swapChain) vkDestroySwapchainKHR(displayDevice->deviceManager.getLogicalDevice(), swapChain, nullptr);
    swapChain = replacement;
    framePresented = false;
    if (!presentProfile) {
        if (auto output = presentProfileOutput())
            presentProfile = std::make_unique<PresentProfile>(std::move(output));
    }
    if (presentProfile) presentProfile->timing.reset();

    // 获取交换链图像
    const VkDevice device = displayDevice->deviceManager.getLogicalDevice();
    coronaHardwareCheck(vkGetSwapchainImagesKHR(device, swapChain, &imageCount, nullptr));
    swapChainImages.resize(imageCount);
    coronaHardwareCheck(vkGetSwapchainImagesKHR(device, swapChain, &imageCount, swapChainImages.data()));
}

void DisplayManager::recreateSwapChain()
{
    coronaHardwareCheck(displayDevice->deviceManager.waitIdle());

    cleanupSyncObjects();
    swapChainImages.clear();

    createSwapChain();
    createSyncObjects();
    currentFrame = 0;
}

// Only the display backend imports memory. Each device binds its own transfer
// buffer to the same aligned host allocation.
static ResourceManager::BufferHardwareWrap importHostBuffer(
    HardwareContext::HardwareUtils& gpu, VmaAllocator allocator, VkBufferCreateInfo info, void* hostPtr)
{
    const VkDevice device = gpu.deviceManager.getLogicalDevice();
    constexpr auto handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkMemoryHostPointerPropertiesEXT properties{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    coronaHardwareCheck(vkGetMemoryHostPointerPropertiesEXT(device, handleType, hostPtr, &properties));

    VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    external.handleTypes = handleType;
    info.pNext = &external;

    ResourceManager::BufferHardwareWrap buffer{};
    buffer.device = &gpu.deviceManager;
    buffer.resourceManager = &gpu.resourceManager;
    buffer.elementCount = static_cast<uint32_t>(info.size);
    buffer.elementSize = 1;
    buffer.bufferUsage = info.usage;
    coronaHardwareCheck(vkCreateBuffer(device, &info, nullptr, &buffer.bufferHandle));

    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device, buffer.bufferHandle, &requirements);
    VmaAllocationCreateInfo allocation{};
    allocation.memoryTypeBits = properties.memoryTypeBits & requirements.memoryTypeBits;
    if (!allocation.memoryTypeBits)
    {
        vkDestroyBuffer(device, buffer.bufferHandle, nullptr);
        throw std::runtime_error("No compatible memory type for the cross-device display buffer");
    }

    VkImportMemoryHostPointerInfoEXT host{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    host.handleType = handleType;
    host.pHostPointer = hostPtr;
    auto result = vmaAllocateDedicatedMemory(allocator, &requirements, &allocation, &host,
                                              &buffer.bufferAlloc, &buffer.bufferAllocInfo);
    if (result == VK_SUCCESS)
    {
        result = vmaBindBufferMemory(allocator, buffer.bufferAlloc, buffer.bufferHandle);
        if (result != VK_SUCCESS) vmaFreeMemory(allocator, buffer.bufferAlloc);
    }
    if (result != VK_SUCCESS)
    {
        vkDestroyBuffer(device, buffer.bufferHandle, nullptr);
        coronaHardwareCheck(result);
    }
    buffer.bufferAllocInfo.size = info.size;
    return buffer;
}

void DisplayManager::setupCrossDeviceTransfer(const ResourceManager::ImageHardwareWrap &sourceImage)
{
    auto next = std::make_shared<CrossDeviceTransfer>();
    next->image = displayDevice->resourceManager.createImage(
        sourceImage.imageSize, sourceImage.imageFormat, sourceImage.pixelSize, sourceImage.imageUsage);
    VkDeviceSize imageSizeBytes = static_cast<VkDeviceSize>(sourceImage.imageSize.x) *
                                  sourceImage.imageSize.y * sourceImage.pixelSize;

    // 计算对齐要求
    uint64_t requiredAlign = alignof(std::max_align_t);
    {
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hostProps{};
        hostProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT;

        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &hostProps;

        vkGetPhysicalDeviceProperties2(getHardwareContext().getMainDevice()->deviceManager.getPhysicalDevice(), &props2);
        requiredAlign = std::max(requiredAlign, hostProps.minImportedHostPointerAlignment);

        vkGetPhysicalDeviceProperties2(displayDevice->deviceManager.getPhysicalDevice(), &props2);
        requiredAlign = std::max(requiredAlign, hostProps.minImportedHostPointerAlignment);
    }

    // P0 修复：将缓冲区大小向上对齐到 minImportedHostPointerAlignment
    // Vulkan spec 要求 VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT 导入的
    // 宿主内存区域大小必须是 minImportedHostPointerAlignment 的整数倍
    VkDeviceSize alignedSize = (imageSizeBytes + requiredAlign - 1) & ~(requiredAlign - 1);

    next->alignment = requiredAlign;
    next->hostBuffer = ::operator new(alignedSize, std::align_val_t(next->alignment));

    auto createStaging = [&](HardwareContext::HardwareUtils& gpu) {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = alignedSize;
        info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        gpu.resourceManager.setQueueFamilies(info);
        return importHostBuffer(gpu, gpu.resourceManager.vmaAllocator, info, next->hostBuffer);
    };
    next->srcStaging = createStaging(*getHardwareContext().getMainDevice());
    next->dstStaging = createStaging(*displayDevice);
    transfer = std::move(next);
}

VkFormat DisplayManager::prepareSurface(void* surface)
{
    if (displaySurface != surface) {
        if (vkSurface || swapChain) cleanUpDisplayManager();
        if (!surface || !initDisplayManager(surface)) return VK_FORMAT_UNDEFINED;
        displaySurface = surface;
    }
    return surfaceFormat.format;
}

void DisplayManager::displayFrame(void *surface, const HardwareImage& source, HardwareExecutorVulkan& producer)
{
    framePresented = false;
    try
    {
#ifdef _WIN32
        // Avoid a blocking acquire for minimized or zero-sized windows.
        RECT client{};
        if (!GetClientRect(static_cast<HWND>(surface), &client) || IsIconic(static_cast<HWND>(surface)) ||
            client.right == client.left || client.bottom == client.top) return;
#endif
        // 检查是否需要重新初始化
        auto* handle = ResourceManager::get(source);
        if (prepareSurface(surface) == VK_FORMAT_UNDEFINED) return;
        const bool crossDevice = producer.hardwareContext != displayDevice;
        if (crossDevice && (!transfer || transfer->image.imageSize != handle->imageSize ||
                            transfer->image.imageFormat != handle->imageFormat))
            setupCrossDeviceTransfer(*handle);

#ifdef _WIN32
        // Query WSI again on resize; the steady-state path only reads the native client rect.
        if (client.right - client.left != static_cast<LONG>(displaySize.x) ||
            client.bottom - client.top != static_cast<LONG>(displaySize.y))
#endif
        {
            VkSurfaceCapabilitiesKHR caps{};
            const auto status = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(displayDevice->deviceManager.getPhysicalDevice(), vkSurface, &caps);
            if (status == VK_ERROR_SURFACE_LOST_KHR)
            {
                cleanUpDisplayManager();
                return;
            }
            coronaHardwareCheck(status);
            if (!caps.currentExtent.width || !caps.currentExtent.height) return;
            const ktm::uvec2 extent{std::clamp(caps.currentExtent.width, caps.minImageExtent.width, caps.maxImageExtent.width),
                                    std::clamp(caps.currentExtent.height, caps.minImageExtent.height, caps.maxImageExtent.height)};
            if (extent != displaySize) recreateSwapChain();
        }
        VkDevice device = displayDevice->deviceManager.getLogicalDevice();
        // Do not hold the entire scene scheduler behind a busy swapchain. Both
        // early returns leave currentFrame and the binary semaphores untouched.
        constexpr uint64_t retryNs = 1'000'000;
        if (const auto previous = acquireConsumed[currentFrame]; previous && !previous.completed()) {
            const auto status = previous.wait(retryNs);
            if (status == VK_TIMEOUT || status == VK_NOT_READY) return;
            coronaHardwareCheck(status);
        }

        uint32_t imageIndex;
        VkResult result = horizon::detail::observeSubmission(horizon::SubmissionEvent::Kind::Acquire, 0,
            [&] { return vkAcquireNextImageKHR(device, swapChain, retryNs,
                        imageAvailableSemaphores[currentFrame], VK_NULL_HANDLE, &imageIndex); });

        if (result == VK_TIMEOUT || result == VK_NOT_READY) return;
        if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_ERROR_SURFACE_LOST_KHR)
        {
            cleanUpDisplayManager();
            return;
        }
        else if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
        {
            coronaHardwareCheck(result);
            return;
        }

        // Graphics work on this device can share the blit's command buffer.
        if (crossDevice || std::ranges::any_of(producer.commandList, [](const auto& command) {
                return command.type != CommandRecordVulkan::ExecutorType::Graphics;
            }))
            producer.commit();

        std::shared_ptr<void> blitOwner;
        if (crossDevice)
        {
            // The source submission can outlive this display if the upload
            // fails. Retain both sides of the copy in that submission.
            struct CopyOwner
            {
                HardwareImage source;
                std::shared_ptr<CrossDeviceTransfer> transfer;
            };
            auto owner = std::make_shared<CopyOwner>(CopyOwner{source, transfer});
            // Both devices import the same memory. Finish the last read before overwriting it.
            CopyImageToBufferCommand copy(*handle, transfer->srcStaging, 0, 0, 0, 1);
            producer.wait(*displayDeviceExecutor).record(&copy, std::move(owner));
            try
            {
                producer.commit();
            }
            catch (...)
            {
                producer.commandList.pop_back();
                throw;
            }
            displayDeviceExecutor->wait(producer);
            blitOwner = transfer;
        }
        else
            blitOwner = std::make_shared<HardwareImage>(source);

        VkSemaphoreSubmitInfo available{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        available.semaphore = imageAvailableSemaphores[currentFrame];
        available.stageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;
        VkSemaphoreSubmitInfo finished{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        finished.semaphore = renderFinishedSemaphores[imageIndex];
        finished.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

        auto& blit = crossDevice ? *displayDeviceExecutor : producer;
        PresentImageCommand presentImage(crossDevice ? transfer->image : *handle, swapChainImages[imageIndex], displaySize);
        std::optional<CopyBufferToImageCommand> upload;
        const auto commands = blit.commandList.size();
        const auto waits = blit.waitSemaphores.size(), signals = blit.signalSemaphores.size();
        try
        {
            if (crossDevice)
                blit.record(&upload.emplace(transfer->dstStaging, transfer->image, 0, 0, 0, 1), transfer);
            blit.waitSemaphores.push_back(available);
            blit.signalSemaphores.push_back(finished);
            blit.record(&presentImage, std::move(blitOwner));
            blit.commit();
        }
        catch (...)
        {
            // Leave a caller-owned executor free of borrowed WSI commands and semaphores on retry.
            blit.commandList.resize(commands);
            blit.waitSemaphores.resize(waits);
            blit.signalSemaphores.resize(signals);
            throw;
        }
        acquireConsumed[currentFrame] = blit.getSubmissionPoint();
        if (crossDevice)
            producer.wait(blit).commit(true);

        VkPresentInfoKHR presentInfo{};
        presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        presentInfo.waitSemaphoreCount = 1;
        presentInfo.pWaitSemaphores = &renderFinishedSemaphores[imageIndex];
        presentInfo.swapchainCount = 1;
        presentInfo.pSwapchains = &swapChain;
        presentInfo.pImageIndices = &imageIndex;
        VkResult presentResult;
        std::int64_t presentEntry{};
        {
            std::lock_guard lock(*presentQueue->queueMutex);
#ifdef _WIN32
            if (presentProfile) {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                presentEntry = now.QuadPart;
            }
#endif
            presentResult = horizon::detail::observeSubmission(horizon::SubmissionEvent::Kind::Present,
                reinterpret_cast<std::uintptr_t>(presentQueue->vkQueue),
                [&] { return vkQueuePresentKHR(presentQueue->vkQueue, &presentInfo); });
        }
        if (presentProfile && presentEntry != 0)
            presentProfile->record(displaySurface, presentEntry, presentResult, displaySize);
        // SUBOPTIMAL still presented this frame. The replacement swapchain
        // will require its own first frame when prepareSurface creates it.
        framePresented = presentResult == VK_SUCCESS || presentResult == VK_SUBOPTIMAL_KHR;
        if (presentResult == VK_ERROR_OUT_OF_DATE_KHR || presentResult == VK_ERROR_SURFACE_LOST_KHR || presentResult == VK_SUBOPTIMAL_KHR ||
            (presentResult == VK_SUCCESS && result == VK_SUBOPTIMAL_KHR))
        {
            cleanUpDisplayManager();
            return;
        }
        coronaHardwareCheck(presentResult);
        currentFrame = (currentFrame + 1) % imageAvailableSemaphores.size();
    }
    catch (const std::exception &e)
    {
        CFW_LOG_ERROR("Display frame failed: {}", e.what());
        cleanUpDisplayManager();
        throw;
    }
}
