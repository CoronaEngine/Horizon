#include "PipelineSnapshot.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>

#ifdef HORIZON_ENABLE_HELICON
bool sameResource(const PipelineResource& a, const PipelineResource& b)
{
    if (a.index() != b.index()) return false;
    if (const auto* buffer = std::get_if<HardwareBuffer>(&a))
        return ResourceManager::get(*buffer) == ResourceManager::get(std::get<HardwareBuffer>(b));
    return ResourceManager::get(std::get<HardwareImage>(a)) == ResourceManager::get(std::get<HardwareImage>(b));
}

void PipelineBindings::erase(uint64_t offset, size_t size, bool uniform)
{
    const auto count = std::erase_if(values, [&](const PipelineBinding& binding) {
        return binding.fixedSlot == UINT32_MAX && binding.uniform == uniform &&
               binding.offset < offset + size && offset < binding.offset + binding.size;
    });
    if (count) cached.reset();
}

#endif

namespace {
#ifdef HORIZON_ENABLE_HELICON
using BindType = EmbeddedShader::ShaderCodeModule::ShaderResources::BindType;
#endif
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

#ifdef HORIZON_ENABLE_HELICON
Descriptor::Use reflectedUse(EmbeddedShader::Ast::AccessPermissions access, bool sampled)
{
    using Access = EmbeddedShader::Ast::AccessPermissions;
    using Use = Descriptor::Use;
    if (sampled && access != Access::ReadOnly)
        throw std::invalid_argument("Sampling requires a read-only image binding");
    switch (access) {
    case Access::ReadOnly: return sampled ? Use::Sampled : Use::Read;
    case Access::WriteOnly: return Use::Write;
    case Access::ReadAndWrite: return Use::ReadWrite;
    default: throw std::invalid_argument("Shader descriptor has no access");
    }
}

inline bool writeBytes(std::span<uint8_t> target, uint64_t offset, const void* data, size_t size)
{
    if (!target.data() || !data || !size || offset > target.size() || size > target.size() - offset)
        return false;
    std::memcpy(target.data() + offset, data, size);
    return true;
}

int32_t descriptorIndex(const PipelineBinding& binding)
{
    return std::visit([&](const auto& value) -> int32_t {
        if (!value) throw std::invalid_argument("A pipeline binding has no resource");
        if constexpr (std::is_same_v<std::decay_t<decltype(value)>, HardwareBuffer>)
            return ResourceManager::get(value)->bindlessIndex;
        else {
            const auto* image = ResourceManager::get(value);
            return binding.table == RuntimeShaderLayout::sampledImageSet && (image->imageUsage & VK_IMAGE_USAGE_STORAGE_BIT)
                       ? image->sampledIndex : image->bindlessIndex;
        }
    }, binding.resource);
}
#endif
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

#ifdef HORIZON_ENABLE_HELICON
PipelineBinding::PipelineBinding(const Descriptor& descriptor)
    : PipelineBinding(descriptor.impl_ ? *descriptor.impl_ : throw std::invalid_argument("Cannot bind an empty descriptor")) {}

PipelineBinding::PipelineBinding(PipelineResource resource, EmbeddedShader::Ast::AccessPermissions access, bool sampled)
    : PipelineBinding(Descriptor::Impl(std::move(resource), reflectedUse(access, sampled))) {}

PipelineBinding::PipelineBinding(Descriptor::Impl descriptor)
    : resource(std::move(descriptor.resource))
{
    if (descriptor.scene || descriptor.table) throw std::invalid_argument("Indirect descriptors require a runtime shader binding");
    using Use = Descriptor::Use;
    table = std::holds_alternative<HardwareBuffer>(resource) ? RuntimeShaderLayout::storageBufferSet
          : descriptor.use == Use::Sampled ? RuntimeShaderLayout::sampledImageSet : RuntimeShaderLayout::storageImageSet;
    access = shaderAccess(descriptor.use);
}

void PipelineBinding::applyFieldAccess(uint32_t set, uint32_t binding, EmbeddedShader::Ast::AccessPermissions declared, bool aliased)
{
    using Access = EmbeddedShader::Ast::AccessPermissions;
    if (binding != RuntimeShaderLayout::tableBinding || set != table)
        throw std::invalid_argument("Descriptor does not match the shader field's table");
    if (declared == Access::None && !aliased) return;
    VkAccessFlags2 allowed{};
    if ((declared & Access::ReadOnly) != Access::None) allowed |= VK_ACCESS_2_SHADER_READ_BIT;
    if ((declared & Access::WriteOnly) != Access::None) allowed |= VK_ACCESS_2_SHADER_WRITE_BIT;
    if ((allowed & access) != access)
        throw std::invalid_argument("Descriptor access is incompatible with the shader field");
    // All shader names for the same physical slot share this captured binding.
    if (aliased) access = allowed;
}

void PipelineBindings::set(PipelineBinding next)
{
    for (const auto& binding : values)
        if (binding.offset == next.offset && binding.size == next.size && binding.uniform == next.uniform &&
            binding.fixedSlot == next.fixedSlot && binding.table == next.table &&
            binding.access == next.access && binding.stages == next.stages &&
            sameResource(binding.resource, next.resource)) return;
    if (next.fixedSlot == UINT32_MAX)
        erase(next.offset, next.size, next.uniform);
    else
        std::erase_if(values, [&](const PipelineBinding& binding) {
            return binding.fixedSlot == next.fixedSlot && binding.table == next.table;
        });
    values.push_back(std::move(next));
    cached.reset();
}

void PipelineBindings::writeValue(std::span<uint8_t> pushConstants, std::span<uint8_t> uniformBytes, int32_t bindType,
                                  uint64_t offset, const void* data, size_t size)
{
    const bool uniform = bindType == BindType::uniformBufferMembers;
    if (!uniform && bindType != BindType::pushConstantMembers)
        throw std::invalid_argument("A descriptor field requires a resource object");
    if (!writeBytes(uniform ? uniformBytes : pushConstants, offset, data, size))
        throw std::invalid_argument("Shader parameter write exceeds its parameter block");
    erase(offset, size, uniform);
}

void PipelineBindings::writeResource(std::span<uint8_t> pushConstants, std::span<uint8_t> uniformBytes, int32_t bindType,
                                     uint64_t offset, uint32_t typeSize, PipelineBinding value,
                                     VkPipelineStageFlags2 stages, std::optional<uint32_t> fixedSlot)
{
    value.stages = stages;
    if (!value.access || !stages) throw std::invalid_argument("Shader descriptor has no access or stage");

    if (bindType == BindType::uniformBufferMembers || bindType == BindType::pushConstantMembers) {
        const uint32_t marker[] = {pendingDescriptorIndex, 0};
        if (typeSize != sizeof(uint32_t) && typeSize != sizeof(marker))
            throw std::invalid_argument("A shader descriptor index must occupy four or eight bytes");
        value.uniform = bindType == BindType::uniformBufferMembers;
        value.offset = offset;
        value.size = typeSize;
        if (!writeBytes(value.uniform ? uniformBytes : pushConstants, offset, marker, typeSize))
            throw std::invalid_argument("Shader descriptor exceeds its parameter block");
    } else {
        uint32_t expectedTable;
        switch (bindType) {
        case BindType::storageBuffer: case BindType::rawBuffer: expectedTable = 1; break;
        case BindType::storageTexture: expectedTable = 2; break;
        case BindType::sampledImages: case BindType::texture: case BindType::sampler: expectedTable = 0; break;
        default: throw std::invalid_argument("Shader field cannot bind a descriptor");
        }
        if (value.table != expectedTable || !fixedSlot)
            throw std::invalid_argument("Descriptor does not match the shader field");
        value.fixedSlot = *fixedSlot;
    }
    set(std::move(value));
}

void PipelineBindings::bindAuto(std::span<uint8_t> pushConstants, std::span<uint8_t> uniformBytes,
                                const EmbeddedShader::AutoBindEntry& entry)
{
    if (entry.boundValueRef) {
        writeValue(pushConstants, uniformBytes, entry.bindType, entry.byteOffset, entry.boundValueRef, entry.boundValueSize);
        return;
    }
    if (!entry.boundResourceRef) return;
    void* resource = *entry.boundResourceRef;
    if (!resource) throw std::invalid_argument("An active EDSL shader resource has no binding");
    auto handle = entry.boundResourceIsBuffer ? PipelineResource(*static_cast<HardwareBuffer*>(resource))
                                              : PipelineResource(*static_cast<HardwareImage*>(resource));
    VkPipelineStageFlags2 stages{};
    if (entry.stages & 1) stages |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
    if (entry.stages & 2) stages |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    if (entry.stages & 4) stages |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    PipelineBinding value(std::move(handle), entry.access, entry.sampled);
    writeResource(pushConstants, uniformBytes, entry.bindType, entry.byteOffset, entry.typeSize, std::move(value), stages);
}

void PipelineBindings::addLayout(const EmbeddedShader::ShaderCodeModule::ShaderResources& resources)
{
    for (const auto& info : resources.bindInfoPool) {
        switch (info.bindType) {
        case BindType::sampledImages: case BindType::texture: case BindType::sampler:
        case BindType::storageBuffer: case BindType::rawBuffer: case BindType::storageTexture: break;
        default: continue;
        }
        if (info.binding == RuntimeShaderLayout::tableBinding && info.set < tableLimits.size() && info.elementCount &&
            info.elementCount < tableLimits[info.set])
            tableLimits[info.set] = static_cast<uint32_t>(info.elementCount);
    }
}

std::shared_ptr<BindingSnapshot> PipelineBindings::snapshot()
{
    if (!cached) {
        auto next = std::make_shared<BindingSnapshot>();
        next->values = values;
        next->tableLimits = tableLimits;
        cached = std::move(next);
    }
    return cached;
}

BindingSnapshot::~BindingSnapshot()
{
    for (auto pool : pools) if (pool) vkDestroyDescriptorPool(device, pool, nullptr);
}

void BindingSnapshot::prepareDescriptors()
{
    std::lock_guard lock(prepareMutex);
    if (prepared) return;
    // An automatic slot belongs to its resource wrapper until retirement;
    // fixed bindings cannot overwrite it. Reuse it across binding snapshots.
    auto& manager = getHardwareContext().getMainDevice()->resourceManager;
    for (auto& binding : values) {
        if (auto buffer = std::get_if<HardwareBuffer>(&binding.resource))
            (void)manager.storeDescriptor(*ResourceManager::get(*buffer));
        else {
            auto& image = *ResourceManager::get(std::get<HardwareImage>(binding.resource));
            if (binding.table == RuntimeShaderLayout::sampledImageSet) manager.storeSampledDescriptor(image);
            else (void)manager.storeDescriptor(image);
        }
    }
    device = getHardwareContext().getMainDevice()->deviceManager.getLogicalDevice();
    constexpr VkDescriptorType types[] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                          VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    for (uint32_t tableIndex = 0; tableIndex < RuntimeShaderLayout::tableCount; ++tableIndex)
    {
        if (sets[tableIndex]) continue;
        const bool used = std::any_of(values.begin(), values.end(), [&](const auto& binding) {
            return binding.table == tableIndex && (binding.fixedSlot != UINT32_MAX || tableLimits[tableIndex] != UINT32_MAX);
        });
        if (!used) continue;
        const auto& table = manager.bindlessDescriptors[tableIndex];
        // Private tables hold only descriptors dereferenced by this invocation.
        // Reserve fixed slots first so a managed parameter can never alias a different resource.
        const uint32_t managedLimit = std::min(table.capacity, tableLimits[tableIndex]);
        std::vector<int32_t> slots(managedLimit, -1);
        for (const auto& binding : values) {
            if (binding.table != tableIndex || binding.fixedSlot == UINT32_MAX) continue;
            if (binding.fixedSlot >= table.capacity) throw std::out_of_range("Fixed descriptor slot exceeds table capacity");
            // A named field may refer to a longer alias of this table in another shader stage.
            if (binding.fixedSlot >= slots.size()) slots.resize(binding.fixedSlot + 1, -1);
            slots[binding.fixedSlot] = descriptorIndex(binding);
        }
        auto managed = std::span(slots).first(managedLimit);
        for (auto& binding : values) {
            if (binding.table != tableIndex || binding.fixedSlot != UINT32_MAX) continue;
            const int32_t index = descriptorIndex(binding);
            auto position = std::ranges::find(managed, index);
            if (position == managed.end()) position = std::ranges::find(managed, -1);
            if (position == managed.end()) throw std::length_error("Private descriptor table is full");
            *position = index;
            binding.privateSlot = static_cast<uint32_t>(position - managed.begin());
        }
        // PARTIALLY_BOUND lets us populate only the used slots. The shared
        // layout still has a fixed count, which the pool must accommodate.
        VkDescriptorPoolSize size{types[tableIndex], table.capacity};
        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &size;
        VkDescriptorPool pool{};
        coronaHardwareCheck(vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool));
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = pool;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &table.descriptorSetLayout;
        VkDescriptorSet set{};
        const VkResult result = vkAllocateDescriptorSets(device, &allocate, &set);
        if (result != VK_SUCCESS) {
            vkDestroyDescriptorPool(device, pool, nullptr);
            coronaHardwareCheck(result);
        }
        pools[tableIndex] = pool;
        sets[tableIndex] = set;
        for (uint32_t destination = 0; destination < slots.size(); ++destination)
        {
            if (slots[destination] < 0) continue;
            VkCopyDescriptorSet slot{VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET};
            slot.srcSet = table.descriptorSet;
            slot.srcBinding = slot.dstBinding = RuntimeShaderLayout::tableBinding;
            slot.srcArrayElement = static_cast<uint32_t>(slots[destination]);
            slot.dstSet = sets[tableIndex];
            slot.dstArrayElement = destination;
            slot.descriptorCount = 1;
            vkUpdateDescriptorSets(device, 0, nullptr, 1, &slot);
        }
    }
    prepared = true;
}

void bindShaderTables(VkCommandBuffer command, VkPipelineBindPoint point, VkPipelineLayout layout,
                      const BindingSnapshot* snapshot, VkDescriptorSet parameters)
#else
void bindShaderTables(VkCommandBuffer command, VkPipelineBindPoint point, VkPipelineLayout layout,
                      VkDescriptorSet parameters)
#endif
{
    using Layout = RuntimeShaderLayout;
    std::array<VkDescriptorSet, Layout::tableCount + 1> sets{};
    const auto& tables = getHardwareContext().getMainDevice()->resourceManager.bindlessDescriptors;
    for (size_t i = 0; i < Layout::tableCount; ++i) {
#ifdef HORIZON_ENABLE_HELICON
        if (snapshot && snapshot->sets[i]) {
            sets[i] = snapshot->sets[i];
            continue;
        }
#endif
        sets[i] = tables[i].descriptorSet;
    }
    sets[Layout::parameterSet] = parameters;
    vkCmdBindDescriptorSets(command, point, layout, 0, Layout::tableCount + uint32_t(parameters != VK_NULL_HANDLE),
                            sets.data(), 0, nullptr);
}

#ifdef HORIZON_ENABLE_HELICON
void BindingSnapshot::writeParameters(std::span<uint8_t> pushConstants, std::span<uint8_t> uniformBytes) const
{
    for (const auto& binding : values)
    {
        if (binding.fixedSlot != UINT32_MAX) continue;
        const auto target = binding.uniform ? uniformBytes : pushConstants;
        if (binding.offset > target.size() || binding.size > target.size() - binding.offset) continue;
        uint32_t stored{};
        std::memcpy(&stored, target.data() + binding.offset, sizeof(stored));
        if (stored != pendingDescriptorIndex) continue;
        const int32_t index = binding.privateSlot == UINT32_MAX ? descriptorIndex(binding) : static_cast<int32_t>(binding.privateSlot);
        if (index < 0) throw std::runtime_error("Pipeline descriptors have not been prepared");
        std::memcpy(target.data() + binding.offset, &index, sizeof(index));
    }
}
#endif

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
#ifdef HORIZON_ENABLE_HELICON
    expected += values.size();
#endif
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
    const auto resolve = [&](const PipelineResource& resource, VkPipelineStageFlags2 stages, VkAccessFlags2 access) {
        if (const auto* buffer = std::get_if<HardwareBuffer>(&resource))
            result.buffer(*ResourceManager::get(*buffer), stages, access);
        else {
            auto* image = ResourceManager::get(std::get<HardwareImage>(resource));
            result.image(*image, stages, access, VK_IMAGE_LAYOUT_GENERAL, imageViewRange(*image));
        }
    };
    for (const auto& use : runtimeUses) resolve(use.resource, runtimeStages, use.access);
#ifdef HORIZON_ENABLE_HELICON
    for (const auto& binding : values)
        if (binding.access) resolve(binding.resource, binding.stages, binding.access);
#endif
}
