#include "PipelineSnapshot.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <list>
#include <chrono>
#include <stdexcept>
#include <unordered_set>

namespace {
using Ray = RayTracePipeline<>;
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

// Submitted commands retain their buffers through GPU completion.
struct RayBuffer {
    Buffer value{};
    RayBuffer() = default;
    RayBuffer(const RayBuffer&) = delete;
    RayBuffer& operator=(const RayBuffer&) = delete;
    ~RayBuffer() { if (value.bufferHandle) value.resourceManager->destroyBuffer(value); }

    void allocate(VkDeviceSize bytes, VkBufferUsageFlags usage, bool mapped = false)
    {
        if (bytes > UINT32_MAX) throw std::length_error("Ray tracing allocation exceeds the buffer size limit");
        value = getHardwareContext().getMainDevice()->resourceManager.createBuffer(
            1, static_cast<uint32_t>(bytes), usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            mapped, ResourceManager::AllocationPolicy::Automatic, true);
    }
};

struct AccelStorage {
    VkAccelerationStructureKHR handle{};
    VkDeviceAddress address{};
    RayBuffer storage;

    void swapStorage(AccelStorage& other)
    {
        std::swap(handle, other.handle);
        std::swap(address, other.address);
        std::swap(storage.value, other.storage.value);
    }

    ~AccelStorage() {
        if (handle) {
            auto& device = *storage.value.device;
            device.getFeaturesUtils().destroyAS(device.getLogicalDevice(), handle, nullptr);
        }
    }
};

// Keep at most one idle destination and one set of build buffers per TLAS.
// Descriptors and queued commands retain versions, not these free resources.
struct TlasCache {
    std::mutex mutex;
    size_t peakInstances{};
    AccelStorage spare;
    RayBuffer input, scratch;
};
}

template<class... Stages>
struct RayTracePipeline<Stages...>::AccelerationStructure::Impl : AccelStorage {
    VkQueryPool compactedSize{};
    VkAccelerationStructureTypeKHR type{};
    bool updateAllowed{};
    bool preferFastBuild{};
    uint32_t instanceCount{};
    std::shared_ptr<TlasCache> cache;
    std::vector<AccelerationStructure> geometries;

    void allocate(VkAccelerationStructureTypeKHR kind, VkDeviceSize bytes)
    {
        type = kind;
        if (cache) {
            std::lock_guard lock(cache->mutex);
            if (cache->spare.handle && cache->spare.storage.value.elementSize >= bytes) {
                swapStorage(cache->spare);
                return;
            }
        }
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
        if (compactedSize) vkDestroyQueryPool(storage.value.device->getLogicalDevice(), compactedSize, nullptr);
        // A captured dispatch can outlive its build. Only the last reference
        // retires the target; the cache never retains the old BLAS references.
        if (cache && handle) {
            std::lock_guard lock(cache->mutex);
            if (storage.value.elementSize > cache->spare.storage.value.elementSize)
                swapStorage(cache->spare);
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
    RayBuffer input, scratch;
    VkDeviceSize indexOffset{};
    uint32_t triangleStride{};
    bool compactCopy{};
    std::atomic_bool queued{};
    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    VkAccelerationStructureBuildRangeInfoKHR range{};

    ~BuildAS() override
    {
        // Input and scratch belong to the command, including any replay or
        // in-flight submission. They can be reused before the TLAS retires.
        if (const auto& cache = target->cache) {
            std::lock_guard lock(cache->mutex);
            if (input.value.elementSize > cache->input.value.elementSize)
                std::swap(input.value, cache->input.value);
            if (scratch.value.elementSize > cache->scratch.value.elementSize)
                std::swap(scratch.value, cache->scratch.value);
        }
    }

    void acquireBuildBuffer(RayBuffer& buffer, RayBuffer TlasCache::*slot,
                            VkDeviceSize bytes, VkBufferUsageFlags usage, bool mapped = false)
    {
        if (const auto& cache = target->cache) {
            std::lock_guard lock(cache->mutex);
            auto& spare = (*cache).*slot;
            if (spare.value.elementSize >= bytes) {
                std::swap(buffer.value, spare.value);
                return;
            }
        }
        buffer.allocate(bytes, usage, mapped);
    }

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
            acquireBuildBuffer(scratch, &TlasCache::scratch, scratchBytes + alignment - 1,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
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
    if (allowUpdate) {
        const auto& previous = source ? source->impl_ : impl_;
        auto& cache = build->target->cache;
        if (previous && previous->cache) {
            std::lock_guard lock(previous->cache->mutex);
            // Release the high-water mark after a large scene shrinks, even
            // when the editor removes just one instance at a time.
            if (instances.size() * 2 >= previous->cache->peakInstances) {
                cache = previous->cache;
                cache->peakInstances = std::max(cache->peakInstances, instances.size());
            }
        }
        if (!cache) {
            cache = std::make_shared<TlasCache>();
            cache->peakInstances = instances.size();
        }
    }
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
    build->acquireBuildBuffer(build->input, &TlasCache::input, bytes, buildInput, true);
    if (!native.empty()) build->input.value.resourceManager->writeMapped(build->input.value, native.data(), bytes);
    data.data.deviceAddress = address(build->input.value);
    build->allocate(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, static_cast<uint32_t>(instances.size()), allowCompaction);
    impl_ = build->target;
    return HardwareExecutor::Command(std::move(build));
}

// The descriptor tables and snapshot layout are fixed for a device. Parameter
// sizes complete the layout key. Keep libraries, never scene resources or SBTs.
struct DeviceManager::RayLibraryCache {
    struct Library {
        VkDevice device{};
        VkPipeline pipeline{};
        VkShaderStageFlagBits kind{};
        uint32_t push{}, uniform{};
        std::string entry;
        std::vector<uint32_t> code;
        ~Library() { if (pipeline) vkDestroyPipeline(device, pipeline, nullptr); }
    };
    std::list<std::shared_ptr<Library>> recent;
    std::mutex mutex;

    VkPipeline link(DeviceManager &manager, VkPipelineLayout layout, const Ray::RuntimeShader &shader) {
        const auto device = manager.getLogicalDevice();
        const auto &caps = rayDevice();
        if (!caps.rayPipelineLibrary || !caps.rayQuery)
            throw std::runtime_error("Callable pipelines require RayQuery and VK_KHR_pipeline_library");
        std::lock_guard lock(mutex);
        VkRayTracingPipelineInterfaceCreateInfoKHR abi{VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_INTERFACE_CREATE_INFO_KHR};
        abi.maxPipelineRayPayloadSize = 16;
        abi.maxPipelineRayHitAttributeSize = 8;
        VkRayTracingPipelineCreateInfoKHR base{VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR};
        base.layout = layout;
        base.maxPipelineRayRecursionDepth = 1;
        base.pLibraryInterface = &abi;
        auto library = [&](VkShaderStageFlagBits kind, const auto &code, const std::string &entry) {
            const char *label = kind == VK_SHADER_STAGE_RAYGEN_BIT_KHR ? "raygen" : "callable";
            for (auto it = recent.begin(); it != recent.end(); ++it) {
                const auto &item = **it;
                if (item.kind == kind && item.push == shader.pushBytes && item.uniform == shader.uniformBytes &&
                    item.entry == entry && item.code == code) {
                    recent.splice(recent.begin(), recent, it);
                    CFW_LOG_INFO("RT library reuse stage={} words={}", label, code.size());
                    return recent.front();
                }
            }
            auto item = std::make_shared<Library>();
            item->device = device;
            item->kind = kind;
            item->push = shader.pushBytes;
            item->uniform = shader.uniformBytes;
            item->code = code;
            item->entry = entry;
            VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            stage.stage = kind;
            stage.pName = entry.c_str();
            stage.module = getHardwareContext().getMainDevice()->resourceManager.createShaderModule(code);
            VkRayTracingShaderGroupCreateInfoKHR group{VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR};
            group.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
            group.generalShader = 0;
            group.closestHitShader = group.anyHitShader = group.intersectionShader = VK_SHADER_UNUSED_KHR;
            auto info = base;
            info.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
            info.stageCount = info.groupCount = 1;
            info.pStages = &stage;
            info.pGroups = &group;
            const auto start = std::chrono::steady_clock::now();
            const auto status = caps.createRayPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &info, nullptr, &item->pipeline);
            vkDestroyShaderModule(device, stage.module, nullptr);
            coronaHardwareCheck(status);
            CFW_LOG_INFO("RT library create stage={} words={} ms={}", label, code.size(),
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            recent.push_front(item);
            if (recent.size() > 16) recent.pop_back();
            return item;
        };
        auto main = library(VK_SHADER_STAGE_RAYGEN_BIT_KHR, shader.raygen, shader.raygenEntry);
        auto material = library(VK_SHADER_STAGE_CALLABLE_BIT_KHR, shader.callable, shader.callableEntry);
        const VkPipeline libs[]{main->pipeline, material->pipeline};
        VkPipelineLibraryCreateInfoKHR libraries{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
        libraries.libraryCount = 2;
        libraries.pLibraries = libs;
        base.pLibraryInfo = &libraries;
        VkPipeline result{};
        const auto start = std::chrono::steady_clock::now();
        // A library hit alone does not prove that the driver avoided codegen
        // while linking. Ask Vulkan first, retry normally only if necessary.
        const bool probe = caps.featuresChain.supportsCompileControl();
        if (probe) base.flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        auto status = caps.createRayPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &base, nullptr, &result);
        const bool required = status == VK_PIPELINE_COMPILE_REQUIRED;
        if (probe && required) {
            base.flags = 0;
            status = caps.createRayPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &base, nullptr, &result);
        }
        coronaHardwareCheck(status);
        CFW_LOG_INFO("RT library link compile_required={} ms={}", !probe ? "unknown" : required ? "yes" : "no",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        return result;
    }
};

namespace {
constexpr VkShaderStageFlags rayStages = VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_MISS_BIT_KHR |
                                         VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR;
struct RayTracePipelineVulkan {
    VkDevice device{};
    VkDescriptorSetLayout uniformLayout{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    // Each Trace command retains this backend, including the SBT, through completion.
    RayBuffer sbt;
    std::array<VkStridedDeviceAddressRegionKHR, 4> regions{};
    uint32_t pushBytes{}, uniformBytes{};
    UniformSnapshotPool uniformPool;

    ~RayTracePipelineVulkan() {
        if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
        if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
        if (uniformLayout) vkDestroyDescriptorSetLayout(device, uniformLayout, nullptr);
    }

    void create(const Ray::RuntimeShader& shader)
    {
        const auto& caps = rayDevice();
        auto& context = *getHardwareContext().getMainDevice();
        device = context.deviceManager.getLogicalDevice();
        pushBytes = shader.pushBytes;
        uniformBytes = shader.uniformBytes;
        std::array<VkDescriptorSetLayout, RuntimeShaderLayout::tableCount + 1> sets{};
        for (size_t i = 0; i < RuntimeShaderLayout::tableCount; ++i) sets[i] = context.resourceManager.bindlessDescriptors[i].descriptorSetLayout;
        if (uniformBytes)
            sets[RuntimeShaderLayout::parameterSet] = uniformLayout = createUniformSnapshotLayout(device);
        VkPushConstantRange range{rayStages, 0, pushBytes};
        VkPipelineLayoutCreateInfo pipelineLayout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pipelineLayout.setLayoutCount = RuntimeShaderLayout::tableCount + uint32_t(uniformLayout != VK_NULL_HANDLE);
        pipelineLayout.pSetLayouts = sets.data();
        pipelineLayout.pushConstantRangeCount = pushBytes != 0;
        pipelineLayout.pPushConstantRanges = &range;
        coronaHardwareCheck(vkCreatePipelineLayout(device, &pipelineLayout, nullptr, &layout));

        if (!shader.callable.empty()) {
            auto &manager = context.deviceManager;
            {
                static std::mutex init;
                std::lock_guard lock(init);
                if (!manager.rayLibraries) manager.rayLibraries = std::make_shared<DeviceManager::RayLibraryCache>();
            }
            pipeline = manager.rayLibraries->link(manager, layout, shader);
            createTable(2);
            return;
        }
        constexpr VkShaderStageFlagBits flags[]{VK_SHADER_STAGE_RAYGEN_BIT_KHR, VK_SHADER_STAGE_MISS_BIT_KHR,
                                               VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR};
        const std::array modules{&shader.raygen, &shader.miss, &shader.closestHit};
        const std::array names{shader.raygenEntry.c_str(), shader.missEntry.c_str(), shader.closestHitEntry.c_str()};
        std::array<VkPipelineShaderStageCreateInfo, 3> stages{};
        std::array<VkRayTracingShaderGroupCreateInfoKHR, 3> groups{};
        try {
            for (uint32_t i = 0; i < stages.size(); ++i) {
                auto& stage = stages[i];
                stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                stage.stage = flags[i];
                stage.module = context.resourceManager.createShaderModule(*modules[i]);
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

        createTable(3);
    }

    void createTable(uint32_t count) {
        auto& context = *getHardwareContext().getMainDevice();
        const auto& caps = rayDevice();
        const auto& props = caps.rayTracingPipelineProperties;
        const auto handleSize = props.shaderGroupHandleSize;
        const auto stride = alignUp(handleSize, props.shaderGroupHandleAlignment);
        const auto spacing = alignUp(stride, props.shaderGroupBaseAlignment);
        std::vector<uint8_t> handles(count * handleSize);
        coronaHardwareCheck(caps.rayGroupHandles(device, pipeline, 0, count, handles.size(), handles.data()));
        const size_t bytes = props.shaderGroupBaseAlignment - 1 + spacing * (count - 1) + stride;
        sbt.allocate(bytes, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR, true);
        const auto base = address(sbt.value);
        const auto aligned = alignUp(base, props.shaderGroupBaseAlignment);
        auto* mapped = static_cast<uint8_t*>(sbt.value.bufferAllocInfo.pMappedData);
        for (size_t i = 0; i < count; ++i) {
            auto &region = regions[count == 2 && i == 1 ? 3 : i];
            region = {aligned + i * spacing, stride, stride};
            std::memcpy(mapped + (region.deviceAddress - base), handles.data() + i * handleSize, handleSize);
        }
        context.resourceManager.flushMapped(sbt.value, bytes);
    }

};
}

template<class... Stages>
struct RayTracePipeline<Stages...>::Impl {
    std::shared_ptr<RayTracePipelineVulkan> backend = std::make_shared<RayTracePipelineVulkan>();

    static Impl& checked(const std::unique_ptr<Impl>& impl)
    {
        if (!impl) throw std::logic_error("Empty ray tracing pipeline");
        return *impl;
    }
};

struct HardwareExecutor::Command::Impl::Trace : HardwareExecutor::Command::Impl, CommandRecordVulkan {
    explicit Trace(Ray::Impl& state, ktm::uvec3 size)
        : backend(state.backend), dimensions(size), bindings(std::make_shared<BindingSnapshot>()) {}

    std::shared_ptr<RayTracePipelineVulkan> backend;
    ktm::uvec3 dimensions;
    std::shared_ptr<BindingSnapshot> bindings;
    std::vector<uint8_t> push, uniform;
    std::shared_ptr<UniformSnapshot> parameters;
    Entry queueEntry(std::shared_ptr<HardwareExecutor::Command::Impl> owner) override { return RecordedCommand(*this, std::move(owner)); }
    ExecutorType getExecutorType() override { return ExecutorType::Compute; }
    void resolveResourceUses(ResourceAccessList& uses) override
    {
        bindings->resolveResourceUses(uses);
        uses.buffer(backend->sbt.value, traceStage, VK_ACCESS_2_SHADER_READ_BIT);
    }
    void commitCommand(HardwareExecutorVulkan& executor) override
    {
        const auto cb = executor.currentRecordQueue->commandBuffer;
        if (!parameters)
            parameters = backend->uniformPool.acquire(uniform, backend->uniformLayout);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, backend->pipeline);
        bindShaderTables(cb, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, backend->layout,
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
    if (shader.callable.empty()) {
        checkStage(shader.miss, shader.missEntry);
        checkStage(shader.closestHit, shader.closestHitEntry);
    } else {
        if (!shader.miss.empty() || !shader.closestHit.empty())
            throw std::invalid_argument("Inline query callable pipelines cannot have hit groups");
        checkStage(shader.callable, shader.callableEntry);
    }
    const auto& limits = rayDevice().supportedProperties.properties.limits;
    if (shader.pushBytes % 4 || shader.pushBytes > limits.maxPushConstantsSize || shader.uniformBytes > limits.maxUniformBufferRange)
        throw std::invalid_argument("Invalid ray tracing parameter sizes");
    impl_->backend->create(shader);
}

template<class... Stages>
HardwareExecutor::Command RayTracePipeline<Stages...>::dispatch(
    ktm::uvec3 dimensions, std::span<const std::byte> push, std::span<const ComputePipeline<>::Binding> resources,
    std::span<const std::byte> uniform, std::span<const std::byte> arguments,
    uint32_t argumentAddressOffset, std::span<const ComputePipeline<>::ArgumentPointer> pointers) const
{
    auto& state = Impl::checked(impl_);
    if (push.size() != state.backend->pushBytes || uniform.size() != state.backend->uniformBytes)
        throw std::invalid_argument("Ray tracing parameter size differs from the runtime shader layout");
    if (!dimensions.x || !dimensions.y || !dimensions.z) return HardwareExecutor::Command(nullptr);
    validateDimensions(dimensions);
    auto trace = std::make_shared<HardwareExecutor::Command::Impl::Trace>(state, dimensions);
    trace->push = copyParameterBytes(reinterpret_cast<const uint8_t*>(push.data()), push.size());
    trace->uniform = copyParameterBytes(reinterpret_cast<const uint8_t*>(uniform.data()), uniform.size());
    trace->bindings->captureRuntime(traceStage, trace->push, trace->uniform, resources, arguments, argumentAddressOffset, pointers);
    return HardwareExecutor::Command(std::move(trace));
}

template<class... Stages>
RayTracePipeline<Stages...>::~RayTracePipeline() = default;
template<class... Stages>
RayTracePipeline<Stages...>::RayTracePipeline(RayTracePipeline&&) noexcept = default;
template<class... Stages>
RayTracePipeline<Stages...>& RayTracePipeline<Stages...>::operator=(RayTracePipeline&&) noexcept = default;

template struct RayTracePipeline<>;
