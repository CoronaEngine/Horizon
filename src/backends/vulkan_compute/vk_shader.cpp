//
//

#include "vk_shader.h"
#include "vk_compute_device.h"
#include "vk_ray_tracing_shader.h"

namespace ocarina {

VkShaderBase::VkShaderBase(VulkanComputeDevice *device, const Function &function, ShaderExecutionMode mode,
                           const string &description)
    : mode_(mode), description_(description), device_(device), parameter_layout_(function, description),
      uniform_layout_(ocarina::uniform_layout(function)) {
    const VkDevice vk_device = device_->logical_device();
    // Value uniforms live in their own dynamic UBO at set 2. Raster keeps them in
    // push constants; compute and raytracing entries use this block.
    if (uniform_layout_.value_size != 0u) {
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0u;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        binding.descriptorCount = 1u;
        binding.stageFlags = parameter_stage();
        VkDescriptorSetLayoutCreateInfo set_layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        set_layout.bindingCount = 1u;
        set_layout.pBindings = &binding;
        OC_VK_CHECK(vkCreateDescriptorSetLayout(vk_device, &set_layout, nullptr, &uniform_set_layout_));
        VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1u};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = 1u;
        pool.poolSizeCount = 1u;
        pool.pPoolSizes = &pool_size;
        OC_VK_CHECK(vkCreateDescriptorPool(vk_device, &pool, nullptr, &uniform_pool_));
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = uniform_pool_;
        allocate.descriptorSetCount = 1u;
        allocate.pSetLayouts = &uniform_set_layout_;
        OC_VK_CHECK(vkAllocateDescriptorSets(vk_device, &allocate, &uniform_set_));
        uniform_buf_ = device_->allocate_buffer(uniform_layout_.value_size, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                                true, "shader_uniforms");
        VkDescriptorBufferInfo buffer{uniform_buf_.buffer, 0u, uniform_layout_.value_size};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = uniform_set_;
        write.dstBinding = 0u;
        write.descriptorCount = 1u;
        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        write.pBufferInfo = &buffer;
        vkUpdateDescriptorSets(vk_device, 1u, &write, 0u, nullptr);
    }

    VkPushConstantRange pc_range{};
    pc_range.stageFlags = parameter_stage();
    pc_range.offset     = 0;
    pc_range.size       = parameter_layout_.push_bytes();

    // Set 1 is the optional read-only parameter block; the uniform block must stay
    // at set 2, so the parameter layout is included whenever uniforms exist.
    VkDescriptorSetLayout layouts[] = {device_->global_desc_layout(), device_->parameter_uniform_layout(),
                                       uniform_set_layout_};
    VkPipelineLayoutCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    ci.setLayoutCount         = uniform_set_layout_ != VK_NULL_HANDLE ? 3u : (parameters_uniform() ? 2u : 1u);
    ci.pSetLayouts            = layouts;
    ci.pushConstantRangeCount = 1u;
    ci.pPushConstantRanges    = &pc_range;
    OC_VK_CHECK(vkCreatePipelineLayout(vk_device, &ci, nullptr, &layout_));
}

VkShaderBase::~VkShaderBase() noexcept {
    if (pipeline_ != VK_NULL_HANDLE)
        vkDestroyPipeline(device_->logical_device(), pipeline_, nullptr);
    if (layout_ != VK_NULL_HANDLE)
        vkDestroyPipelineLayout(device_->logical_device(), layout_, nullptr);
    if (params_uniform_pool_ != VK_NULL_HANDLE)
        vkDestroyDescriptorPool(device_->logical_device(), params_uniform_pool_, nullptr);
    if (params_buf_.buffer != VK_NULL_HANDLE)
        device_->free_buffer(params_buf_);
    if (uniform_buf_.buffer != VK_NULL_HANDLE)
        device_->free_buffer(uniform_buf_);
    if (uniform_pool_ != VK_NULL_HANDLE)
        vkDestroyDescriptorPool(device_->logical_device(), uniform_pool_, nullptr);
    if (uniform_set_layout_ != VK_NULL_HANDLE)
        vkDestroyDescriptorSetLayout(device_->logical_device(), uniform_set_layout_, nullptr);
}

VkPipelineBindPoint VkShaderBase::bind_point() const noexcept {
    return mode_ == ShaderExecutionMode::RayTracingPipeline ?
               VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR : VK_PIPELINE_BIND_POINT_COMPUTE;
}

VkPipelineStageFlagBits VkShaderBase::access_stage() const noexcept {
    return mode_ == ShaderExecutionMode::RayTracingPipeline ?
               VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
}

VkShaderStageFlagBits VkShaderBase::parameter_stage() const noexcept {
    return mode_ == ShaderExecutionMode::RayTracingPipeline ? VK_SHADER_STAGE_RAYGEN_BIT_KHR : VK_SHADER_STAGE_COMPUTE_BIT;
}

VkPipelineShaderStageCreateInfo VkShaderBase::create_stage(const VkShaderModuleCode &module) const noexcept {
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = module.spirv.size() * 4;
    smi.pCode    = module.spirv.data();
    VkShaderModule shader_mod = VK_NULL_HANDLE;
    OC_VK_CHECK(vkCreateShaderModule(device_->logical_device(), &smi, nullptr, &shader_mod));

    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage               = module.stage;
    stage.module              = shader_mod;
    stage.pName               = module.entry.c_str();

    return stage;
}

VkComputeShader::VkComputeShader(VulkanComputeDevice *device, const VkShaderProgram &program, const Function &function,
                                 const string &description, uint3 workgroup_size)
    : VkShaderBase(device, function, program.execution_mode, description), function_(function),
      workgroup_size_(workgroup_size) {
    OC_ERROR_IF(program.modules.size() != 1 || program.modules.front().stage != VK_SHADER_STAGE_COMPUTE_BIT,
                "Expected one compute shader module for ", description);
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device_->physical_device(), &properties);
    const auto &counts = properties.limits.maxComputeWorkGroupCount;
    max_group_count_ = make_uint3(counts[0], counts[1], counts[2]);
    auto stage = create_stage(program.modules.front());
    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.stage  = stage;
    pci.layout = layout_;
    const bool capture_statistics = device_->has_pipeline_statistics();
    if (capture_statistics)
        pci.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    OC_VK_CHECK(vkCreateComputePipelines(
        device_->logical_device(), VK_NULL_HANDLE, 1u, &pci, nullptr, &pipeline_));
    if (capture_statistics)
        device_->report_pipeline_statistics(pipeline_, description);
    vkDestroyShaderModule(device_->logical_device(), stage.module, nullptr);
}

void VkShaderBase::launch(handle_ty stream, ShaderDispatchCommand *cmd) noexcept {
    const uint3 dim = cmd->dispatch_dim();
    if (!dim.x || !dim.y || !dim.z) return;
    device_->immediate_submit([&](VkCommandBuffer cb) {
        dispatch(cb, dim, cmd->argument_data(), 0, true, VK_NULL_HANDLE, 0u, cmd->uniforms());
    });
}

void VkShaderBase::dispatch(VkCommandBuffer cb, uint3 dim, span<const std::byte> data, VkDeviceAddress params,
                            bool bind_pipeline, VkDescriptorSet uniform_set, uint32_t uniform_offset,
                            span<const std::byte> uniforms) noexcept {
    if (!dim.x || !dim.y || !dim.z) return;
    OC_ERROR_IF(data.size_bytes() < parameter_layout_.extent,
                "Vulkan shader argument data is smaller than its parameter layout");
    if (!parameters_inline() && !params && !data.empty()) {
        if (params_buf_.buffer == VK_NULL_HANDLE) {
            params_buf_ = device_->allocate_buffer(
                (data.size_bytes() + 3u) / 4u * 4u,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                    (parameters_uniform() ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : 0u),
                true, "shader_params");
            if (parameters_uniform()) {
                VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1u};
                VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                pool.maxSets = 1u; pool.poolSizeCount = 1u; pool.pPoolSizes = &size;
                OC_VK_CHECK(vkCreateDescriptorPool(device_->logical_device(), &pool, nullptr, &params_uniform_pool_));
                VkDescriptorSetLayout layout = device_->parameter_uniform_layout();
                VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                allocate.descriptorPool = params_uniform_pool_; allocate.descriptorSetCount = 1u; allocate.pSetLayouts = &layout;
                OC_VK_CHECK(vkAllocateDescriptorSets(device_->logical_device(), &allocate, &params_uniform_set_));
                VkDescriptorBufferInfo buffer{params_buf_.buffer, 0u, parameter_layout_.uniform_bytes};
                VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                write.dstSet = params_uniform_set_; write.dstBinding = 0u; write.descriptorCount = 1u;
                write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; write.pBufferInfo = &buffer;
                vkUpdateDescriptorSets(device_->logical_device(), 1u, &write, 0u, nullptr);
            }
        }
        void *mapped = nullptr;
        OC_VK_CHECK(vmaMapMemory(device_->vma_allocator(), params_buf_.alloc, &mapped));
        memcpy(mapped, data.data(), data.size_bytes());
        OC_VK_CHECK(vmaFlushAllocation(device_->vma_allocator(), params_buf_.alloc, 0, data.size_bytes()));
        vmaUnmapMemory(device_->vma_allocator(), params_buf_.alloc);
    }

    if (bind_pipeline) {
        vkCmdBindPipeline(cb, bind_point(), pipeline_);
        VkDescriptorSet gs = device_->global_desc_set();
        vkCmdBindDescriptorSets(cb, bind_point(), layout_, 0, 1, &gs, 0, nullptr);
    }

    // Uniform values (set 2): upload when they changed and bind the dynamic block.
    if (uniform_set_ != VK_NULL_HANDLE && !uniforms.empty()) {
        const bool changed = uploaded_uniforms_.size() != uniforms.size() ||
                             std::memcmp(uploaded_uniforms_.data(), uniforms.data(), uniforms.size()) != 0;
        if (changed) {
            void *mapped = nullptr;
            OC_VK_CHECK(vmaMapMemory(device_->vma_allocator(), uniform_buf_.alloc, &mapped));
            std::memcpy(mapped, uniforms.data(),
                        std::min<size_t>(uniforms.size(), uniform_layout_.value_size));
            OC_VK_CHECK(vmaFlushAllocation(device_->vma_allocator(), uniform_buf_.alloc, 0, VK_WHOLE_SIZE));
            vmaUnmapMemory(device_->vma_allocator(), uniform_buf_.alloc);
            uploaded_uniforms_.assign(uniforms.begin(), uniforms.end());
        }
        const uint32_t offset = 0u;
        vkCmdBindDescriptorSets(cb, bind_point(), layout_, 2u, 1u, &uniform_set_, 1u, &offset);
    }

    if (parameters_uniform()) {
        OC_ERROR_IF(params && uniform_set == VK_NULL_HANDLE,
                    "Staged NRD UBO parameters require their immutable arena descriptor");
        VkDescriptorSet selected = params ? uniform_set : params_uniform_set_;
        const uint32_t offset = params ? uniform_offset : 0u;
        OC_ERROR_IF(selected == VK_NULL_HANDLE, "NRD UBO parameter descriptor is missing");
        // Dynamic offsets are per-dispatch state even if the pipeline and set0
        // remain bound. Never update a descriptor already used by pending work.
        vkCmdBindDescriptorSets(cb, bind_point(), layout_, 1u, 1u, &selected, 1u, &offset);
    }

    uint8_t pc[VkShaderParameterLayout::max_push_bytes]{};
    if (parameters_inline()) {
        if (parameter_layout_.extent)
            memcpy(pc + VkShaderParameterLayout::inline_offset, data.data(), parameter_layout_.extent);
    } else {
        uint64_t addr = params ? params : params_buf_.address;
        memcpy(pc + VkShaderParameterLayout::params_offset, &addr, sizeof(addr));
    }
    memcpy(pc + VkShaderParameterLayout::dim_offset, &dim, 12);

    record_dispatch(cb, dim, pc);
}

void VkShaderBase::dispatch_barrier(VkCommandBuffer cb) const noexcept {
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                            VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, access_stage(), device_->shader_stages() | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &barrier, 0, nullptr, 0, nullptr);
}

void VkComputeShader::record_dispatch(VkCommandBuffer cb, uint3 dim, uint8_t *pc) const noexcept {
    const uint3 wgs = workgroup_size_;
    uint3 grid = function_.grid_dim();
    // ray tracing launches exactly dispatch_dim rays and ignores compute launch
    // configuration. Ray queries run in a compute pipeline here, so derive
    // enough groups to cover that same raygen domain even for a configured grid.
    if (execution_mode() == ShaderExecutionMode::ComputeRayQuery ||
        execution_mode() == ShaderExecutionMode::ComputeSoftwareTrace ||
        function_.is_raytracing_kernel() || !grid.x || !grid.y || !grid.z)
        grid = make_uint3(dim.x / wgs.x + uint(dim.x % wgs.x != 0u),
                          dim.y / wgs.y + uint(dim.y % wgs.y != 0u),
                          dim.z / wgs.z + uint(dim.z % wgs.z != 0u));
    for (uint64_t z = 0; z < grid.z; z += max_group_count_.z)
        for (uint64_t y = 0; y < grid.y; y += max_group_count_.y)
            for (uint64_t x = 0; x < grid.x; x += max_group_count_.x) {
                const uint3 base = make_uint3(uint(x), uint(y), uint(z));
                const uint3 count = make_uint3(std::min(grid.x - base.x, max_group_count_.x),
                                              std::min(grid.y - base.y, max_group_count_.y),
                                              std::min(grid.z - base.z, max_group_count_.z));
                memcpy(pc + VkShaderParameterLayout::group_base_offset, &base, 12);
                vkCmdPushConstants(cb, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, parameter_layout_.push_bytes(), pc);
                vkCmdDispatch(cb, count.x, count.y, count.z);
            }
}

VkShaderBase *VkShaderFactory::create(VulkanComputeDevice *device, const VkShaderProgram &program,
                                      const Function &function, const string &description, uint3 workgroup_size) {
    if (program.execution_mode == ShaderExecutionMode::RayTracingPipeline)
        return new VkRayTracingShader(device, program, function, description);
    return new VkComputeShader(device, program, function, description, workgroup_size);
}

VkPrunedComputeShader::VkPrunedComputeShader(VulkanComputeDevice *device, const Function &function,
                                             std::shared_ptr<SlangPrunedStage> stage, const string &description,
                                             uint3 workgroup_size, ShaderExecutionMode mode) noexcept
    : device_(device), function_(&function), description_(description),
      workgroup_size_(workgroup_size), mode_(mode), stage_(ocarina::move(stage)) {
    OC_ERROR_IF(stage_ == nullptr, "Branch-pruned shader has no compiled stage");
}

VkPrunedComputeShader::~VkPrunedComputeShader() noexcept {
    for (auto &entry : variants_) {
        delete reinterpret_cast<VkShaderBase *>(entry.second);
    }
}

handle_ty VkPrunedComputeShader::entry_handle() const noexcept {
    std::lock_guard lock(mutex_);
    vector<bool> conditions;
    conditions.reserve(stage_->conditions().size());
    for (const auto &detector : stage_->conditions()) conditions.push_back(detector());
    string bits;
    bits.reserve(conditions.size());
    for (bool value : conditions) bits.push_back(value ? '1' : '0');
    if (auto iter = variants_.find(bits); iter != variants_.end()) return iter->second;
    VkShaderProgram program = stage_->link(conditions);
    auto *variant = VkShaderFactory::create(device_, program, *function_, description_, workgroup_size_);
    const handle_ty handle = reinterpret_cast<handle_ty>(variant);
    variants_.emplace(bits, handle);
    return handle;
}

}// namespace ocarina
