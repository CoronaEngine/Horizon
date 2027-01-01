#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

#include "FeaturesChain.h"
#include "HardwareWrapper/HardwareUtilsVulkan.h"

class DeviceManager
{
  public:
    struct RayLibraryCache;
    std::shared_ptr<RayLibraryCache> rayLibraries;

    struct QueueUtils
    {
        std::shared_ptr<std::mutex> queueMutex;
        std::shared_ptr<std::atomic_uint64_t> timelineValue;
        // Host-observed completion belongs to the physical queue, even when
        // each submission uses a different executor. Never publish reservations.
        std::shared_ptr<std::atomic_uint64_t> completedValue = std::make_shared<std::atomic_uint64_t>(0);

        void observeCompletion(uint64_t value) const noexcept
        {
            auto known = completedValue->load(std::memory_order_relaxed);
            while (known < value && !completedValue->compare_exchange_weak(
                       known, value, std::memory_order_release, std::memory_order_relaxed)) {}
        }

        bool hasCompleted(uint64_t value) const noexcept
        {
            return completedValue->load(std::memory_order_acquire) >= value;
        }
        VkSemaphore timelineSemaphore{VK_NULL_HANDLE};
        VkFence queueWaitFence{VK_NULL_HANDLE};
        uint32_t queueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        VkQueue vkQueue{VK_NULL_HANDLE};
        VkCommandPool commandPool{VK_NULL_HANDLE};
        std::array<VkCommandBuffer, 3> commandBuffers{};
        VkCommandBuffer commandBuffer{VK_NULL_HANDLE};
        DeviceManager *deviceManager{nullptr};
    };

    struct FeaturesUtils
    {
        std::set<const char *> instanceExtensions;
        std::set<const char *> deviceExtensions;
        VkPhysicalDeviceAccelerationStructurePropertiesKHR accelerationStructureProperties{};
        VkPhysicalDeviceRayTracingPipelinePropertiesKHR rayTracingPipelineProperties{};
        VkPhysicalDeviceProperties2 supportedProperties{};
        VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
        VkPhysicalDeviceFloatControlsProperties floatControls{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES};
        bool shaderFmaFloat32{};
        bool computeDerivativeGroupQuads{};
        bool memoryBudget{};
        bool accelerationStructure{};
        bool rayQuery{};
        bool rayTrace{};
        bool rayPipelineLibrary{};
        PFN_vkCreateAccelerationStructureKHR createAS{};
        PFN_vkDestroyAccelerationStructureKHR destroyAS{};
        PFN_vkGetAccelerationStructureBuildSizesKHR buildSizes{};
        PFN_vkGetAccelerationStructureDeviceAddressKHR addressAS{};
        PFN_vkCmdBuildAccelerationStructuresKHR buildAS{};
        PFN_vkCmdWriteAccelerationStructuresPropertiesKHR writeASProperties{};
        PFN_vkCmdCopyAccelerationStructureKHR copyAS{};
        PFN_vkCreateRayTracingPipelinesKHR createRayPipelines{};
        PFN_vkGetRayTracingShaderGroupHandlesKHR rayGroupHandles{};
        PFN_vkCmdTraceRaysKHR traceRays{};
        DeviceFeaturesChain featuresChain;
    };

    DeviceManager();
    ~DeviceManager();

    DeviceManager(const DeviceManager &) = delete;
    DeviceManager &operator=(const DeviceManager &) = delete;
    DeviceManager(DeviceManager &&) = delete;
    DeviceManager &operator=(DeviceManager &&) = delete;

    void initDeviceManager(const CreateCallback &createCallback, const VkInstance &vkInstance, const VkPhysicalDevice &physicalDevice);
    void cleanUpDeviceManager();
    [[nodiscard]] VkResult waitIdle() noexcept;
    void markDeviceLost() noexcept { deviceLost.store(true, std::memory_order_release); }
    [[nodiscard]] bool isDeviceLost() const noexcept { return deviceLost.load(std::memory_order_acquire); }

    const QueueUtils* findPresentQueue(VkSurfaceKHR surface, uint32_t& graphicsFamily) const;

    VkPhysicalDevice getPhysicalDevice() const
    {
        return physicalDevice;
    }
    VkDevice getLogicalDevice() const
    {
        return logicalDevice;
    }
    const FeaturesUtils &getFeaturesUtils() const
    {
        return deviceFeaturesUtils;
    }
    FeaturesUtils &getFeaturesUtils()
    {
        return deviceFeaturesUtils;
    }
    uint16_t getQueueFamilyNumber() const
    {
        return static_cast<uint16_t>(queueFamilies.size());
    }
    [[nodiscard]] uint32_t computeTimestampBits() const;

    bool operator==(const DeviceManager &other) const
    {
        return physicalDevice == other.physicalDevice && logicalDevice == other.logicalDevice;
    }

  private:
    friend struct HardwareExecutorVulkan;

    void createDevices(const CreateCallback &createInfo, const VkInstance &vkInstance);
    void createQueueUtils();
    //bool createCommandBuffers();

    void destroyQueueResources(std::vector<QueueUtils> &queues);

    VkPhysicalDevice physicalDevice{VK_NULL_HANDLE};
    VkDevice logicalDevice{VK_NULL_HANDLE};
    std::atomic_bool deviceLost{false};
    FeaturesUtils deviceFeaturesUtils;

    std::atomic_uint16_t currentComputeQueueIndex{0};
    std::atomic_uint16_t currentTransferQueueIndex{0};

    std::vector<QueueUtils> graphicsQueues;
    std::vector<QueueUtils> computeQueues;
    std::vector<QueueUtils> transferQueues;
    std::vector<VkQueueFamilyProperties> queueFamilies;

    // 用于追踪已销毁的资源，避免共享队列的重复释放
    std::set<VkCommandPool> destroyedPools;
};
