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

class AstToSlangSource : public AstToCppSource {
public:
    // How the vertex stage obtains its inputs.
    //   Attributes -- inputs arrive as vertex attributes (POSITION0, TEXCOORDn).
    //   Pulled     -- inputs are read through the indirect-draw root push
    //                 constants, which is what the Horizon raster pipeline
    //                 requires: it issues vkCmdDrawIndirect with no vertex
    //                 input bindings and hands the shader the draw packet,
    //                 geometry table and vertex addresses.
    enum class RasterVertexInput {
        Attributes,
        Pulled,
    };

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
    RasterVertexInput vertex_input_{RasterVertexInput::Attributes};
    const vector<Variable> *raster_pipeline_uniforms_{nullptr};
    [[nodiscard]] bool native_pipeline() const noexcept {
        return context_.execution_mode == ShaderExecutionMode::RayTracingPipeline;
    }
    // True while emitting a vertex stage that pulls its own vertex data.
    [[nodiscard]] bool pulls_vertices() const noexcept {
        return is_pipeline_vertex() && vertex_input_ == RasterVertexInput::Pulled;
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
        bool obfuscation, bool supports_warp32,
        RasterVertexInput vertex_input = RasterVertexInput::Attributes) noexcept;
};

}// namespace ocarina
