#pragma once

#include "ast/function.h"
#include "ast/shader_library.h"
#include "shader_program.h"
#include <array>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace slang { struct IGlobalSession; struct ISession; }

namespace ocarina {

struct FunctionRequirements;

using ShaderLibraries = vector<std::shared_ptr<const ShaderLibrary>>;

// Resolved once from the public hardware capabilities. Compilation and cache
// lookup never need a graphics context, a queue, or a native device handle.
struct SlangCompilerConfig {
    fs::path builtin_directory;
    fs::path cache_directory;
    bool supports_warp32{};
    bool supports_native_float32_fma{};
    bool has_ray_query{};
    bool has_ray_tracing_pipeline{};
    bool preserve_float32{};
    bool preserve_float16{};
    uint32_t rte_widths{}; // Bits 0, 1 and 2 select 16-, 32- and 64-bit floats.
    bool independent_float32_rounding{};
    bool code_obfuscation{};
    bool operator==(const SlangCompilerConfig &) const = default;
};

struct ShaderCompilationContext {
    ShaderCompileOptions options{};
    ShaderExecutionMode execution_mode{ShaderExecutionMode::Compute};
    string description;
    uint32_t argument_uniform_bytes{};
};

// One stage of a branch-pruned shader: the shared type header module, the core
// module, and for each host-value `$if` a true and a false branch module
// compiled once. link() selects one module per branch, links the combination in
// the stage's Slang session and returns its SPIR-V; combinations are cached in
// memory and on disk.
class OC_GENERATOR_API SlangPrunedStage {
public:
    struct State;
    explicit SlangPrunedStage(std::shared_ptr<State> state) noexcept;
    ~SlangPrunedStage() noexcept;
    SlangPrunedStage(const SlangPrunedStage &) = delete;
    SlangPrunedStage &operator=(const SlangPrunedStage &) = delete;

    [[nodiscard]] ShaderProgram link(const vector<bool> &conditions) const noexcept;
    // Link distinct condition combinations. Module/composite linking stays on
    // the caller thread; the expensive per-variant getEntryPointCode work runs
    // on up to \p workers threads (0 selects the hardware concurrency).
    [[nodiscard]] vector<ShaderProgram> link_many(const vector<vector<bool>> &conditions,
                                                  uint32_t workers = 0) const;
    // Evaluate host conditions on the calling thread.
    [[nodiscard]] vector<bool> evaluate_conditions() const;
    [[nodiscard]] const vector<std::function<bool()>> &conditions() const noexcept;

private:
    std::shared_ptr<State> state_;
};

// Synchronous cache misses on this thread may share modules until scope exit.
// Imported libraries and stages that need deferred linking own private sessions.
class OC_GENERATOR_API ShaderCompilationBatch {
    friend class SlangShaderCompiler;
    ShaderCompilationBatch *previous_;
    std::shared_ptr<std::mutex> mutex_;
    slang::IGlobalSession *global_{};
    std::array<slang::ISession *, 4> sessions_{};

public:
    ShaderCompilationBatch() noexcept;
    ~ShaderCompilationBatch() noexcept;
    ShaderCompilationBatch(const ShaderCompilationBatch &) = delete;
    ShaderCompilationBatch &operator=(const ShaderCompilationBatch &) = delete;
};

class OC_GENERATOR_API SlangShaderCompiler {
private:
    const SlangCompilerConfig config_;
    // Shared with compiled pruned stages so runtime variant linking and new
    // compilations serialize access to the Slang global session.
    mutable std::shared_ptr<std::mutex> compile_mutex_{std::make_shared<std::mutex>()};
    mutable slang::IGlobalSession *global_session_{};
    mutable slang::IGlobalSession *library_global_session_{};
    // Protected by compile_mutex_. No captured resources or native handles.
    mutable unordered_map<uint64_t, string> compute_files_;
    // Serialized checked-module IR for branch-pruned stages. The cache key is
    // derived from module content, compiler configuration and module imports;
    // entries are loaded into each new stage session through Slang's IR API.
    mutable std::unordered_map<uint64_t, vector<std::byte>> module_ir_blobs_;
    mutable std::deque<uint64_t> module_ir_order_;
    mutable size_t module_ir_bytes_{};

    [[nodiscard]] bool load_module_ir(uint64_t key, vector<std::byte> &blob) const;
    void remember_module_ir(uint64_t key, const vector<std::byte> &blob) const;
    void store_module_ir(uint64_t key, const vector<std::byte> &blob) const;
    void drop_module_ir(uint64_t key) const;

    slang::IGlobalSession *global_for(const ShaderLibraries &libraries) const noexcept;
    slang::ISession *acquire_session(ShaderExecutionMode mode, const ShaderLibraries &libraries) const noexcept;
    slang::ISession *create_session(ShaderExecutionMode mode, const ShaderLibraries &libraries) const noexcept;
    [[nodiscard]] std::shared_ptr<SlangPrunedStage> compile_pruned_impl(
        const Function &vertex, const Function &fragment, bool raster, bool vertex_stage,
        uint3 workgroup_size, const ShaderCompilationContext &context) const noexcept;

public:
    explicit SlangShaderCompiler(SlangCompilerConfig config) noexcept;
    SlangShaderCompiler(const SlangShaderCompiler &) = delete;
    SlangShaderCompiler &operator=(const SlangShaderCompiler &) = delete;
    ~SlangShaderCompiler() noexcept;

    [[nodiscard]] ShaderProgram compile_program(const Function &function, uint3 workgroup_size,
                                                  const ShaderCompilationContext &context,
                                                  const FunctionRequirements *requirements = nullptr) const noexcept;

    // Compile the vertex/fragment pair the Ocarina raster code generator emits.
    // The returned program holds one module per stage in that order.
    [[nodiscard]] ShaderProgram compile_raster_program(const Function &vertex, const Function &fragment,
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
