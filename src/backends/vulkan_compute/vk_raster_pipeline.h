//
// Vulkan raster pipeline: graphics pipeline, render pass, framebuffer and the
// recording of one indexed draw into a colour (plus optional depth) target.
//

#pragma once

#include "rhi/raster_pipeline.h"
#include "vk_shader_program.h"
#include "util.h"
#include <vulkan/vulkan.h>

#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace ocarina {

class VulkanComputeDevice;
class SlangPrunedStage;

class VkRasterPipeline final : public RasterPipeline::Impl {
public:
    VkRasterPipeline(VulkanComputeDevice *device, const Function &vertex, const Function &fragment,
                     const RasterPipelineDesc &desc, const string &description);
    // Create a variant from already linked vertex/fragment SPIR-V.
    VkRasterPipeline(VulkanComputeDevice *device, const VkShaderProgram &program,
                     const Function &vertex, const Function &fragment,
                     const RasterPipelineDesc &desc, const string &description);
    ~VkRasterPipeline() noexcept override;

    void launch(handle_ty stream, RasterDrawCommand *cmd) noexcept override;

    [[nodiscard]] const string &description() const noexcept { return description_; }

private:
    // One render pass, framebuffer and graphics pipeline per attachment set.
    struct Target {
        VkFormat color_format{VK_FORMAT_UNDEFINED};
        VkFormat depth_format{VK_FORMAT_UNDEFINED};
        VkImageView color_view{VK_NULL_HANDLE};
        VkImageView depth_view{VK_NULL_HANDLE};
        // Two passes share the framebuffer: one clears, one loads.
        VkRenderPass render_pass_clear{VK_NULL_HANDLE};
        VkRenderPass render_pass_load{VK_NULL_HANDLE};
        VkFramebuffer framebuffer{VK_NULL_HANDLE};
        VkPipelineLayout layout{VK_NULL_HANDLE};
        VkPipeline pipeline{VK_NULL_HANDLE};
    };

    VulkanComputeDevice *device_{};
    RasterPipelineDesc desc_{};
    string description_;
    VkShaderModule vertex_module_{VK_NULL_HANDLE};
    VkShaderModule fragment_module_{VK_NULL_HANDLE};
    // Value uniforms shared by both stages: range of the push constant block.
    UniformLayout uniform_layout_;
    // Set 1: captured resource descriptors (uniform buffer, dynamic offset).
    VkDescriptorSetLayout resource_layout_{VK_NULL_HANDLE};
    VkDescriptorPool resource_pool_{VK_NULL_HANDLE};
    VkDescriptorSet resource_set_{VK_NULL_HANDLE};
    VkBufferAllocation resource_buffer_{};
    ocarina::vector<uint8_t> uploaded_resources_;
    std::map<std::pair<handle_ty, handle_ty>, Target> targets_;

    [[nodiscard]] Target &target_for(handle_ty color, handle_ty depth) noexcept;
    void release(Target &target) noexcept;
};

// A raster pipeline with host-condition `$if` branches in one or both stages.
// The selected branch modules are linked into a VkRasterPipeline variant per
// condition combination (cached) when a draw is recorded.
class VkPrunedRasterPipeline final : public RasterPipeline::Impl {
private:
    VulkanComputeDevice *device_{};
    const Function *vertex_{};
    const Function *fragment_{};
    RasterPipelineDesc desc_{};
    string description_;
    std::shared_ptr<SlangPrunedStage> vertex_stage_;
    std::shared_ptr<SlangPrunedStage> fragment_stage_;
    mutable std::mutex mutex_;
    mutable std::unordered_map<string, handle_ty> variants_;

public:
    VkPrunedRasterPipeline(VulkanComputeDevice *device, const Function &vertex, const Function &fragment,
                           const RasterPipelineDesc &desc, const string &description) noexcept;
    ~VkPrunedRasterPipeline() noexcept override;
    void launch(handle_ty stream, RasterDrawCommand *cmd) noexcept override { (void)stream; (void)cmd; }
    [[nodiscard]] handle_ty entry_handle() const noexcept override;
};

}// namespace ocarina
