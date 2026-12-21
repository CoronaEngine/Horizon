#pragma once

#include <memory>
#include <mutex>
#include <ktm/ktm.h>

#include "Horizon.h"
#ifdef HORIZON_ENABLE_HELICON
#include "Compiler/ShaderCodeCompiler.h"
#endif
#include "HardwareWrapper/HardwareVulkan/DeviceManager.h"
#include "HardwareWrapper/HardwareVulkan/HardwareExecutorVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include "PipelineSnapshot.h"

namespace horizon::detail {
struct ComputePipelineVulkan
{
    ~ComputePipelineVulkan();

#ifdef HORIZON_ENABLE_HELICON
    explicit ComputePipelineVulkan(const EmbeddedShader::ComputePipelineObject& shader);
    explicit ComputePipelineVulkan(EmbeddedShader::ShaderCodeModule module);
    explicit ComputePipelineVulkan(ComputePipeline<>::RuntimeShader shader);
    bool runtime{};
    void prepare();

    // Direct-access methods: bypass string lookup, use pre-resolved metadata
    void setPushConstantDirect(uint64_t byteOffset, const void *data, size_t size, int32_t bindType);
    void setResourceDirect(uint64_t byteOffset, uint32_t typeSize, PipelineBinding value,
                           int32_t bindType, uint32_t slot);
    void bindAuto(const EmbeddedShader::AutoBindEntry& entry);
#else
    explicit ComputePipelineVulkan(ComputePipeline<>::RuntimeShader shader);
    void prepare();
#endif

private:
    friend class ::HardwareExecutor::Command;
    std::once_flag initialization;
    void createComputePipeline();

    VkPipelineLayout pipelineLayout{VK_NULL_HANDLE};
    VkPipeline pipeline{VK_NULL_HANDLE};

#ifdef HORIZON_ENABLE_HELICON
    std::unique_ptr<uint8_t[]> pushConstant;
    EmbeddedShader::ShaderCodeModule shaderCode;
    std::string entryPoint{"main"};

    // Per-pipeline UBO support
    std::unique_ptr<uint8_t[]> tempUBO;
    uint32_t uboSize{0};
    VkDescriptorSetLayout uboDescriptorSetLayout{VK_NULL_HANDLE};
    PipelineBindings bindings;
#else
    ComputePipeline<>::RuntimeShader shader;
    VkDescriptorSetLayout uboDescriptorSetLayout{VK_NULL_HANDLE};
#endif
    UniformSnapshotPool uniformPool;
};
} // namespace horizon::detail

using horizon::detail::ComputePipelineVulkan;

struct HardwareExecutor::Command::Impl::Dispatch final : HardwareExecutor::Command::Impl, CommandRecordVulkan
{
#ifdef HORIZON_ENABLE_HELICON
    Dispatch(std::shared_ptr<ComputePipelineVulkan> pipeline, ktm::uvec3 groups);
#endif
    using Compute = ComputePipeline<>;
    Dispatch(std::shared_ptr<ComputePipelineVulkan> pipeline, ktm::uvec3 groups,
             std::span<const std::byte> push, std::span<const Compute::Binding> resources,
             std::span<const std::byte> uniforms, std::span<const std::byte> arguments,
             uint32_t argumentAddressOffset, std::span<const Compute::ArgumentPointer> pointers);
    Entry queueEntry(std::shared_ptr<Impl> owner) override { return RecordedCommand(*this, std::move(owner)); }
    ExecutorType getExecutorType() override { return ExecutorType::Compute; }
    void resolveResourceUses(ResourceAccessList& result) override;
    void commitCommand(HardwareExecutorVulkan& executor) override;

    std::shared_ptr<ComputePipelineVulkan> backend;
    ktm::uvec3 groupCount;
    std::vector<uint8_t> pushConstant;
    std::vector<uint8_t> uniformBytes;
    std::shared_ptr<BindingSnapshot> bindings;
    std::shared_ptr<UniformSnapshot> uniform;
};
