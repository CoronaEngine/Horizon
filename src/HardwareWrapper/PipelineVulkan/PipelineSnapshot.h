#pragma once

#include "HardwareWrapper/HardwareVulkan/HardwareExecutorVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include "HardwareWrapper/HardwareVulkan/ResourceAccess.h"
#include <optional>
#include <mutex>
#include <span>
#include <array>
#include <variant>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

using PipelineResource = std::variant<HardwareBuffer, HardwareImage>;

struct PipelineBinding
{
    static HardwareExecutor::Descriptor sceneDescriptor(const RayTracePipeline<>::AccelerationStructure& scene);
};

struct BindingSnapshot
{
    // Runtime dispatches patch their arguments at capture, so only ownership
    // and access survive until recording. All entries share the shader stages.
    struct RuntimeUse {
        PipelineResource resource;
        VkAccessFlags2 access;
    };
    std::vector<RuntimeUse> runtimeUses;
    struct BufferTable;
    std::vector<std::shared_ptr<const BufferTable>> bufferTables;
    VkPipelineStageFlags2 runtimeStages{};
    using Scene = RayTracePipeline<>::AccelerationStructure;
    std::vector<std::pair<Scene, VkPipelineStageFlags2>> scenes;
    VkDeviceAddress captureScene(const Scene& scene, VkPipelineStageFlags2 stages);
    void resolveScenes(ResourceAccessList& result) const;
    BindingSnapshot() = default;
    BindingSnapshot(const BindingSnapshot&) = delete;
    using Compute = ComputePipeline<>;
    void captureRuntime(VkPipelineStageFlags2 stages, std::vector<uint8_t>& pushConstant,
                        std::vector<uint8_t>& uniformBytes, std::span<const Compute::Binding> resources,
                        std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
                        std::span<const Compute::ArgumentPointer> pointers);
    void resolveResourceUses(ResourceAccessList& result) const;
};

void bindShaderTables(VkCommandBuffer command, VkPipelineBindPoint point, VkPipelineLayout layout,
                      VkDescriptorSet parameters);

// Each invocation owns its upload and descriptor set until its submission's
// timeline point completes. The layout is compatible with the pipeline's set 3.
struct UniformSnapshot
{
    HardwareBuffer buffer;
    std::vector<uint8_t> uploadedBytes;
    VkDevice device{VK_NULL_HANDLE};
    VkDescriptorPool pool{VK_NULL_HANDLE};
    VkDescriptorSet set{VK_NULL_HANDLE};

    UniformSnapshot() = default;
    UniformSnapshot(const UniformSnapshot&) = delete;
    UniformSnapshot& operator=(const UniformSnapshot&) = delete;
    ~UniformSnapshot();
    void prepare(std::span<const uint8_t> bytes, VkDescriptorSetLayout layout, VkAccelerationStructureKHR scene = VK_NULL_HANDLE);
};

// A slot is writable only when no queued/in-flight invocation retains it.
struct UniformSnapshotPool {
    std::mutex mutex;
    std::vector<std::shared_ptr<UniformSnapshot>> slots;
    size_t next{0};
    std::shared_ptr<UniformSnapshot> acquire(std::span<const uint8_t> bytes, VkDescriptorSetLayout layout,
                                             VkAccelerationStructureKHR scene = VK_NULL_HANDLE);
};

VkDescriptorSetLayout createUniformSnapshotLayout(VkDevice device, bool uniform = true, bool scene = false);
std::vector<uint8_t> copyParameterBytes(const uint8_t* data, size_t size);
