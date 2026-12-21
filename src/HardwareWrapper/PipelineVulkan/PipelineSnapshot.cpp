#include "PipelineSnapshot.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace {
using Descriptor = HardwareExecutor::Descriptor;

VkAccessFlags2 shaderAccess(Descriptor::Use use)
{
    switch (use) {
    case Descriptor::Use::Read: case Descriptor::Use::Sampled: return VK_ACCESS_2_SHADER_READ_BIT;
    case Descriptor::Use::Write: return VK_ACCESS_2_SHADER_WRITE_BIT;
    case Descriptor::Use::ReadWrite: return VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
    }
    throw std::invalid_argument("Invalid shader descriptor access");
}
}

struct BindingSnapshot::BufferTable
{
    struct Entry {
        HardwareBuffer buffer;
        uint32_t offset;
        VkAccessFlags2 access;
    };
    std::vector<Entry> entries;
    std::vector<std::byte> records;
    HardwareBuffer storage;
    std::once_flag initialized;

    void prepare()
    {
        std::call_once(initialized, [&] {
            for (const auto& entry : entries) {
                const auto address = ResourceManager::addressOf(entry.buffer);
                std::memcpy(records.data() + entry.offset, &address, sizeof(address));
            }
            auto upload = HardwareBuffer::parameterUpload(static_cast<uint32_t>(records.size()));
            if (!upload.copyFromData(records.data(), records.size()))
                throw std::runtime_error("Cannot upload runtime buffer table");
            storage = std::move(upload);
            std::vector<std::byte>().swap(records);
        });
    }
};

struct HardwareExecutor::Descriptor::Impl
{
    PipelineResource resource;
    Use use;
    std::optional<BindingSnapshot::Scene> scene;
    std::shared_ptr<BindingSnapshot::BufferTable> table;

    explicit Impl(std::shared_ptr<BindingSnapshot::BufferTable> value) : use(Use::Read), table(std::move(value)) {}

    explicit Impl(const BindingSnapshot::Scene& value) : use(Use::Read), scene(value) {}

    Impl(PipelineResource value, Use role) : resource(std::move(value)), use(role)
    {
        if (const auto* buffer = std::get_if<HardwareBuffer>(&resource)) {
            if (use == Use::Sampled || !*buffer || !(ResourceManager::get(*buffer)->bufferUsage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))
                throw std::invalid_argument("Shader descriptors require a storage buffer and a storage access mode");
        } else {
            const auto& image = std::get<HardwareImage>(resource);
            const auto usage = use == Use::Sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : VK_IMAGE_USAGE_STORAGE_BIT;
            if (!image || !(ResourceManager::get(image)->imageUsage & usage))
                throw std::invalid_argument("Image usage does not support this shader descriptor");
        }
    }

    static Descriptor create(PipelineResource resource, Use use)
    {
        return Descriptor(std::make_shared<const Impl>(std::move(resource), use));
    }
};

Descriptor HardwareExecutor::Descriptor::bufferTable(std::vector<std::byte> records, std::vector<BufferPatch> patches)
{
    if (records.empty() || records.size() > UINT32_MAX)
        throw std::invalid_argument("Invalid buffer table extent");
    auto table = std::make_shared<BindingSnapshot::BufferTable>();
    table->entries.reserve(patches.size());
    if (!std::ranges::is_sorted(patches, {}, &BufferPatch::offset))
        std::ranges::sort(patches, {}, &BufferPatch::offset);
    size_t end = 0;
    for (const auto& patch : patches) {
        const auto& native = patch.buffer.impl_;
        if (!native || native->scene || native->table || !std::holds_alternative<HardwareBuffer>(native->resource))
            throw std::invalid_argument("An address record requires a buffer descriptor");
        if (patch.offset > records.size() || sizeof(VkDeviceAddress) > records.size() - patch.offset)
            throw std::out_of_range("Buffer address exceeds table extent");
        if (patch.offset < end)
            throw std::invalid_argument("Buffer table address patches overlap");
        end = patch.offset + sizeof(VkDeviceAddress);
        table->entries.emplace_back(std::get<HardwareBuffer>(native->resource), patch.offset, shaderAccess(native->use));
    }
    table->records = std::move(records);
    return Descriptor(std::make_shared<const Impl>(std::move(table)));
}

Descriptor PipelineBinding::sceneDescriptor(const BindingSnapshot::Scene& scene)
{
    return Descriptor(std::make_shared<const Descriptor::Impl>(scene));
}

Descriptor HardwareBuffer::storeReadDescriptor() const { return Descriptor::Impl::create(*this, Descriptor::Use::Read); }
Descriptor HardwareBuffer::storeWriteDescriptor() const { return Descriptor::Impl::create(*this, Descriptor::Use::Write); }
Descriptor HardwareBuffer::storeReadWriteDescriptor() const { return Descriptor::Impl::create(*this, Descriptor::Use::ReadWrite); }

Descriptor HardwareImage::storeReadDescriptor() const { return Descriptor::Impl::create(*this, Descriptor::Use::Read); }
Descriptor HardwareImage::storeWriteDescriptor() const { return Descriptor::Impl::create(*this, Descriptor::Use::Write); }
Descriptor HardwareImage::storeReadWriteDescriptor() const { return Descriptor::Impl::create(*this, Descriptor::Use::ReadWrite); }
Descriptor HardwareImage::storeSampledDescriptor() const { return Descriptor::Impl::create(*this, Descriptor::Use::Sampled); }

void bindShaderTables(VkCommandBuffer command, VkPipelineBindPoint point, VkPipelineLayout layout,
                      VkDescriptorSet parameters)
{
    using Layout = RuntimeShaderLayout;
    std::array<VkDescriptorSet, Layout::tableCount + 1> sets{};
    const auto& tables = getHardwareContext().getMainDevice()->resourceManager.bindlessDescriptors;
    for (size_t i = 0; i < Layout::tableCount; ++i)
        sets[i] = tables[i].descriptorSet;
    sets[Layout::parameterSet] = parameters;
    vkCmdBindDescriptorSets(command, point, layout, 0, Layout::tableCount + uint32_t(parameters != VK_NULL_HANDLE),
                            sets.data(), 0, nullptr);
}

std::vector<uint8_t> copyParameterBytes(const uint8_t* data, size_t size)
{
    return data && size ? std::vector<uint8_t>(data, data + size) : std::vector<uint8_t>{};
}

VkDescriptorSetLayout createUniformSnapshotLayout(VkDevice device, bool uniform, bool scene)
{
    const VkDescriptorSetLayoutBinding bindings[]{
        {RuntimeShaderLayout::uniformBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr},
        {RuntimeShaderLayout::sceneBinding, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_ALL, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    info.bindingCount = uint32_t(uniform) + uint32_t(scene);
    info.pBindings = bindings + !uniform;
    VkDescriptorSetLayout layout{};
    coronaHardwareCheck(vkCreateDescriptorSetLayout(device, &info, nullptr, &layout));
    return layout;
}

UniformSnapshot::~UniformSnapshot()
{
    if (pool) vkDestroyDescriptorPool(device, pool, nullptr);
}

void UniformSnapshot::prepare(std::span<const uint8_t> bytes, VkDescriptorSetLayout layout, VkAccelerationStructureKHR scene)
{
    if (bytes.empty() && !scene) return;
    if (!bytes.empty() && !buffer) buffer = HardwareBuffer(static_cast<uint32_t>(bytes.size()), HardwareBuffer::Usage::UniformBuffer);
    if (uploadedBytes.size() != bytes.size() || !std::equal(bytes.begin(), bytes.end(), uploadedBytes.begin()))
    {
        if (!buffer.copyFromData(bytes.data(), bytes.size()))
            throw std::runtime_error("Cannot upload invocation uniform data");
        uploadedBytes.assign(bytes.begin(), bytes.end());
    }
    if (set) return;
    device = getHardwareContext().getMainDevice()->deviceManager.getLogicalDevice();
    VkDescriptorPoolSize sizes[]{{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1}};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = uint32_t(!bytes.empty()) + uint32_t(scene != VK_NULL_HANDLE);
    poolInfo.pPoolSizes = sizes + bytes.empty();
    coronaHardwareCheck(vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool));
    VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation.descriptorPool = pool;
    allocation.descriptorSetCount = 1;
    allocation.pSetLayouts = &layout;
    coronaHardwareCheck(vkAllocateDescriptorSets(device, &allocation, &set));
    VkDescriptorBufferInfo info{};
    VkWriteDescriptorSetAccelerationStructureKHR as{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    as.accelerationStructureCount = 1;
    as.pAccelerationStructures = &scene;
    VkWriteDescriptorSet writes[2]{};
    uint32_t count = 0;
    if (!bytes.empty()) {
        info = {ResourceManager::get(buffer)->bufferHandle, 0, bytes.size()};
        auto& write = writes[count++];
        write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = set;
        write.descriptorCount = 1;
        write.dstBinding = RuntimeShaderLayout::uniformBinding;
        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        write.pBufferInfo = &info;
    }
    if (scene) {
        auto& write = writes[count++];
        write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &as};
        write.dstSet = set;
        write.dstBinding = RuntimeShaderLayout::sceneBinding;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    }
    vkUpdateDescriptorSets(device, count, writes, 0, nullptr);
}

std::shared_ptr<UniformSnapshot> UniformSnapshotPool::acquire(std::span<const uint8_t> bytes, VkDescriptorSetLayout layout,
                                                              VkAccelerationStructureKHR scene)
{
    if (bytes.empty() && !scene) return {};
    std::lock_guard lock(mutex);
    if (!slots.empty()) {
        // Immutable bytes and descriptor sets can serve multiple in-flight invocations.
        const auto& latest = slots[next ? next - 1 : slots.size() - 1];
        if (std::ranges::equal(bytes, latest->uploadedBytes)) return latest;
    }
    for (size_t visited = 0; visited < slots.size(); ++visited)
    {
        const size_t index = (next + visited) % slots.size();
        if (slots[index].use_count() == 1)
        {
            slots[index]->prepare(bytes, layout, scene);
            next = (index + 1) % slots.size();
            return slots[index];
        }
    }
    auto slot = std::make_shared<UniformSnapshot>();
    slot->prepare(bytes, layout, scene);
    slots.push_back(slot);
    next = 0;
    return slot;
}

void BindingSnapshot::captureRuntime(VkPipelineStageFlags2 stages, std::vector<uint8_t>& pushConstant,
                                     std::vector<uint8_t>& uniformBytes, std::span<const Compute::Binding> resources,
                                     std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
                                     std::span<const Compute::ArgumentPointer> pointers)
{
    using Target = Compute::Target;
    if (arguments.size() > UINT32_MAX) throw std::length_error("Runtime arguments exceed the buffer size limit");
    auto bytes = copyParameterBytes(reinterpret_cast<const uint8_t*>(arguments.data()), arguments.size());
    const auto patch = [&](Target target, uint32_t offset, auto value) {
        auto* block = target == Target::Push ? &pushConstant : target == Target::Uniform ? &uniformBytes :
                      target == Target::Arguments ? &bytes : nullptr;
        if (!block || offset > block->size() || sizeof(value) > block->size() - offset)
            throw std::out_of_range("Runtime resource patch exceeds its parameter block");
        std::memcpy(block->data() + offset, &value, sizeof(value));
    };

    // Resolve each patch once. The same snapshot owns the handles and declares
    // their access to the barrier planner, including indirect/bindless resources.
    runtimeStages = stages;
    runtimeUses.reserve(resources.size() + !bytes.empty());
    for (const auto& resource : resources) {
        if (resource.indexMask && (!resource.narrowIndex || (resource.indexMask & RuntimeShaderLayout::indexMask)))
            throw std::invalid_argument("Descriptor tag overlaps the index or is not narrow");
        const auto& native = resource.descriptor.impl_;
        if (!native) throw std::invalid_argument("Cannot bind an empty descriptor");
        if (resource.sampler != HardwareImage::Sampler::ImageDefault && native->use != Descriptor::Use::Sampled)
            throw std::invalid_argument("A sampler override requires a sampled image");
        if (native->table) {
            if (resource.narrowIndex || resource.bufferOffset)
                throw std::invalid_argument("Buffer tables require a full address without offsets");
            // KeepAlive can refer to an address saved by an earlier dispatch.
            // Keep its storage and access dependencies even without a patch.
            native->table->prepare();
            if (resource.target != Target::KeepAlive)
                patch(resource.target, resource.offset, ResourceManager::addressOf(native->table->storage));
            bufferTables.push_back(native->table);
            continue;
        }
        if (native->scene) {
            if (resource.narrowIndex || resource.bufferOffset)
                throw std::invalid_argument("Scene bindings require a full address without offsets");
            const auto address = captureScene(*native->scene, stages);
            if (resource.target != Target::KeepAlive) patch(resource.target, resource.offset, address);
            continue;
        }
        const auto& binding = runtimeUses.emplace_back(native->resource, shaderAccess(native->use));
        if (resource.target == Target::KeepAlive) continue;
        if (auto* buffer = std::get_if<HardwareBuffer>(&binding.resource); buffer && !resource.narrowIndex) {
            const auto* value = ResourceManager::get(*buffer);
            if (resource.bufferOffset >= uint64_t(value->elementCount) * value->elementSize)
                throw std::out_of_range("Runtime binding starts outside the buffer");
            patch(resource.target, resource.offset, ResourceManager::addressOf(*buffer) + resource.bufferOffset);
            continue;
        }
        if (resource.bufferOffset) throw std::invalid_argument("Descriptor indices do not take a buffer offset");
        int32_t index;
        if (auto* buffer = std::get_if<HardwareBuffer>(&binding.resource)) {
            auto* value = ResourceManager::get(*buffer);
            index = value->resourceManager->storeDescriptor(*value);
        } else {
            auto* image = ResourceManager::get(std::get<HardwareImage>(binding.resource));
            index = native->use == Descriptor::Use::Sampled ? image->resourceManager->storeSampledDescriptor(*image, resource.sampler)
                                                            : image->resourceManager->storeDescriptor(*image);
        }
        if (static_cast<uint32_t>(index) >= RuntimeShaderLayout::indexMask)
            throw std::out_of_range("Descriptor index exceeds the runtime shader layout");
        if (resource.narrowIndex) patch(resource.target, resource.offset, static_cast<uint32_t>(index) | resource.indexMask);
        else patch(resource.target, resource.offset, static_cast<uint64_t>(index));
    }
    if (!bytes.empty()) {
        auto upload = HardwareBuffer::parameterUpload(static_cast<uint32_t>(bytes.size()));
        const auto address = ResourceManager::addressOf(upload);
        if (argumentAddressOffset != UINT32_MAX) patch(Target::Push, argumentAddressOffset, address);
        for (const auto& pointer : pointers) {
            if (pointer.argumentOffset >= bytes.size()) throw std::out_of_range("Invalid runtime argument pointer");
            patch(pointer.target, pointer.offset, address + pointer.argumentOffset);
        }
        if (!upload.copyFromData(bytes.data(), bytes.size()))
            throw std::runtime_error("Runtime arguments require a mapped upload buffer");
        runtimeUses.emplace_back(std::move(upload), VK_ACCESS_2_SHADER_READ_BIT);
    } else if (!pointers.empty()) throw std::invalid_argument("Argument pointers require argument storage");
}

void BindingSnapshot::resolveResourceUses(ResourceAccessList& result) const
{
    auto expected = runtimeUses.size();
    for (const auto& table : bufferTables) expected += table->entries.size() + 1;
    if (expected > 8) result.uses.reserve(result.uses.size() + expected);
    if (!scenes.empty()) resolveScenes(result);
    // A reusable address table does not make its contents read-only. Preserve
    // alias merging and the actual stages of each dispatch, including replay.
    for (const auto& table : bufferTables) {
        result.buffer(*ResourceManager::get(table->storage), runtimeStages, VK_ACCESS_2_SHADER_READ_BIT);
        for (const auto& entry : table->entries)
            result.buffer(*ResourceManager::get(entry.buffer), runtimeStages, entry.access);
    }
    for (const auto& use : runtimeUses) {
        if (const auto* buffer = std::get_if<HardwareBuffer>(&use.resource))
            result.buffer(*ResourceManager::get(*buffer), runtimeStages, use.access);
        else {
            auto* image = ResourceManager::get(std::get<HardwareImage>(use.resource));
            result.image(*image, runtimeStages, use.access, VK_IMAGE_LAYOUT_GENERAL, imageViewRange(*image));
        }
    }
}
