#include "PipelineSnapshot.h"

#include <array>
#include <atomic>
#include <cstring>

namespace {
using Ray = RayTracePipeline<>;
using Module = EmbeddedShader::ShaderCodeModule;
using Buffer = ResourceManager::BufferHardwareWrap;
constexpr auto buildStage = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
constexpr auto traceStage = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
constexpr auto asRead = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
constexpr auto asWrite = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
constexpr auto buildInput = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;

const DeviceManager::FeaturesUtils& accelerationDevice()
{
    const auto& caps = getHardwareContext().getMainDevice()->deviceManager.getFeaturesUtils();
    if (!caps.accelerationStructure) throw std::runtime_error("Device does not support acceleration structures");
    return caps;
}

const DeviceManager::FeaturesUtils& rayDevice()
{
    const auto& caps = accelerationDevice();
    if (!caps.rayTrace) throw std::runtime_error("Device does not support ray tracing pipelines");
    return caps;
}

void validateDimensions(ktm::uvec3 dims)
{
    if (!dims.x || !dims.y || !dims.z) return;
    rayDevice();
    ComputePipeline<>::capabilities().validateRayDispatch(dims);
}

VkDeviceAddress address(const Buffer& buffer)
{
    VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    info.buffer = buffer.bufferHandle;
    return vkGetBufferDeviceAddress(buffer.device->getLogicalDevice(), &info);
}

VkDeviceSize alignUp(VkDeviceSize value, VkDeviceSize alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

void buildBarrier(VkCommandBuffer cb, VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess, VkAccessFlags2 dstAccess)
{
    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask = srcStage;
    barrier.srcAccessMask = srcAccess;
    barrier.dstStageMask = buildStage;
    barrier.dstAccessMask = dstAccess;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(cb, &dependency);
}

// All allocations participate in the same access tracking. By default their
// destruction is deferred until the recorded queue timelines have completed.
template<ResourceManager::BufferRetirement retirement = ResourceManager::BufferRetirement::QueueTimelines>
struct RayBuffer {
    Buffer value{};
    RayBuffer() = default;
    RayBuffer(const RayBuffer&) = delete;
    RayBuffer& operator=(const RayBuffer&) = delete;
    ~RayBuffer() { if (value.bufferHandle) value.resourceManager->destroyBuffer(value, retirement); }

    void allocate(VkDeviceSize bytes, VkBufferUsageFlags usage, bool mapped = false)
    {
        if (bytes > UINT32_MAX) throw std::length_error("Ray tracing allocation exceeds the buffer size limit");
        value = getHardwareContext().getMainDevice()->resourceManager.createBuffer(
            1, static_cast<uint32_t>(bytes), usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            mapped, ResourceManager::AllocationPolicy::Automatic, true);
    }
};
}

template<class... Stages>
struct RayTracePipeline<Stages...>::AccelerationStructure::Impl {
    VkAccelerationStructureKHR handle{};
    VkQueryPool compactedSize{};
    VkDeviceAddress address{};
    VkAccelerationStructureTypeKHR type{};
    bool updateAllowed{};
    bool preferFastBuild{};
    uint32_t instanceCount{};
    RayBuffer<> storage;
    std::vector<AccelerationStructure> geometries;

    void allocate(VkAccelerationStructureTypeKHR kind, VkDeviceSize bytes)
    {
        type = kind;
        storage.allocate(bytes, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
        auto& device = *storage.value.device;
        const auto& caps = device.getFeaturesUtils();
        VkAccelerationStructureCreateInfoKHR create{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        create.buffer = storage.value.bufferHandle;
        create.size = bytes;
        create.type = type;
        coronaHardwareCheck(caps.createAS(device.getLogicalDevice(), &create, nullptr, &handle));
        VkAccelerationStructureDeviceAddressInfoKHR location{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        location.accelerationStructure = handle;
        address = caps.addressAS(device.getLogicalDevice(), &location);
    }

    ~Impl() {
        if (handle) {
            auto& device = *storage.value.device;
            if (compactedSize) vkDestroyQueryPool(device.getLogicalDevice(), compactedSize, nullptr);
            device.getFeaturesUtils().destroyAS(device.getLogicalDevice(), handle, nullptr);
        }
    }
};

template<class... Stages>
HardwareExecutor::Descriptor RayTracePipeline<Stages...>::AccelerationStructure::storeReadDescriptor() const
{
    if (impl_ && impl_->type != VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR)
        throw std::invalid_argument("A trace binding requires a TLAS");
    return PipelineBinding::sceneDescriptor(*this);
}

VkDeviceAddress BindingSnapshot::captureScene(const Scene& scene, VkPipelineStageFlags2 stages)
{
    if (!scene.impl_) return {};
    if (stages != traceStage && !accelerationDevice().rayQuery)
        throw std::runtime_error("Device does not support ray queries");
    scenes.emplace_back(scene, stages);
    return scene.impl_->address;
}

void BindingSnapshot::resolveScenes(ResourceAccessList& result) const
{
    for (const auto& [scene, stages] : scenes) {
        result.buffer(scene.impl_->storage.value, stages, asRead);
        for (const auto& child : scene.impl_->geometries) result.buffer(child.impl_->storage.value, stages, asRead);
    }
}

struct HardwareExecutor::Command::Impl::BuildAS : HardwareExecutor::Command::Impl, CommandRecordVulkan {
    std::shared_ptr<Ray::AccelerationStructure::Impl> target = std::make_shared<Ray::AccelerationStructure::Impl>();
    HardwareBuffer vertices, indices;
    Ray::AccelerationStructure source;
    RayBuffer<> input, scratch;
    VkDeviceSize indexOffset{};
    uint32_t triangleStride{};
    bool compactCopy{};
    std::atomic_bool queued{};
    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    VkAccelerationStructureBuildRangeInfoKHR range{};

    Entry queueEntry(std::shared_ptr<HardwareExecutor::Command::Impl> owner) override
    {
        // Rebuilding the source could invalidate the size used by a queued compact copy.
        if (target->compactedSize && queued.exchange(true, std::memory_order_relaxed))
            throw std::logic_error("A build with compaction enabled can only be queued once");
        return RecordedCommand(*this, std::move(owner));
    }
    ExecutorType getExecutorType() override { return ExecutorType::Compute; }

    void allocate(VkAccelerationStructureTypeKHR type, uint32_t count, bool allowCompaction)
    {
        const auto& caps = accelerationDevice();
        const auto device = getHardwareContext().getMainDevice()->deviceManager.getLogicalDevice();
        if (allowCompaction && !ComputePipeline<>::capabilities().accelerationStructureCompaction)
            throw std::runtime_error("Device does not support acceleration structure compaction");
        range.primitiveCount = count;
        info.type = type;
        info.flags = target->preferFastBuild
            ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR
            : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        if (target->updateAllowed) info.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
        if (allowCompaction) info.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
        info.mode = source.impl_ ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        if (source.impl_) info.srcAccelerationStructure = source.impl_->handle;
        info.geometryCount = 1;
        info.pGeometries = &geometry;
        VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        caps.buildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &count, &sizes);
        target->allocate(type, sizes.accelerationStructureSize);
        info.dstAccelerationStructure = target->handle;
        if (allowCompaction) {
            VkQueryPoolCreateInfo query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            query.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
            query.queryCount = 1;
            coronaHardwareCheck(vkCreateQueryPool(device, &query, nullptr, &target->compactedSize));
            // An unsubmitted or failed build must leave the query unavailable.
            vkResetQueryPool(device, target->compactedSize, 0, 1);
        }
        const auto scratchBytes = source.impl_ ? sizes.updateScratchSize : sizes.buildScratchSize;
        if (scratchBytes) {
            const auto alignment = caps.accelerationStructureProperties.minAccelerationStructureScratchOffsetAlignment;
            scratch.allocate(scratchBytes + alignment - 1, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            info.scratchData.deviceAddress = alignUp(address(scratch.value), alignment);
        }
    }

    void resolveResourceUses(ResourceAccessList& uses) override
    {
        uses.buffer(target->storage.value, buildStage, asWrite);
        if (source.impl_) uses.buffer(source.impl_->storage.value, buildStage, asRead);
        if (scratch.value.bufferHandle) uses.buffer(scratch.value, buildStage, asRead | asWrite);
        if (vertices) {
            uses.buffer(*ResourceManager::get(vertices), buildStage, VK_ACCESS_2_SHADER_READ_BIT);
            if (triangleStride) {
                uses.buffer(*ResourceManager::get(indices), VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                uses.buffer(input.value, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            } else uses.buffer(*ResourceManager::get(indices), buildStage, VK_ACCESS_2_SHADER_READ_BIT);
        } else {
            for (const auto& child : target->geometries) uses.buffer(child.impl_->storage.value, buildStage, asRead);
        }
        if (input.value.bufferHandle) uses.buffer(input.value, buildStage, VK_ACCESS_2_SHADER_READ_BIT);
    }

    void commitCommand(HardwareExecutorVulkan& executor) override
    {
        const auto cb = executor.currentRecordQueue->commandBuffer;
        const auto& caps = accelerationDevice();
        if (compactCopy) {
            VkCopyAccelerationStructureInfoKHR copy{VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR};
            copy.src = source.impl_->handle;
            copy.dst = target->handle;
            copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
            caps.copyAS(cb, &copy);
            return;
        }
        if (triangleStride) {
            // Pack on the same queue so preceding uploads and GPU writes are visible.
            const auto src = ResourceManager::get(indices)->bufferHandle;
            const VkDeviceSize bytes = geometry.geometry.triangles.indexType == VK_INDEX_TYPE_UINT16 ? 6 : 12;
            std::array<VkBufferCopy, 256> regions;
            for (uint32_t first = 0; first < range.primitiveCount;) {
                const auto n = std::min<uint32_t>(range.primitiveCount - first, regions.size());
                for (uint32_t i = 0; i < n; ++i) {
                    const VkDeviceSize triangle = first + i;
                    regions[i] = {indexOffset + triangle * triangleStride, triangle * bytes, bytes};
                }
                vkCmdCopyBuffer(cb, src, input.value.bufferHandle, n, regions.data());
                first += n;
            }
            buildBarrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        }
        const auto* ranges = &range;
        caps.buildAS(cb, 1, &info, &ranges);
        if (target->compactedSize) {
            buildBarrier(cb, buildStage, asWrite, asRead);
            caps.writeASProperties(cb, 1, &target->handle, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
                                   target->compactedSize, 0);
        }
    }
};

template<class... Stages>
HardwareExecutor::Command RayTracePipeline<Stages...>::AccelerationStructure::build(
    const HardwareBuffer& vertices, const HardwareBuffer& indices, uint32_t positionOffset)
{
    if (!vertices || !indices || uint64_t(positionOffset) + 12 > vertices.getElementSize())
        throw std::invalid_argument("Invalid triangle streams or position offset");
    return build(vertices, indices, TriangleRange{
        positionOffset, 0, uint32_t(vertices.getElementSize()), uint32_t(vertices.getElementCount()),
        uint32_t(indices.getElementCount()), uint32_t(indices.getElementSize())});
}

template<class... Stages>
HardwareExecutor::Command RayTracePipeline<Stages...>::AccelerationStructure::build(
    const HardwareBuffer& vertices, const HardwareBuffer& indices, TriangleRange range)
{
    const auto& caps = accelerationDevice();
    const auto* v = ResourceManager::get(vertices);
    const auto* i = ResourceManager::get(indices);
    if (!vertices || !indices || !range.vertexCount || !range.indexCount || range.indexCount % 3 ||
        (range.indexBytes != 2 && range.indexBytes != 4) || range.indexOffset % range.indexBytes ||
        range.vertexStride < 12 || range.vertexStride % 4 || range.vertexOffset % 4 ||
        !(v->bufferUsage & buildInput))
        throw std::invalid_argument("Triangle builds require float3 positions and triangle-list uint16 or uint32 indices");
    const auto count = range.indexCount / 3;
    const auto tripleBytes = 3 * range.indexBytes;
    const auto stride = range.triangleStride ? range.triangleStride : tripleBytes;
    if (stride < tripleBytes || stride % range.indexBytes)
        throw std::invalid_argument("Triangle stride must contain three aligned indices");
    const auto indexUsage = stride == tripleBytes ? buildInput : VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (!(i->bufferUsage & indexUsage)) throw std::invalid_argument("Index buffer lacks the required build or copy usage");
    const auto vbSize = uint64_t(v->elementCount) * v->elementSize;
    const auto ibSize = uint64_t(i->elementCount) * i->elementSize;
    if (range.vertexOffset > vbSize || uint64_t(range.vertexCount - 1) * range.vertexStride + 12 > vbSize - range.vertexOffset ||
        range.indexOffset > ibSize || uint64_t(count - 1) * stride + tripleBytes > ibSize - range.indexOffset)
        throw std::out_of_range("Triangle build range exceeds its buffer");
    if (count > caps.accelerationStructureProperties.maxPrimitiveCount) throw std::length_error("Too many ray tracing triangles");
    auto build = std::make_shared<HardwareExecutor::Command::Impl::BuildAS>();
    build->vertices = vertices;
    build->indices = indices;
    build->geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    build->target->preferFastBuild = range.preferFastBuild;
    build->geometry.flags = range.opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
    if (range.noDuplicateAnyHit) build->geometry.flags |= VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
    auto& triangles = build->geometry.geometry.triangles;
    triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    triangles.vertexData.deviceAddress = ResourceManager::addressOf(vertices) + range.vertexOffset;
    triangles.vertexStride = range.vertexStride;
    triangles.maxVertex = range.vertexCount - 1;
    triangles.indexType = range.indexBytes == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    if (stride != tripleBytes) {
        build->indexOffset = range.indexOffset;
        build->triangleStride = stride;
        build->input.allocate(uint64_t(count) * tripleBytes, buildInput | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        triangles.indexData.deviceAddress = address(build->input.value);
    } else triangles.indexData.deviceAddress = ResourceManager::addressOf(indices) + range.indexOffset;
    build->allocate(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, count, range.allowCompaction);
    impl_ = build->target;
    return HardwareExecutor::Command(std::move(build));
}

template<class... Stages>
HardwareExecutor::Command RayTracePipeline<Stages...>::AccelerationStructure::compact(uint64_t* savedBytes)
{
    if (!impl_ || !impl_->compactedSize)
        throw std::invalid_argument("Compaction requires a static build with allowCompaction enabled");
    VkDeviceSize bytes{};
    const auto device = impl_->storage.value.device->getLogicalDevice();
    const auto status = vkGetQueryPoolResults(device, impl_->compactedSize, 0, 1, sizeof(bytes), &bytes,
                                              sizeof(bytes), VK_QUERY_RESULT_64_BIT);
    if (status == VK_NOT_READY) throw std::logic_error("Wait for the acceleration structure build before compacting");
    coronaHardwareCheck(status);
    const auto previous = impl_->storage.value.elementSize;
    if (!bytes || bytes >= previous) {
        if (savedBytes) *savedBytes = 0;
        return HardwareExecutor::Command(nullptr);
    }
    auto copy = std::make_shared<HardwareExecutor::Command::Impl::BuildAS>();
    copy->compactCopy = true;
    copy->source = *this;
    copy->target->allocate(impl_->type, bytes);
    copy->target->geometries = impl_->geometries;
    impl_ = copy->target;
    if (savedBytes) *savedBytes = previous - bytes;
    return HardwareExecutor::Command(std::move(copy));
}

template<class... Stages>
HardwareExecutor::Command RayTracePipeline<Stages...>::AccelerationStructure::build(
    std::span<const Instance> instances, bool allowUpdate, bool preferFastBuild, bool allowCompaction)
{
    if (allowUpdate && allowCompaction) throw std::invalid_argument("Compaction requires a static TLAS");
    return buildInstances(instances, allowUpdate, preferFastBuild, allowCompaction, nullptr);
}

template<class... Stages>
HardwareExecutor::Command RayTracePipeline<Stages...>::AccelerationStructure::update(
    std::span<const Instance> instances, const AccelerationStructure& source)
{
    if (!source.impl_ || !source.impl_->updateAllowed || source.impl_->instanceCount != instances.size())
        throw std::invalid_argument("Refitting requires an update-enabled TLAS with the same instance count");
    return buildInstances(instances, true, source.impl_->preferFastBuild, false, &source);
}

template<class... Stages>
HardwareExecutor::Command RayTracePipeline<Stages...>::AccelerationStructure::buildInstances(
    std::span<const Instance> instances, bool allowUpdate, bool preferFastBuild, bool allowCompaction,
    const AccelerationStructure* source)
{
    const auto& caps = accelerationDevice();
    if (instances.size() > caps.accelerationStructureProperties.maxInstanceCount ||
        instances.size() > UINT32_MAX / sizeof(VkAccelerationStructureInstanceKHR))
        throw std::length_error("Too many ray tracing instances");

    auto build = std::make_shared<HardwareExecutor::Command::Impl::BuildAS>();
    if (source) build->source = *source;
    build->target->updateAllowed = allowUpdate;
    build->target->preferFastBuild = preferFastBuild;
    build->target->instanceCount = static_cast<uint32_t>(instances.size());
    std::vector<VkAccelerationStructureInstanceKHR> native;
    native.reserve(instances.size());
    std::unordered_set<const Impl*> referenced;
    for (const auto& instance : instances) {
        if (!instance.geometry.impl_ || instance.geometry.impl_->type != VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR)
            throw std::invalid_argument("Instance geometry must reference a BLAS");
        const auto id = instance.id == UINT32_MAX ? uint32_t(native.size()) : instance.id;
        if (id > 0xffffff) throw std::out_of_range("Instance ID exceeds 24 bits");
        auto& item = native.emplace_back();
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 4; ++col) item.transform.matrix[row][col] = instance.transform[col][row];
        item.instanceCustomIndex = id;
        item.mask = instance.mask;
        if (instance.disableFaceCulling) item.flags |= VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        item.accelerationStructureReference = instance.geometry.impl_->address;
        if (referenced.insert(instance.geometry.impl_.get()).second)
            build->target->geometries.push_back(instance.geometry);
    }
    build->geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    auto& data = build->geometry.geometry.instances;
    data.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    // Vulkan also requires a valid input address for zero active primitives.
    const size_t bytes = std::max<size_t>(native.size(), 1) * sizeof(VkAccelerationStructureInstanceKHR);
    build->input.allocate(bytes, buildInput, true);
    if (!native.empty()) build->input.value.resourceManager->writeMapped(build->input.value, native.data(), bytes);
    data.data.deviceAddress = address(build->input.value);
    build->allocate(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, static_cast<uint32_t>(instances.size()), allowCompaction);
    impl_ = build->target;
    return HardwareExecutor::Command(std::move(build));
}

namespace {
constexpr VkShaderStageFlags rayStages = VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_MISS_BIT_KHR |
                                         VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR;
struct RayTracePipelineVulkan {
    VkDevice device{};
    VkDescriptorSetLayout sceneLayout{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    // Each Trace command retains this backend through GPU completion. Release
    // its private SBT alongside the pipeline, before DLL teardown can stop the
    // retirement worker and leave the validation layer tracking a live buffer.
    RayBuffer<ResourceManager::BufferRetirement::LastCommand> sbt;
    std::array<VkStridedDeviceAddressRegionKHR, 4> regions{};
    bool usesScene{};
    bool runtime{};
    std::vector<uint8_t> push, uniform;
    PipelineBindings bindings;

    ~RayTracePipelineVulkan() {
        if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
        if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
        if (sceneLayout) vkDestroyDescriptorSetLayout(device, sceneLayout, nullptr);
    }

    void create(const std::array<const Module*, 3>& modules,
                const std::array<const char*, 3>& names = {"main", "main", "main"})
    {
        const auto& caps = rayDevice();
        auto& context = *getHardwareContext().getMainDevice();
        device = context.deviceManager.getLogicalDevice();
        for (const auto* module : modules) {
            const auto& resources = module->shaderResources;
            bindings.addLayout(resources);
            uniform.resize(std::max<size_t>(uniform.size(), resources.uniformBufferSize));
            push.resize(std::max<size_t>(push.size(), resources.pushConstantSize));
            for (const auto& field : resources.bindInfoPool)
                usesScene |= field.bindType == Module::ShaderResources::accelerationStructure;
        }
        if (push.size() > caps.supportedProperties.properties.limits.maxPushConstantsSize)
            throw std::length_error("Ray tracing push constants exceed device limits");
        std::array<VkDescriptorSetLayout, RuntimeShaderLayout::tableCount + 1> sets{};
        for (size_t i = 0; i < RuntimeShaderLayout::tableCount; ++i) sets[i] = context.resourceManager.bindlessDescriptors[i].descriptorSetLayout;
        if (usesScene || !uniform.empty())
            sets[RuntimeShaderLayout::parameterSet] = sceneLayout = createUniformSnapshotLayout(device, !uniform.empty(), usesScene);
        VkPushConstantRange range{rayStages, 0, static_cast<uint32_t>(push.size())};
        VkPipelineLayoutCreateInfo pipelineLayout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pipelineLayout.setLayoutCount = RuntimeShaderLayout::tableCount + uint32_t(sceneLayout != VK_NULL_HANDLE);
        pipelineLayout.pSetLayouts = sets.data();
        pipelineLayout.pushConstantRangeCount = !push.empty();
        pipelineLayout.pPushConstantRanges = &range;
        coronaHardwareCheck(vkCreatePipelineLayout(device, &pipelineLayout, nullptr, &layout));

        constexpr VkShaderStageFlagBits flags[]{VK_SHADER_STAGE_RAYGEN_BIT_KHR, VK_SHADER_STAGE_MISS_BIT_KHR,
                                               VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR};
        std::array<VkPipelineShaderStageCreateInfo, 3> stages{};
        std::array<VkRayTracingShaderGroupCreateInfoKHR, 3> groups{};
        try {
            for (uint32_t i = 0; i < stages.size(); ++i) {
                auto& stage = stages[i];
                stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                stage.stage = flags[i];
                stage.module = context.resourceManager.createShaderModule(std::get<std::vector<uint32_t>>(modules[i]->shaderCode));
                stage.pName = names[i];
                auto& group = groups[i];
                group.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
                group.type = i == 2 ? VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR : VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
                group.generalShader = i == 2 ? VK_SHADER_UNUSED_KHR : i;
                group.closestHitShader = i == 2 ? i : VK_SHADER_UNUSED_KHR;
                group.anyHitShader = group.intersectionShader = VK_SHADER_UNUSED_KHR;
            }
            VkRayTracingPipelineCreateInfoKHR info{VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR};
            info.stageCount = stages.size();
            info.pStages = stages.data();
            info.groupCount = groups.size();
            info.pGroups = groups.data();
            info.maxPipelineRayRecursionDepth = 1;
            info.layout = layout;
            coronaHardwareCheck(caps.createRayPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline));
        } catch (...) {
            for (const auto& stage : stages) if (stage.module) vkDestroyShaderModule(device, stage.module, nullptr);
            throw;
        }
        for (const auto& stage : stages) vkDestroyShaderModule(device, stage.module, nullptr);

        const auto& props = caps.rayTracingPipelineProperties;
        const auto handleSize = props.shaderGroupHandleSize;
        const auto stride = alignUp(handleSize, props.shaderGroupHandleAlignment);
        const auto spacing = alignUp(stride, props.shaderGroupBaseAlignment);
        std::vector<uint8_t> handles(groups.size() * handleSize);
        coronaHardwareCheck(caps.rayGroupHandles(device, pipeline, 0, groups.size(), handles.size(), handles.data()));
        const size_t bytes = props.shaderGroupBaseAlignment - 1 + spacing * (groups.size() - 1) + stride;
        sbt.allocate(bytes, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR, true);
        const auto base = address(sbt.value);
        const auto aligned = alignUp(base, props.shaderGroupBaseAlignment);
        auto* mapped = static_cast<uint8_t*>(sbt.value.bufferAllocInfo.pMappedData);
        for (size_t i = 0; i < groups.size(); ++i) {
            regions[i] = {aligned + i * spacing, stride, stride};
            std::memcpy(mapped + (regions[i].deviceAddress - base), handles.data() + i * handleSize, handleSize);
        }
        context.resourceManager.flushMapped(sbt.value, bytes);
    }

    void setPushConstantDirect(uint64_t offset, const void* data, size_t size, int32_t type)
    {
        bindings.writeValue(push, uniform, type, offset, data, size);
    }
    void setResourceDirect(uint64_t offset, uint32_t size, PipelineBinding value, int32_t type, uint32_t slot)
    {
        bindings.writeResource(push, uniform, type, offset, size, std::move(value), traceStage, slot);
    }
};
}

template<class... Stages>
struct RayTracePipeline<Stages...>::Impl {
    std::shared_ptr<RayTracePipelineVulkan> backend = std::make_shared<RayTracePipelineVulkan>();
    AccelerationStructure scene;
    // Slots in this pool share the scene descriptor and recycle only after GPU completion.
    std::shared_ptr<UniformSnapshotPool> parameters = std::make_shared<UniformSnapshotPool>();

    static Impl& checked(const std::unique_ptr<Impl>& impl)
    {
        if (!impl) throw std::logic_error("Empty ray tracing pipeline");
        return *impl;
    }
};

struct HardwareExecutor::Command::Impl::Trace : HardwareExecutor::Command::Impl, CommandRecordVulkan {
    explicit Trace(Ray::Impl& state, ktm::uvec3 size)
        : backend(state.backend), scene(state.scene), dimensions(size),
          bindings(backend->runtime ? std::make_shared<BindingSnapshot>() : backend->bindings.snapshot()),
          push(backend->push), uniform(backend->uniform), pool(state.parameters) {}

    std::shared_ptr<RayTracePipelineVulkan> backend;
    Ray::AccelerationStructure scene;
    ktm::uvec3 dimensions;
    std::shared_ptr<BindingSnapshot> bindings;
    std::vector<uint8_t> push, uniform;
    std::shared_ptr<UniformSnapshotPool> pool;
    std::shared_ptr<UniformSnapshot> parameters;
    Entry queueEntry(std::shared_ptr<HardwareExecutor::Command::Impl> owner) override { return RecordedCommand(*this, std::move(owner)); }
    ExecutorType getExecutorType() override { return ExecutorType::Compute; }
    void resolveResourceUses(ResourceAccessList& uses) override
    {
        bindings->resolveResourceUses(uses);
        if (scene.impl_) {
            uses.buffer(scene.impl_->storage.value, traceStage, asRead);
            for (const auto& child : scene.impl_->geometries) uses.buffer(child.impl_->storage.value, traceStage, asRead);
        }
        uses.buffer(backend->sbt.value, traceStage, VK_ACCESS_2_SHADER_READ_BIT);
    }
    void commitCommand(HardwareExecutorVulkan& executor) override
    {
        const auto cb = executor.currentRecordQueue->commandBuffer;
        if (!backend->runtime) {
            bindings->prepareDescriptors();
            bindings->writeParameters(push, uniform);
        }
        if (!parameters)
            parameters = pool->acquire(uniform, backend->sceneLayout, scene.impl_ ? scene.impl_->handle : VK_NULL_HANDLE);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, backend->pipeline);
        bindShaderTables(cb, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, backend->layout, bindings.get(),
                         parameters ? parameters->set : VK_NULL_HANDLE);
        if (!push.empty()) vkCmdPushConstants(cb, backend->layout, rayStages, 0, static_cast<uint32_t>(push.size()), push.data());
        const auto& regions = backend->regions;
        rayDevice().traceRays(cb, &regions[0], &regions[1], &regions[2], &regions[3], dimensions.x, dimensions.y, dimensions.z);
    }
};

template<class... Stages>
RayTracePipeline<Stages...>::RayTracePipeline(RuntimeShader shader) : impl_(std::make_unique<Impl>())
{
    const auto checkStage = [](const std::vector<uint32_t>& words, const std::string& entry) {
        if (words.size() < 5 || words.front() != 0x07230203u || entry.empty() || entry.find('\0') != std::string::npos)
            throw std::invalid_argument("Invalid ray tracing shader or entry point");
    };
    checkStage(shader.raygen, shader.raygenEntry);
    checkStage(shader.miss, shader.missEntry);
    checkStage(shader.closestHit, shader.closestHitEntry);
    const auto& limits = rayDevice().supportedProperties.properties.limits;
    if (shader.pushBytes % 4 || shader.pushBytes > limits.maxPushConstantsSize || shader.uniformBytes > limits.maxUniformBufferRange)
        throw std::invalid_argument("Invalid ray tracing parameter sizes");
    Module raygen(std::move(shader.raygen)), miss(std::move(shader.miss)), hit(std::move(shader.closestHit));
    raygen.shaderResources.pushConstantSize = shader.pushBytes;
    raygen.shaderResources.uniformBufferSize = shader.uniformBytes;
    impl_->backend->runtime = true;
    impl_->backend->create({&raygen, &miss, &hit},
                           {shader.raygenEntry.c_str(), shader.missEntry.c_str(), shader.closestHitEntry.c_str()});
}

template<class... Stages>
HardwareExecutor::Command RayTracePipeline<Stages...>::dispatch(
    ktm::uvec3 dimensions, std::span<const std::byte> push, std::span<const ComputePipeline<>::Binding> resources,
    std::span<const std::byte> uniform, std::span<const std::byte> arguments,
    uint32_t argumentAddressOffset, std::span<const ComputePipeline<>::ArgumentPointer> pointers) const
{
    auto& state = Impl::checked(impl_);
    if (!state.backend->runtime) throw std::logic_error("Explicit parameters require runtime ray tracing shaders");
    if (push.size() != state.backend->push.size() || uniform.size() != state.backend->uniform.size())
        throw std::invalid_argument("Ray tracing parameter size differs from the runtime shader layout");
    if (!dimensions.x || !dimensions.y || !dimensions.z) return HardwareExecutor::Command(nullptr);
    validateDimensions(dimensions);
    auto trace = std::make_shared<HardwareExecutor::Command::Impl::Trace>(state, dimensions);
    if (!push.empty()) std::memcpy(trace->push.data(), push.data(), push.size());
    if (!uniform.empty()) std::memcpy(trace->uniform.data(), uniform.data(), uniform.size());
    trace->bindings->captureRuntime(traceStage, trace->push, trace->uniform, resources, arguments, argumentAddressOffset, pointers);
    return HardwareExecutor::Command(std::move(trace));
}

template<class... Stages>
RayTracePipeline<Stages...>::RayTracePipeline(const Module& raygen, const Module& miss, const Module& hit)
    : impl_(std::make_unique<Impl>())
{
    impl_->backend->create({&raygen, &miss, &hit});
}

template<class... Stages>
RayTracePipeline<Stages...>::~RayTracePipeline() = default;
template<class... Stages>
RayTracePipeline<Stages...>::RayTracePipeline(RayTracePipeline&&) noexcept = default;
template<class... Stages>
RayTracePipeline<Stages...>& RayTracePipeline<Stages...>::operator=(RayTracePipeline&&) noexcept = default;

template<class... Stages>
void RayTracePipeline<Stages...>::SceneField::operator=(const AccelerationStructure& scene)
{
    if (!scene.impl_ || scene.impl_->type != VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR)
        throw std::invalid_argument("Ray tracing scene requires a TLAS");
    auto& state = Impl::checked(pipeline_.impl_);
    if (state.scene.impl_ != scene.impl_) {
        state.parameters = std::make_shared<UniformSnapshotPool>();
        state.scene = scene;
    }
}

template<class... Stages>
HardwareExecutor::Command RayTracePipeline<Stages...>::operator()(uint32_t width, uint32_t height, uint32_t depth)
{
    if (!width || !height || !depth) return HardwareExecutor::Command(nullptr);
    auto& state = Impl::checked(impl_);
    if (state.backend->runtime) throw std::logic_error("Use dispatch() for runtime ray tracing shaders");
    if (state.backend->usesScene && !state.scene.impl_) throw std::logic_error("Ray tracing scene is unbound");
    validateDimensions(ktm::uvec3(width, height, depth));
    return HardwareExecutor::Command(std::make_shared<HardwareExecutor::Command::Impl::Trace>(state, ktm::uvec3(width, height, depth)));
}

template struct RayTracePipeline<>;
template struct EmbeddedShader::BoundField<RayTracePipeline<>>;
