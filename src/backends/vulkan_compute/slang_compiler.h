#pragma once

#include "ast/function.h"
#include "vk_shader_program.h"
#include <array>
#include <functional>
#include <memory>
#include <mutex>

namespace slang { struct IGlobalSession; struct ISession; }

namespace ocarina {

class VulkanComputeDevice;

struct ShaderCompilationContext {
    ShaderCompileOptions options{};
    ShaderExecutionMode execution_mode{ShaderExecutionMode::Compute};
    string description;
};

// One stage of a branch-pruned shader: the shared type header module, the core
// module, and for each host-value `$if` a true and a false branch module
// compiled once. link() selects one module per branch, links the combination in
// the stage's Slang session and returns its SPIR-V; combinations are cached in
// memory and on disk.
class SlangPrunedStage {
public:
    struct State;
    explicit SlangPrunedStage(std::shared_ptr<State> state) noexcept;
    ~SlangPrunedStage() noexcept;
    SlangPrunedStage(const SlangPrunedStage &) = delete;
    SlangPrunedStage &operator=(const SlangPrunedStage &) = delete;

    [[nodiscard]] VkShaderProgram link(const vector<bool> &conditions) const noexcept;
    [[nodiscard]] const vector<std::function<bool()>> &conditions() const noexcept;

private:
    std::shared_ptr<State> state_;
};

class SlangShaderCompiler {
private:
    VulkanComputeDevice *device_;
    // Shared with compiled pruned stages so runtime variant linking and new
    // compilations serialize access to the Slang global session.
    mutable std::shared_ptr<std::mutex> compile_mutex_{std::make_shared<std::mutex>()};
    mutable slang::IGlobalSession *global_session_{};
    mutable std::array<slang::ISession *, 3> sessions_{};

    mutable bool preserve_float32_{};
    mutable bool preserve_float16_{};
    mutable uint32_t rte_widths_{};
    mutable uint32_t rounding_independence_{};

    slang::ISession *session_for(ShaderExecutionMode mode) const noexcept;
    slang::ISession *create_session(ShaderExecutionMode mode, const Function *first = nullptr,
                                    const Function *second = nullptr) const noexcept;
    [[nodiscard]] std::shared_ptr<SlangPrunedStage> compile_pruned_impl(
        const Function &vertex, const Function &fragment, bool raster, bool vertex_stage,
        uint3 workgroup_size, const ShaderCompilationContext &context) const noexcept;

public:
    explicit SlangShaderCompiler(VulkanComputeDevice *device) noexcept;
    ~SlangShaderCompiler() noexcept;

    [[nodiscard]] VkShaderProgram compile_program(const Function &function, uint3 workgroup_size,
                                                  const ShaderCompilationContext &context) const noexcept;

    // Compile the vertex/fragment pair the Ocarina raster code generator emits.
    // The returned program holds one module per stage in that order.
    [[nodiscard]] VkShaderProgram compile_raster_program(const Function &vertex, const Function &fragment,
                                                         const ShaderCompilationContext &context) const noexcept;

    // Branch pruning: compile the shared header/core and all branch modules once
    // and return a stage that can link a condition combination on demand.
    [[nodiscard]] std::shared_ptr<SlangPrunedStage> compile_pruned_stage(
        const Function &function, uint3 workgroup_size, const ShaderCompilationContext &context) const noexcept;
    [[nodiscard]] std::shared_ptr<SlangPrunedStage> compile_pruned_raster_stage(
        const Function &vertex, const Function &fragment, bool vertex_stage,
        const ShaderCompilationContext &context) const noexcept;
};

}// namespace ocarina
