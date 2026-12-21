#include "RasterPipeline.h"

#include <algorithm>
#include <span>
#include <stdexcept>

#include "HardwareWrapper/HardwareUtilsVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"

namespace {
using Raster = RasterPipeline<>;

static_assert(sizeof(Raster::IndirectPacket) == sizeof(VkDrawIndirectCommand));
static_assert(sizeof(Raster::IndexedIndirectPacket) == sizeof(VkDrawIndexedIndirectCommand));

uint32_t maxDrawIndirectCount()
{
    const auto& caps = getHardwareContext().getMainDevice()->deviceManager.getFeaturesUtils();
    return caps.featuresChain.core().multiDrawIndirect
        ? caps.supportedProperties.properties.limits.maxDrawIndirectCount : 1;
}

VkImageLayout colorAttachmentLayout(const ResourceManager::ImageHardwareWrap& image)
{
    // Descriptor-backed targets stay in their descriptor layout through the pass.
    // The planner orders the color write against the stages that consume it.
    return (image.imageUsage & (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT))
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
}

// Ocarina's indexed target() outputs are float4. A single return-valued
// fragment kernel may also use an integer output.
bool integerColor(HardwareImage::Format format)
{
    using enum HardwareImage::Format;
    switch (format) {
    case R8_UINT: case RG8_UINT: case RGBA8_UINT: case RGBA8_SINT:
    case R16_UINT: case RG16_UINT: case RGBA16_UINT: case RGBA16_SINT:
    case R32_UINT: case RG32_UINT: case RGBA32_UINT: case RGBA32_SINT:
        return true;
    default:
        return false;
    }
}

bool sameAttachment(const HardwareImage& a, const HardwareImage& b)
{
    const auto* left = ResourceManager::get(a);
    const auto* right = ResourceManager::get(b);
    if (left == right) return true;
    if (!left || !right) return false;
    // A framebuffer binds the first mip and layer of each supplied view.
    return left->imageHandle == right->imageHandle && left->imageFormat == right->imageFormat &&
           left->aspectMask == right->aspectMask && left->baseMipLevel == right->baseMipLevel &&
           left->baseArrayLayer == right->baseArrayLayer;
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
    checkStage(runtime.vertex, runtime.vertexEntry);
    checkStage(runtime.fragment, runtime.fragmentEntry);
    const auto& caps = getHardwareContext().getMainDevice()->deviceManager.getFeaturesUtils();
    const auto& limits = caps.supportedProperties.properties.limits;
    if (!runtime.colorTargetCount || runtime.colorTargetCount >
        std::min(limits.maxColorAttachments, limits.maxFragmentOutputAttachments))
        throw std::invalid_argument("Invalid raster color target count for this device");
    if (runtime.usesDrawIndex && !caps.featuresChain.vulkan11().shaderDrawParameters)
        throw std::invalid_argument("draw_id() requires shader draw parameters");
    const auto pushSize = uint64_t(runtime.pushBytes) + (runtime.usesDrawIndex ? sizeof(uint32_t) : 0u);
    if (runtime.pushBytes % 4 || pushSize > limits.maxPushConstantsSize ||
        runtime.uniformBytes > limits.maxUniformBufferRange)
        throw std::invalid_argument("Invalid runtime raster parameter sizes");
    if (runtime.vertexStride > limits.maxVertexInputBindingStride || runtime.vertexStride % 4)
        throw std::invalid_argument("Invalid runtime vertex stride");
    std::vector<bool> used(limits.maxVertexInputAttributes);
    for (const auto& attr : runtime.vertexAttributes) {
        if (attr.location >= used.size() || used[attr.location] || attr.offset > limits.maxVertexInputAttributeOffset ||
            attr.offset % 4 || attr.offset > runtime.vertexStride || vertexType(attr.format).bytes > runtime.vertexStride - attr.offset)
            throw std::invalid_argument("Invalid or duplicate runtime vertex attribute");
        used[attr.location] = true;
    }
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
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    if (hasDepth) {
        dependency.srcStageMask |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependency.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    dependency.dstStageMask = dependency.srcStageMask;

    // 创建渲染通道
    VkRenderPassCreateInfo renderPassInfo{};
    renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    renderPassInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
    renderPassInfo.pAttachments = attachments.data();
    renderPassInfo.subpassCount = 1;
    renderPassInfo.pSubpasses = &subpass;
    renderPassInfo.dependencyCount = 1;
    renderPassInfo.pDependencies = &dependency;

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

    VkPipelineVertexInputStateCreateInfo vertexInputInfo{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkVertexInputBindingDescription vertexBinding{};
    std::vector<VkVertexInputAttributeDescription> attributes;
    if (!runtime.vertexAttributes.empty()) {
        vertexBinding = {0, runtime.vertexStride, VK_VERTEX_INPUT_RATE_VERTEX};
        for (const auto& attr : runtime.vertexAttributes)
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
    pushConstantRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pushConstantRange.offset = 0;
    pushConstantRange.size = runtime.pushBytes + (runtime.usesDrawIndex ? 4u : 0u);

    // 获取描述符集布局
    // 创建 per-pipeline UBO 描述符（如果有 UBO）
    if (runtime.uniformBytes > 0)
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
    if (runtime.uniformBytes > 0)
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
    pipelineInfo.pVertexInputState = &vertexInputInfo;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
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
        std::array<VkPipelineShaderStageCreateInfo, 2> infos{};
        uint32_t count{};
        ~ShaderStages() {
            for (uint32_t i = 0; i < count; ++i)
                vkDestroyShaderModule(device, infos[i].module, nullptr);
        }
    } stages{device};
    const auto addStage = [&](const std::vector<uint32_t>& code, const std::string& entry, VkShaderStageFlagBits stage) {
        VkPipelineShaderStageCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage = stage;
        info.pName = entry.c_str();
        info.module = mainDevice->resourceManager.createShaderModule(code);
        stages.infos[stages.count++] = info;
    };
    addStage(runtime.vertex, runtime.vertexEntry, VK_SHADER_STAGE_VERTEX_BIT);
    addStage(runtime.fragment, runtime.fragmentEntry, VK_SHADER_STAGE_FRAGMENT_BIT);
    pipelineInfo.stageCount = stages.count;
    pipelineInfo.pStages = stages.infos.data();
    coronaHardwareCheck(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &graphicsPipeline));
}

HardwareExecutor::Command::Impl::Draw::Draw(
    std::shared_ptr<RasterPipelineVulkan> backend, const Raster::DrawInfo& info,
    std::span<const std::byte> push, std::span<const ComputePipeline<>::Binding> resources,
    std::span<const std::byte> uniforms, std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
    std::span<const ComputePipeline<>::ArgumentPointer> pointers,
    Mode drawMode, const Raster::IndirectDrawInfo* indirect)
    : pipeline(std::move(backend)), pass{!info.clear, !info.clear && info.depth}, depthImage(info.depth),
      draw{.vertices = info.vertices, .indices = info.indices, .indexCount = info.indexCount,
           .index32 = info.index32, .firstIndex = info.firstIndex, .vertexOffset = info.vertexOffset,
           .scissor = info.scissor}, mode(drawMode)
{
    const auto& shader = pipeline->runtime;
    if (info.color && !info.colors.empty())
        throw std::invalid_argument("Specify either color or colors for a raster draw");
    const auto& first = info.colors.empty() ? info.color : info.colors.front().image;
    if (!first || (info.colors.empty() ? 1u : info.colors.size()) != shader.colorTargetCount)
        throw std::invalid_argument("Raster color attachments must match the fragment outputs");
    imageSize = ResourceManager::get(first)->imageSize;
    if (!imageSize.x || !imageSize.y) throw std::invalid_argument("Raster draw requires a nonzero extent");
    renderTargets.reserve(shader.colorTargetCount);
    clearValues.resize(shader.colorTargetCount + static_cast<bool>(depthImage));
    const auto appendColor = [&](const HardwareImage& target, const std::array<float, 4>& clear) {
        const auto* image = ResourceManager::get(target);
        if (!image || image->depth || !(image->imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ||
            image->imageSize != imageSize)
            throw std::invalid_argument("Raster color attachments must be 2D color targets with matching extents");
        if (!info.colors.empty() && integerColor(image->format))
            throw std::invalid_argument("The float4 target list requires floating-point or normalized color formats");
        if (pipeline->rasterState.blend != Raster::Blend::Opaque && !image->allocationOwner->supportsColorBlend)
            throw std::invalid_argument("Raster color attachment does not support blending");
        if (std::ranges::any_of(renderTargets, [&](const auto& other) { return sameAttachment(other, target); }))
            throw std::invalid_argument("Raster color attachments must use distinct image subresources");
        std::ranges::copy(clear, clearValues[renderTargets.size()].color.float32);
        renderTargets.push_back(target);
    };
    if (info.colors.empty()) appendColor(info.color, info.clearColor);
    for (const auto& color : info.colors) appendColor(color.image, color.clearColor);
    if (depthImage) {
        const auto& image = *ResourceManager::get(depthImage);
        if (image.depth || !(image.imageUsage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) ||
            (image.imageFormat != VK_FORMAT_D16_UNORM && image.imageFormat != VK_FORMAT_D32_SFLOAT))
            throw std::invalid_argument("Raster depth attachment requires a depth image with a depth format");
        if (image.imageSize != imageSize || !(info.clearDepth >= 0.f && info.clearDepth <= 1.f))
            throw std::invalid_argument("Invalid depth extent or clear depth");
        clearValues.back().depthStencil.depth = info.clearDepth;
    }
    if (push.size() != shader.pushBytes || uniforms.size() != shader.uniformBytes)
        throw std::invalid_argument("Raster parameter size differs from the runtime shader layout");
    if (indirect) {
        commands = indirect->commands;
        commandCount = indirect->count;
        commandOffset = indirect->offset;
        const uint32_t packetSize = mode == Mode::IndexedIndirect
            ? sizeof(Raster::IndexedIndirectPacket) : sizeof(Raster::IndirectPacket);
        commandStride = indirect->stride ? indirect->stride : packetSize;
        if (!commands || !(ResourceManager::get(commands)->bufferUsage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT))
            throw std::invalid_argument("Indirect draw requires a RasterIndirect buffer");
        const uint64_t bytes = commands.getElementSize() * commands.getElementCount();
        // Subtract the offset first so even an untrusted 64-bit offset cannot wrap.
        if (commandOffset % 4 || commandStride % 4 || commandStride < packetSize ||
            commandOffset > bytes || uint64_t(commandCount - 1) * commandStride + packetSize > bytes - commandOffset)
            throw std::invalid_argument("Invalid indirect draw range or stride");
    }
    if (mode != Mode::Indirect) {
        // GPU-generated indices cannot be inspected here. Validate the bound stream itself.
        const uint64_t indexCount = indirect ? 1 : uint64_t(info.firstIndex) + info.indexCount;
        if (!info.indices || !(ResourceManager::get(info.indices)->bufferUsage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT) ||
            indexCount * (info.index32 ? 4u : 2u) > info.indices.getElementSize() * info.indices.getElementCount())
            throw std::invalid_argument("Invalid indexed draw range or index buffer usage");
    }
    if (!shader.vertexAttributes.empty() && (!info.vertices ||
        !(ResourceManager::get(info.vertices)->bufferUsage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) ||
        info.vertices.getElementCount() * info.vertices.getElementSize() < shader.vertexStride))
        throw std::invalid_argument("Raster draw requires a valid vertex stream");
    pushConstants = copyParameterBytes(reinterpret_cast<const uint8_t*>(push.data()), push.size());
    uniformBytes = copyParameterBytes(reinterpret_cast<const uint8_t*>(uniforms.data()), uniforms.size());
    bindings = std::make_shared<BindingSnapshot>();
    bindings->captureRuntime(pipeline->shaderStages, pushConstants, uniformBytes, resources, arguments,
                             argumentAddressOffset, pointers);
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
        if (image->mipLevels == 1 && image->arrayLayers == 1) return image->imageView;
        return image->resourceManager->createImageView(*image, 0, 0);
    };
    for (const auto& target : renderTargets)
    {
        auto* image = ResourceManager::get(target);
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

void HardwareExecutor::Command::Impl::Draw::resolveResourceUses(ResourceAccessList& result)
{
    bindings->resolveResourceUses(result);
    if (!pipeline->runtime.vertexAttributes.empty())
        result.buffer(*ResourceManager::get(draw.vertices), VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT,
                      VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT);
    if (mode != Mode::Indirect)
        result.buffer(*ResourceManager::get(draw.indices), VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT);
    if (commands)
        result.buffer(*ResourceManager::get(commands), VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                      VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    for (const auto& target : renderTargets)
        if (target)
        {
            auto* image = ResourceManager::get(target);
            auto range = imageViewRange(*image);
            range.levelCount = 1;
            range.layerCount = 1;
            result.image(*image, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                         colorAttachmentLayout(*image), range);
        }
    if (depthImage)
    {
        auto* image = ResourceManager::get(depthImage);
        auto range = imageViewRange(*image);
        range.levelCount = 1;
        range.layerCount = 1;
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
    if (!uniform) uniform = pipeline->uniformPool.acquire(uniformBytes, pipeline->uboDescriptorSetLayout);
    VkRenderPassBeginInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    info.renderPass = graphics.renderPass;
    info.framebuffer = framebuffer->framebuffer;
    info.renderArea.extent = {imageSize.x, imageSize.y};
    info.clearValueCount = static_cast<uint32_t>(clearValues.size());
    info.pClearValues = clearValues.data();
    vkCmdBeginRenderPass(commandBuffer, &info, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport{0, 0, static_cast<float>(imageSize.x), static_cast<float>(imageSize.y), 0, 1};
    vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics.pipeline);
    bindShaderTables(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout,
                     uniform ? uniform->set : VK_NULL_HANDLE);
    constexpr VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    if (!pushConstants.empty()) {
        vkCmdPushConstants(commandBuffer, pipelineLayout, stages, 0,
                           static_cast<uint32_t>(pushConstants.size()), pushConstants.data());
    }
    VkRect2D clip{{0, 0}, info.renderArea.extent};
    if (draw.scissor) {
        const auto& rect = *draw.scissor;
        const auto x = std::clamp<int64_t>(rect.x, 0, imageSize.x);
        const auto y = std::clamp<int64_t>(rect.y, 0, imageSize.y);
        const auto right = std::clamp<int64_t>(int64_t(rect.x) + rect.width, x, imageSize.x);
        const auto bottom = std::clamp<int64_t>(int64_t(rect.y) + rect.height, y, imageSize.y);
        clip = {{int32_t(x), int32_t(y)}, {uint32_t(right - x), uint32_t(bottom - y)}};
    }
    vkCmdSetScissor(commandBuffer, 0, 1, &clip);
    if (!pipeline->runtime.vertexAttributes.empty()) {
        constexpr VkDeviceSize offset = 0;
        const auto vertices = ResourceManager::get(draw.vertices)->bufferHandle;
        vkCmdBindVertexBuffers(commandBuffer, 0, 1, &vertices, &offset);
    }
    if (mode != Mode::Indirect)
        vkCmdBindIndexBuffer(commandBuffer, ResourceManager::get(draw.indices)->bufferHandle, 0,
                             draw.index32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
    // SV_DrawIndex restarts at zero on every native command, including
    // devices that can submit only one indirect packet at a time.
    const auto setDrawBase = [&](uint32_t first) {
        if (pipeline->runtime.usesDrawIndex)
            vkCmdPushConstants(commandBuffer, pipelineLayout, stages, pipeline->runtime.pushBytes,
                               sizeof(first), &first);
    };
    if (mode == Mode::Indexed) {
        setDrawBase(0);
        vkCmdDrawIndexed(commandBuffer, draw.indexCount, 1, draw.firstIndex, draw.vertexOffset, 0);
    } else {
        const auto buffer = ResourceManager::get(commands)->bufferHandle;
        const auto limit = maxDrawIndirectCount();
        for (uint32_t first = 0; first < commandCount;) {
            setDrawBase(first);
            const auto count = std::min(limit, commandCount - first);
            const auto offset = commandOffset + VkDeviceSize(first) * commandStride;
            if (mode == Mode::IndexedIndirect)
                vkCmdDrawIndexedIndirect(commandBuffer, buffer, offset, count, commandStride);
            else
                vkCmdDrawIndirect(commandBuffer, buffer, offset, count, commandStride);
            first += count;
        }
    }

    vkCmdEndRenderPass(commandBuffer);
    for (size_t i = 0; i < renderTargets.size(); ++i)
    {
        auto* image = ResourceManager::get(renderTargets[i]);
        auto range = imageViewRange(*image);
        range.levelCount = 1;
        range.layerCount = 1;
        setImageSubresourceLayout(*image, range, graphics.finalLayouts[i]);
    }
}

template<class VS, class FS>
struct RasterPipeline<VS, FS>::Impl
{
    std::shared_ptr<RasterPipelineVulkan> backend;

    static Impl& checked(const std::unique_ptr<Impl>& impl)
    {
        if (!impl || !impl->backend) throw std::logic_error("Empty raster pipeline handle");
        return *impl;
    }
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
    if (!info.indexCount) return HardwareExecutor::Command(nullptr);
    return HardwareExecutor::Command(std::make_shared<HardwareExecutor::Command::Impl::Draw>(
        backend, info, push, bindings, uniform, arguments, argumentAddressOffset, pointers));
}

template<class VS, class FS>
HardwareExecutor::Command RasterPipeline<VS, FS>::drawIndirect(
    const IndirectDrawInfo& info, std::span<const std::byte> push, std::span<const ComputePipeline<>::Binding> bindings,
    std::span<const std::byte> uniform, std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
    std::span<const ComputePipeline<>::ArgumentPointer> pointers) const
{
    if (!info.count) return HardwareExecutor::Command(nullptr);
    using Draw = HardwareExecutor::Command::Impl::Draw;
    return HardwareExecutor::Command(std::make_shared<Draw>(
        Impl::checked(impl_).backend, info.draw, push, bindings, uniform, arguments, argumentAddressOffset, pointers,
        Draw::Mode::Indirect, &info));
}

template<class VS, class FS>
HardwareExecutor::Command RasterPipeline<VS, FS>::drawIndexedIndirect(
    const IndirectDrawInfo& info, std::span<const std::byte> push, std::span<const ComputePipeline<>::Binding> bindings,
    std::span<const std::byte> uniform, std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
    std::span<const ComputePipeline<>::ArgumentPointer> pointers) const
{
    if (!info.count) return HardwareExecutor::Command(nullptr);
    using Draw = HardwareExecutor::Command::Impl::Draw;
    return HardwareExecutor::Command(std::make_shared<Draw>(
        Impl::checked(impl_).backend, info.draw, push, bindings, uniform, arguments, argumentAddressOffset, pointers,
        Draw::Mode::IndexedIndirect, &info));
}

template<class VS, class FS>
RasterPipeline<VS, FS>::~RasterPipeline() = default;

template<class VS, class FS>
RasterPipeline<VS, FS>::RasterPipeline(RasterPipeline&&) noexcept = default;

template<class VS, class FS>
RasterPipeline<VS, FS>& RasterPipeline<VS, FS>::operator=(RasterPipeline&&) noexcept = default;

template struct RasterPipeline<void, void>;
