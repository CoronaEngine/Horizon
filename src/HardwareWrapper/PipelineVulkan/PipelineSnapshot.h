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
#ifdef HORIZON_ENABLE_HELICON
bool sameResource(const PipelineResource& a, const PipelineResource& b);

// Parameter snapshots carry this marker until commit resolves the binding.
// A cleared draw parameter remains zero and must not be patched on replay.
inline constexpr uint32_t pendingDescriptorIndex = UINT32_MAX;
#endif

struct PipelineBinding
{
    static HardwareExecutor::Descriptor sceneDescriptor(const RayTracePipeline<>::AccelerationStructure& scene);
#ifdef HORIZON_ENABLE_HELICON
    explicit PipelineBinding(const HardwareExecutor::Descriptor& descriptor);
    PipelineBinding(PipelineResource resource, EmbeddedShader::Ast::AccessPermissions access, bool sampled = false);
    void applyFieldAccess(uint32_t set, uint32_t binding, EmbeddedShader::Ast::AccessPermissions declared, bool aliased);

    uint64_t offset{};
    uint32_t size{};
    bool uniform{};
    PipelineResource resource;
    uint32_t fixedSlot{UINT32_MAX};
    uint32_t table{};
    uint32_t privateSlot{UINT32_MAX};
    VkPipelineStageFlags2 stages{};
    VkAccessFlags2 access{};

private:
    explicit PipelineBinding(HardwareExecutor::Descriptor::Impl descriptor);
#endif
};

struct BindingSnapshot
{
#ifdef HORIZON_ENABLE_HELICON
    std::vector<PipelineBinding> values;
#endif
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
#ifdef HORIZON_ENABLE_HELICON
    std::array<uint32_t, RuntimeShaderLayout::tableCount> tableLimits{UINT32_MAX, UINT32_MAX, UINT32_MAX};
    VkDevice device{VK_NULL_HANDLE};
    std::array<VkDescriptorPool, RuntimeShaderLayout::tableCount> pools{};
    std::array<VkDescriptorSet, RuntimeShaderLayout::tableCount> sets{};
    std::mutex prepareMutex;
    bool prepared{false};
    ~BindingSnapshot();
#endif
    BindingSnapshot() = default;
    BindingSnapshot(const BindingSnapshot&) = delete;
    using Compute = ComputePipeline<>;
    void captureRuntime(VkPipelineStageFlags2 stages, std::vector<uint8_t>& pushConstant,
                        std::vector<uint8_t>& uniformBytes, std::span<const Compute::Binding> resources,
                        std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
                        std::span<const Compute::ArgumentPointer> pointers);
    void resolveResourceUses(ResourceAccessList& result) const;
#ifdef HORIZON_ENABLE_HELICON
    // Fixed slots and bounded shader arrays use private descriptor tables.
    void prepareDescriptors();
    void writeParameters(std::span<uint8_t> pushConstants, std::span<uint8_t> uniformBytes) const;
#endif
};

#ifdef HORIZON_ENABLE_HELICON
void bindShaderTables(VkCommandBuffer command, VkPipelineBindPoint point, VkPipelineLayout layout,
                      const BindingSnapshot* snapshot, VkDescriptorSet parameters);
inline void bindShaderTables(VkCommandBuffer command, VkPipelineBindPoint point, VkPipelineLayout layout, VkDescriptorSet parameters)
{
    bindShaderTables(command, point, layout, nullptr, parameters);
}

struct PipelineBindings
{
    std::vector<PipelineBinding> values;
    std::array<uint32_t, RuntimeShaderLayout::tableCount> tableLimits{UINT32_MAX, UINT32_MAX, UINT32_MAX};
    std::shared_ptr<BindingSnapshot> cached;
    void addLayout(const EmbeddedShader::ShaderCodeModule::ShaderResources& resources);
    void bindAuto(std::span<uint8_t> pushConstants, std::span<uint8_t> uniformBytes, const EmbeddedShader::AutoBindEntry& entry);
    void writeValue(std::span<uint8_t> pushConstants, std::span<uint8_t> uniformBytes, int32_t bindType,
                    uint64_t offset, const void* data, size_t size);
    void writeResource(std::span<uint8_t> pushConstants, std::span<uint8_t> uniformBytes, int32_t bindType,
                       uint64_t offset, uint32_t typeSize, PipelineBinding value, VkPipelineStageFlags2 stages,
                       std::optional<uint32_t> fixedSlot = std::nullopt);
    void erase(uint64_t offset, size_t size, bool uniform);
    void set(PipelineBinding binding);
    std::shared_ptr<BindingSnapshot> snapshot();
};

namespace EmbeddedShader {
template<class PipelineType>
BoundField<PipelineType> BoundField<PipelineType>::operator[](uint32_t element) const
{
    if (descriptorCount_ == UINT64_MAX) throw std::invalid_argument("Only descriptor fields support indexing");
    if (element == UINT32_MAX || (descriptorCount_ && element >= descriptorCount_))
        throw std::out_of_range("Shader descriptor array index is out of range");
    auto field = *this;
    field.element_ = element;
    return field;
}

template<class PipelineType>
void BoundField<PipelineType>::writeValue(const void* data, size_t size)
{
    auto& state = PipelineType::Impl::checked(pipeline_->impl_);
    state.backend->setPushConstantDirect(byteOffset, data, size, bindType);
}

template<class PipelineType>
void BoundField<PipelineType>::writeResource(const ::HardwareBuffer& buffer)
{
    using Bind = ShaderCodeModule::ShaderResources;
    if (bindType != Bind::storageBuffer && bindType != Bind::rawBuffer)
        throw std::invalid_argument("Assign a buffer descriptor to a shader index field");
    const auto access = access_ != Ast::AccessPermissions::None ? access_
        : bindType == Bind::rawBuffer ? Ast::AccessPermissions::ReadOnly : Ast::AccessPermissions::ReadAndWrite;
    writeBinding(PipelineBinding(buffer, access));
}

template<class PipelineType>
void BoundField<PipelineType>::writeResource(const ::HardwareImage& image)
{
    using Bind = ShaderCodeModule::ShaderResources;
    if constexpr (std::is_same_v<PipelineType, ::HeliconRasterPipeline<>>) {
        if (bindType == Bind::stageOutputs) {
            PipelineType::Impl::checked(pipeline_->impl_).backend->setRenderTarget(location, image);
            return;
        }
    }
    if (bindType == Bind::storageTexture) {
        const auto access = access_ == Ast::AccessPermissions::None ? Ast::AccessPermissions::ReadAndWrite : access_;
        writeBinding(PipelineBinding(image, access));
    } else if (bindType == Bind::texture || bindType == Bind::sampledImages || bindType == Bind::sampler)
        writeBinding(PipelineBinding(image, Ast::AccessPermissions::ReadOnly, true));
    else throw std::invalid_argument("Assign an image descriptor to a shader index field");
}

template<class PipelineType>
void BoundField<PipelineType>::writeResource(const Descriptor& descriptor)
{
    writeBinding(PipelineBinding(descriptor));
}

template<class PipelineType>
void BoundField<PipelineType>::writeBinding(auto value)
{
    if (descriptorCount_ != UINT64_MAX) value.applyFieldAccess(set, binding, access_, aliased_);
    auto& state = PipelineType::Impl::checked(pipeline_->impl_);
    state.backend->setResourceDirect(byteOffset, typeSize, std::move(value), bindType, element_);
}

// Only the pipeline implementation files have the complete Impl needed for these writes.
extern template struct BoundField<::ComputePipeline<>>;
extern template struct BoundField<::HeliconRasterPipeline<>>;
} // namespace EmbeddedShader
#else
void bindShaderTables(VkCommandBuffer command, VkPipelineBindPoint point, VkPipelineLayout layout,
                      VkDescriptorSet parameters);
#endif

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
