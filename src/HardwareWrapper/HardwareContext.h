#pragma once

#include <atomic>
#include <list>
#include <mutex>

#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"

class DisplayManager;
struct DeferredRelease;

struct HardwareContext
{
  public:
    struct HardwareUtils
    {
        HardwareUtils();
        ~HardwareUtils();
        DeviceManager deviceManager;
        ResourceManager resourceManager;

        // Only executors whose final host wait failed need to hand off batches.
        void adoptSubmissions(std::list<DeferredRelease>& submissions) noexcept;
        void collectCompletedSubmissions() noexcept;

      private:
        friend struct HardwareContext;
        std::mutex submissionsMutex;
        std::list<DeferredRelease> orphanedSubmissions;
        std::atomic_bool hasOrphans{false};
        // Reserved for an unrecoverable failure to quiesce devices at exit.
        std::shared_ptr<HardwareUtils> shutdownHold;
    };

    HardwareContext();
    ~HardwareContext();

    HardwareContext(const HardwareContext &) = delete;
    HardwareContext &operator=(const HardwareContext &) = delete;
    HardwareContext(HardwareContext &&) = delete;
    HardwareContext &operator=(HardwareContext &&) = delete;

    [[nodiscard]] VkInstance getVulkanInstance() const
    {
        return vkInstance;
    }

    [[nodiscard]] const std::vector<std::shared_ptr<HardwareUtils>> &getAllDevices() const
    {
        return hardwareUtils;
    }

    [[nodiscard]] std::shared_ptr<HardwareUtils> getMainDevice() const
    {
        return mainDevice;
    }

  private:
    void prepareFeaturesChain();
    void createVkInstance(const CreateCallback &createInfo);
    void chooseMainDevice();
    void setupDebugMessenger();
    void cleanupDebugMessenger();

    VkInstance vkInstance{VK_NULL_HANDLE};
    VkDebugUtilsMessengerEXT debugMessenger{VK_NULL_HANDLE};

    CreateCallback hardwareCreateInfos{};
    std::vector<std::shared_ptr<HardwareUtils>> hardwareUtils;
    std::shared_ptr<HardwareUtils> mainDevice;
};

// Vulkan is initialized on first GPU use, not before main().
HardwareContext &getHardwareContext();
