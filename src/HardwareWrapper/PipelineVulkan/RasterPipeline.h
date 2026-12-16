#pragma once

#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "Horizon.h"
#include "Compiler/ShaderCodeCompiler.h"
#include "HardwareWrapper/HardwareVulkan/DeviceManager.h"
#include "HardwareWrapper/HardwareVulkan/HardwareExecutorVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include "PipelineSnapshot.h"

namespace horizon::detail {
struct RasterPipelineVulkan
{
  public:
    using ConditionInfo = EmbeddedShader::ShaderCodeCompiler::ConditionInfo;
    RasterPipelineVulkan(RasterPipeline<>::RuntimeShader shader, RasterPipeline<>::State state);
    bool usesVertexInputs() const { return runtime.has_value(); }
    RasterPipelineVulkan(EmbeddedShader::ShaderCodeModule vertexSpirV,
                         EmbeddedShader::ShaderCodeModule fragmentSpirV, RasterPipeline<>::State state, uint32_t viewCount);
    RasterPipelineVulkan(const EmbeddedShader::ShaderCodeModule* task, const EmbeddedShader::ShaderCodeModule& mesh,
                         const EmbeddedShader::ShaderCodeModule& fragment, MeshPipeline<>::State state, uint32_t viewCount);
    RasterPipelineVulkan(const EmbeddedShader::RasterPipelineObject& shaders, const ConditionInfo& vertexConditions,
                         const ConditionInfo& fragmentConditions, RasterPipeline<>::State state, uint32_t viewCount);
    ~RasterPipelineVulkan();

    std::shared_ptr<RasterPipelineVulkan> variant(const EmbeddedShader::RasterPipelineObject& shaders,
                                                  const ConditionInfo& vertexConditions,
                                                  const ConditionInfo& fragmentConditions) const;

    // Direct-access methods: bypass string lookup, use pre-resolved metadata
    void setPushConstantDirect(uint64_t byteOffset, const void *data, size_t size, int32_t bindType);
    void setResourceDirect(uint64_t byteOffset, uint32_t typeSize, PipelineBinding value,
                           int32_t bindType, uint32_t slot);
    void setRenderTarget(uint32_t location, const HardwareImage& image);

    struct Root {
        VkDeviceAddress packets, geometries, parameters;
        uint32_t groupBase, drawBase;
    };
    static_assert(sizeof(RasterPipeline<>::IndirectPacket) == 32);
    static_assert(offsetof(RasterPipeline<>::IndirectPacket, geometryIndex) == sizeof(VkDrawIndirectCommand));
    static_assert(offsetof(RasterPipeline<>::IndirectPacket, firstInstance) == offsetof(VkDrawIndirectCommand, firstInstance));
    static_assert(sizeof(Root) == 32 && offsetof(Root, drawBase) == 28);

    struct GraphicsState
    {
        VkDevice device{};
        VkRenderPass renderPass{};
        VkPipeline pipeline{};
        VkPipelineLayout layout{};
        std::vector<VkFormat> colorFormats;
        std::vector<VkImageLayout> finalLayouts;
        VkFormat depthFormat{VK_FORMAT_UNDEFINED};
        RasterPipeline<>::Pass pass;
        ~GraphicsState();
    };
    struct FramebufferState
    {
        VkDevice device{};
        VkFramebuffer framebuffer{};
        std::shared_ptr<GraphicsState> graphics;
        std::vector<HardwareImage> targets;
        HardwareImage depth;
        ktm::uvec2 size{};
        ~FramebufferState();
    };
  private:
    friend class ::HardwareExecutor::Command;
    std::vector<std::shared_ptr<HardwareBuffer>> uploadPool;
    std::mutex uploadMutex;
    void initializeStageBindings(uint32_t viewCount);
    void createRenderPass(GraphicsState& state);
    void createGraphicsPipeline(GraphicsState& state);

    int multiviewCount{1};

    std::vector<std::shared_ptr<GraphicsState>> graphicsStates;
    std::shared_ptr<FramebufferState> lastFramebuffer;

    const RasterPipeline<>::State rasterState;
    std::optional<RasterPipeline<>::RuntimeShader> runtime;
    std::vector<HardwareImage> renderTargets;

    std::optional<EmbeddedShader::ShaderCodeModule> taskShaderCode;
    EmbeddedShader::ShaderCodeModule vertexOrMeshCode;
    EmbeddedShader::ShaderCodeModule fragShaderCode;
    PFN_vkCmdDrawMeshTasksIndirectEXT drawMeshTasksIndirect{};
    VkPipelineStageFlags2 shaderStages{VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT};
    VkShaderStageFlags meshPushStages{};
    std::vector<uint8_t> meshPushConstants;

    // Per-pipeline UBO support
    std::unique_ptr<uint8_t[]> tempUBO;
    uint32_t uboSize{0};
    VkDescriptorSetLayout uboDescriptorSetLayout{VK_NULL_HANDLE};
    PipelineBindings bindings;
    UniformSnapshotPool uniformPool;

};
} // namespace horizon::detail

using horizon::detail::RasterPipelineVulkan;

struct HardwareExecutor::Command::Impl::Draw final : HardwareExecutor::Command::Impl, CommandRecordVulkan
{
    struct GeometryEntry {
        VkDeviceAddress vertices, indices;
        uint32_t strideWords, indexBytes, vertexCount, reserved{};
    };
    static_assert(sizeof(GeometryEntry) == 32);
    struct IndirectGroup {
        HardwareBuffer vertices, indices, packets, parameters;
        std::shared_ptr<HardwareBuffer> geometryUpload;
        VkRect2D scissor;
        uint32_t count;
        RasterPipelineVulkan::Root root;
    };

    std::shared_ptr<RasterPipelineVulkan> pipeline;
    ktm::uvec2 imageSize{};
    RasterPipeline<>::Pass pass;
    bool startsPass{};
    HardwareImage depthImage;
    std::vector<HardwareImage> renderTargets;
    std::vector<VkClearValue> clearValues;
    std::vector<IndirectGroup> groups;
    std::optional<RasterPipeline<>::DrawInfo> indexed;
    uint32_t drawCount{};
    std::vector<uint8_t> meshPushConstants;
    std::vector<uint8_t> uniformBytes;
    std::shared_ptr<BindingSnapshot> bindings;
    std::shared_ptr<UniformSnapshot> uniform;
    std::shared_ptr<RasterPipelineVulkan::FramebufferState> framebuffer;

    Draw(std::shared_ptr<RasterPipelineVulkan> backend, const HardwareImage& depth, std::optional<ktm::uvec2> extent,
         std::optional<RasterPipeline<>::Pass> pass, const HardwareImage* color = nullptr);
    Draw(std::shared_ptr<RasterPipelineVulkan> backend, const RasterPipeline<>::DrawInfo& info,
         std::span<const std::byte> push, std::span<const ComputePipeline<>::Binding> resources,
         std::span<const std::byte> uniforms, std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
         std::span<const ComputePipeline<>::ArgumentPointer> pointers);
    bool sameAttachments(const Draw& next) const;
    bool canMerge(const Draw& next) const;
    IndirectGroup* captureGroup(const HardwareBuffer& packets, uint32_t count,
                                std::optional<RasterPipeline<>::ScissorRect> scissor,
                                std::span<const EmbeddedShader::AutoBindEntry> entries = {});
    void appendIndirect(const HardwareBuffer& vertices, const HardwareBuffer& indices,
                        const HardwareBuffer& packets, uint32_t count, const HardwareBuffer& parameters,
                        std::optional<RasterPipeline<>::ScissorRect> scissor,
                        std::span<const EmbeddedShader::AutoBindEntry> entries);
    void prepareFramebuffer();
    Entry queueEntry(std::shared_ptr<Impl> owner) override { return RecordedCommand(*this, std::move(owner)); }
    ExecutorType getExecutorType() override { return ExecutorType::Graphics; }
    void resolveResourceUses(ResourceAccessList& result) override;
    void commitCommand(HardwareExecutorVulkan& executor) override;
};
