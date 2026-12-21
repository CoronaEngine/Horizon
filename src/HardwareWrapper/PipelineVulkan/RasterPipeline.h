#pragma once

#include <memory>
#include <utility>
#include <vector>

#include "Horizon.h"
#include "HardwareWrapper/HardwareVulkan/DeviceManager.h"
#include "HardwareWrapper/HardwareVulkan/HardwareExecutorVulkan.h"
#include "HardwareWrapper/HardwareVulkan/ResourceManager.h"
#include "PipelineSnapshot.h"

namespace horizon::detail {
struct RasterPipelineVulkan
{
  public:
    RasterPipelineVulkan(RasterPipeline<>::RuntimeShader shader, RasterPipeline<>::State state);
    ~RasterPipelineVulkan();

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
    void createRenderPass(GraphicsState& state);
    void createGraphicsPipeline(GraphicsState& state);

    std::vector<std::shared_ptr<GraphicsState>> graphicsStates;
    std::shared_ptr<FramebufferState> lastFramebuffer;

    const RasterPipeline<>::State rasterState;
    RasterPipeline<>::RuntimeShader runtime;
    VkPipelineStageFlags2 shaderStages{VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT};

    // Per-pipeline UBO support
    VkDescriptorSetLayout uboDescriptorSetLayout{VK_NULL_HANDLE};
    UniformSnapshotPool uniformPool;
};
} // namespace horizon::detail

using horizon::detail::RasterPipelineVulkan;

struct HardwareExecutor::Command::Impl::Draw final : HardwareExecutor::Command::Impl, CommandRecordVulkan
{
    std::shared_ptr<RasterPipelineVulkan> pipeline;
    ktm::uvec2 imageSize{};
    RasterPipeline<>::Pass pass;
    HardwareImage depthImage;
    std::vector<HardwareImage> renderTargets;
    std::vector<VkClearValue> clearValues;
    RasterPipeline<>::DrawInfo draw;
    enum class Mode { Indexed, Indirect, IndexedIndirect };
    Mode mode;
    HardwareBuffer commands;
    VkDeviceSize commandOffset{};
    uint32_t commandCount{}, commandStride{};
    std::vector<uint8_t> pushConstants;
    std::vector<uint8_t> uniformBytes;
    std::shared_ptr<BindingSnapshot> bindings;
    std::shared_ptr<UniformSnapshot> uniform;
    std::shared_ptr<RasterPipelineVulkan::FramebufferState> framebuffer;

    Draw(std::shared_ptr<RasterPipelineVulkan> backend, const RasterPipeline<>::DrawInfo& info,
         std::span<const std::byte> push, std::span<const ComputePipeline<>::Binding> resources,
         std::span<const std::byte> uniforms, std::span<const std::byte> arguments, uint32_t argumentAddressOffset,
         std::span<const ComputePipeline<>::ArgumentPointer> pointers,
         Mode mode = Mode::Indexed, const RasterPipeline<>::IndirectDrawInfo* indirect = nullptr);
    void prepareFramebuffer();
    Entry queueEntry(std::shared_ptr<Impl> owner) override { return RecordedCommand(*this, std::move(owner)); }
    ExecutorType getExecutorType() override { return ExecutorType::Graphics; }
    void resolveResourceUses(ResourceAccessList& result) override;
    void commitCommand(HardwareExecutorVulkan& executor) override;
};
