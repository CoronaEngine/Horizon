//
// specifics with Slang/Vulkan equivalents. Unlike DSL it also overrides the
// C++-only constructs AstToCppSource emits (struct alignas, `T v{}` locals,
// references, static_cast, oc_-prefixed literals, matrix `*`).
//

#pragma once

#include "generator/ast_to_cpp_source.h"
#include "slang_compiler.h"

namespace ocarina {

struct EmittedSlangSource {
    string source;
    string function_name;
    bool requires_half_rte;
};

struct EmittedSlangPipeline {
    EmittedSlangSource vertex;
    EmittedSlangSource fragment;
};

// Branch pruning output: every branch body is its own Slang module ("branch_N"
// with a true and a false variant) that imports the shared "type_header"
// module. The core module imports the header and calls the branch functions
// (declared extern); at runtime one variant per branch is selected and linked.
struct EmittedSlangPrunedBranch {
    string true_source;
    string false_source;
    std::function<bool()> condition_detector;
};

struct EmittedSlangPrunedStage {
    string header_source;
    string core_source;
    vector<EmittedSlangPrunedBranch> branches;
    string function_name;
    bool requires_half_rte{false};
};

struct EmittedSlangPrunedPipeline {
    EmittedSlangPrunedStage vertex;
    EmittedSlangPrunedStage fragment;
};

class AstToSlangSource : public AstToCppSource {
private:
    // Entry ABI the emitter uses for the function it is currently generating.
    // The AST carries no stage: generate() emits one entry, and
    // generate_raster_pipeline() chooses a side for each of its two functions.
    enum class EntryKind {
        COMPUTE,
        RASTER_SINGLE,
        RASTER_VERTEX,
        RASTER_FRAGMENT,
    };

    const ShaderCompilationContext &context_;
    unordered_set<const Function *> reachable_functions_;
    EntryKind entry_kind_{EntryKind::COMPUTE};
    const Function *entry_function_{nullptr};
    // Branch pruning (split Slang modules) emission state.
    struct PrunedBranch {
        string signature;
        string arguments;
        string true_module;
        string false_module;
        std::function<bool()> detector;
        bool returns{false};
    };
    bool pruned_{false};
    bool pruned_emitting_branch_{false};
    bool pruned_branch_returns_{false};
    Scratch pruned_header_types_;
    Scratch pruned_header_helpers_;
    Scratch pruned_header_prologue_;
    Scratch pruned_header_functions_;
    Scratch pruned_core_;
    vector<PrunedBranch> pruned_branches_;
    vector<vector<size_t>> pruned_module_refs_;
    vector<size_t> pruned_header_refs_;
    vector<size_t> pruned_core_refs_;
    void _emit_pruned_stage(const Function &function) noexcept;
    void _emit_pruned_callable(const Function *function) noexcept;
    void _emit_pruned_entry(const Function &function) noexcept;
    void _flush_pruned_helpers() noexcept;
    void _emit_pruned_if(const IfStmt *stmt) noexcept;
    [[nodiscard]] string _pruned_externs(const vector<size_t> &refs) const noexcept;
    [[nodiscard]] EmittedSlangPrunedStage _pruned_result(const Function &function,
                                                         uint64_t stage_hash) noexcept;
    const vector<Variable> *raster_pipeline_uniforms_{nullptr};
    // Captured textures/buffers of both stages, appended to the same block.
    const vector<Variable> *raster_pipeline_resources_{nullptr};
    [[nodiscard]] bool native_pipeline() const noexcept {
        return context_.execution_mode == ShaderExecutionMode::RayTracingPipeline;
    }
    // True only while emitting the entry point that owns the raster ABI.
    [[nodiscard]] bool is_raster_entry(const Function &f) const noexcept {
        return entry_kind_ != EntryKind::COMPUTE && &f == entry_function_;
    }
    [[nodiscard]] bool is_pipeline_vertex() const noexcept {
        return entry_kind_ == EntryKind::RASTER_VERTEX;
    }
    [[nodiscard]] bool is_pipeline_fragment() const noexcept {
        return entry_kind_ == EntryKind::RASTER_FRAGMENT;
    }
protected:
    // Set once an emitted function uses THREAD_ID; the oc_thread_id helper is
    // only emitted then, with the compiled workgroup dimensions.
    bool uses_thread_id_{false};
    bool requires_half_rte_{false};
    bool supports_warp32_{true};
    bool inline_parameters_{false};
    uint32_t uniform_parameter_bytes_{};
    Scratch storage_functions_;
    set<const Type *> storage_types_;
    set<string> value_helpers_;
    // In a storage-reference callable variant, these argument variables hold
    // physical addresses. Each access uses the host ABI instead of copy-in/out.
    set<uint> storage_reference_arguments_;
    // Kernel aggregates proven to be immutable leaf-only reads. Offsets use
    // the unchanged host argument ABI; captured resources remain eager.
    const Function *lazy_parameter_function_{};
    map<uint, size_t> lazy_parameter_offsets_;
    [[nodiscard]] bool _lazy_parameter_offset(const Expression *expr, size_t &offset) noexcept;
    void _emit_converted_value(const Type *target, const Expression *value) noexcept;
    void _emit_custom_call(const CallExpr *expr) noexcept;
    void _emit_matrix_constructor(const CallExpr *expr) noexcept;
    void _emit_default_value(const Type *type) noexcept;
    void _emit_array_operation(const Type *result, const list<const Expression *> &arguments,
                               string_view operation, bool infix = false, bool prefix = false) noexcept;
    void _emit_function_body(const Function &f) noexcept;
    // Raster entry-point interface: UBO, input struct and output struct.
    void _emit_raster_interfaces(const Function &f) noexcept;
    // Two-stage raster interface: shared UBO, VS input/clip output, or FS
    // varying input/target output.
    void _emit_raster_pipeline_interfaces(const Function &f) noexcept;
    // Local aliases for input/uniform structs and the output aggregate.
    void _emit_raster_locals(const Function &f) noexcept;
    void _emit_storage_functions(const Type *type) noexcept;
    void _emit_storage_fields(const Type *type, size_t offset, const string &value, bool load,
                              size_t root_alignment = 1u) noexcept;
    void _emit_buffer_address(const SubscriptExpr *expr) noexcept;
    [[nodiscard]] bool _is_storage_reference(const Expression *expr) const noexcept;
    void _emit_storage_address(const Expression *expr) noexcept;
    void _emit_storage_load(const Expression *expr) noexcept;

    // Emit the push-constant block, argument-blob accessors and workgroup
    // statics for one kernel. Called once per kernel from _emit_function().
    void _emit_kernel_params(const Function &f) noexcept;
    // Uniform block of a compute/raytracing entry: the Vars the kernel captured
    // from outside are bound as values at set 2, mirroring raster's push-constant
    // block. Resources still travel with the argument blob.
    void _emit_uniform_block(const Function &f) noexcept;
    // Declare eager arguments; defer proven read-only aggregate leaf accesses.
    void _emit_kernel_argument_loads(const Function &f) noexcept;
    void _emit_parameter_load(const Type *type, size_t offset) noexcept;

    // ── AstToCppSource virtual overrides ──────────────────────────────────
    using AstToCppSource::visit;
    void visit(const UnaryExpr *expr) noexcept override;
    void visit(const BinaryExpr *expr) noexcept override;
    void visit(const SubscriptExpr *expr) noexcept override;
    void visit(const MemberExpr *expr) noexcept override;
    void visit(const RefExpr *expr) noexcept override;
    void visit(const AssignStmt *stmt) noexcept override;
    void visit(const IfStmt *stmt) noexcept override;
    void visit(const LoopStmt *stmt) noexcept override;
    void visit(const ReturnStmt *stmt) noexcept override;
    void visit(const CallExpr *expr) noexcept override;
    void visit(const CastExpr *expr) noexcept override;
    void visit(const LiteralExpr *expr) noexcept override;
    void visit(const Type *type) noexcept override;
    void _emit_raytracing_param(const Function &f) noexcept override;
    void _emit_function(const Function &f) noexcept override;
    void _emit_type_name(const Type *type) noexcept override;
    void _emit_arguments(const Function &f) noexcept override;
    void _emit_builtin_var(Variable v) noexcept override;
    void _emit_struct_name(const Type *type) noexcept override;
    void _emit_builtin_vars_define(const Function &f) noexcept override;
    void _emit_variable_define(const Variable &v) noexcept override;
    void _emit_local_var_define(const ScopeStmt *scope) noexcept override;
    void _emit_statements(span<const Statement *const> statements) noexcept override;

private:
    AstToSlangSource(const ShaderCompilationContext &context, bool obfuscation, bool supports_warp32)
        : AstToCppSource(obfuscation), context_(context), supports_warp32_(supports_warp32) {}
    void emit(const Function &function) noexcept override;

public:
    [[nodiscard]] static EmittedSlangSource generate(const Function &function, const ShaderCompilationContext &context,
                                                     bool obfuscation, bool supports_warp32) noexcept;
    // Emit a matching vertex/fragment pair. Both shaders share one uniform
    // block containing the union of the uniforms used by either stage.
    [[nodiscard]] static EmittedSlangPipeline generate_raster_pipeline(
        const Function &vertex, const Function &fragment, const ShaderCompilationContext &context,
        bool obfuscation, bool supports_warp32) noexcept;
    // True when the function (or any reachable callable) contains a host-value
    // `$if`, i.e. an IfStmt with a runtime condition detector.
    [[nodiscard]] static bool has_host_branches(const Function &function) noexcept;
    // Split-module emission for branch pruning (compute/raytracing-query entry).
    [[nodiscard]] static EmittedSlangPrunedStage generate_pruned(
        const Function &function, const ShaderCompilationContext &context,
        bool obfuscation, bool supports_warp32) noexcept;
    // Split-module emission for one stage of a vertex/fragment raster pair.
    [[nodiscard]] static EmittedSlangPrunedPipeline generate_raster_pruned(
        const Function &vertex, const Function &fragment, const ShaderCompilationContext &context,
        bool obfuscation, bool supports_warp32) noexcept;
};

}// namespace ocarina
