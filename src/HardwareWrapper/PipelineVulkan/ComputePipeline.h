#pragma once

#include <memory>
#include <mutex>
#include <ktm/ktm.h>

#include "Horizon.h"
#include "HardwareWrapper/HardwareVulkan/DeviceManager.h"
#include "HardwareWrapper/HardwareVulkan/HardwareExecutorVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include "PipelineSnapshot.h"

namespace horizon::detail {
struct ComputePipelineVulkan
{
    ~ComputePipelineVulkan();

    explicit ComputePipelineVulkan(ComputePipeline<>::RuntimeShader shader);
    void prepare();

private:
    friend class ::HardwareExecutor::Command;
    std::once_flag initialization;
    std::once_flag coverageInitialization;
    void createComputePipeline();
    VkPipeline createVariant(bool coverage, const char* entryName = nullptr) const;
    VkPipeline selectPipeline(bool coverage);

    VkPipelineLayout pipelineLayout{VK_NULL_HANDLE};
    VkPipeline pipeline{VK_NULL_HANDLE};
    VkPipeline coveragePipeline{VK_NULL_HANDLE};
    struct Wavefront;
    std::unique_ptr<Wavefront> wavefront;

    ComputePipeline<>::RuntimeShader shader;
    VkDescriptorSetLayout uboDescriptorSetLayout{VK_NULL_HANDLE};
    UniformSnapshotPool uniformPool;
};
} // namespace horizon::detail

using horizon::detail::ComputePipelineVulkan;

struct HardwareExecutor::Command::Impl::Dispatch final : HardwareExecutor::Command::Impl, CommandRecordVulkan
{
    using Compute = ComputePipeline<>;
    Dispatch(std::shared_ptr<ComputePipelineVulkan> pipeline, ktm::uvec3 groups,
             std::span<const std::byte> push, std::span<const Compute::Binding> resources,
             std::span<const std::byte> uniforms, std::span<const std::byte> arguments,
             uint32_t argumentAddressOffset, std::span<const Compute::ArgumentPointer> pointers);
    Entry queueEntry(std::shared_ptr<Impl> owner) override;
    ExecutorType getExecutorType() override { return ExecutorType::Compute; }
    void resolveResourceUses(ResourceAccessList& result) override;
    void commitCommand(HardwareExecutorVulkan& executor) override;

    std::shared_ptr<ComputePipelineVulkan> backend;
    bool coverage{};
    ktm::uvec3 groupCount;
    std::vector<uint8_t> pushConstant;
    std::vector<uint8_t> uniformBytes;
    std::shared_ptr<BindingSnapshot> bindings;
    std::shared_ptr<UniformSnapshot> uniform;
    std::shared_ptr<HardwareBuffer> waveStorage;
    uint32_t waveRows{};
};
