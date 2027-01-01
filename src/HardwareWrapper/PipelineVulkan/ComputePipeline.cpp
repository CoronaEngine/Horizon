#include "ComputePipeline.h"
#include <algorithm>

#include "HardwareWrapper/HardwareUtilsVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include <span>
#include <array>
#include <stdexcept>
#include <charconv>
#include <cstring>
#include <cstdlib>
#include <cstdio>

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
    result.rayPipelineLibrary = device.rayPipelineLibrary;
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

// The private stage ABI is described by the entry points in the same
// SPIR-V module as main. Never depend on a second cache lookup at dispatch.
struct ComputePipelineVulkan::Wavefront
{
    // Two queue counts, followed by one indirect command per queue.
    static constexpr uint32_t baseBytes = 32, pushBytes = 44, headerBytes = 32;
    static constexpr uint32_t maxPixels = 65535u * 32u; // Vulkan minimum maxComputeWorkGroupCount.x
    static constexpr uint32_t rounds = 16;
    static constexpr std::array<std::string_view, 6> giNames{
        "oc_sdf_v2_init_", "oc_sdf_v2_front", "oc_sdf_v2_shadow",
        "oc_sdf_v2_back", "oc_sdf_v2_closest", "oc_sdf_v2_finish"};
    static constexpr std::array<std::string_view, 7> diNames{
        "oc_sdf_di_v2_init_", "oc_sdf_di_v2_front", "oc_sdf_di_v2_shadow0",
        "oc_sdf_di_v2_body", "oc_sdf_di_v2_shadow1", "oc_sdf_di_v2_pair", "oc_sdf_di_v2_finish"};
    static constexpr std::array<std::string_view, 6> dualNames{
        "oc_sdf_di_v3_init_", "oc_sdf_di_v3_front", "oc_sdf_di_v3_shadow0",
        "oc_sdf_di_v3_body", "oc_sdf_di_v3_shadow1", "oc_sdf_di_v3_finish"};
    using Stages = std::vector<VkPipeline>;
    Stages pipelines, coveragePipelines;
    bool directLight{};
    bool dual{};
    bool disabled{};
    std::string init;
    uint32_t stride{}, budget{};
    std::mutex mutex;
    std::shared_ptr<HardwareBuffer> storage;
    uint32_t reserved{};

    static std::unique_ptr<Wavefront> inspect(const ComputePipeline<>::RuntimeShader& shader)
    {
        if (shader.pushBytes != baseBytes || shader.entryPoint != "main") return {};
        const auto& words = shader.spirv;
        std::string_view init;
        unsigned giMask = 0, diMask = 0, dualMask = 0;
        for (size_t offset = 5; offset < words.size();) {
            const auto size = words[offset] >> 16, op = words[offset] & 0xffffu;
            if (!size || size > words.size() - offset) return {};
            if (op == 16 || op == 331) break; // Execution modes follow all OpEntryPoint records.
            if (op == 15 && size >= 4 && words[offset+1] == 5) {
                auto begin = reinterpret_cast<const char*>(words.data()+offset+3);
                auto end = static_cast<const char*>(std::memchr(begin, 0, (size-3)*4));
                if (!end) return {};
                std::string_view name(begin, end-begin);
                auto match = [&](const auto& names, unsigned& mask) {
                    if (name.starts_with(names[0])) { init = name; mask |= 1; }
                    for (size_t i = 1; i < names.size(); ++i)
                        if (name == names[i]) mask |= 1u << i;
                };
                match(giNames, giMask);
                match(diNames, diMask);
                match(dualNames, dualMask);
            }
            offset += size;
        }
        if (!((giMask == ((1u << giNames.size()) - 1u) && !diMask && !dualMask) ||
              (diMask == ((1u << diNames.size()) - 1u) && !giMask && !dualMask) ||
              (dualMask == ((1u << dualNames.size()) - 1u) && !giMask && !diMask))) return {};
        auto result = std::make_unique<Wavefront>();
        result->dual = dualMask != 0;
        result->directLight = diMask || dualMask;
        result->pipelines.resize(dualMask ? dualNames.size() : diMask ? diNames.size() : giNames.size());
        result->init = init;
        auto end = init.data()+init.size();
        auto prefix = dualMask ? dualNames[0] : diMask ? diNames[0] : giNames[0];
        auto parsed = std::from_chars(init.data() + prefix.size(), end, result->stride);
        if (parsed.ec != std::errc{} || parsed.ptr != end || result->stride < 64 ||
            result->stride > 2048 || result->stride % 16) return {};
        auto caps = ComputePipeline<>::capabilities();
        if (caps.maxPushBytes < pushBytes || !caps.subgroupBallot || caps.subgroupSize != 32) return {};
        result->budget = static_cast<uint32_t>(std::min<uint64_t>(256ull << 20, caps.deviceLocalMemoryBytes / 32));
        if (result->budget < headerBytes + result->stride) return {};
        return result;
    }

    // A queued command owns a lease until it retires. Additional views can
    // use the direct entry instead of aliasing an in-flight allocation.
    std::shared_ptr<HardwareBuffer> acquire(const std::vector<uint8_t>& push, ktm::uvec3 groups, uint32_t& rows)
    {
        if (push.size() < baseBytes) return {};
        std::array<uint32_t, 6> dims;
        std::memcpy(dims.data(), push.data() + 8, sizeof(dims));
        const auto [width, height, depth, bx, by, bz] = dims;
        if (!width || !height || depth != 1 || bx || by || bz || groups.z != 1 ||
            groups.y != height || groups.x != 1 + (width - 1) / 32) return {};
        // Paired visibility can generate two requests per pixel.
        rows = std::min(height, std::min(dual ? maxPixels / 2 : maxPixels, (budget - headerBytes) / stride) / width);
        if (!rows) return {};
        const auto bytes = headerBytes + rows * width * stride;
        std::lock_guard lock(mutex);
        if (disabled || (storage && storage.use_count() > 1)) return {};
        if (reserved < bytes) {
            storage.reset();
            reserved = 0;
            try {
                storage = std::make_shared<HardwareBuffer>(HardwareBuffer::deviceLocal(
                    bytes, 1, HardwareBuffer::Usage::RasterIndirect));
            } catch (const std::exception&) { return {}; }
            if (!*storage) return {};
            reserved = bytes;
        }
        return storage;
    }

    void build(ComputePipelineVulkan& owner, bool coverage)
    {
        auto& stages = coverage ? coveragePipelines : pipelines;
        if (coverage) stages.resize(pipelines.size());
        try {
            for (size_t i = 0; i < stages.size(); ++i) {
                const auto entry = !i ? init.c_str() : (dual ? dualNames[i] : directLight ? diNames[i] : giNames[i]).data();
                stages[i] = owner.createVariant(coverage, entry);
                if (!stages[i]) break;
            }
        } catch (const std::runtime_error&) {
            // The corresponding original entry is always available.
        }
        if (!stages.back()) {
            const auto device = getHardwareContext().getMainDevice()->deviceManager.getLogicalDevice();
            for (auto& p : stages) {
                if (p) vkDestroyPipeline(device, p, nullptr);
                p = VK_NULL_HANDLE;
            }
            if (!coverage) {
                std::lock_guard storageLock(mutex);
                disabled = true;
                storage.reset();
                reserved = 0;
            }
        }
    }

    void record(VkCommandBuffer cb, VkPipelineLayout layout, ktm::uvec3 groups, std::vector<uint8_t>& push,
                uint32_t rows, VkBuffer scratch, const Stages& stages) const
    {
        uint32_t width;
        std::memcpy(&width, push.data()+8, sizeof(width));
        for (uint32_t base = 0; base < groups.y;) {
            auto height = std::min(rows, groups.y-base);
            auto count = width * height;
            std::memcpy(push.data()+24, &base, sizeof(base));
            std::memcpy(push.data()+40, &count, sizeof(count));
            vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes, push.data());
            auto run = [&](unsigned stage, int queue = -1, int produces = -1) {
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, stages[stage]);
                if (queue >= 0)
                    vkCmdDispatchIndirect(cb, scratch, 2 * sizeof(uint32_t) + queue * sizeof(VkDispatchIndirectCommand));
                else if (directLight && stage == 0)
                    vkCmdDispatch(cb, 1, 1, 1);
                else
                    vkCmdDispatch(cb, groups.x, height, 1);
                if (stage + 1 == stages.size() && base + height == groups.y) return;
                // Synchronize both the parameter read and the data itself.
                // A consumed slot may be reset by the very next producer.
                VkPipelineStageFlags src = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                VkPipelineStageFlags dst = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
                if (queue >= 0) src |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
                if (produces >= 0) {
                    dst |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
                    barrier.dstAccessMask |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
                }
                vkCmdPipelineBarrier(cb, src, dst, 0, 1, &barrier, 0, nullptr, 0, nullptr);
            };
            run(0);
            if (directLight) {
                run(1, -1, 0);
                run(2, 0);
                run(3, -1, 1);
                run(4, 1);
                if (dual) run(5);
                else {
                    run(5, -1, 0);
                    run(2, 0);
                    run(6);
                }
            } else {
                for (uint32_t n = 0; n < rounds; ++n) {
                    run(1, -1, 1);
                    run(2, 1);
                    run(3, -1, 0);
                    if (n + 1 < rounds) run(4, 0);
                }
                run(5); // resume any still-live path before the original epilogue
            }
            base += height;
        }
    }
};

ComputePipelineVulkan::ComputePipelineVulkan(ComputePipeline<>::RuntimeShader shader)
    : wavefront(Wavefront::inspect(shader)), shader(std::move(shader)) {}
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
        if (wavefront) {
            for (auto p : wavefront->pipelines) if (p) vkDestroyPipeline(device, p, nullptr);
            for (auto p : wavefront->coveragePipelines) if (p) vkDestroyPipeline(device, p, nullptr);
        }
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
    pushConstantRange.size = wavefront ? Wavefront::pushBytes : shader.pushBytes;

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
    if (wavefront) wavefront->build(*this, false);
}

VkPipeline ComputePipelineVulkan::selectPipeline(bool coverage)
{
    prepare();
    if (!coverage) return pipeline;
    std::call_once(coverageInitialization, [this] {
        coveragePipeline = createVariant(true);
        if (wavefront) wavefront->build(*this, true);
    });
    return coveragePipeline;
}

VkPipeline ComputePipelineVulkan::createVariant(bool coverage, const char* entryName) const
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
    shaderStageInfo.pName = entryName ? entryName : shader.entryPoint.c_str();
    shaderStageInfo.pSpecializationInfo = coverage ? &options : nullptr;
    VkComputePipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipelineInfo.stage = shaderStageInfo;
    pipelineInfo.layout = pipelineLayout;

    pipelineInfo.stage.module = mainDevice->resourceManager.createShaderModule(shader.spirv);
    VkPipeline variant = VK_NULL_HANDLE;
    const auto result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &variant);
    vkDestroyShaderModule(device, pipelineInfo.stage.module, nullptr);
    if (entryName && result != VK_SUCCESS) return VK_NULL_HANDLE;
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

auto HardwareExecutor::Command::Impl::Dispatch::queueEntry(std::shared_ptr<Impl> owner) -> Entry
{
    if (!backend->wavefront) return RecordedCommand(*this, std::move(owner));
    // A command can be copied and enqueued on independent executors.
    // Lease scratch at enqueue, never in the shared command template.
    auto invocation = std::make_shared<Dispatch>(*this);
    auto& wf = *backend->wavefront;
    invocation->waveStorage = wf.acquire(pushConstant, groupCount, invocation->waveRows);
    if (invocation->waveStorage) {
        invocation->pushConstant.resize(wf.pushBytes);
        const auto address = ResourceManager::addressOf(*invocation->waveStorage);
        std::memcpy(invocation->pushConstant.data() + wf.baseBytes, &address, sizeof(address));
    }
    return RecordedCommand(*invocation, invocation);
}

void HardwareExecutor::Command::Impl::Dispatch::resolveResourceUses(ResourceAccessList& result)
{
    bindings->resolveResourceUses(result);
    if (waveStorage)
        result.buffer(*ResourceManager::get(*waveStorage),
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                      VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
}

void HardwareExecutor::Command::Impl::Dispatch::commitCommand(HardwareExecutorVulkan& executor)
{
    const auto pipeline = backend->selectPipeline(coverage);
    const auto commandBuffer = executor.currentRecordQueue->commandBuffer;
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    if (!uniform) uniform = backend->uniformPool.acquire(uniformBytes, backend->uboDescriptorSetLayout);
    bindShaderTables(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, backend->pipelineLayout,
                     uniform ? uniform->set : VK_NULL_HANDLE);
    if (waveStorage) {
        const auto& wf = *backend->wavefront;
        const auto& stages = coverage ? wf.coveragePipelines : wf.pipelines;
        if (stages.back()) {
            if (std::getenv("OC_SDF_REPORT"))
                std::fprintf(stderr, "SDF %swavefront stride=%u rows=%u rounds=%u\n", wf.directLight ? "DI " : "",
                             wf.stride, waveRows, wf.dual ? 2u : wf.directLight ? 3u : wf.rounds);
            wf.record(commandBuffer, backend->pipelineLayout, groupCount, pushConstant, waveRows,
                      ResourceManager::get(*waveStorage)->bufferHandle, stages);
            return;
        }
    }
    if (!pushConstant.empty())
        vkCmdPushConstants(commandBuffer, backend->pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, static_cast<uint32_t>(pushConstant.size()), pushConstant.data());
    vkCmdDispatch(commandBuffer, groupCount.x, groupCount.y, groupCount.z);
}
