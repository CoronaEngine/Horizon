#include "RasterPipeline.h"

#include <algorithm>
#include <span>
#include <stdexcept>

#include "HardwareWrapper/HardwareUtilsVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include "Compiler/ShaderUtils.h"

namespace {
using Raster = RasterPipeline<>;
using Mesh = MeshPipeline<>;
using Module = EmbeddedShader::ShaderCodeModule;
static_assert(sizeof(Mesh::IndirectPacket) == sizeof(VkDrawMeshTasksIndirectCommandEXT));
static_assert(offsetof(Mesh::IndirectPacket, groupCountX) == offsetof(VkDrawMeshTasksIndirectCommandEXT, groupCountX));
static_assert(offsetof(Mesh::IndirectPacket, groupCountY) == offsetof(VkDrawMeshTasksIndirectCommandEXT, groupCountY));
static_assert(offsetof(Mesh::IndirectPacket, groupCountZ) == offsetof(VkDrawMeshTasksIndirectCommandEXT, groupCountZ));

VkImageLayout colorAttachmentLayout(const ResourceManager::ImageHardwareWrap& image)
{
    // Descriptor-backed targets stay in their descriptor layout through the pass.
    // The planner orders the color write against the stages that consume it.
    return (image.imageUsage & (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT))
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
}

bool coversRenderArea(const ResourceManager::ImageHardwareWrap& image, ktm::uvec2 extent, uint32_t views)
{
    return !image.depth && image.imageSize.x >= extent.x && image.imageSize.y >= extent.y && image.arrayLayers >= views;
}

uint32_t maxDrawIndirectCount()
{
    auto& caps = getHardwareContext().getMainDevice()->deviceManager.getFeaturesUtils();
    return caps.featuresChain.getChainHead()->features.multiDrawIndirect
        ? caps.supportedProperties.properties.limits.maxDrawIndirectCount : 1;
}

bool sameAttachment(const HardwareImage& a, const HardwareImage& b)
{
    const auto* left = ResourceManager::get(a);
    const auto* right = ResourceManager::get(b);
    if (left == right) return true;
    if (!left || !right) return false;
    // Framebuffers use only the first mip of each view.
    return left->imageHandle == right->imageHandle && left->imageFormat == right->imageFormat &&
           left->aspectMask == right->aspectMask && left->baseMipLevel == right->baseMipLevel &&
           left->baseArrayLayer == right->baseArrayLayer && left->arrayLayers == right->arrayLayers;
}

struct VertexType { VkFormat format; uint32_t bytes; };
VertexType vertexType(Raster::VertexFormat format)
{
    using enum Raster::VertexFormat;
    switch (format) {
    case Float: return {VK_FORMAT_R32_SFLOAT, 4};
    case Float2: return {VK_FORMAT_R32G32_SFLOAT, 8};
    case Float3: return {VK_FORMAT_R32G32B32_SFLOAT, 12};
    case Float4: return {VK_FORMAT_R32G32B32A32_SFLOAT, 16};
    case UInt: return {VK_FORMAT_R32_UINT, 4};
    case UInt2: return {VK_FORMAT_R32G32_UINT, 8};
    case UInt3: return {VK_FORMAT_R32G32B32_UINT, 12};
    case UInt4: return {VK_FORMAT_R32G32B32A32_UINT, 16};
    }
    throw std::invalid_argument("Unknown vertex format");
}
}

RasterPipelineVulkan::RasterPipelineVulkan(Raster::RuntimeShader shader, Raster::State state)
    : rasterState(state), runtime(std::move(shader))
{
    const auto checkStage = [](const std::vector<uint32_t>& words, const std::string& entry) {
        if (words.size() < 5 || words.front() != 0x07230203u || entry.empty() || entry.find('\0') != std::string::npos)
            throw std::invalid_argument("Invalid runtime raster shader or entry point");
    };
    checkStage(runtime->vertex, runtime->vertexEntry);
    checkStage(runtime->fragment, runtime->fragmentEntry);
    const auto& limits = getHardwareContext().getMainDevice()->deviceManager.getFeaturesUtils().supportedProperties.properties.limits;
    if (runtime->pushBytes % 4 || runtime->pushBytes > limits.maxPushConstantsSize ||
        runtime->uniformBytes > limits.maxUniformBufferRange)
        throw std::invalid_argument("Invalid runtime raster parameter sizes");
    if (runtime->vertexStride > limits.maxVertexInputBindingStride || runtime->vertexStride % 4)
        throw std::invalid_argument("Invalid runtime vertex stride");
    std::vector<bool> used(limits.maxVertexInputAttributes);
    for (const auto& attr : runtime->vertexAttributes) {
        if (attr.location >= used.size() || used[attr.location] || attr.offset > limits.maxVertexInputAttributeOffset ||
            attr.offset % 4 || attr.offset > runtime->vertexStride || vertexType(attr.format).bytes > runtime->vertexStride - attr.offset)
            throw std::invalid_argument("Invalid or duplicate runtime vertex attribute");
        used[attr.location] = true;
    }
    vertexOrMeshCode.shaderCode = std::move(runtime->vertex);
    fragShaderCode.shaderCode = std::move(runtime->fragment);
    uboSize = runtime->uniformBytes;
}

RasterPipelineVulkan::RasterPipelineVulkan(EmbeddedShader::ShaderCodeModule vertexSpirV,
                                           EmbeddedShader::ShaderCodeModule fragmentSpirV, Raster::State state, uint32_t viewCount)
    : rasterState(state), vertexOrMeshCode(std::move(vertexSpirV)), fragShaderCode(std::move(fragmentSpirV))
{
    initializeStageBindings(viewCount);
}

RasterPipelineVulkan::RasterPipelineVulkan(const Module* task, const Module& mesh, const Module& fragment,
                                           Mesh::State state, uint32_t viewCount)
    : rasterState{state.depthWrite, state.compare, state.blend}, vertexOrMeshCode(mesh), fragShaderCode(fragment)
{
    auto& device = getHardwareContext().getMainDevice()->deviceManager;
    const auto& caps = device.getFeaturesUtils();
    if (!caps.meshShaderFeatures.meshShader || (task && !caps.meshShaderFeatures.taskShader))
        throw std::runtime_error(task ? "Device does not support mesh and task shaders" : "Device does not support mesh shaders");
    if (viewCount > 1 && (!caps.meshShaderFeatures.multiviewMeshShader ||
                         viewCount > caps.meshShaderProperties.maxMeshMultiviewViewCount))
        throw std::invalid_argument("Mesh multiview count exceeds device capabilities");
    const auto checkWorkgroup = [](const Module& module, const uint32_t (&limits)[3], uint32_t maxInvocations) {
        const auto& size = module.shaderResources.entryPointInfoPool.at(0).numthreads;
        if (!size.x || !size.y || !size.z || size.x > limits[0] || size.y > limits[1] || size.z > limits[2] ||
            uint64_t(size.x) * size.y * size.z > maxInvocations)
            throw std::invalid_argument("Mesh or task shader local workgroup size exceeds device capabilities");
    };
    const auto& properties = caps.meshShaderProperties;
    checkWorkgroup(mesh, properties.maxMeshWorkGroupSize, properties.maxMeshWorkGroupInvocations);
    if (task) checkWorkgroup(*task, properties.maxTaskWorkGroupSize, properties.maxTaskWorkGroupInvocations);
    drawMeshTasksIndirect = reinterpret_cast<PFN_vkCmdDrawMeshTasksIndirectEXT>(
        vkGetDeviceProcAddr(device.getLogicalDevice(), "vkCmdDrawMeshTasksIndirectEXT"));
    if (!drawMeshTasksIndirect) throw std::runtime_error("Device does not expose indirect mesh draws");

    shaderStages = VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    meshPushStages = VK_SHADER_STAGE_MESH_BIT_EXT | VK_SHADER_STAGE_FRAGMENT_BIT;
    if (task) {
        taskShaderCode = *task;
        shaderStages |= VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT;
        meshPushStages |= VK_SHADER_STAGE_TASK_BIT_EXT;
    }
    initializeStageBindings(viewCount);
    if (meshPushConstants.size() > caps.supportedProperties.properties.limits.maxPushConstantsSize)
        throw std::invalid_argument("Mesh shader push constants exceed device capabilities");
}

RasterPipelineVulkan::RasterPipelineVulkan(const EmbeddedShader::RasterPipelineObject& shaders,
                                           const ConditionInfo& vertexConditions, const ConditionInfo& fragmentConditions,
                                           Raster::State state, uint32_t viewCount)
    : rasterState(state),
      vertexOrMeshCode(shaders.vertex->getShaderCode(EmbeddedShader::ShaderLanguage::SpirV, vertexConditions)),
      fragShaderCode(shaders.fragment->getShaderCode(EmbeddedShader::ShaderLanguage::SpirV, fragmentConditions))
{
    EmbeddedShader::linkRasterDrawParameter(vertexOrMeshCode, fragShaderCode);
    initializeStageBindings(viewCount);
}

void RasterPipelineVulkan::initializeStageBindings(uint32_t viewCount)
{
    if (viewCount == 0 || viewCount > 32) throw std::invalid_argument("Invalid multiview count");
    renderTargets.resize(std::ranges::count(fragShaderCode.shaderResources.bindInfoPool, Module::ShaderResources::stageOutputs,
                                            &Module::ShaderResources::ShaderBindInfo::bindType));
    multiviewCount = viewCount;
    uint32_t pushSize = 0;
    for (const auto* stage : {taskShaderCode ? &*taskShaderCode : nullptr, &vertexOrMeshCode, &fragShaderCode}) {
        if (!stage) continue;
        const auto& resources = stage->shaderResources;
        bindings.addLayout(resources);
        uboSize = std::max(uboSize, resources.uniformBufferSize);
        pushSize = std::max(pushSize, resources.pushConstantSize);
    }
    if (drawMeshTasksIndirect) meshPushConstants.resize((size_t(pushSize) + 3) & ~size_t(3));
    if (uboSize) tempUBO = std::make_unique<uint8_t[]>(uboSize);
}

RasterPipelineVulkan::GraphicsState::~GraphicsState()
{
    if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
    if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
    if (renderPass) vkDestroyRenderPass(device, renderPass, nullptr);
}

RasterPipelineVulkan::FramebufferState::~FramebufferState()
{
    if (framebuffer) vkDestroyFramebuffer(device, framebuffer, nullptr);
}

RasterPipelineVulkan::~RasterPipelineVulkan()
{
    if (uboDescriptorSetLayout)
        vkDestroyDescriptorSetLayout(getHardwareContext().getMainDevice()->deviceManager.getLogicalDevice(),
                                     uboDescriptorSetLayout, nullptr);
}

void RasterPipelineVulkan::createRenderPass(GraphicsState& state)
{
    auto& renderPass = state.renderPass;
    const auto mainDevice = getHardwareContext().getMainDevice();
    if (!mainDevice)
    {
        throw std::runtime_error("No main device available");
    }

    const auto& features = mainDevice->deviceManager.getFeaturesUtils();
    if (multiviewCount > 1 && (!features.featuresChain.supportsMultiview() ||
                              multiviewCount > features.multiviewProperties.maxMultiviewViewCount))
        throw std::invalid_argument("Multiview count exceeds the enabled device capabilities");

    // 配置附件描述
    const bool hasDepth = state.depthFormat != VK_FORMAT_UNDEFINED;
    std::vector<VkAttachmentDescription> attachments;
    attachments.reserve(state.colorFormats.size() + hasDepth);

    for (size_t i = 0; i < state.colorFormats.size(); ++i)
    {
        VkAttachmentDescription attachment{};
        attachment.format = state.colorFormats[i];
        attachment.samples = VK_SAMPLE_COUNT_1_BIT;
        attachment.loadOp = state.pass.loadColor ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachment.initialLayout = state.finalLayouts[i];
        attachment.finalLayout = state.finalLayouts[i];
        attachments.push_back(attachment);
    }

    // 深度附件
    if (hasDepth) {
        VkAttachmentDescription depthAttachment{};
        depthAttachment.format = state.depthFormat;
        depthAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
        depthAttachment.loadOp = state.pass.loadDepth ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depthAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depthAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depthAttachment.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depthAttachment.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        attachments.push_back(depthAttachment);
    }

    // 配置颜色附件引用
    std::vector<VkAttachmentReference> colorReferences;
    colorReferences.reserve(state.colorFormats.size());
    for (uint32_t i = 0; i < state.colorFormats.size(); ++i)
    {
        colorReferences.push_back({i, state.finalLayouts[i]});
    }

    // 配置深度附件引用
    VkAttachmentReference depthAttachmentRef{};
    depthAttachmentRef.attachment = static_cast<uint32_t>(colorReferences.size());
    depthAttachmentRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    // 配置子通道
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = static_cast<uint32_t>(colorReferences.size());
    subpass.pColorAttachments = colorReferences.data();
    subpass.pDepthStencilAttachment = hasDepth ? &depthAttachmentRef : nullptr;

    // 配置子通道依赖
    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    if (hasDepth) {
        dependency.srcStageMask |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependency.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    dependency.dstStageMask = dependency.srcStageMask;

    // 配置多视图
    const uint32_t viewMask = UINT32_MAX >> (32 - multiviewCount);
    VkRenderPassMultiviewCreateInfo multiviewCreateInfo{};
    multiviewCreateInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO;
    multiviewCreateInfo.subpassCount = 1;
    multiviewCreateInfo.pViewMasks = &viewMask;
    multiviewCreateInfo.correlationMaskCount = 0;

    // 创建渲染通道
    VkRenderPassCreateInfo renderPassInfo{};
    renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    renderPassInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
    renderPassInfo.pAttachments = attachments.data();
    renderPassInfo.subpassCount = 1;
    renderPassInfo.pSubpasses = &subpass;
    renderPassInfo.dependencyCount = 1;
    renderPassInfo.pDependencies = &dependency;
    renderPassInfo.pNext = multiviewCount > 1 ? &multiviewCreateInfo : nullptr;

    coronaHardwareCheck(vkCreateRenderPass(mainDevice->deviceManager.getLogicalDevice(), &renderPassInfo, nullptr, &renderPass));
}

void RasterPipelineVulkan::createGraphicsPipeline(GraphicsState& state)
{
    auto& graphicsPipeline = state.pipeline;
    auto& pipelineLayout = state.layout;
    const auto renderPass = state.renderPass;
    const auto mainDevice = getHardwareContext().getMainDevice();
    if (!mainDevice)
    {
        throw std::runtime_error("No main device available");
    }

    const VkDevice device = mainDevice->deviceManager.getLogicalDevice();

    if (!drawMeshTasksIndirect && !runtime) {
        if (!mainDevice->deviceManager.getFeaturesUtils().featuresChain.supportsPulledRaster())
            throw std::runtime_error("Legacy raster requires bufferDeviceAddress and shaderDrawParameters");
        if (std::ranges::find(vertexOrMeshCode.shaderResources.bindInfoPool, Module::ShaderResources::stageInputs,
                              &Module::ShaderResources::ShaderBindInfo::bindType) != vertexOrMeshCode.shaderResources.bindInfoPool.end())
            throw std::invalid_argument("Legacy vertex shaders must use BDA vertex pulling");
        for (const auto* stage : {&vertexOrMeshCode, &fragShaderCode}) {
            if (stage->shaderResources.pushConstantSize > sizeof(Root))
                throw std::invalid_argument("Raster shader push constants exceed the indirect draw root size");
        }
    }

    VkPipelineVertexInputStateCreateInfo vertexInputInfo{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkVertexInputBindingDescription vertexBinding{};
    std::vector<VkVertexInputAttributeDescription> attributes;
    if (runtime && !runtime->vertexAttributes.empty()) {
        vertexBinding = {0, runtime->vertexStride, VK_VERTEX_INPUT_RATE_VERTEX};
        for (const auto& attr : runtime->vertexAttributes)
            attributes.push_back({attr.location, 0, vertexType(attr.format).format, attr.offset});
        vertexInputInfo.vertexBindingDescriptionCount = 1;
        vertexInputInfo.pVertexBindingDescriptions = &vertexBinding;
        vertexInputInfo.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
        vertexInputInfo.pVertexAttributeDescriptions = attributes.data();
    }

    // 配置输入装配
    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
    inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    switch (rasterState.topology) {
    case Raster::Topology::TriangleList: inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    case Raster::Topology::TriangleStrip: inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    case Raster::Topology::LineList: inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
    case Raster::Topology::LineStrip: inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
    case Raster::Topology::PointList: inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
    }
    inputAssembly.primitiveRestartEnable = VK_FALSE;

    // 配置视口状态
    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    // 配置光栅化
    VkPipelineRasterizationStateCreateInfo rasterInfo{};
    rasterInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterInfo.depthClampEnable = VK_FALSE;
    rasterInfo.rasterizerDiscardEnable = VK_FALSE;
    rasterInfo.polygonMode = VK_POLYGON_MODE_FILL;
    rasterInfo.lineWidth = 1.0f;
    rasterInfo.cullMode = VK_CULL_MODE_NONE;
    rasterInfo.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterInfo.depthBiasEnable = VK_FALSE;

    // 配置多重采样
    VkPipelineMultisampleStateCreateInfo multisampling{};
    multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisampling.sampleShadingEnable = VK_FALSE;
    multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    // 配置深度模板
    VkPipelineDepthStencilStateCreateInfo depthStencil{};
    depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depthStencil.depthTestEnable = rasterState.depthTest;
    depthStencil.depthWriteEnable = rasterState.depthWrite ? VK_TRUE : VK_FALSE;
    switch (rasterState.compare) {
    case Raster::Compare::Less: depthStencil.depthCompareOp = VK_COMPARE_OP_LESS; break;
    case Raster::Compare::LessEqual: depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL; break;
    case Raster::Compare::Equal: depthStencil.depthCompareOp = VK_COMPARE_OP_EQUAL; break;
    case Raster::Compare::Always: depthStencil.depthCompareOp = VK_COMPARE_OP_ALWAYS; break;
    case Raster::Compare::Greater: depthStencil.depthCompareOp = VK_COMPARE_OP_GREATER; break;
    case Raster::Compare::GreaterEqual: depthStencil.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL; break;
    case Raster::Compare::NotEqual: depthStencil.depthCompareOp = VK_COMPARE_OP_NOT_EQUAL; break;
    case Raster::Compare::Never: depthStencil.depthCompareOp = VK_COMPARE_OP_NEVER; break;
    }
    depthStencil.depthBoundsTestEnable = VK_FALSE;
    depthStencil.stencilTestEnable = VK_FALSE;

    // 配置颜色混合
    VkPipelineColorBlendAttachmentState colorBlendAttachment{};
    colorBlendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    colorBlendAttachment.blendEnable = rasterState.blend != Raster::Blend::Opaque;
    colorBlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    colorBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    colorBlendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
    colorBlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    colorBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    colorBlendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;

    if (rasterState.blend == Raster::Blend::Additive) {
        colorBlendAttachment.srcColorBlendFactor = colorBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        colorBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    }

    std::vector<VkPipelineColorBlendAttachmentState> colorBlendAttachments(state.colorFormats.size(), colorBlendAttachment);

    VkPipelineColorBlendStateCreateInfo colorBlending{};
    colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlending.logicOpEnable = VK_FALSE;
    colorBlending.logicOp = VK_LOGIC_OP_COPY;
    colorBlending.attachmentCount = static_cast<uint32_t>(colorBlendAttachments.size());
    colorBlending.pAttachments = colorBlendAttachments.data();

    // 配置动态状态
    std::vector<VkDynamicState> dynamicStates =
        {
            VK_DYNAMIC_STATE_VIEWPORT,
            VK_DYNAMIC_STATE_SCISSOR};

    VkPipelineDynamicStateCreateInfo dynamicState{};
    dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamicState.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());
    dynamicState.pDynamicStates = dynamicStates.data();

    // 配置推送常量
    VkPushConstantRange pushConstantRange{};
    pushConstantRange.stageFlags = drawMeshTasksIndirect ? meshPushStages : VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pushConstantRange.offset = 0;
    pushConstantRange.size = runtime ? runtime->pushBytes :
                             drawMeshTasksIndirect ? static_cast<uint32_t>(meshPushConstants.size()) : sizeof(Root);

    // 获取描述符集布局
    // 创建 per-pipeline UBO 描述符（如果有 UBO）
    if (uboSize > 0)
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
    if (uboSize > 0)
    {
        setLayouts.push_back(uboDescriptorSetLayout);
    }

    // 创建管线布局
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = static_cast<uint32_t>(setLayouts.size());
    pipelineLayoutInfo.pSetLayouts = setLayouts.data();
    pipelineLayoutInfo.pushConstantRangeCount = pushConstantRange.size ? 1 : 0;
    pipelineLayoutInfo.pPushConstantRanges = &pushConstantRange;

    coronaHardwareCheck(vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout));

    // 创建图形管线
    VkGraphicsPipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineInfo.pVertexInputState = drawMeshTasksIndirect ? nullptr : &vertexInputInfo;
    pipelineInfo.pInputAssemblyState = drawMeshTasksIndirect ? nullptr : &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterInfo;
    pipelineInfo.pMultisampleState = &multisampling;
    pipelineInfo.pDepthStencilState = state.depthFormat != VK_FORMAT_UNDEFINED ? &depthStencil : nullptr;
    pipelineInfo.pColorBlendState = &colorBlending;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = pipelineLayout;
    pipelineInfo.renderPass = renderPass;
    pipelineInfo.subpass = 0;
    pipelineInfo.basePipelineHandle = VK_NULL_HANDLE;

    struct ShaderStages {
        VkDevice device;
        std::array<VkPipelineShaderStageCreateInfo, 3> infos{};
        uint32_t count{};
        ~ShaderStages() {
            for (uint32_t i = 0; i < count; ++i)
                vkDestroyShaderModule(device, infos[i].module, nullptr);
        }
    } stages{device};
    const auto addStage = [&](const Module& module, VkShaderStageFlagBits stage) {
        VkPipelineShaderStageCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage = stage;
        info.pName = runtime ? (stage == VK_SHADER_STAGE_VERTEX_BIT ? runtime->vertexEntry.c_str() :
                                runtime->fragmentEntry.c_str()) : "main";
        info.module = mainDevice->resourceManager.createShaderModule(std::get<std::vector<uint32_t>>(module.shaderCode));
        stages.infos[stages.count++] = info;
    };
    if (taskShaderCode) addStage(*taskShaderCode, VK_SHADER_STAGE_TASK_BIT_EXT);
    addStage(vertexOrMeshCode, drawMeshTasksIndirect ? VK_SHADER_STAGE_MESH_BIT_EXT : VK_SHADER_STAGE_VERTEX_BIT);
    addStage(fragShaderCode, VK_SHADER_STAGE_FRAGMENT_BIT);
    pipelineInfo.stageCount = stages.count;
    pipelineInfo.pStages = stages.infos.data();
    coronaHardwareCheck(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &graphicsPipeline));
}

HardwareExecutor::Command::Impl::Draw::Draw(std::shared_ptr<RasterPipelineVulkan> backend, const HardwareImage& depth,
                                            std::optional<ktm::uvec2> extent, std::optional<Raster::Pass> requestedPass,
                                            const HardwareImage* color)
    : pipeline(std::move(backend)), pass(requestedPass.value_or(Raster::Pass{})),
      startsPass(requestedPass.has_value()), depthImage(depth),
      renderTargets(color ? std::vector<HardwareImage>{*color} : pipeline->renderTargets)
{
    if (!extent) {
        const auto first = std::find_if(renderTargets.begin(), renderTargets.end(), [](const HardwareImage& image) { return bool(image); });
        const HardwareImage& target = first != renderTargets.end() ? *first : depthImage;
        if (!target)
            throw std::invalid_argument("An inferred raster extent requires a bound color or depth image");
        extent = ResourceManager::get(target)->imageSize;
    }
    imageSize = *extent;
    if (!imageSize.x || !imageSize.y) throw std::invalid_argument("Raster draw requires a nonzero extent");
    clearValues.reserve(renderTargets.size() + static_cast<bool>(depthImage));
    for (const auto& target : renderTargets)
        clearValues.push_back(target ? ResourceManager::get(target)->clearValue : VkClearValue{});
    if (depthImage) {
        const auto& image = *ResourceManager::get(depthImage);
        if (!(image.imageUsage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) ||
            (image.imageFormat != VK_FORMAT_D16_UNORM && image.imageFormat != VK_FORMAT_D32_SFLOAT))
            throw std::invalid_argument("Raster depth attachment requires a depth image with a depth format");
        if (!coversRenderArea(image, imageSize, pipeline->multiviewCount))
            throw std::invalid_argument("Raster depth attachment is smaller than the invocation extent or view count");
        clearValues.push_back(image.clearValue);
    } else {
        pass.loadDepth = false;
    }
}

HardwareExecutor::Command::Impl::Draw::Draw(
    std::shared_ptr<RasterPipelineVulkan> backend, const Raster::DrawInfo& info,
    std::span<const std::byte> push, std::span<const ComputePipeline<>::Binding> resources,
    std::span<const std::byte> uniforms, std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
    std::span<const ComputePipeline<>::ArgumentPointer> pointers)
    : Draw(std::move(backend), info.depth, std::nullopt, Raster::Pass{!info.clear, !info.clear}, &info.color)
{
    const auto& shader = *pipeline->runtime;
    if (!info.color || !(ResourceManager::get(info.color)->imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        throw std::invalid_argument("Indexed draw requires a color attachment");
    if (info.depth && (ResourceManager::get(info.depth)->imageSize != imageSize ||
                       !(info.clearDepth >= 0.f && info.clearDepth <= 1.f)))
        throw std::invalid_argument("Invalid depth extent or clear depth");
    if (push.size() != shader.pushBytes || uniforms.size() != shader.uniformBytes)
        throw std::invalid_argument("Raster parameter size differs from the runtime shader layout");
    if (info.indexCount) {
        const auto indexBytes = (uint64_t(info.firstIndex) + info.indexCount) * (info.index32 ? 4u : 2u);
        if (!info.indices || !(ResourceManager::get(info.indices)->bufferUsage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT) ||
            indexBytes > info.indices.getElementSize() * info.indices.getElementCount())
            throw std::invalid_argument("Invalid indexed draw range or index buffer usage");
        if (!shader.vertexAttributes.empty() && (!info.vertices ||
            !(ResourceManager::get(info.vertices)->bufferUsage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) ||
            info.vertices.getElementCount() * info.vertices.getElementSize() < shader.vertexStride))
            throw std::invalid_argument("Indexed draw requires a valid vertex stream");
    }
    indexed = info;
    drawCount = info.indexCount ? 1u : 0u;
    std::ranges::copy(info.clearColor, clearValues.front().color.float32);
    if (info.depth) clearValues.back().depthStencil.depth = info.clearDepth;
    meshPushConstants = copyParameterBytes(reinterpret_cast<const uint8_t*>(push.data()), push.size());
    uniformBytes = copyParameterBytes(reinterpret_cast<const uint8_t*>(uniforms.data()), uniforms.size());
    bindings = std::make_shared<BindingSnapshot>();
    bindings->captureRuntime(pipeline->shaderStages, meshPushConstants, uniformBytes, resources, arguments,
                             argumentAddressOffset, pointers);
}

bool HardwareExecutor::Command::Impl::Draw::canMerge(const Draw& next) const
{
    if (indexed || next.indexed || !bindings || !next.bindings || pipeline != next.pipeline ||
        uniformBytes != next.uniformBytes || meshPushConstants != next.meshPushConstants)
        return false;
    if (bindings != next.bindings && !std::ranges::equal(bindings->values, next.bindings->values,
        [](const PipelineBinding& a, const PipelineBinding& b) {
            return a.offset == b.offset && a.size == b.size && a.uniform == b.uniform &&
                   a.fixedSlot == b.fixedSlot && a.table == b.table && a.stages == b.stages &&
                   a.access == b.access && sameResource(a.resource, b.resource);
        })) return false;

    return std::ranges::none_of(bindings->values, [](const PipelineBinding& binding) {
        return (binding.access & VK_ACCESS_2_SHADER_WRITE_BIT) != 0;
    });
}

bool HardwareExecutor::Command::Impl::Draw::sameAttachments(const Draw& next) const
{
    return imageSize == next.imageSize && pipeline->multiviewCount == next.pipeline->multiviewCount &&
           sameAttachment(depthImage, next.depthImage) &&
           std::ranges::equal(renderTargets, next.renderTargets, sameAttachment);
}

void HardwareExecutor::Command::Impl::Draw::prepareFramebuffer()
{
    if (framebuffer) return;
    auto& lastFramebuffer = pipeline->lastFramebuffer;
    if (lastFramebuffer && lastFramebuffer->graphics->pass == pass &&
        lastFramebuffer->size.x == imageSize.x && lastFramebuffer->size.y == imageSize.y &&
        sameAttachment(lastFramebuffer->depth, depthImage) &&
        std::equal(lastFramebuffer->targets.begin(), lastFramebuffer->targets.end(),
                   renderTargets.begin(), renderTargets.end(), sameAttachment)) {
        framebuffer = lastFramebuffer;
        return;
    }
    auto* depth = ResourceManager::get(depthImage);
    std::vector<VkFormat> formats;
    std::vector<VkImageLayout> finalLayouts;
    std::vector<VkImageView> views;
    const auto attachmentView = [](auto* image) {
        if (image->mipLevels == 1 && !image->cube) return image->imageView;
        return image->resourceManager->createImageView(*image, UINT32_MAX, 0);
    };
    for (const auto& target : renderTargets)
    {
        if (!target) throw std::runtime_error("Raster invocation has an unbound color attachment");
        auto* image = ResourceManager::get(target);
        if (!coversRenderArea(*image, imageSize, pipeline->multiviewCount))
            throw std::runtime_error("Raster attachment is smaller than the invocation extent or view count");
        formats.push_back(image->imageFormat);
        finalLayouts.push_back(colorAttachmentLayout(*image));
        views.push_back(attachmentView(image));
    }
    const auto depthFormat = depth ? depth->imageFormat : VK_FORMAT_UNDEFINED;
    if (depth) views.push_back(attachmentView(depth));
    std::shared_ptr<RasterPipelineVulkan::GraphicsState> graphics;
    for (const auto& cached : pipeline->graphicsStates)
        if (cached->colorFormats == formats && cached->finalLayouts == finalLayouts &&
            cached->depthFormat == depthFormat && cached->pass == pass)
        { graphics = cached; break; }
    const auto device = getHardwareContext().getMainDevice()->deviceManager.getLogicalDevice();
    if (!graphics)
    {
        graphics = std::make_shared<RasterPipelineVulkan::GraphicsState>();
        graphics->device = device;
        graphics->colorFormats = std::move(formats);
        graphics->finalLayouts = std::move(finalLayouts);
        graphics->depthFormat = depthFormat;
        graphics->pass = pass;
        pipeline->createRenderPass(*graphics);
        pipeline->createGraphicsPipeline(*graphics);
        pipeline->graphicsStates.push_back(graphics);
    }
    auto next = std::make_shared<RasterPipelineVulkan::FramebufferState>();
    next->device = device;
    next->graphics = graphics;
    next->targets = renderTargets;
    next->depth = depthImage;
    next->size = imageSize;
    VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    info.renderPass = graphics->renderPass;
    info.attachmentCount = static_cast<uint32_t>(views.size());
    info.pAttachments = views.data();
    info.width = imageSize.x;
    info.height = imageSize.y;
    info.layers = 1;
    coronaHardwareCheck(vkCreateFramebuffer(device, &info, nullptr, &next->framebuffer));
    framebuffer = lastFramebuffer = std::move(next);
}

void RasterPipelineVulkan::setPushConstantDirect(uint64_t byteOffset, const void *data, size_t size, int32_t bindType)
{
    bindings.writeValue(meshPushConstants, {tempUBO.get(), uboSize},
                        bindType, byteOffset, data, size);
}

void RasterPipelineVulkan::setResourceDirect(uint64_t byteOffset, uint32_t typeSize, PipelineBinding value,
                                            int32_t bindType, uint32_t slot)
{
    bindings.writeResource(meshPushConstants, {tempUBO.get(), uboSize}, bindType, byteOffset, typeSize, std::move(value),
                           shaderStages, slot);
}

void RasterPipelineVulkan::setRenderTarget(uint32_t location, const HardwareImage& image)
{
    renderTargets.at(location) = image;
}

auto HardwareExecutor::Command::Impl::Draw::captureGroup(const HardwareBuffer& packets, uint32_t count,
    std::optional<Raster::ScissorRect> scissor, std::span<const EmbeddedShader::AutoBindEntry> entries) -> IndirectGroup*
{
    if (!count) return nullptr;
    const auto stride = pipeline->drawMeshTasksIndirect ? sizeof(Mesh::IndirectPacket) : sizeof(Raster::IndirectPacket);
    if (!packets || packets.getElementSize() != stride || count > packets.getElementCount() ||
        !(ResourceManager::get(packets)->bufferUsage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT))
        throw std::invalid_argument("Invalid indirect packet buffer or draw count");
    if (pipeline->drawMeshTasksIndirect) {
        // Splitting a user-authored mesh draw would restart the shader's native DrawIndex.
        if (count > maxDrawIndirectCount()) throw std::invalid_argument("Mesh indirect draw count exceeds the device limit");
    }
    VkRect2D clip{{0, 0}, {imageSize.x, imageSize.y}};
    if (scissor) {
        const auto x = std::max(0, scissor->x);
        const auto y = std::max(0, scissor->y);
        const auto right = std::min<int64_t>(imageSize.x, int64_t(scissor->x) + scissor->width);
        const auto bottom = std::min<int64_t>(imageSize.y, int64_t(scissor->y) + scissor->height);
        if (right <= x || bottom <= y) return nullptr;
        clip = {{x, y}, {uint32_t(right - x), uint32_t(bottom - y)}};
    }
    for (const auto& entry : entries)
        if (entry.bindType != EmbeddedShader::ShaderCodeModule::ShaderResources::stageOutputs)
            pipeline->bindings.bindAuto({}, {pipeline->tempUBO.get(), pipeline->uboSize}, entry);
    uniformBytes = copyParameterBytes(pipeline->tempUBO.get(), pipeline->uboSize);
    meshPushConstants = pipeline->meshPushConstants;
    bindings = pipeline->bindings.snapshot();
    drawCount = count;
    auto& group = groups.emplace_back();
    group.packets = packets;
    group.scissor = clip;
    group.count = count;
    return &group;
}

void HardwareExecutor::Command::Impl::Draw::appendIndirect(const HardwareBuffer& vertices, const HardwareBuffer& indices,
    const HardwareBuffer& packets, uint32_t count, const HardwareBuffer& parameters,
    std::optional<Raster::ScissorRect> scissor, std::span<const EmbeddedShader::AutoBindEntry> entries)
{
    if (!count) return;
    if (!vertices || !indices || vertices.getElementSize() % 4 ||
        (indices.getElementSize() != 2 && indices.getElementSize() != 4))
        throw std::invalid_argument("Invalid GPU raster geometry");
    auto* group = captureGroup(packets, count, scissor, entries);
    if (!group) return;
    group->vertices = vertices;
    group->indices = indices;
    group->parameters = parameters;
    auto& pool = pipeline->uploadPool;
    {
        std::lock_guard lock(pipeline->uploadMutex);
        auto free = std::find_if(pool.begin(), pool.end(), [](const auto& buffer) { return buffer.use_count() == 1; });
        if (free == pool.end()) {
            group->geometryUpload = pool.emplace_back(std::make_shared<HardwareBuffer>(HardwareBuffer::parameterUpload(sizeof(GeometryEntry))));
        } else {
            group->geometryUpload = *free;
        }
    }

    const GeometryEntry geometry{ResourceManager::addressOf(vertices), ResourceManager::addressOf(indices), uint32_t(vertices.getElementSize() / 4),
                                 uint32_t(indices.getElementSize()), uint32_t(vertices.getElementCount())};
    if (!group->geometryUpload->copyFromData(&geometry, sizeof(geometry)))
        throw std::runtime_error("Raster geometry upload requires host-visible memory");
    const auto geometryAddress = ResourceManager::addressOf(*group->geometryUpload);
    // Use the reserved zero word as a valid base for shaders with no per-draw parameters.
    const auto parameterAddress = parameters ? ResourceManager::addressOf(parameters) : geometryAddress + offsetof(GeometryEntry, reserved);
    group->root = {ResourceManager::addressOf(packets), geometryAddress, parameterAddress, 0, 0};
}

void HardwareExecutor::Command::Impl::Draw::resolveResourceUses(ResourceAccessList& result)
{
    constexpr auto shaderStages = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    if (bindings) bindings->resolveResourceUses(result);
    if (indexed && indexed->indexCount) {
        if (!pipeline->runtime->vertexAttributes.empty())
            result.buffer(*ResourceManager::get(indexed->vertices), VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT,
                          VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT);
        result.buffer(*ResourceManager::get(indexed->indices), VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT);
    }
    for (const auto& group : groups) {
        if (pipeline->drawMeshTasksIndirect) {
            result.buffer(*ResourceManager::get(group.packets), VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                          VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
            continue;
        }
        result.buffer(*ResourceManager::get(group.packets), VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | shaderStages,
                      VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        result.buffer(*ResourceManager::get(*group.geometryUpload), shaderStages, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        if (group.parameters)
            result.buffer(*ResourceManager::get(group.parameters), shaderStages, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        for (const auto* buffer : {&group.vertices, &group.indices})
            result.buffer(*ResourceManager::get(*buffer), shaderStages, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }
    for (const auto& target : renderTargets)
        if (target)
        {
            auto* image = ResourceManager::get(target);
            auto range = imageViewRange(*image);
            range.levelCount = 1;
            range.layerCount = pipeline->multiviewCount;
            result.image(*image, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                         colorAttachmentLayout(*image), range);
        }
    if (depthImage)
    {
        auto* image = ResourceManager::get(depthImage);
        auto range = imageViewRange(*image);
        range.levelCount = 1;
        range.layerCount = pipeline->multiviewCount;
        result.image(*image, VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                     VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, range);
    }
}

void HardwareExecutor::Command::Impl::Draw::commitCommand(HardwareExecutorVulkan& hardwareExecutor)
{
    prepareFramebuffer();
    const auto& graphics = *framebuffer->graphics;
    const auto pipelineLayout = graphics.layout;
    const auto commandBuffer = hardwareExecutor.currentRecordQueue->commandBuffer;
    if (bindings) {
        if (!indexed) {
            bindings->prepareDescriptors();
            bindings->writeParameters(meshPushConstants, uniformBytes);
        }
        if (!uniform) uniform = pipeline->uniformPool.acquire(uniformBytes, pipeline->uboDescriptorSetLayout);
    }
    VkRenderPassBeginInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    info.renderPass = graphics.renderPass;
    info.framebuffer = framebuffer->framebuffer;
    info.renderArea.extent = {imageSize.x, imageSize.y};
    info.clearValueCount = static_cast<uint32_t>(clearValues.size());
    info.pClearValues = clearValues.data();
    vkCmdBeginRenderPass(commandBuffer, &info, VK_SUBPASS_CONTENTS_INLINE);
    ++hardwareExecutor.recordedRasterPassCount;
    VkViewport viewport{0, 0, static_cast<float>(imageSize.x), static_cast<float>(imageSize.y), 0, 1};
    vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics.pipeline);
    bindShaderTables(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, bindings.get(),
                     uniform ? uniform->set : VK_NULL_HANDLE);
    const uint32_t limit = maxDrawIndirectCount();
    if (!meshPushConstants.empty()) {
        const VkShaderStageFlags stages = indexed ? VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT :
                                                   pipeline->meshPushStages;
        vkCmdPushConstants(commandBuffer, pipelineLayout, stages, 0,
                           static_cast<uint32_t>(meshPushConstants.size()), meshPushConstants.data());
    }
    if (indexed && indexed->indexCount) {
        VkRect2D clip{{0, 0}, info.renderArea.extent};
        vkCmdSetScissor(commandBuffer, 0, 1, &clip);
        if (!pipeline->runtime->vertexAttributes.empty()) {
            constexpr VkDeviceSize offset = 0;
            const auto vertices = ResourceManager::get(indexed->vertices)->bufferHandle;
            vkCmdBindVertexBuffers(commandBuffer, 0, 1, &vertices, &offset);
        }
        vkCmdBindIndexBuffer(commandBuffer, ResourceManager::get(indexed->indices)->bufferHandle, 0,
                             indexed->index32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(commandBuffer, indexed->indexCount, 1, indexed->firstIndex, indexed->vertexOffset, 0);
    }
    for (const auto& group : groups) {
        vkCmdSetScissor(commandBuffer, 0, 1, &group.scissor);
        const VkBuffer commands = ResourceManager::get(group.packets)->bufferHandle;
        if (pipeline->drawMeshTasksIndirect) {
            pipeline->drawMeshTasksIndirect(commandBuffer, commands, 0, group.count, sizeof(Mesh::IndirectPacket));
            continue;
        }
        auto root = group.root;
        for (uint32_t first = 0; first < group.count;) {
            const auto count = std::min(group.count - first, limit);
            root.groupBase = first;
            vkCmdPushConstants(commandBuffer, pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(root), &root);
            vkCmdDrawIndirect(commandBuffer, commands, VkDeviceSize(first) * sizeof(Raster::IndirectPacket),
                              count, sizeof(Raster::IndirectPacket));
            first += count;
        }
    }

    vkCmdEndRenderPass(commandBuffer);
    for (size_t i = 0; i < renderTargets.size(); ++i)
    {
        auto* image = ResourceManager::get(renderTargets[i]);
        auto range = imageViewRange(*image);
        range.levelCount = 1;
        range.layerCount = pipeline->multiviewCount;
        setImageSubresourceLayout(*image, range, graphics.finalLayouts[i]);
    }
}

std::shared_ptr<RasterPipelineVulkan> RasterPipelineVulkan::variant(
    const EmbeddedShader::RasterPipelineObject& shaders, const ConditionInfo& vertexConditions,
    const ConditionInfo& fragmentConditions) const
{
    auto next = std::make_shared<RasterPipelineVulkan>(shaders, vertexConditions, fragmentConditions, rasterState, multiviewCount);
    if (next->renderTargets.size() == renderTargets.size()) next->renderTargets = renderTargets;
    return next;
}

template<class VS, class FS>
struct RasterPipeline<VS, FS>::Impl
{
    std::shared_ptr<RasterPipelineVulkan> backend;
    std::unique_ptr<EmbeddedShader::RasterPipelineObject> variants;
    EmbeddedShader::ShaderCodeCompiler::ConditionInfo vertexConditions, fragmentConditions;
    std::vector<EmbeddedShader::AutoBindEntry> autoBindEntries;

    static Impl& checked(const std::unique_ptr<Impl>& impl)
    {
        if (!impl || !impl->backend) throw std::logic_error("Empty raster pipeline handle");
        return *impl;
    }

    void refreshShaderVariant();
};

template<class VS, class FS>
RasterPipeline<VS, FS>::RasterPipeline() = default;

template<class VS, class FS>
RasterPipeline<VS, FS>::RasterPipeline(RuntimeShader shader, State state) : impl_(std::make_unique<Impl>())
{
    impl_->backend = std::make_shared<RasterPipelineVulkan>(std::move(shader), state);
}

template<class VS, class FS>
HardwareExecutor::Command RasterPipeline<VS, FS>::drawIndexed(
    const DrawInfo& info, std::span<const std::byte> push, std::span<const ComputePipeline<>::Binding> bindings,
    std::span<const std::byte> uniform, std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
    std::span<const ComputePipeline<>::ArgumentPointer> pointers) const
{
    const auto& backend = Impl::checked(impl_).backend;
    if (!backend->usesVertexInputs()) throw std::logic_error("drawIndexed() requires runtime raster shaders");
    return HardwareExecutor::Command(std::make_shared<HardwareExecutor::Command::Impl::Draw>(
        backend, info, push, bindings, uniform, arguments, argumentAddressOffset, pointers));
}

template<class VS, class FS>
RasterPipeline<VS, FS>::RasterPipeline(EmbeddedShader::VertexEntry vertex, EmbeddedShader::FragmentEntry fragment,
                                       State state, EmbeddedShader::CompilerOption options, uint32_t views,
                                       std::source_location location)
    : impl_(std::make_unique<Impl>())
{
    if (vertex.module || fragment.module) {
        if (!vertex.module || !fragment.module)
            throw std::invalid_argument("Raster pipeline requires two EDSL stages or two precompiled stages");
        impl_->backend = std::make_shared<RasterPipelineVulkan>(*vertex.module, *fragment.module, state, views);
        return;
    }

    auto shaders = EmbeddedShader::RasterPipelineObject::compile(
        std::move(vertex), std::move(fragment), std::move(options), location);
    impl_->vertexConditions = shaders.vertex->getCurrentConditionInfo();
    impl_->fragmentConditions = shaders.fragment->getCurrentConditionInfo();
    impl_->backend = std::make_shared<RasterPipelineVulkan>(shaders, impl_->vertexConditions, impl_->fragmentConditions, state, views);
    impl_->autoBindEntries = std::move(shaders.autoBindEntries);
    if (!impl_->vertexConditions.empty() || !impl_->fragmentConditions.empty())
        impl_->variants = std::make_unique<EmbeddedShader::RasterPipelineObject>(std::move(shaders));
}

template<class VS, class FS>
RasterPipeline<VS, FS>::~RasterPipeline() = default;

template<class VS, class FS>
RasterPipeline<VS, FS>::RasterPipeline(RasterPipeline&&) noexcept = default;

template<class VS, class FS>
RasterPipeline<VS, FS>& RasterPipeline<VS, FS>::operator=(RasterPipeline&&) noexcept = default;

template<class VS, class FS>
HardwareExecutor::Command RasterPipeline<VS, FS>::operator()(
    const HardwareBuffer& vertices, const HardwareBuffer& indices, const HardwareBuffer& packets, uint32_t count,
    const HardwareBuffer& parameters, const HardwareImage& depth, std::optional<ScissorRect> scissor,
    std::optional<Pass> pass, std::optional<ktm::uvec2> extent)
{
    if (!count && !pass) return HardwareExecutor::Command(nullptr);
    auto& pipeline = Impl::checked(impl_);
    if (pipeline.backend->usesVertexInputs()) throw std::logic_error("Use drawIndexed() for runtime raster shaders");
    if (pipeline.variants) pipeline.refreshShaderVariant();
    auto& backend = *pipeline.backend;
    for (const auto& entry : pipeline.autoBindEntries) {
        if (entry.bindType == EmbeddedShader::ShaderCodeModule::ShaderResources::stageOutputs && entry.boundResourceRef) {
            auto* image = static_cast<HardwareImage*>(*entry.boundResourceRef);
            backend.setRenderTarget(entry.location, image ? *image : HardwareImage{});
        }
    }
    auto draw = std::make_shared<HardwareExecutor::Command::Impl::Draw>(pipeline.backend, depth, extent, pass);
    draw->appendIndirect(vertices, indices, packets, count, parameters, scissor, pipeline.autoBindEntries);
    if (!draw->drawCount && !pass) return HardwareExecutor::Command(nullptr);
    return HardwareExecutor::Command(std::move(draw));
}

template<class VS, class FS>
void RasterPipeline<VS, FS>::Impl::refreshShaderVariant()
{
    auto vertex = variants->vertex->getCurrentConditionInfo();
    auto fragment = variants->fragment->getCurrentConditionInfo();
    if (vertex == vertexConditions && fragment == fragmentConditions) return;
    auto next = backend->variant(*variants, vertex, fragment);
    variants->updateAutoBind(vertex, fragment);
    autoBindEntries = std::move(variants->autoBindEntries);
    backend = std::move(next);
    vertexConditions = std::move(vertex);
    fragmentConditions = std::move(fragment);
}

template struct RasterPipeline<void, void>;
template struct EmbeddedShader::BoundField<RasterPipeline<>>;

template<class... Stages>
struct MeshPipeline<Stages...>::Impl
{
    std::shared_ptr<RasterPipelineVulkan> backend;

    static Impl& checked(const std::unique_ptr<Impl>& impl)
    {
        if (!impl) throw std::logic_error("Empty mesh pipeline handle");
        return *impl;
    }
};

template<class... Stages>
MeshPipeline<Stages...>::MeshPipeline(const Module* task, const Module& mesh, const Module& fragment,
                                      State state, uint32_t views)
    : impl_(std::make_unique<Impl>())
{
    impl_->backend = std::make_shared<RasterPipelineVulkan>(task, mesh, fragment, state, views);
}

template<class... Stages>
MeshPipeline<Stages...>::~MeshPipeline() = default;

template<class... Stages>
MeshPipeline<Stages...>::MeshPipeline(MeshPipeline&&) noexcept = default;

template<class... Stages>
MeshPipeline<Stages...>& MeshPipeline<Stages...>::operator=(MeshPipeline&&) noexcept = default;

template<class... Stages>
HardwareExecutor::Command MeshPipeline<Stages...>::operator()(
    const HardwareBuffer& packets, uint32_t count, const HardwareImage& depth, std::optional<Raster::ScissorRect> scissor,
    std::optional<Raster::Pass> pass, std::optional<ktm::uvec2> extent)
{
    if (!count && !pass) return HardwareExecutor::Command(nullptr);
    auto draw = std::make_shared<HardwareExecutor::Command::Impl::Draw>(Impl::checked(impl_).backend, depth, extent, pass);
    draw->captureGroup(packets, count, scissor);
    if (!draw->drawCount && !pass) return HardwareExecutor::Command(nullptr);
    return HardwareExecutor::Command(std::move(draw));
}

template struct MeshPipeline<>;
template struct EmbeddedShader::BoundField<MeshPipeline<>>;
