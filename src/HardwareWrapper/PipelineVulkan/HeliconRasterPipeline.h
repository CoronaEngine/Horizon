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
struct HeliconRasterPipelineVulkan
{
  public:
    using ConditionInfo = EmbeddedShader::ShaderCodeCompiler::ConditionInfo;
    HeliconRasterPipelineVulkan(EmbeddedShader::ShaderCodeModule vertexSpirV,
                         EmbeddedShader::ShaderCodeModule fragmentSpirV, HeliconRasterPipeline<>::State state, uint32_t viewCount);
    HeliconRasterPipelineVulkan(const EmbeddedShader::RasterPipelineObject& shaders, const ConditionInfo& vertexConditions,
                         const ConditionInfo& fragmentConditions, HeliconRasterPipeline<>::State state, uint32_t viewCount);
    ~HeliconRasterPipelineVulkan();

    std::shared_ptr<HeliconRasterPipelineVulkan> variant(const EmbeddedShader::RasterPipelineObject& shaders,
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
    static_assert(sizeof(HeliconRasterPipeline<>::IndirectPacket) == 32);
    static_assert(offsetof(HeliconRasterPipeline<>::IndirectPacket, geometryIndex) == sizeof(VkDrawIndirectCommand));
    static_assert(offsetof(HeliconRasterPipeline<>::IndirectPacket, firstInstance) == offsetof(VkDrawIndirectCommand, firstInstance));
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
        HeliconRasterPipeline<>::Pass pass;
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

    const HeliconRasterPipeline<>::State rasterState;
    std::vector<HardwareImage> renderTargets;

    EmbeddedShader::ShaderCodeModule vertexCode;
    EmbeddedShader::ShaderCodeModule fragShaderCode;
    VkPipelineStageFlags2 shaderStages{VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT};
    std::vector<uint8_t> pushConstants;

    // Per-pipeline UBO support
    std::unique_ptr<uint8_t[]> tempUBO;
    uint32_t uboSize{0};
    VkDescriptorSetLayout uboDescriptorSetLayout{VK_NULL_HANDLE};
    PipelineBindings bindings;
    UniformSnapshotPool uniformPool;

};
} // namespace horizon::detail

using horizon::detail::HeliconRasterPipelineVulkan;

struct HardwareExecutor::Command::Impl::PulledDraw final : HardwareExecutor::Command::Impl, CommandRecordVulkan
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
        HeliconRasterPipelineVulkan::Root root;
    };

    std::shared_ptr<HeliconRasterPipelineVulkan> pipeline;
    ktm::uvec2 imageSize{};
    HeliconRasterPipeline<>::Pass pass;
    bool startsPass{};
    HardwareImage depthImage;
    std::vector<HardwareImage> renderTargets;
    std::vector<VkClearValue> clearValues;
    std::vector<IndirectGroup> groups;
    uint32_t drawCount{};
    std::vector<uint8_t> pushConstants;
    std::vector<uint8_t> uniformBytes;
    std::shared_ptr<BindingSnapshot> bindings;
    std::shared_ptr<UniformSnapshot> uniform;
    std::shared_ptr<HeliconRasterPipelineVulkan::FramebufferState> framebuffer;

    PulledDraw(std::shared_ptr<HeliconRasterPipelineVulkan> backend, const HardwareImage& depth, std::optional<ktm::uvec2> extent,
         std::optional<HeliconRasterPipeline<>::Pass> pass, const HardwareImage* color = nullptr);
    bool sameAttachments(const PulledDraw& next) const;
    bool canMerge(const PulledDraw& next) const;
    IndirectGroup* captureGroup(const HardwareBuffer& packets, uint32_t count,
                                std::optional<HeliconRasterPipeline<>::ScissorRect> scissor,
                                std::span<const EmbeddedShader::AutoBindEntry> entries = {});
    void appendIndirect(const HardwareBuffer& vertices, const HardwareBuffer& indices,
                        const HardwareBuffer& packets, uint32_t count, const HardwareBuffer& parameters,
                        std::optional<HeliconRasterPipeline<>::ScissorRect> scissor,
                        std::span<const EmbeddedShader::AutoBindEntry> entries);
    void prepareFramebuffer();
    Entry queueEntry(std::shared_ptr<Impl> owner) override { return RecordedCommand(*this, std::move(owner)); }
    ExecutorType getExecutorType() override { return ExecutorType::Graphics; }
    void resolveResourceUses(ResourceAccessList& result) override;
    void commitCommand(HardwareExecutorVulkan& executor) override;
};
