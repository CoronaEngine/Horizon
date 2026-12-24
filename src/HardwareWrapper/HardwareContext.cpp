#include "HardwareContext.h"

#include <algorithm>

#include "HardwareUtilsVulkan.h"
#include "HardwareVulkan/HardwareExecutorVulkan.h"

#include <volk.h>

HardwareContext &getHardwareContext()
{
#ifdef _WIN32
    // A DLL's static destructors run under the loader lock, where calling
    // a partially unloaded Vulkan loader is unsafe.
    static const bool inDll = [] {
        HMODULE module{};
        return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                  reinterpret_cast<LPCWSTR>(&getHardwareContext), &module) &&
               module != GetModuleHandleW(nullptr);
    }();
    if (inDll) {
        static auto* context = new HardwareContext();
        return *context;
    }
#endif
    // Executables tear down the device and its ray tracing resources before the
    // loader unloads the validation layer and its own worker threads.
    static HardwareContext context;
    return context;
}

HardwareContext::HardwareContext()
{
    if (volkInitialize() != VK_SUCCESS)
    {
        throw std::runtime_error("Failed to initialize Volk!");
    }

    prepareFeaturesChain();
    createVkInstance(hardwareCreateInfos);

    volkLoadInstance(vkInstance);

    uint32_t deviceCount = 0;
    vkEnumeratePhysicalDevices(vkInstance, &deviceCount, nullptr);

    if (deviceCount == 0)
    {
        throw std::runtime_error("Failed to find GPUs! Please ensure you have a Vulkan-capable GPU.");
    }

    std::vector<VkPhysicalDevice> devices(deviceCount);
    vkEnumeratePhysicalDevices(vkInstance, &deviceCount, devices.data());

    struct DeviceCandidate
    {
        VkPhysicalDevice physicalDevice;
        VkDriverId driverId;
    };
    std::vector<DeviceCandidate> candidates;
    candidates.reserve(devices.size());
    for (const auto &physicalDevice : devices)
    {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(physicalDevice, &properties);

        if (properties.apiVersion < VK_API_VERSION_1_4)
        {
            CFW_LOG_WARNING("Skipping device '{}' due to Vulkan API {}.{}.{} (< 1.4)",
                            properties.deviceName,
                            VK_VERSION_MAJOR(properties.apiVersion),
                            VK_VERSION_MINOR(properties.apiVersion),
                            VK_VERSION_PATCH(properties.apiVersion));
            continue;
        }

        VkPhysicalDeviceVulkan12Properties driverProperties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
        VkPhysicalDeviceProperties2 properties2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties2.pNext = &driverProperties;
        vkGetPhysicalDeviceProperties2(physicalDevice, &properties2);
        candidates.push_back({physicalDevice, driverProperties.driverID});
    }

    const bool preferKosmicKrisp = std::any_of(candidates.begin(), candidates.end(),
        [](const DeviceCandidate &candidate) { return candidate.driverId == VK_DRIVER_ID_MESA_KOSMICKRISP; });

    hardwareUtils.reserve(candidates.size());
    for (const auto &candidate : candidates)
    {
        if (preferKosmicKrisp && candidate.driverId == VK_DRIVER_ID_MOLTENVK)
        {
            CFW_LOG_DEBUG("Skipping MoltenVK in favor of KosmicKrisp");
            continue;
        }

        auto utils = std::make_shared<HardwareUtils>();
        utils->deviceManager.initDeviceManager(hardwareCreateInfos, vkInstance, candidate.physicalDevice);
        utils->resourceManager.initResourceManager(utils->deviceManager, vkInstance);
        hardwareUtils.push_back(std::move(utils));
    }

    if (hardwareUtils.empty())
    {
        throw std::runtime_error("No Vulkan 1.4-capable GPU found.");
    }

    chooseMainDevice();

    CFW_LOG_DEBUG("Hardware Context initialized with {} device(s)", hardwareUtils.size());
}

HardwareContext::HardwareUtils::HardwareUtils() = default;
HardwareContext::HardwareUtils::~HardwareUtils() = default;

void HardwareContext::HardwareUtils::adoptSubmissions(std::list<DeferredRelease>& submissions) noexcept
{
    std::lock_guard lock(submissionsMutex);
    orphanedSubmissions.splice(orphanedSubmissions.end(), submissions);
    hasOrphans.store(true, std::memory_order_release);
}

void HardwareContext::HardwareUtils::collectCompletedSubmissions() noexcept
{
    while (hasOrphans.load(std::memory_order_acquire))
    {
        // A resource deleter may re-enter the executor. Release owners outside
        // the lock and avoid allocating a temporary list on the recovery path.
        DeferredRelease ready;
        std::lock_guard lock(submissionsMutex);
        const auto it = std::find_if(orphanedSubmissions.begin(), orphanedSubmissions.end(),
                                     [](const auto& batch) { return batch.point.completed(); });
        if (it == orphanedSubmissions.end()) return;
        ready = std::move(*it);
        orphanedSubmissions.erase(it);
        hasOrphans.store(!orphanedSubmissions.empty(), std::memory_order_release);
    }
}

HardwareContext::~HardwareContext()
{
    // A cross-device transfer can own imports on both devices. Quiesce every
    // queue before destroying any submitted owners, allocator or device.
    for (auto& utils : hardwareUtils)
    {
        const auto result = utils->deviceManager.waitIdle();
        if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST)
        {
            // Neither device nor queue waits established completion. At process
            // exit keep all dependent native objects alive rather than free
            // memory still in use by a device.
            std::fprintf(stderr, "GPU shutdown wait failed (%d), abandoning live devices.\n", static_cast<int>(result));
            for (auto& live : hardwareUtils) live->shutdownHold = live;
            return;
        }
    }
    // Release outside list operations. A host dependency may itself own an
    // executor, whose destructor can re-enter collection or hand off more work.
    for (auto& utils : hardwareUtils)
        while (!utils->orphanedSubmissions.empty())
        {
            auto batch = std::move(utils->orphanedSubmissions.front());
            utils->orphanedSubmissions.pop_front();
        }
    for (auto& utils : hardwareUtils)
    {
        utils->resourceManager.cleanUpResourceManager();
        utils->deviceManager.cleanUpDeviceManager();
    }

    hardwareUtils.clear();
    mainDevice.reset();

    cleanupDebugMessenger();

    if (vkInstance != VK_NULL_HANDLE)
    {
        vkDestroyInstance(vkInstance, nullptr);
        vkInstance = VK_NULL_HANDLE;
    }
}

void HardwareContext::prepareFeaturesChain()
{
    // 配置所需实例扩展
    hardwareCreateInfos.requiredInstanceExtensions = [](const VkInstance &, const VkPhysicalDevice &) {
        std::set<const char *> extensions{
            "VK_KHR_surface",
            // VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME,      // 移除: 未使用且部分设备不支持
            // VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, // 移除: surface_maintenance1 的依赖
            VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME,
            VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME};

#if _WIN32 || _WIN64
        extensions.insert(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
#elif __APPLE__
        extensions.insert(VK_EXT_METAL_SURFACE_EXTENSION_NAME);
#elif __linux__
        // Keep Xlib macros out of the backend headers. This only needs the extension name.
        extensions.insert("VK_KHR_xlib_surface");
#endif
        return extensions;
    };

    // 配置所需设备扩展
    hardwareCreateInfos.requiredDeviceExtensions = [](const VkInstance &, const VkPhysicalDevice &) {
        return std::set<const char *>{
            VK_KHR_SWAPCHAIN_EXTENSION_NAME,
            // VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME,  // 移除: 部分 AMD 核显不支持
            VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME,
            VK_KHR_16BIT_STORAGE_EXTENSION_NAME,
            //VK_AMD_GPU_SHADER_HALF_FLOAT_EXTENSION_NAME,
            VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
            VK_EXT_SHADER_SUBGROUP_BALLOT_EXTENSION_NAME,
            VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
            VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
            // Cross-device presentation shares host memory between the two devices.
            VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
            VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME};
    };

    hardwareCreateInfos.requiredDeviceFeatures = [](const VkInstance &, const VkPhysicalDevice &) {
        VkPhysicalDeviceFeatures features{};
        features.multiDrawIndirect = VK_TRUE;
        features.drawIndirectFirstInstance = VK_TRUE;
        features.samplerAnisotropy = VK_TRUE;
        features.textureCompressionBC = VK_TRUE;
        features.textureCompressionASTC_LDR = VK_TRUE;
        features.shaderInt16 = VK_TRUE;
        // DeviceManager intersects these requests with the selected GPU's features.
        features.shaderInt64 = VK_TRUE;
        features.shaderFloat64 = VK_TRUE;
        features.shaderStorageImageExtendedFormats = VK_TRUE;
        features.shaderStorageImageReadWithoutFormat = VK_TRUE;
        features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
        features.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
        features.shaderStorageImageArrayDynamicIndexing = VK_TRUE;
        features.shaderStorageBufferArrayDynamicIndexing = VK_TRUE;
        features.wideLines = VK_TRUE;
        features.fragmentStoresAndAtomics = VK_TRUE;

        VkPhysicalDeviceVulkan11Features features11{};
        features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        features11.storageBuffer16BitAccess = VK_TRUE;
        features11.uniformAndStorageBuffer16BitAccess = VK_TRUE;
        features11.storagePushConstant16 = VK_TRUE;
        // Allow runtime vertex stages to access Vulkan draw parameters when supported.
        features11.shaderDrawParameters = VK_TRUE;

        VkPhysicalDeviceVulkan12Features features12{};
        features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        features12.bufferDeviceAddress = VK_TRUE;
        features12.scalarBlockLayout = VK_TRUE;
        features12.shaderBufferInt64Atomics = VK_TRUE;
        features12.shaderSharedInt64Atomics = VK_TRUE;
        features12.shaderInt8 = VK_TRUE;
        features12.storageBuffer8BitAccess = VK_TRUE;
        features12.uniformAndStorageBuffer8BitAccess = VK_TRUE;
        features12.storagePushConstant8 = VK_TRUE;
        features12.shaderSubgroupExtendedTypes = VK_TRUE;
        features12.shaderStorageImageArrayNonUniformIndexing = VK_TRUE;
        features12.shaderFloat16 = VK_TRUE;
        features12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
        features12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
        features12.shaderUniformBufferArrayNonUniformIndexing = VK_TRUE;
        features12.descriptorBindingUniformBufferUpdateAfterBind = VK_TRUE;
        features12.shaderStorageBufferArrayNonUniformIndexing = VK_TRUE;
        features12.descriptorBindingStorageBufferUpdateAfterBind = VK_TRUE;
        features12.descriptorBindingPartiallyBound = VK_TRUE;
        features12.runtimeDescriptorArray = VK_TRUE;
        features12.descriptorBindingStorageImageUpdateAfterBind = VK_TRUE;
        features12.descriptorBindingVariableDescriptorCount = VK_TRUE;
        features12.descriptorIndexing = VK_TRUE;
        features12.timelineSemaphore = VK_TRUE;
        features12.hostQueryReset = VK_TRUE;

        VkPhysicalDeviceVulkan13Features features13{};
        features13.shaderDemoteToHelperInvocation = VK_TRUE;
        features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        features13.synchronization2 = VK_TRUE;
        features13.maintenance4 = VK_TRUE;

        // 移除: swapchainMaintenance1 特性 (部分 AMD 核显不支持)
        // VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT features_swapchain_maintenance1{};
        // features_swapchain_maintenance1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT;
        // features_swapchain_maintenance1.swapchainMaintenance1 = VK_TRUE;

        return (DeviceFeaturesChain() | features | features11 | features12 | features13);
    };
}

void HardwareContext::createVkInstance(const CreateCallback &initInfo)
{
    const auto inputExtensions = initInfo.requiredInstanceExtensions(vkInstance, nullptr);
    std::vector<const char *> requiredExtensions(inputExtensions.begin(), inputExtensions.end());
    std::vector<const char *> requiredLayers;

#ifdef CABBAGE_ENGINE_DEBUG
    uint32_t layerCount = 0;
    vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
    std::vector<VkLayerProperties> availableLayers(layerCount);
    vkEnumerateInstanceLayerProperties(&layerCount, availableLayers.data());

    const auto validationLayerAvailable = std::any_of(availableLayers.begin(), availableLayers.end(),
                                                      [](const VkLayerProperties &props) {
                                                          return strcmp("VK_LAYER_KHRONOS_validation", props.layerName) == 0;
                                                      });

    if (validationLayerAvailable)
    {
        requiredExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        requiredExtensions.push_back(VK_EXT_DEBUG_REPORT_EXTENSION_NAME);
        requiredLayers.push_back("VK_LAYER_KHRONOS_validation");
    }
#endif

    uint32_t extensionCount = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr);
    std::vector<VkExtensionProperties> availableExtensions(extensionCount);
    vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, availableExtensions.data());

    requiredExtensions.erase(std::remove_if(requiredExtensions.begin(), requiredExtensions.end(),
                                            [&availableExtensions](const char *ext) {
                                                const bool supported = std::any_of(availableExtensions.begin(), availableExtensions.end(),
                                                                                   [ext](const VkExtensionProperties &props) {
                                                                                       return strcmp(ext, props.extensionName) == 0;
                                                                                   });

                                                if (!supported)
                                                {
                                                    CFW_LOG_WARNING("Warning: Instance extension not supported: {}", ext);
                                                }
                                                return !supported;
                                            }),

                             requiredExtensions.end());

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.apiVersion = VK_API_VERSION_1_4;

    VkInstanceCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &appInfo;
    createInfo.enabledExtensionCount = static_cast<uint32_t>(requiredExtensions.size());
    createInfo.ppEnabledExtensionNames = requiredExtensions.data();
    createInfo.enabledLayerCount = static_cast<uint32_t>(requiredLayers.size());
    createInfo.ppEnabledLayerNames = requiredLayers.data();
    createInfo.pNext = nullptr;

#if defined(__APPLE__)
    // MoltenVK 是 portability 驱动。loader 只有在实例显式请求枚举 portability
    // 设备时才会加载它，否则 vkCreateInstance 以 VK_ERROR_INCOMPATIBLE_DRIVER 失败。
    createInfo.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
#endif

#ifdef CABBAGE_ENGINE_DEBUG
    VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo{};
    if (!requiredLayers.empty())
    {
        debugCreateInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        debugCreateInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT |
                                          VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                          VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        debugCreateInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                      VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        debugCreateInfo.pfnUserCallback = debugCallback;
        createInfo.pNext = &debugCreateInfo;
    }
#endif

    coronaHardwareCheck(vkCreateInstance(&createInfo, nullptr, &vkInstance));

#ifdef CABBAGE_ENGINE_DEBUG
    if (!requiredLayers.empty())
    {
        setupDebugMessenger();
    }
#endif
}

void HardwareContext::setupDebugMessenger()
{
#ifdef CABBAGE_ENGINE_DEBUG
    VkDebugUtilsMessengerCreateInfoEXT createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    createInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT |
                                 VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                 VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    createInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                             VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    createInfo.pfnUserCallback = debugCallback;

    if (createDebugUtilsMessengerEXT(vkInstance, &createInfo, nullptr, &debugMessenger) != VK_SUCCESS)
    {
        throw std::runtime_error("Failed to set up debug messenger!");
    }
#endif
}

void HardwareContext::cleanupDebugMessenger()
{
#ifdef CABBAGE_ENGINE_DEBUG
    if (debugMessenger != VK_NULL_HANDLE && vkInstance != VK_NULL_HANDLE)
    {
        destroyDebugUtilsMessengerEXT(vkInstance, debugMessenger, nullptr);
        debugMessenger = VK_NULL_HANDLE;
    }
#endif
}

void HardwareContext::chooseMainDevice()
{
    if (hardwareUtils.empty())
    {
        throw std::runtime_error("No hardware devices available!");
    }

    mainDevice = *std::min_element(hardwareUtils.begin(), hardwareUtils.end(),
                                   [](const std::shared_ptr<HardwareUtils> &a, const std::shared_ptr<HardwareUtils> &b) {
                                       const auto typeA = a->deviceManager.getFeaturesUtils().supportedProperties.properties.deviceType;
                                       const auto typeB = b->deviceManager.getFeaturesUtils().supportedProperties.properties.deviceType;
                                       return getDeviceTypePriority(typeA) < getDeviceTypePriority(typeB);
                                   });

    CFW_LOG_DEBUG("Selected main device: {}",
                  mainDevice->deviceManager.getFeaturesUtils().supportedProperties.properties.deviceName);
}
