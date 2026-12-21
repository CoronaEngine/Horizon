#include "ComputePipeline.h"

#include "HardwareWrapper/HardwareUtilsVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include <span>
#include <array>
#include <stdexcept>

template<class CS>
struct ComputePipeline<CS>::Impl
{
    std::shared_ptr<ComputePipelineVulkan> backend;
#ifdef HORIZON_ENABLE_HELICON
    std::unique_ptr<EmbeddedShader::ComputePipelineObject> variants;
    std::vector<EmbeddedShader::AutoBindEntry> autoBindEntries;
#endif

    static Impl& checked(const std::unique_ptr<Impl>& impl)
    {
        if (!impl || !impl->backend) throw std::runtime_error("Empty ComputePipeline<> handle");
        return *impl;
    }
};

template<class CS>
ComputePipeline<CS>::ComputePipeline() = default;

template<class CS>
void ComputePipeline<CS>::Capabilities::validateRayDispatch(ktm::uvec3 dims) const
{
    if (!dims.x || !dims.y || !dims.z) return;
    for (unsigned i = 0; i < 3; ++i) {
        if (dims[i] > maxRayDimensions[i])
            throw std::out_of_range("Ray dispatch dimension " + std::to_string(dims[i]) + " exceeds axis " +
                                    std::to_string(i) + " limit " + std::to_string(maxRayDimensions[i]));
    }
    // Only two uint32_t factors are guaranteed to fit in a uint64_t.
    if (uint64_t(dims.x) * dims.y > maxRayDispatchInvocationCount / dims.z)
        throw std::out_of_range("Ray dispatch " + std::to_string(dims.x) + " x " + std::to_string(dims.y) +
                                " x " + std::to_string(dims.z) + " exceeds maxRayDispatchInvocationCount " +
                                std::to_string(maxRayDispatchInvocationCount));
}

template<class CS>
auto ComputePipeline<CS>::capabilities() -> Capabilities
{
    const auto& main = *getHardwareContext().getMainDevice();
    const auto& device = main.deviceManager.getFeaturesUtils();
    const auto& limits = device.supportedProperties.properties.limits;
    const auto& features = device.featuresChain;
    const auto& fp = device.floatControls;
    const auto& subgroup = device.subgroup;
    const auto ops = (subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) ? subgroup.supportedOperations : 0u;
    Capabilities result;
    result.deviceLocalMemoryBytes = main.resourceManager.deviceLocalMemoryBytes();
    for (unsigned i = 0; i < RuntimeShaderLayout::tableCount; ++i)
        result.bindlessCapacity[i] = main.resourceManager.bindlessDescriptors[i].capacity;
    for (unsigned i = 0; i < 3; ++i) {
        result.maxGroupCount[i] = limits.maxComputeWorkGroupCount[i];
        result.maxGroupSize[i] = limits.maxComputeWorkGroupSize[i];
        result.maxRayDimensions[i] = static_cast<uint32_t>(
            std::min<uint64_t>(UINT32_MAX, uint64_t(result.maxGroupSize[i]) * result.maxGroupCount[i]));
    }
    result.maxGroupInvocations = limits.maxComputeWorkGroupInvocations;
    result.maxPushBytes = limits.maxPushConstantsSize;
    result.maxUniformBytes = limits.maxUniformBufferRange;
    result.subgroupSize = subgroup.subgroupSize;
    result.subgroupBasic = (ops & VK_SUBGROUP_FEATURE_BASIC_BIT) != 0;
    result.subgroupArithmetic = (ops & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT) != 0;
    result.subgroupBallot = (ops & VK_SUBGROUP_FEATURE_BALLOT_BIT) != 0;
    result.drawIndirectFirstInstance = features.core().drawIndirectFirstInstance;
    result.shaderDrawParameters = features.vulkan11().shaderDrawParameters;
    result.maxColorAttachments = std::min(limits.maxColorAttachments, limits.maxFragmentOutputAttachments);
    result.bufferDeviceAddress = features.supportsBufferAddress();
    result.scalarBlockLayout = features.vulkan12().scalarBlockLayout;
    result.shaderInt64 = features.core().shaderInt64;
    result.shaderFloat64 = features.core().shaderFloat64;
    result.shaderFloat16 = features.vulkan12().shaderFloat16;
    result.shaderInt16 = features.core().shaderInt16;
    result.shaderInt8 = features.vulkan12().shaderInt8;
    result.storageBuffer8BitAccess = features.vulkan12().storageBuffer8BitAccess;
    result.storageBuffer16BitAccess = features.vulkan11().storageBuffer16BitAccess;
    result.shaderBufferInt64Atomics = features.vulkan12().shaderBufferInt64Atomics;
    result.shaderSharedInt64Atomics = features.vulkan12().shaderSharedInt64Atomics;
    result.shaderFmaFloat32 = device.shaderFmaFloat32;
    result.denormPreserveFloat32 = fp.shaderDenormPreserveFloat32;
    result.signedZeroInfNanPreserveFloat16 = fp.shaderSignedZeroInfNanPreserveFloat16;
    result.signedZeroInfNanPreserveFloat32 = fp.shaderSignedZeroInfNanPreserveFloat32;
    result.signedZeroInfNanPreserveFloat64 = fp.shaderSignedZeroInfNanPreserveFloat64;
    result.roundingModeRTEFloat16 = fp.shaderRoundingModeRTEFloat16;
    result.roundingModeRTEFloat32 = fp.shaderRoundingModeRTEFloat32;
    result.roundingModeRTEFloat64 = fp.shaderRoundingModeRTEFloat64;
    result.independentFloat32Rounding =
        fp.roundingModeIndependence != VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE;
    result.accelerationStructure = device.accelerationStructure;
    result.accelerationStructureCompaction = device.accelerationStructure && features.vulkan12().hostQueryReset &&
                                             device.writeASProperties && device.copyAS;
    result.rayQuery = device.rayQuery;
    result.rayTracingPipeline = device.rayTrace;
    result.maxRayDispatchInvocationCount = device.rayTracingPipelineProperties.maxRayDispatchInvocationCount;
    return result;
}

template<class CS>
ComputePipeline<CS>::ComputePipeline(RuntimeShader shader) : impl_(std::make_unique<Impl>())
{
    if (shader.spirv.size() < 5 || shader.spirv.front() != 0x07230203u || shader.entryPoint.empty() ||
        shader.entryPoint.find('\0') != std::string::npos || shader.pushBytes % 4 != 0)
        throw std::invalid_argument("Invalid runtime compute shader or push constant alignment");
    const auto caps = capabilities();
    if (shader.pushBytes > caps.maxPushBytes || shader.uniformBytes > caps.maxUniformBytes)
        throw std::length_error("Runtime compute parameters exceed device limits");
    impl_->backend = std::make_shared<ComputePipelineVulkan>(std::move(shader));
}

template<class CS>
void ComputePipeline<CS>::prepare() const
{
    auto& backend = Impl::checked(impl_).backend;
#ifdef HORIZON_ENABLE_HELICON
    if (!backend->runtime) throw std::logic_error("Explicit preparation requires a runtime compute shader");
#endif
    backend->prepare();
}

template<class CS>
HardwareExecutor::Command ComputePipeline<CS>::dispatch(
    ktm::uvec3 groups, std::span<const std::byte> push, std::span<const Binding> bindings,
    std::span<const std::byte> uniform, std::span<const std::byte> arguments,
    uint32_t argumentAddressOffset, std::span<const ArgumentPointer> pointers) const
{
    auto& backend = Impl::checked(impl_).backend;
#ifdef HORIZON_ENABLE_HELICON
    if (!backend->runtime) throw std::logic_error("Explicit parameters require a runtime compute shader");
#endif
    const auto caps = capabilities();
    for (unsigned i = 0; i < 3; ++i)
        if (groups[i] > caps.maxGroupCount[i]) throw std::out_of_range("Compute group count exceeds device limit");
    auto command = std::make_shared<HardwareExecutor::Command::Impl::Dispatch>(
        backend, groups, push, bindings, uniform, arguments, argumentAddressOffset, pointers);
    return HardwareExecutor::Command(std::move(command));
}

#ifdef HORIZON_ENABLE_HELICON
template<class CS>
ComputePipeline<CS>::ComputePipeline(EmbeddedShader::ComputeEntry shader, ktm::uvec3 numthreads,
                                     EmbeddedShader::CompilerOption options, const std::source_location& location)
    : impl_(std::make_unique<Impl>())
{
    if (shader.module) {
        impl_->backend = std::make_shared<ComputePipelineVulkan>(*shader.module);
        return;
    }
    auto compiled = shader.compile(numthreads, std::move(options), location);
    impl_->backend = std::make_shared<ComputePipelineVulkan>(compiled);
    impl_->autoBindEntries = std::move(compiled.autoBindEntries);
    if (!compiled.conditions.empty())
        impl_->variants = std::make_unique<EmbeddedShader::ComputePipelineObject>(std::move(compiled));
}
#endif

template<class CS>
ComputePipeline<CS>::~ComputePipeline() = default;

template<class CS>
ComputePipeline<CS>::ComputePipeline(ComputePipeline&&) noexcept = default;

template<class CS>
ComputePipeline<CS>& ComputePipeline<CS>::operator=(ComputePipeline&&) noexcept = default;

#ifdef HORIZON_ENABLE_HELICON
template<class CS>
HardwareExecutor::Command ComputePipeline<CS>::operator()(uint16_t x, uint16_t y, uint16_t z)
{
    auto& impl = Impl::checked(impl_);
    if (impl.backend->runtime) throw std::logic_error("Use dispatch() for a runtime compute shader");
    if (auto& variants = impl.variants)
    {
        auto conditions = variants->compute->getCurrentConditionInfo();
        if (conditions != variants->conditions)
        {
            impl.backend = std::make_shared<ComputePipelineVulkan>(variants->updateAutoBind(conditions));
            impl.autoBindEntries = std::move(variants->autoBindEntries);
            variants->conditions = std::move(conditions);
        }
    }

    for (const auto& entry : impl.autoBindEntries) impl.backend->bindAuto(entry);
    return HardwareExecutor::Command(std::make_shared<HardwareExecutor::Command::Impl::Dispatch>(
        impl.backend, ktm::uvec3{x, y, z}));
}

template struct ComputePipeline<void>;
template struct EmbeddedShader::BoundField<ComputePipeline<>>;

ComputePipelineVulkan::ComputePipelineVulkan(const EmbeddedShader::ComputePipelineObject& shader)
    : ComputePipelineVulkan(shader.compute->getShaderCode(EmbeddedShader::ShaderLanguage::SpirV, shader.conditions)) {}

ComputePipelineVulkan::ComputePipelineVulkan(ComputePipeline<>::RuntimeShader shader)
    : runtime(true), shaderCode(std::move(shader.spirv)), entryPoint(std::move(shader.entryPoint)),
      uboSize(shader.uniformBytes)
{
    shaderCode.shaderResources.pushConstantSize = shader.pushBytes;
    shaderCode.shaderResources.uniformBufferSize = shader.uniformBytes;
}

ComputePipelineVulkan::ComputePipelineVulkan(EmbeddedShader::ShaderCodeModule module)
    : shaderCode(std::move(module))
{
    bindings.addLayout(shaderCode.shaderResources);
    const auto &resources = shaderCode.shaderResources;

    const uint32_t pushConstantSize = resources.pushConstantSize;
    if (pushConstantSize > 0)
    {
        this->pushConstant = std::make_unique<uint8_t[]>(pushConstantSize);
    }

    uboSize = resources.uniformBufferSize;
    if (uboSize > 0)
    {
        tempUBO = std::make_unique<uint8_t[]>(uboSize);
    }
}

#else
template struct ComputePipeline<void>;

ComputePipelineVulkan::ComputePipelineVulkan(ComputePipeline<>::RuntimeShader shader)
    : shader(std::move(shader)) {}
#endif
ComputePipelineVulkan::~ComputePipelineVulkan()
{
    if (!pipeline && !pipelineLayout && !uboDescriptorSetLayout) return;
    VkDevice device = VK_NULL_HANDLE;
    if (const auto mainDevice = getHardwareContext().getMainDevice())
    {
        device = mainDevice->deviceManager.getLogicalDevice();
    }

    if (device != VK_NULL_HANDLE)
    {
        if (pipeline != VK_NULL_HANDLE)
        {
            vkDestroyPipeline(device, pipeline, nullptr);
            pipeline = VK_NULL_HANDLE;
        }

        if (pipelineLayout != VK_NULL_HANDLE)
        {
            vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
            pipelineLayout = VK_NULL_HANDLE;
        }

        // 清理 per-pipeline UBO 描述符资源
        if (uboDescriptorSetLayout != VK_NULL_HANDLE)
        {
            vkDestroyDescriptorSetLayout(device, uboDescriptorSetLayout, nullptr);
            uboDescriptorSetLayout = VK_NULL_HANDLE;
        }
    }
}

#ifdef HORIZON_ENABLE_HELICON
void ComputePipelineVulkan::setPushConstantDirect(uint64_t byteOffset, const void *data, size_t size, int32_t bindType)
{
    bindings.writeValue({pushConstant.get(), shaderCode.shaderResources.pushConstantSize}, {tempUBO.get(), uboSize},
                        bindType, byteOffset, data, size);
}

void ComputePipelineVulkan::setResourceDirect(uint64_t byteOffset, uint32_t typeSize, PipelineBinding value,
                                              int32_t bindType, uint32_t slot)
{
    bindings.writeResource({pushConstant.get(), shaderCode.shaderResources.pushConstantSize}, {tempUBO.get(), uboSize},
                           bindType, byteOffset, typeSize, std::move(value), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, slot);
}

void ComputePipelineVulkan::bindAuto(const EmbeddedShader::AutoBindEntry& entry)
{
    bindings.bindAuto({pushConstant.get(), shaderCode.shaderResources.pushConstantSize}, {tempUBO.get(), uboSize}, entry);
}

#endif
void ComputePipelineVulkan::prepare()
{
    std::call_once(initialization, [this] { createComputePipeline(); });
}

void ComputePipelineVulkan::createComputePipeline()
{
    const auto mainDevice = getHardwareContext().getMainDevice();
    if (!mainDevice)
    {
        throw std::runtime_error("No main device available");
    }

    const VkDevice device = mainDevice->deviceManager.getLogicalDevice();

    // 配置计算着色器阶段
    VkPipelineShaderStageCreateInfo shaderStageInfo{};
    shaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shaderStageInfo.stage = VK_SHADER_STAGE_COMPUTE_BIT;
#ifdef HORIZON_ENABLE_HELICON
    shaderStageInfo.pName = entryPoint.c_str();
#else
    shaderStageInfo.pName = shader.entryPoint.c_str();
#endif

    // 配置推送常量
    VkPushConstantRange pushConstantRange{};
    pushConstantRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pushConstantRange.offset = 0;
#ifdef HORIZON_ENABLE_HELICON
    pushConstantRange.size = shaderCode.shaderResources.pushConstantSize;

    // 获取描述符集布局
    // 创建 per-pipeline UBO 描述符（如果有 UBO）
    if (uboSize > 0)
#else
    pushConstantRange.size = shader.pushBytes;

    // 获取描述符集布局
    // 创建 per-pipeline UBO 描述符（如果有 UBO）
    if (shader.uniformBytes > 0)
#endif
    {
        if (!uboDescriptorSetLayout)
            uboDescriptorSetLayout = createUniformSnapshotLayout(device);
    }

    std::vector<VkDescriptorSetLayout> setLayouts;
    setLayouts.reserve(RuntimeShaderLayout::tableCount + 1);
    for (size_t i = 0; i < RuntimeShaderLayout::tableCount; ++i)
    {
        setLayouts.push_back(mainDevice->resourceManager.bindlessDescriptors[i].descriptorSetLayout);
    }
#ifdef HORIZON_ENABLE_HELICON
    if (uboSize > 0)
#else
    if (shader.uniformBytes > 0)
#endif
    {
        setLayouts.push_back(uboDescriptorSetLayout);
    }

    // 创建管线布局
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = static_cast<uint32_t>(setLayouts.size());
    pipelineLayoutInfo.pSetLayouts = setLayouts.data();
    pipelineLayoutInfo.pushConstantRangeCount = pushConstantRange.size > 0 ? 1 : 0;
    pipelineLayoutInfo.pPushConstantRanges = pushConstantRange.size > 0 ? &pushConstantRange : nullptr;

    if (!pipelineLayout)
        coronaHardwareCheck(vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout));

    // 创建计算管线
    VkComputePipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipelineInfo.stage = shaderStageInfo;
    pipelineInfo.layout = pipelineLayout;

#ifdef HORIZON_ENABLE_HELICON
    pipelineInfo.stage.module = mainDevice->resourceManager.createShaderModule(shaderCode);
#else
    pipelineInfo.stage.module = mainDevice->resourceManager.createShaderModule(shader.spirv);
#endif
    const auto result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);
    vkDestroyShaderModule(device, pipelineInfo.stage.module, nullptr);
    coronaHardwareCheck(result);
}
#ifdef HORIZON_ENABLE_HELICON

HardwareExecutor::Command::Impl::Dispatch::Dispatch(std::shared_ptr<ComputePipelineVulkan> pipeline, ktm::uvec3 groups)
    : backend(std::move(pipeline)), groupCount(groups),
      pushConstant(copyParameterBytes(backend->pushConstant.get(), backend->shaderCode.shaderResources.pushConstantSize)),
      uniformBytes(copyParameterBytes(backend->tempUBO.get(), backend->uboSize)),
      bindings(backend->bindings.snapshot()) {}
#endif

HardwareExecutor::Command::Impl::Dispatch::Dispatch(
    std::shared_ptr<ComputePipelineVulkan> pipeline, ktm::uvec3 groups, std::span<const std::byte> push,
    std::span<const Compute::Binding> resources, std::span<const std::byte> uniforms,
    std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
    std::span<const Compute::ArgumentPointer> pointers)
    : backend(std::move(pipeline)), groupCount(groups), bindings(std::make_shared<BindingSnapshot>())
{
#ifdef HORIZON_ENABLE_HELICON
    if (push.size() != backend->shaderCode.shaderResources.pushConstantSize || uniforms.size() != backend->uboSize)
#else
    if (push.size() != backend->shader.pushBytes || uniforms.size() != backend->shader.uniformBytes)
#endif
        throw std::invalid_argument("Compute parameter size differs from the runtime shader layout");
    pushConstant = copyParameterBytes(reinterpret_cast<const uint8_t*>(push.data()), push.size());
    uniformBytes = copyParameterBytes(reinterpret_cast<const uint8_t*>(uniforms.data()), uniforms.size());
    bindings->captureRuntime(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, pushConstant, uniformBytes,
                             resources, arguments, argumentAddressOffset, pointers);
}

void HardwareExecutor::Command::Impl::Dispatch::resolveResourceUses(ResourceAccessList& result)
{
    bindings->resolveResourceUses(result);
}

void HardwareExecutor::Command::Impl::Dispatch::commitCommand(HardwareExecutorVulkan& executor)
{
    backend->prepare();
    const auto commandBuffer = executor.currentRecordQueue->commandBuffer;
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, backend->pipeline);
#ifdef HORIZON_ENABLE_HELICON
    if (!backend->runtime) {
        bindings->prepareDescriptors();
        bindings->writeParameters(pushConstant, uniformBytes);
    }
    if (!uniform) uniform = backend->uniformPool.acquire(uniformBytes, backend->uboDescriptorSetLayout);
    bindShaderTables(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, backend->pipelineLayout, bindings.get(),
#else
    if (!uniform) uniform = backend->uniformPool.acquire(uniformBytes, backend->uboDescriptorSetLayout);
    bindShaderTables(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, backend->pipelineLayout,
#endif
                     uniform ? uniform->set : VK_NULL_HANDLE);
    if (!pushConstant.empty())
        vkCmdPushConstants(commandBuffer, backend->pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, static_cast<uint32_t>(pushConstant.size()), pushConstant.data());
    vkCmdDispatch(commandBuffer, groupCount.x, groupCount.y, groupCount.z);
}
