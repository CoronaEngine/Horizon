//
// Vulkan raster pipeline implementation.
//

#include "vk_raster_pipeline.h"
#include "vk_compute_device.h"
#include "vk_stream.h"
#include "vk_texture.h"
#include "slang_compiler.h"

#include <array>

namespace ocarina {

namespace {

VkShaderModule create_shader_module(VkDevice device, const vector<uint32_t> &spirv) noexcept {
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = spirv.size() * sizeof(uint32_t);
    info.pCode = spirv.data();
    VkShaderModule module = VK_NULL_HANDLE;
    OC_VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
    return module;
}

VkFormat vertex_format_to_vk(VertexFormat format) noexcept {
    switch (format) {
        case VertexFormat::FLOAT: return VK_FORMAT_R32_SFLOAT;
        case VertexFormat::FLOAT2: return VK_FORMAT_R32G32_SFLOAT;
        case VertexFormat::FLOAT3: return VK_FORMAT_R32G32B32_SFLOAT;
        case VertexFormat::FLOAT4: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case VertexFormat::UINT: return VK_FORMAT_R32_UINT;
        case VertexFormat::UINT2: return VK_FORMAT_R32G32_UINT;
        case VertexFormat::UINT3: return VK_FORMAT_R32G32B32_UINT;
        case VertexFormat::UINT4: return VK_FORMAT_R32G32B32A32_UINT;
    }
    return VK_FORMAT_R32G32B32_SFLOAT;
}

VkCompareOp compare_to_vk(SamplerCompareFunc compare) noexcept {
    switch (compare) {
        case SamplerCompareFunc::LE: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case SamplerCompareFunc::GE: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case SamplerCompareFunc::L: return VK_COMPARE_OP_LESS;
        case SamplerCompareFunc::G: return VK_COMPARE_OP_GREATER;
        case SamplerCompareFunc::E: return VK_COMPARE_OP_EQUAL;
        case SamplerCompareFunc::NE: return VK_COMPARE_OP_NOT_EQUAL;
        case SamplerCompareFunc::A: return VK_COMPARE_OP_ALWAYS;
        case SamplerCompareFunc::N: return VK_COMPARE_OP_NEVER;
    }
    return VK_COMPARE_OP_LESS;
}

VkPrimitiveTopology topology_to_vk(PrimitiveType topology) noexcept {
    switch (topology) {
        case PrimitiveType::POINTS: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case PrimitiveType::LINES: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case PrimitiveType::LINE_STRIP: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case PrimitiveType::TRIANGLES: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        case PrimitiveType::TRIANGLE_STRIP: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    }
    return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

void image_barrier(VkCommandBuffer cb, VkImage image, VkImageAspectFlags aspect,
                   VkImageLayout old_layout, VkImageLayout new_layout,
                   VkAccessFlags src_access, VkAccessFlags dst_access,
                   VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) noexcept {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.oldLayout = old_layout;
    barrier.newLayout = new_layout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspect, 0u, 1u, 0u, 1u};
    barrier.srcAccessMask = src_access;
    barrier.dstAccessMask = dst_access;
    vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

VkRenderPass create_render_pass(VkDevice device, VkFormat color_format, VkFormat depth_format,
                                bool clear) noexcept {
    std::array<VkAttachmentDescription, 2> attachments{};
    uint32_t count = 0u;
    VkAttachmentReference color_reference{};
    attachments[count].format = color_format;
    attachments[count].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[count].loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    attachments[count].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[count].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[count].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[count].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[count].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_reference = {count++, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};

    VkAttachmentReference depth_reference{};
    const bool has_depth = depth_format != VK_FORMAT_UNDEFINED;
    if (has_depth) {
        attachments[count].format = depth_format;
        attachments[count].samples = VK_SAMPLE_COUNT_1_BIT;
        attachments[count].loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        attachments[count].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachments[count].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachments[count].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachments[count].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        attachments[count].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth_reference = {count++, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    }

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1u;
    subpass.pColorAttachments = &color_reference;
    subpass.pDepthStencilAttachment = has_depth ? &depth_reference : nullptr;

    std::array<VkSubpassDependency, 2> dependencies{};
    dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[0].dstSubpass = 0u;
    dependencies[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                   VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dependencies[0].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dependencies[1].srcSubpass = 0u;
    dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                   VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dependencies[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dependencies[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = count;
    info.pAttachments = attachments.data();
    info.subpassCount = 1u;
    info.pSubpasses = &subpass;
    info.dependencyCount = static_cast<uint32_t>(dependencies.size());
    info.pDependencies = dependencies.data();
    VkRenderPass render_pass = VK_NULL_HANDLE;
    OC_VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &render_pass));
    return render_pass;
}

VkPipeline create_graphics_pipeline(VkDevice device, const RasterPipelineDesc &desc,
                                    VkShaderModule vertex, VkShaderModule fragment,
                                    VkRenderPass render_pass, VkPipelineLayout layout,
                                    VkFormat color_format, VkFormat depth_format) noexcept {
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment;
    stages[1].pName = "main";

    vector<VkVertexInputBindingDescription> bindings;
    if (desc.vertex_stride != 0u) {
        bindings.push_back({0u, desc.vertex_stride, VK_VERTEX_INPUT_RATE_VERTEX});
    }
    vector<VkVertexInputAttributeDescription> attributes;
    attributes.reserve(desc.vertex_attributes.size());
    for (const RasterVertexAttribute &attribute : desc.vertex_attributes) {
        attributes.push_back({attribute.location, 0u, vertex_format_to_vk(attribute.format),
                              attribute.offset});
    }
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex_input.vertexBindingDescriptionCount = static_cast<uint32_t>(bindings.size());
    vertex_input.pVertexBindingDescriptions = bindings.data();
    vertex_input.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
    vertex_input.pVertexAttributeDescriptions = attributes.data();

    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = topology_to_vk(desc.topology);
    assembly.primitiveRestartEnable = VK_FALSE;

    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1u;
    viewport.scissorCount = 1u;

    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.depthClampEnable = VK_FALSE;
    raster.rasterizerDiscardEnable = VK_FALSE;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.depthBiasEnable = VK_FALSE;
    raster.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    multisample.sampleShadingEnable = VK_FALSE;

    VkPipelineDepthStencilStateCreateInfo depth_stencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    const bool has_depth = depth_format != VK_FORMAT_UNDEFINED;
    depth_stencil.depthTestEnable = (has_depth && desc.depth_test) ? VK_TRUE : VK_FALSE;
    depth_stencil.depthWriteEnable = (has_depth && desc.depth_write) ? VK_TRUE : VK_FALSE;
    depth_stencil.depthCompareOp = compare_to_vk(desc.depth_compare);
    depth_stencil.depthBoundsTestEnable = VK_FALSE;
    depth_stencil.stencilTestEnable = VK_FALSE;
    depth_stencil.minDepthBounds = 0.0f;
    depth_stencil.maxDepthBounds = 1.0f;

    VkPipelineColorBlendAttachmentState blend{};
    blend.blendEnable = desc.blend_enable ? VK_TRUE : VK_FALSE;
    blend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.colorBlendOp = VK_BLEND_OP_ADD;
    blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.alphaBlendOp = VK_BLEND_OP_ADD;
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                           VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo color_blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    color_blend.attachmentCount = 1u;
    color_blend.pAttachments = &blend;
    (void)color_format;

    constexpr std::array<VkDynamicState, 2> dynamic_states{VK_DYNAMIC_STATE_VIEWPORT,
                                                           VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
    dynamic.pDynamicStates = dynamic_states.data();

    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = static_cast<uint32_t>(stages.size());
    info.pStages = stages.data();
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pDepthStencilState = &depth_stencil;
    info.pColorBlendState = &color_blend;
    info.pDynamicState = &dynamic;
    info.layout = layout;
    info.renderPass = render_pass;
    info.subpass = 0u;
    VkPipeline pipeline = VK_NULL_HANDLE;
    OC_VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline));
    return pipeline;
}

}// namespace

VkRasterPipeline::VkRasterPipeline(VulkanComputeDevice *device, const Function &vertex,
                                   const Function &fragment, const RasterPipelineDesc &desc,
                                   const string &description)
    : VkRasterPipeline(device,
                       device->compiler()->compile_raster_program(
                           vertex, fragment, ShaderCompilationContext{{}, ShaderExecutionMode::Compute, description}),
                       vertex, fragment, desc, description) {}

VkRasterPipeline::VkRasterPipeline(VulkanComputeDevice *device, const VkShaderProgram &program,
                                   const Function &vertex, const Function &fragment,
                                   const RasterPipelineDesc &desc, const string &description)
    : device_(device), desc_(desc), description_(description) {
    OC_ERROR_IF(program.modules.size() != 2u, "Raster program must contain a vertex and a fragment stage");
    vertex_module_ = create_shader_module(device->logical_device(), program.modules[0].spirv);
    fragment_module_ = create_shader_module(device->logical_device(), program.modules[1].spirv);
    // Both stages declare the same uniform block, so one range covers them.
    uniform_layout_ = pipeline_uniform_layout(vertex, fragment);
    if (uniform_layout_.resource_size != 0u) {
        const VkDevice vk_device = device->logical_device();
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0u;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        binding.descriptorCount = 1u;
        binding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo set_layout_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        set_layout_info.bindingCount = 1u;
        set_layout_info.pBindings = &binding;
        OC_VK_CHECK(vkCreateDescriptorSetLayout(vk_device, &set_layout_info, nullptr, &resource_layout_));
        VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1u};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = 1u;
        pool.poolSizeCount = 1u;
        pool.pPoolSizes = &pool_size;
        OC_VK_CHECK(vkCreateDescriptorPool(vk_device, &pool, nullptr, &resource_pool_));
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = resource_pool_;
        allocate.descriptorSetCount = 1u;
        allocate.pSetLayouts = &resource_layout_;
        OC_VK_CHECK(vkAllocateDescriptorSets(vk_device, &allocate, &resource_set_));
        resource_buffer_ = device->allocate_buffer(uniform_layout_.resource_size,
                                                  VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true,
                                                  "raster_resources");
        VkDescriptorBufferInfo buffer{resource_buffer_.buffer, 0u, uniform_layout_.resource_size};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = resource_set_;
        write.dstBinding = 0u;
        write.descriptorCount = 1u;
        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        write.pBufferInfo = &buffer;
        vkUpdateDescriptorSets(vk_device, 1u, &write, 0u, nullptr);
        uploaded_resources_.assign(uniform_layout_.resource_size, uint8_t{0});
    }
}

VkRasterPipeline::~VkRasterPipeline() noexcept {
    const VkDevice device = device_->logical_device();
    for (auto &entry : targets_) release(entry.second);
    targets_.clear();
    if (vertex_module_ != VK_NULL_HANDLE) vkDestroyShaderModule(device, vertex_module_, nullptr);
    if (fragment_module_ != VK_NULL_HANDLE) vkDestroyShaderModule(device, fragment_module_, nullptr);
    if (resource_buffer_.buffer != VK_NULL_HANDLE) device_->free_buffer(resource_buffer_);
    if (resource_pool_ != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, resource_pool_, nullptr);
    if (resource_layout_ != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, resource_layout_, nullptr);
}

void VkRasterPipeline::release(Target &target) noexcept {
    const VkDevice device = device_->logical_device();
    if (target.pipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, target.pipeline, nullptr);
    if (target.layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, target.layout, nullptr);
    if (target.framebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(device, target.framebuffer, nullptr);
    if (target.render_pass_clear != VK_NULL_HANDLE) vkDestroyRenderPass(device, target.render_pass_clear, nullptr);
    if (target.render_pass_load != VK_NULL_HANDLE) vkDestroyRenderPass(device, target.render_pass_load, nullptr);
    if (target.color_view != VK_NULL_HANDLE) vkDestroyImageView(device, target.color_view, nullptr);
    if (target.depth_view != VK_NULL_HANDLE) vkDestroyImageView(device, target.depth_view, nullptr);
    target = Target{};
}

VkRasterPipeline::Target &VkRasterPipeline::target_for(handle_ty color, handle_ty depth) noexcept {
    const auto key = std::make_pair(color, depth);
    auto iter = targets_.find(key);
    if (iter != targets_.end()) return iter->second;

    auto *color_texture = reinterpret_cast<VkTexture2D *>(color);
    auto *depth_texture = depth != 0u ? reinterpret_cast<VkTexture2D *>(depth) : nullptr;
    OC_ERROR_IF(color_texture == nullptr, "Raster draw requires a colour target");
    const auto color_res = color_texture->resolution();
    if (depth_texture != nullptr) {
        const auto depth_res = depth_texture->resolution();
        OC_ERROR_IF(color_res.x != depth_res.x || color_res.y != depth_res.y,
                    "Raster attachments must share the same extent");
    }

    Target target;
    // The image view may use a different format than its pixel storage (a
    // swapchain back buffer is usually BGRA), so use the real format to keep the
    // render pass and pipeline compatible, otherwise red and blue swap.
    target.color_format = color_texture->vk_format();
    target.depth_format = depth_texture != nullptr
                              ? pixel_storage_to_vk_format(depth_texture->pixel_storage())
                              : VK_FORMAT_UNDEFINED;

    // Attachment views own their lifetime here, so the pipeline does not depend
    // on the texture's descriptor views.
    const auto create_view = [&](VkImage image, VkFormat format, VkImageAspectFlags aspect) {
        VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        info.image = image;
        info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        info.format = format;
        info.subresourceRange = {aspect, 0u, 1u, 0u, 1u};
        VkImageView view = VK_NULL_HANDLE;
        OC_VK_CHECK(vkCreateImageView(device_->logical_device(), &info, nullptr, &view));
        return view;
    };
    target.color_view = create_view(color_texture->vk_image(), target.color_format,
                                    VK_IMAGE_ASPECT_COLOR_BIT);
    if (depth_texture != nullptr) {
        target.depth_view = create_view(depth_texture->vk_image(), target.depth_format,
                                        VK_IMAGE_ASPECT_DEPTH_BIT);
    }

    const VkDevice device = device_->logical_device();
    target.render_pass_clear = create_render_pass(device, target.color_format, target.depth_format, true);
    target.render_pass_load = create_render_pass(device, target.color_format, target.depth_format, false);

    // Set 0 is the device's global bindless set: sampled textures and buffers a
    // raster kernel captures resolve through it, like compute kernels.
    const VkDescriptorSetLayout set_layouts[] = {device_->global_desc_layout(), resource_layout_};
    VkPushConstantRange uniform_range{};
    if (uniform_layout_.value_size != 0u) {
        uniform_range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        uniform_range.offset = 0u;
        uniform_range.size = uniform_layout_.value_size;
    }
    VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = resource_layout_ != VK_NULL_HANDLE ? 2u : 1u;
    layout_info.pSetLayouts = set_layouts;
    layout_info.pushConstantRangeCount = uniform_layout_.value_size != 0u ? 1u : 0u;
    layout_info.pPushConstantRanges = uniform_layout_.value_size != 0u ? &uniform_range : nullptr;
    OC_VK_CHECK(vkCreatePipelineLayout(device, &layout_info, nullptr, &target.layout));

    target.pipeline = create_graphics_pipeline(device, desc_, vertex_module_, fragment_module_,
                                               target.render_pass_clear, target.layout,
                                               target.color_format, target.depth_format);

    std::array<VkImageView, 2> views{target.color_view, target.depth_view};
    VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    framebuffer.renderPass = target.render_pass_clear;
    framebuffer.attachmentCount = depth_texture != nullptr ? 2u : 1u;
    framebuffer.pAttachments = views.data();
    framebuffer.width = color_res.x;
    framebuffer.height = color_res.y;
    framebuffer.layers = 1u;
    OC_VK_CHECK(vkCreateFramebuffer(device, &framebuffer, nullptr, &target.framebuffer));

    return targets_.emplace(key, target).first->second;
}

void VkRasterPipeline::launch(handle_ty stream, RasterDrawCommand *cmd) noexcept {
    auto *vk_stream = stream != 0u ? reinterpret_cast<VkComputeStream *>(stream) : nullptr;
    auto *color_texture = reinterpret_cast<VkTexture2D *>(cmd->color());
    OC_ERROR_IF(color_texture == nullptr, "Raster draw requires a colour target");
    auto *depth_texture = cmd->depth() != 0u ? reinterpret_cast<VkTexture2D *>(cmd->depth()) : nullptr;

    Target &target = target_for(cmd->color(), cmd->depth());
    VkDeviceSize vertex_offset = 0u;
    VkDeviceSize index_offset = 0u;
    const VkBuffer vertex_buffer = device_->get_vk_buffer(cmd->vertices(), &vertex_offset);
    const VkBuffer index_buffer = device_->get_vk_buffer(cmd->indices(), &index_offset);
    const auto extent = color_texture->resolution();
    const VkIndexType index_type = cmd->index_32bit() ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    const bool clear = cmd->clear();
    // Swapchain images live in the presentation engine: start from an undefined
    // layout (their previous contents are discarded) and end in PRESENT_SRC.
    const bool presentable = color_texture->presentable();

    // The clear values belong to the draw, so one pipeline can clear different
    // targets with different values.
    const float4 clear_color = cmd->clear_color();
    std::array<VkClearValue, 2> clear_values{};
    clear_values[0].color = {{clear_color.x, clear_color.y, clear_color.z, clear_color.w}};
    clear_values[1].depthStencil = {cmd->clear_depth(), 0u};

    const auto body = [&](VkCommandBuffer cb) {
        image_barrier(cb, color_texture->vk_image(), VK_IMAGE_ASPECT_COLOR_BIT,
                      presentable ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      presentable ? 0u : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT),
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        if (depth_texture != nullptr) {
            image_barrier(cb, depth_texture->vk_image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                          VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
        }

        VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        begin.renderPass = clear ? target.render_pass_clear : target.render_pass_load;
        begin.framebuffer = target.framebuffer;
        begin.renderArea = {{0, 0}, {extent.x, extent.y}};
        begin.clearValueCount = depth_texture != nullptr ? 2u : 1u;
        begin.pClearValues = clear_values.data();
        vkCmdBeginRenderPass(cb, &begin, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport viewport{0.f, 0.f, static_cast<float>(extent.x), static_cast<float>(extent.y), 0.f, 1.f};
        VkRect2D scissor{{0, 0}, {extent.x, extent.y}};
        vkCmdSetViewport(cb, 0u, 1u, &viewport);
        vkCmdSetScissor(cb, 0u, 1u, &scissor);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, target.pipeline);
        {
            VkDescriptorSet bindless = device_->global_desc_set();
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, target.layout, 0u, 1u,
                                    &bindless, 0u, nullptr);
        }
        if (resource_set_ != VK_NULL_HANDLE && !cmd->resources().empty()) {
            if (uploaded_resources_ != cmd->resources()) {
                void *mapped = nullptr;
                OC_VK_CHECK(vmaMapMemory(device_->vma_allocator(), resource_buffer_.alloc, &mapped));
                memcpy(mapped, cmd->resources().data(),
                       std::min<size_t>(cmd->resources().size(), uniform_layout_.resource_size));
                OC_VK_CHECK(vmaFlushAllocation(device_->vma_allocator(), resource_buffer_.alloc, 0, VK_WHOLE_SIZE));
                vmaUnmapMemory(device_->vma_allocator(), resource_buffer_.alloc);
                uploaded_resources_ = cmd->resources();
            }
            const uint32_t resource_offset = 0u;
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, target.layout, 1u, 1u,
                                    &resource_set_, 1u, &resource_offset);
        }
        if (!cmd->uniforms().empty()) {
            vkCmdPushConstants(cb, target.layout,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0u, static_cast<uint32_t>(cmd->uniforms().size()),
                               cmd->uniforms().data());
        }
        if (desc_.vertex_stride != 0u) {
            vkCmdBindVertexBuffers(cb, 0u, 1u, &vertex_buffer, &vertex_offset);
        }
        vkCmdBindIndexBuffer(cb, index_buffer, index_offset, index_type);
        vkCmdDrawIndexed(cb, cmd->index_count(), 1u, cmd->first_index(), cmd->vertex_offset(), 0u);
        vkCmdEndRenderPass(cb);

        // The compute side addresses every image in GENERAL layout.
        image_barrier(cb, color_texture->vk_image(), VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      presentable ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_GENERAL,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                      presentable ? 0u : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT),
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                      presentable ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        if (depth_texture != nullptr) {
            image_barrier(cb, depth_texture->vk_image(), VK_IMAGE_ASPECT_DEPTH_BIT,
                          VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                          VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        }
    };
    if (vk_stream != nullptr) {
        vk_stream->record(body);
    } else {
        device_->immediate_submit(std::function<void(VkCommandBuffer)>{body});
    }
}

// ── Branch pruning ───────────────────────────────────────────────────────────

VkPrunedRasterPipeline::VkPrunedRasterPipeline(VulkanComputeDevice *device, const Function &vertex,
                                               const Function &fragment, const RasterPipelineDesc &desc,
                                               const string &description) noexcept
    : device_(device), vertex_(&vertex), fragment_(&fragment), desc_(desc), description_(description) {
    const ShaderCompilationContext context{{}, ShaderExecutionMode::Compute, description};
    vertex_stage_ = device_->compiler()->compile_pruned_raster_stage(vertex, fragment, true, context);
    fragment_stage_ = device_->compiler()->compile_pruned_raster_stage(vertex, fragment, false, context);
    OC_ERROR_IF(vertex_stage_ == nullptr || fragment_stage_ == nullptr,
                "Branch-pruned raster pipeline has no compiled stage");
}

VkPrunedRasterPipeline::~VkPrunedRasterPipeline() noexcept {
    for (auto &entry : variants_) {
        delete reinterpret_cast<VkRasterPipeline *>(entry.second);
    }
}

handle_ty VkPrunedRasterPipeline::entry_handle() const noexcept {
    std::lock_guard lock(mutex_);
    vector<bool> vertex_conditions, fragment_conditions;
    for (const auto &detector : vertex_stage_->conditions()) vertex_conditions.push_back(detector());
    for (const auto &detector : fragment_stage_->conditions()) fragment_conditions.push_back(detector());
    string key;
    key.reserve(vertex_conditions.size() + fragment_conditions.size() + 1u);
    for (bool value : vertex_conditions) key.push_back(value ? '1' : '0');
    key.push_back('|');
    for (bool value : fragment_conditions) key.push_back(value ? '1' : '0');
    if (auto iter = variants_.find(key); iter != variants_.end()) return iter->second;
    VkShaderProgram vertex_program = vertex_stage_->link(vertex_conditions);
    VkShaderProgram fragment_program = fragment_stage_->link(fragment_conditions);
    OC_ERROR_IF(vertex_program.modules.size() != 1u || fragment_program.modules.size() != 1u,
                "Branch-pruned raster stages must each produce one module");
    VkShaderProgram combined{vertex_program.execution_mode,
                             {ocarina::move(vertex_program.modules[0]), ocarina::move(fragment_program.modules[0])}};
    auto *variant = new VkRasterPipeline(device_, combined, *vertex_, *fragment_, desc_, description_);
    const handle_ty handle = reinterpret_cast<handle_ty>(variant);
    variants_.emplace(key, handle);
    return handle;
}

}// namespace ocarina
