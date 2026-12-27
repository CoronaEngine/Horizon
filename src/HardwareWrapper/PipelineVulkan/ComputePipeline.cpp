#include "ComputePipeline.h"
#include <algorithm>

#include "HardwareWrapper/HardwareUtilsVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include <span>
#include <array>
#include <stdexcept>

template<class CS>
struct ComputePipeline<CS>::Impl
{
    std::shared_ptr<ComputePipelineVulkan> backend;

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
    backend->prepare();
}

template<class CS>
HardwareExecutor::Command ComputePipeline<CS>::dispatch(
    ktm::uvec3 groups, std::span<const std::byte> push, std::span<const Binding> bindings,
    std::span<const std::byte> uniform, std::span<const std::byte> arguments,
    uint32_t argumentAddressOffset, std::span<const ArgumentPointer> pointers) const
{
    auto& backend = Impl::checked(impl_).backend;
    const auto caps = capabilities();
    for (unsigned i = 0; i < 3; ++i)
        if (groups[i] > caps.maxGroupCount[i]) throw std::out_of_range("Compute group count exceeds device limit");
    auto command = std::make_shared<HardwareExecutor::Command::Impl::Dispatch>(
        backend, groups, push, bindings, uniform, arguments, argumentAddressOffset, pointers);
    return HardwareExecutor::Command(std::move(command));
}

template<class CS>
ComputePipeline<CS>::~ComputePipeline() = default;

template<class CS>
ComputePipeline<CS>::ComputePipeline(ComputePipeline&&) noexcept = default;

template<class CS>
ComputePipeline<CS>& ComputePipeline<CS>::operator=(ComputePipeline&&) noexcept = default;

template struct ComputePipeline<void>;

ComputePipelineVulkan::ComputePipelineVulkan(ComputePipeline<>::RuntimeShader shader)
    : shader(std::move(shader)) {}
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
        if (coveragePipeline) vkDestroyPipeline(device, coveragePipeline, nullptr);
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

    // 配置推送常量
    VkPushConstantRange pushConstantRange{};
    pushConstantRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pushConstantRange.offset = 0;
    pushConstantRange.size = shader.pushBytes;

    // 获取描述符集布局
    // 创建 per-pipeline UBO 描述符（如果有 UBO）
    if (shader.uniformBytes > 0)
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
    if (shader.uniformBytes > 0)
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
    pipeline = createVariant(false);
}

VkPipeline ComputePipelineVulkan::selectPipeline(bool coverage)
{
    prepare();
    if (!coverage) return pipeline;
    std::call_once(coverageInitialization, [this] { coveragePipeline = createVariant(true); });
    return coveragePipeline;
}

VkPipeline ComputePipelineVulkan::createVariant(bool coverage) const
{
    const auto mainDevice = getHardwareContext().getMainDevice();
    const auto device = mainDevice->deviceManager.getLogicalDevice();
    // AlphaCoverage uses a tagged argument-table pointer. Specialize the
    // same module lazily, so ordinary scenes keep the small shadow path and
    // no per-ray retry loop. The layout and encoded commands stay identical.
    const uint32_t enabled = 1u;
    const VkSpecializationMapEntry entry{0x4f43u, 0, sizeof(enabled)};
    const VkSpecializationInfo options{1, &entry, sizeof(enabled), &enabled};
    VkPipelineShaderStageCreateInfo shaderStageInfo{};
    shaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shaderStageInfo.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    shaderStageInfo.pName = shader.entryPoint.c_str();
    shaderStageInfo.pSpecializationInfo = coverage ? &options : nullptr;
    VkComputePipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipelineInfo.stage = shaderStageInfo;
    pipelineInfo.layout = pipelineLayout;

    pipelineInfo.stage.module = mainDevice->resourceManager.createShaderModule(shader.spirv);
    VkPipeline variant = VK_NULL_HANDLE;
    const auto result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &variant);
    vkDestroyShaderModule(device, pipelineInfo.stage.module, nullptr);
    coronaHardwareCheck(result);
    return variant;
}

HardwareExecutor::Command::Impl::Dispatch::Dispatch(
    std::shared_ptr<ComputePipelineVulkan> pipeline, ktm::uvec3 groups, std::span<const std::byte> push,
    std::span<const Compute::Binding> resources, std::span<const std::byte> uniforms,
    std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
    std::span<const Compute::ArgumentPointer> pointers)
    : backend(std::move(pipeline)), groupCount(groups), bindings(std::make_shared<BindingSnapshot>())
{
    if (push.size() != backend->shader.pushBytes || uniforms.size() != backend->shader.uniformBytes)
        throw std::invalid_argument("Compute parameter size differs from the runtime shader layout");
    coverage = std::any_of(pointers.begin(), pointers.end(),
                            [](const auto &p) { return (p.argumentOffset & 15u) == 1u; });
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
    const auto pipeline = backend->selectPipeline(coverage);
    const auto commandBuffer = executor.currentRecordQueue->commandBuffer;
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    if (!uniform) uniform = backend->uniformPool.acquire(uniformBytes, backend->uboDescriptorSetLayout);
    bindShaderTables(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, backend->pipelineLayout,
                     uniform ? uniform->set : VK_NULL_HANDLE);
    if (!pushConstant.empty())
        vkCmdPushConstants(commandBuffer, backend->pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, static_cast<uint32_t>(pushConstant.size()), pushConstant.data());
    vkCmdDispatch(commandBuffer, groupCount.x, groupCount.y, groupCount.z);
}
