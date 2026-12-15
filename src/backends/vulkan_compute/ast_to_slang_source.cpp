//
//

#include "ast_to_slang_source.h"
#include "generator/uniforms.h"
#include "ast/expression.h"
#include "ast/function_requirements.h"
#include "core/util/util.h"
#include "core/type_system/precision_policy.h"
#include "core/type_system/type_desc.h"
#include "vk_compute_device.h"
#include "vk_shader_parameters.h"
#include "trace_requirements.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <set>

namespace ocarina {

namespace {

[[nodiscard]] bool contains_call(const Expression *expr) noexcept {
    switch (expr->tag()) {
        case Expression::Tag::CALL: return true;
        case Expression::Tag::UNARY:
            return contains_call(static_cast<const UnaryExpr *>(expr)->operand());
        case Expression::Tag::BINARY: {
            const auto *binary = static_cast<const BinaryExpr *>(expr);
            return contains_call(binary->lhs()) || contains_call(binary->rhs());
        }
        case Expression::Tag::MEMBER:
            return contains_call(static_cast<const MemberExpr *>(expr)->parent());
        case Expression::Tag::SUBSCRIPT: {
            const auto *subscript = static_cast<const SubscriptExpr *>(expr);
            bool result = contains_call(subscript->range());
            subscript->for_each_index([&](const Expression *index) { result |= contains_call(index); });
            return result;
        }
        case Expression::Tag::CAST:
            return contains_call(static_cast<const CastExpr *>(expr)->expression());
        case Expression::Tag::CONDITIONAL: {
            const auto *conditional = static_cast<const ConditionalExpr *>(expr);
            return contains_call(conditional->pred()) || contains_call(conditional->true_()) ||
                   contains_call(conditional->false_());
        }
        default: return false;
    }
}


bool requires_storage_helper(const Type *type) noexcept {
    return type->is_structure() || type->is_array() || type->is_matrix() ||
           type->tag() == Type::Tag::BOOL ||
           (type->is_vector() && type->element()->tag() == Type::Tag::BOOL);
}

[[nodiscard]] size_t storage_vector_alignment(const Type *type) noexcept {
    if (!type->is_vector() || (type->dimension() != 2u && type->dimension() != 4u)) return 0u;
    const auto tag = type->element()->tag();
    if (tag != Type::Tag::FLOAT && tag != Type::Tag::INT && tag != Type::Tag::UINT) return 0u;
    return type->dimension() * sizeof(uint32_t);
}

[[nodiscard]] size_t storage_vector_root_alignment(const Type *type, size_t offset) noexcept {
    const size_t alignment = storage_vector_alignment(type);
    if (alignment != 0u) return offset % alignment == 0u ? alignment : 0u;
    if (!type->is_structure()) return 0u;
    size_t member_offset = 0u;
    size_t root_alignment = 0u;
    for (const Type *member : type->members()) {
        member_offset = mem_offset(member_offset, member->alignment());
        root_alignment = std::max(root_alignment, storage_vector_root_alignment(member, offset + member_offset));
        member_offset += member->size();
    }
    return root_alignment;
}

[[nodiscard]] string_view precision_policy_name(PrecisionPolicy policy) noexcept {
    switch (policy) {
        case PrecisionPolicy::force_f16: return "force_f16";
        case PrecisionPolicy::force_f32: return "force_f32";
    }
    return "unknown";
}

struct SlangScalarName {
    string_view ocarina;
    string_view slang;
};

// Scalar prefixes of ocarina type names ("half3", "uchar2", "float4x4", ...).
// No entry is a prefix of another, so lookup order does not matter.
constexpr std::array<SlangScalarName, 12> slang_scalar_names{{
    {"bool", "bool"},
    {"float", "float"},
    {"real", "float"},
    {"half", "float16_t"},
    {"int", "int"},
    {"uint", "uint"},
    {"uchar", "uint8_t"},
    {"char", "int8_t"},
    {"ushort", "uint16_t"},
    {"short", "int16_t"},
    {"ulong", "uint64_t"},
    {"long", "int64_t"},
}};

// Map an ocarina scalar/vector/matrix type name to its Slang spelling.
// Matrices store host columns as Slang rows; swap dimensions for every scalar
// type, including float. Scalar/vector shorthand is only used where available.
[[nodiscard]] string slang_type_name(string_view name) noexcept {
    for (const auto &entry : slang_scalar_names) {
        if (!name.starts_with(entry.ocarina)) continue;
        string_view shape = name.substr(entry.ocarina.size());
        if (shape.empty()) return string(entry.slang);
        auto x = shape.find('x');
        if (x != string_view::npos) {
            return ocarina::format("matrix<{}, {}, {}>", entry.slang,
                                   shape.substr(x + 1), shape.substr(0, x));
        }
        if (entry.slang == "bool" || entry.slang == "int" ||
            entry.slang == "uint" || entry.slang == "float") {
            return string(entry.slang) + string(shape);
        }
        return ocarina::format("vector<{}, {}>", entry.slang, shape);
    }
    return string(name);
}

[[nodiscard]] bool is_half_value(const Type *type) noexcept {
    if (type == nullptr) return false;
    while (type->is_vector() || type->is_matrix()) type = type->element();
    return type->tag() == Type::Tag::HALF;
}

[[nodiscard]] bool is_floating_value(const Type *type) noexcept {
    while (type->is_vector() || type->is_matrix() || type->is_array()) type = type->element();
    return type->tag() == Type::Tag::FLOAT || type->tag() == Type::Tag::REAL || type->tag() == Type::Tag::HALF;
}

[[nodiscard]] bool is_integer_value(const Type *type) noexcept {
    while (type->is_vector()) type = type->element();
    return type->tag() == Type::Tag::INT || type->tag() == Type::Tag::UINT || type->tag() == Type::Tag::ULONG;
}

// Encode binary16 through integer bits: a final native float-to-half cast may
// flush half subnormals even when the preceding float value was rounded.
[[nodiscard]] string half_conversion_prefix(const Type *type) noexcept {
    string source = "float";
    if (type->is_vector()) source = ocarina::format("float{}", type->dimension());
    if (type->is_matrix())
        source = ocarina::format("matrix<float, {}, {}>", type->dimension(), type->element()->dimension());
    return ocarina::format("oc_float2half(({}(", source);
}

[[nodiscard]] bool is_half_constructor(CallOp op) noexcept {
    return (op >= CallOp::MAKE_REAL2 && op <= CallOp::MAKE_HALF4) ||
           (op >= CallOp::MAKE_FLOAT2X2 && op <= CallOp::MAKE_HALF4X4);
}

[[nodiscard]] bool needs_half_assignment_rounding(const Type *target, const Expression *value) noexcept {
    if (!is_half_value(target)) return false;
    if (!is_half_value(value->type())) return true;
    switch (value->tag()) {
        // These values already have binary16 precision. In particular, do not
        // canonicalize NaN payloads during bit casts, storage loads, or copies.
        case Expression::Tag::REF:
        case Expression::Tag::MEMBER:
        case Expression::Tag::SUBSCRIPT:
        case Expression::Tag::LITERAL:
        case Expression::Tag::CONSTANT:
        case Expression::Tag::CAST: return false;
        case Expression::Tag::CALL: {
            const auto op = static_cast<const CallExpr *>(value)->call_op();
            return !(is_half_constructor(op) || op == CallOp::FLOAT2HALF ||
                     op == CallOp::FMA || op == CallOp::INVERSE ||
                     op == CallOp::CUSTOM || op == CallOp::SELECT ||
                     op == CallOp::BYTE_BUFFER_READ ||
                     op == CallOp::BINDLESS_ARRAY_BUFFER_READ || op == CallOp::BINDLESS_ARRAY_BYTE_BUFFER_READ);
        }
        default: return true;
    }
}

// Host packs bool/8-bit/16-bit kernel arguments at byte granularity, which a
// typed physical-storage pointer cannot address portably (Slang bool is 4 bytes,
// 8/16-bit storage is optional). Such scalars are extracted from the enclosing
// 32-bit word instead. Returns an empty string for every other type.
[[nodiscard]] string narrow_scalar_load(const Type *type, size_t offset) noexcept {
    size_t width = 0;
    switch (type->tag()) {
        case Type::Tag::BOOL:
        case Type::Tag::UCHAR:
        case Type::Tag::CHAR: width = 8; break;
        case Type::Tag::USHORT:
        case Type::Tag::SHORT:
        case Type::Tag::HALF: width = 16; break;
        default: return {};
    }
    string bits = ocarina::format("oc_param_bits({}u, {}u)", offset / 4 * 4, offset % 4 * 8);
    uint mask = width == 8 ? 0xffu : 0xffffu;
    switch (type->tag()) {
        case Type::Tag::BOOL:
            return ocarina::format("(({} & 0x{:x}u) != 0u)", bits, mask);
        case Type::Tag::UCHAR:
            return ocarina::format("uint8_t({} & 0x{:x}u)", bits, mask);
        case Type::Tag::USHORT:
            return ocarina::format("uint16_t({} & 0x{:x}u)", bits, mask);
        case Type::Tag::CHAR:
            return ocarina::format("int8_t((int({}) << {}) >> {})", bits, 32 - width, 32 - width);
        case Type::Tag::SHORT:
            return ocarina::format("int16_t((int({}) << {}) >> {})", bits, 32 - width, 32 - width);
        case Type::Tag::HALF:
            return ocarina::format("bit_cast<float16_t>(uint16_t({} & 0x{:x}u))", bits, mask);
        default: return {};
    }
}

// ── Branch pruning AST helpers ───────────────────────────────────────────────

template<typename Fn>
void walk_expression_refs(const Expression *expr, Fn &&on_variable) noexcept {
    if (expr == nullptr) return;
    switch (expr->tag()) {
        case Expression::Tag::UNARY:
            walk_expression_refs(static_cast<const UnaryExpr *>(expr)->operand(), on_variable);
            break;
        case Expression::Tag::BINARY: {
            const auto *binary = static_cast<const BinaryExpr *>(expr);
            walk_expression_refs(binary->lhs(), on_variable);
            walk_expression_refs(binary->rhs(), on_variable);
            break;
        }
        case Expression::Tag::MEMBER:
            walk_expression_refs(static_cast<const MemberExpr *>(expr)->parent(), on_variable);
            break;
        case Expression::Tag::SUBSCRIPT: {
            const auto *subscript = static_cast<const SubscriptExpr *>(expr);
            walk_expression_refs(subscript->range(), on_variable);
            subscript->for_each_index([&](const Expression *index) {
                walk_expression_refs(index, on_variable);
            });
            break;
        }
        case Expression::Tag::CONDITIONAL: {
            const auto *conditional = static_cast<const ConditionalExpr *>(expr);
            walk_expression_refs(conditional->pred(), on_variable);
            walk_expression_refs(conditional->true_(), on_variable);
            walk_expression_refs(conditional->false_(), on_variable);
            break;
        }
        case Expression::Tag::CAST:
            walk_expression_refs(static_cast<const CastExpr *>(expr)->expression(), on_variable);
            break;
        case Expression::Tag::CALL:
            for (const Expression *argument : static_cast<const CallExpr *>(expr)->arguments()) {
                walk_expression_refs(argument, on_variable);
            }
            break;
        case Expression::Tag::REF:
            on_variable(static_cast<const RefExpr *>(expr)->variable());
            break;
        default: break;
    }
}

void collect_branch_locals(const Statement *statement, std::set<uint> &locals) noexcept;
void collect_branch_locals(const ScopeStmt *scope, std::set<uint> &locals) noexcept {
    for (const Variable &variable : scope->local_vars()) locals.insert(variable.uid());
    for (const Statement *statement : scope->statements()) collect_branch_locals(statement, locals);
}
void collect_branch_locals(const Statement *statement, std::set<uint> &locals) noexcept {
    if (statement == nullptr) return;
    switch (statement->tag()) {
        case Statement::Tag::SCOPE:
            collect_branch_locals(static_cast<const ScopeStmt *>(statement), locals);
            break;
        case Statement::Tag::IF: {
            const auto *if_stmt = static_cast<const IfStmt *>(statement);
            collect_branch_locals(if_stmt->true_branch(), locals);
            collect_branch_locals(if_stmt->false_branch(), locals);
            break;
        }
        case Statement::Tag::LOOP:
            collect_branch_locals(static_cast<const LoopStmt *>(statement)->body(), locals);
            break;
        case Statement::Tag::FOR:
            collect_branch_locals(static_cast<const ForStmt *>(statement)->body(), locals);
            break;
        case Statement::Tag::SWITCH:
            collect_branch_locals(static_cast<const SwitchStmt *>(statement)->body(), locals);
            break;
        case Statement::Tag::SWITCH_CASE:
            collect_branch_locals(static_cast<const SwitchCaseStmt *>(statement)->body(), locals);
            break;
        case Statement::Tag::SWITCH_DEFAULT:
            collect_branch_locals(static_cast<const SwitchDefaultStmt *>(statement)->body(), locals);
            break;
        default: break;
    }
}

bool scope_has_host_branch(const ScopeStmt *scope) noexcept;

bool statement_has_host_branch(const Statement *statement) noexcept {
    if (statement == nullptr) return false;
    switch (statement->tag()) {
        case Statement::Tag::SCOPE:
            return scope_has_host_branch(static_cast<const ScopeStmt *>(statement));
        case Statement::Tag::IF: {
            const auto *if_stmt = static_cast<const IfStmt *>(statement);
            if (if_stmt->has_condition_detector()) return true;
            return statement_has_host_branch(static_cast<const Statement *>(if_stmt->true_branch())) ||
                   statement_has_host_branch(static_cast<const Statement *>(if_stmt->false_branch()));
        }
        case Statement::Tag::LOOP:
            return scope_has_host_branch(static_cast<const LoopStmt *>(statement)->body());
        case Statement::Tag::FOR:
            return scope_has_host_branch(static_cast<const ForStmt *>(statement)->body());
        case Statement::Tag::SWITCH:
            return scope_has_host_branch(static_cast<const SwitchStmt *>(statement)->body());
        case Statement::Tag::SWITCH_CASE:
            return scope_has_host_branch(static_cast<const SwitchCaseStmt *>(statement)->body());
        case Statement::Tag::SWITCH_DEFAULT:
            return scope_has_host_branch(static_cast<const SwitchDefaultStmt *>(statement)->body());
        default: return false;
    }
}

bool scope_has_host_branch(const ScopeStmt *scope) noexcept {
    for (const Statement *statement : scope->statements()) {
        if (statement_has_host_branch(statement)) return true;
    }
    return false;
}

// A host-if branch becomes a separate function, so control flow that would
// cross that function boundary is not representable. Bare returns are
// representable as a boolean return from the branch function: the caller then
// returns from the enclosing function after the branch call.
void validate_branch_scope(const ScopeStmt *scope, uint loop_depth, uint switch_depth, bool &has_return) noexcept;

void validate_branch_statement(const Statement *statement, uint loop_depth, uint switch_depth,
                               bool &has_return) noexcept {
    if (statement == nullptr) return;
    switch (statement->tag()) {
        case Statement::Tag::RETURN:
            if (static_cast<const ReturnStmt *>(statement)->expression() != nullptr) {
                OC_ERROR("A host-condition $if branch cannot return a value: "
                         "only a bare $return can be propagated from the branch function");
            }
            has_return = true;
            break;
        case Statement::Tag::BREAK:
            OC_ERROR_IF(loop_depth == 0u && switch_depth == 0u,
                        "A host-condition $if branch cannot break out of an enclosing loop: the branch is a separate Slang function");
            break;
        case Statement::Tag::CONTINUE:
            OC_ERROR_IF(loop_depth == 0u,
                        "A host-condition $if branch cannot continue an enclosing loop: the branch is a separate Slang function");
            break;
        case Statement::Tag::SCOPE:
            validate_branch_scope(static_cast<const ScopeStmt *>(statement), loop_depth, switch_depth, has_return);
            break;
        case Statement::Tag::IF: {
            const auto *if_stmt = static_cast<const IfStmt *>(statement);
            validate_branch_scope(if_stmt->true_branch(), loop_depth, switch_depth, has_return);
            validate_branch_scope(if_stmt->false_branch(), loop_depth, switch_depth, has_return);
            break;
        }
        case Statement::Tag::LOOP:
            validate_branch_scope(static_cast<const LoopStmt *>(statement)->body(), loop_depth + 1u, switch_depth,
                                  has_return);
            break;
        case Statement::Tag::FOR:
            validate_branch_scope(static_cast<const ForStmt *>(statement)->body(), loop_depth + 1u, switch_depth,
                                  has_return);
            break;
        case Statement::Tag::SWITCH:
            validate_branch_scope(static_cast<const SwitchStmt *>(statement)->body(), loop_depth, switch_depth + 1u,
                                  has_return);
            break;
        case Statement::Tag::SWITCH_CASE:
            validate_branch_scope(static_cast<const SwitchCaseStmt *>(statement)->body(), loop_depth, switch_depth,
                                  has_return);
            break;
        case Statement::Tag::SWITCH_DEFAULT:
            validate_branch_scope(static_cast<const SwitchDefaultStmt *>(statement)->body(), loop_depth, switch_depth,
                                  has_return);
            break;
        default: break;
    }
}

void validate_branch_scope(const ScopeStmt *scope, uint loop_depth, uint switch_depth, bool &has_return) noexcept {
    for (const Statement *statement : scope->statements()) {
        validate_branch_statement(statement, loop_depth, switch_depth, has_return);
    }
}

struct PrunedParam {
    const Type *type{};
    string name;
    bool written{false};
    bool reference{false};
    uint uid{0};
};

struct PrunedRefs {
    std::map<string, PrunedParam> params;
    bool uses_output{false};
    bool writes_output{false};
};

[[nodiscard]] bool is_resource_value_type(const Type *type) noexcept {
    switch (type->tag()) {
        case Type::Tag::BUFFER:
        case Type::Tag::BYTE_BUFFER:
        case Type::Tag::TEXTURE2D:
        case Type::Tag::TEXTURE3D:
        case Type::Tag::BINDLESS_ARRAY:
        case Type::Tag::ACCEL: return true;
        default: return false;
    }
}

void note_branch_ref(const Variable &variable, const std::set<uint> &locals, PrunedRefs &refs) noexcept {
    if (locals.contains(variable.uid())) return;
    const auto tag = variable.tag();
    if (tag == Variable::Tag::MEMBER || tag == Variable::Tag::SHARED || tag == Variable::Tag::EXTERNAL) return;
    if (tag == Variable::Tag::RASTER_POSITION || tag == Variable::Tag::RASTER_TARGET) {
        refs.uses_output = true;
        return;
    }
    const string name = variable.final_name();
    auto [iter, inserted] = refs.params.try_emplace(
        name, PrunedParam{variable.type(), name, false, tag == Variable::Tag::REFERENCE, variable.uid()});
    (void)inserted;
    (void)iter;
}

[[nodiscard]] const Variable *assigned_root_variable(const Expression *expression) noexcept {
    while (expression != nullptr) {
        if (expression->tag() == Expression::Tag::REF) {
            return &static_cast<const RefExpr *>(expression)->variable();
        }
        if (expression->tag() == Expression::Tag::MEMBER) {
            expression = static_cast<const MemberExpr *>(expression)->parent();
            continue;
        }
        if (expression->tag() == Expression::Tag::SUBSCRIPT) {
            expression = static_cast<const SubscriptExpr *>(expression)->range();
            continue;
        }
        break;
    }
    return nullptr;
}

void mark_branch_write(const Expression *lhs, const std::set<uint> &locals, PrunedRefs &refs) noexcept {
    const Variable *root = assigned_root_variable(lhs);
    if (root == nullptr || locals.contains(root->uid())) return;
    const auto tag = root->tag();
    if (tag == Variable::Tag::RASTER_POSITION || tag == Variable::Tag::RASTER_TARGET) {
        refs.uses_output = true;
        refs.writes_output = true;
        return;
    }
    if (tag == Variable::Tag::MEMBER || tag == Variable::Tag::SHARED || tag == Variable::Tag::EXTERNAL ||
        tag == Variable::Tag::REFERENCE) {
        return;
    }
    // Writing through a buffer/texture descriptor (buffer[i] = ...) does not
    // reassign the descriptor itself, so the handle can be passed by value.
    if (is_resource_value_type(root->type())) return;
    const string name = root->final_name();
    auto [iter, inserted] = refs.params.try_emplace(
        name, PrunedParam{root->type(), name, false, root->tag() == Variable::Tag::REFERENCE, root->uid()});
    (void)inserted;
    (void)iter;
    iter->second.written = true;
}

void mark_call_writes(const CallExpr *call, const std::set<uint> &locals, PrunedRefs &refs) noexcept {
    auto mark_argument = [&](uint index) {
        if (index < call->arguments().size()) mark_branch_write(call->argument(index), locals, refs);
    };
    if (call->call_op() == CallOp::CUSTOM && call->function() != nullptr) {
        const vector<Variable> parameters = call->function()->all_arguments();
        for (uint index = 0u; index < parameters.size() && index < call->arguments().size(); ++index) {
            if (parameters[index].tag() == Variable::Tag::REFERENCE) mark_argument(index);
        }
        return;
    }
    switch (call->call_op()) {
        case CallOp::COORDINATE_SYSTEM:
            mark_argument(1u);
            mark_argument(2u);
            break;
        case CallOp::MAKE_NORMAL_TANGENT:
            mark_argument(2u);
            mark_argument(3u);
            break;
        case CallOp::TRACE_CLOSEST_WITH_DISTANCE:
            // Arguments are (accel, ray, distance-out).
            mark_argument(2u);
            break;
        default: break;
    }
}

void analyze_branch_scope(const ScopeStmt *scope, const std::set<uint> &locals, PrunedRefs &refs) noexcept;
void analyze_branch_statement(const Statement *statement, const std::set<uint> &locals, PrunedRefs &refs) noexcept {
    if (statement == nullptr) return;
    auto note_expr = [&](const Expression *expression) {
        walk_expression_refs(expression, [&](const Variable &variable) { note_branch_ref(variable, locals, refs); });
    };
    switch (statement->tag()) {
        case Statement::Tag::SCOPE:
            analyze_branch_scope(static_cast<const ScopeStmt *>(statement), locals, refs);
            break;
        case Statement::Tag::ASSIGN: {
            const auto *assign = static_cast<const AssignStmt *>(statement);
            mark_branch_write(assign->lhs(), locals, refs);
            note_expr(assign->lhs());
            note_expr(assign->rhs());
            break;
        }
        case Statement::Tag::EXPR: {
            const auto *expr_stmt = static_cast<const ExprStmt *>(statement);
            if (expr_stmt->expression() && expr_stmt->expression()->tag() == Expression::Tag::CALL) {
                mark_call_writes(static_cast<const CallExpr *>(expr_stmt->expression()), locals, refs);
            }
            note_expr(expr_stmt->expression());
            break;
        }
        case Statement::Tag::RETURN:
            note_expr(static_cast<const ReturnStmt *>(statement)->expression());
            break;
        case Statement::Tag::IF: {
            const auto *if_stmt = static_cast<const IfStmt *>(statement);
            if (!if_stmt->has_condition_detector()) note_expr(if_stmt->condition());
            analyze_branch_scope(if_stmt->true_branch(), locals, refs);
            analyze_branch_scope(if_stmt->false_branch(), locals, refs);
            break;
        }
        case Statement::Tag::LOOP:
            analyze_branch_scope(static_cast<const LoopStmt *>(statement)->body(), locals, refs);
            break;
        case Statement::Tag::FOR: {
            const auto *for_stmt = static_cast<const ForStmt *>(statement);
            note_expr(for_stmt->var());
            note_expr(for_stmt->condition());
            note_expr(for_stmt->step());
            analyze_branch_scope(for_stmt->body(), locals, refs);
            break;
        }
        case Statement::Tag::SWITCH: {
            const auto *switch_stmt = static_cast<const SwitchStmt *>(statement);
            note_expr(switch_stmt->expression());
            analyze_branch_scope(switch_stmt->body(), locals, refs);
            break;
        }
        case Statement::Tag::SWITCH_CASE: {
            const auto *switch_case = static_cast<const SwitchCaseStmt *>(statement);
            note_expr(switch_case->expression());
            analyze_branch_scope(switch_case->body(), locals, refs);
            break;
        }
        case Statement::Tag::SWITCH_DEFAULT:
            analyze_branch_scope(static_cast<const SwitchDefaultStmt *>(statement)->body(), locals, refs);
            break;
        default: break;
    }
}

void analyze_branch_scope(const ScopeStmt *scope, const std::set<uint> &locals, PrunedRefs &refs) noexcept {
    for (const Statement *statement : scope->statements()) {
        analyze_branch_statement(statement, locals, refs);
    }
}

}// namespace

// ── visit(CallExpr) ──────────────────────────────────────────────────────────

EmittedSlangSource AstToSlangSource::generate(const Function &function, const ShaderCompilationContext &context,
                                              bool obfuscation, bool supports_warp32) noexcept {
    // A body that writes position() is the vertex side of a pair; only
    // generate_raster_pipeline() knows how to emit it.
    OC_ERROR_IF(function.has_position_output(),
                "Use generate_raster_pipeline() for vertex/fragment shader pairs");
    // AST and type hashes are memoized lazily. Different compiler/device
    // instances can share the same function graph and interned types.
    static std::mutex emission_mutex;
    std::lock_guard lock(emission_mutex);
    AstToSlangSource emitter{context, obfuscation, supports_warp32};
    emitter.entry_function_ = &function;
    emitter.entry_kind_ = function.has_raster_interface() ? EntryKind::RASTER_SINGLE : EntryKind::COMPUTE;
    auto requirements = analyze_function_requirements(function);
    OC_ERROR_IF(requirements.uses_trace && context.execution_mode == ShaderExecutionMode::Compute,
                "Slang compute program contains trace operations");
    if (emitter.native_pipeline() && !native_trace_compatible(requirements)) {
        OC_ERROR("Slang ray generation is incompatible with ", requirements.diagnostic_sources.front());
    }
    emitter.reachable_functions_ = std::move(requirements.reachable_functions);
    emitter.emit(function);
    return {string(emitter.scratch().view()), function.func_name(), emitter.requires_half_rte_};
}

namespace {

struct RasterPairSetup {
    vector<Variable> uniforms;
    vector<Variable> resources;
};

// Validate the vertex/fragment pair and collect the shared uniform/resource
// lists. Both the normal and the branch-pruning raster generators use it.
[[nodiscard]] RasterPairSetup prepare_raster_pair(const Function &vertex, const Function &fragment) noexcept {
    // The caller chooses which body is the vertex stage and which is the
    // fragment stage; the AST only has to satisfy the stage's interface.
    const auto fragment_inputs = fragment.input_vars();
    const Variable *vertex_position = nullptr;
    for (const Variable &output : vertex.semantic_outputs()) {
        if (output.tag() == Variable::Tag::RASTER_POSITION) {
            vertex_position = &output;
        } else {
            OC_ERROR_IF(output.tag() == Variable::Tag::RASTER_TARGET,
                        "target() is only valid in the fragment stage");
        }
    }
    OC_ERROR_IF(vertex_position == nullptr,
                "The vertex stage must write position()");
    const Type *vertex_position_type = vertex_position->type();
    OC_ERROR_IF(!vertex_position_type->is_vector() || vertex_position_type->dimension() != 4u
                    || (vertex_position_type->element()->tag() != Type::Tag::FLOAT
                        && vertex_position_type->element()->tag() != Type::Tag::REAL),
                "position() must use a float4 clip position");

    const Variable *vertex_varying = vertex.output_var();
    if (vertex_varying != nullptr) {
        OC_ERROR_IF(!vertex_varying->type()->is_scalar() && !vertex_varying->type()->is_vector(),
                    "A vertex varying return value must be a scalar or vector");
    }
    OC_ERROR_IF(fragment_inputs.size() > 1u,
                "The generated raster pipeline supports at most one fragment varying");
    if (fragment_inputs.empty()) {
        // No varying input: the vertex varying is allowed to be absent.
    } else {
        OC_ERROR_IF(vertex_varying == nullptr,
                    "The fragment stage has a varying input but the vertex stage has no return value");
        OC_ERROR_IF(fragment_inputs.front().type()->hash() != vertex_varying->type()->hash(),
                    "The fragment varying type must match the vertex varying type");
    }

    bool has_fragment_target = !fragment.semantic_outputs().empty();
    for (const Variable &output : fragment.semantic_outputs()) {
        OC_ERROR_IF(output.tag() != Variable::Tag::RASTER_TARGET,
                    "position() is only valid in the vertex stage");
    }
    if (fragment.output_var() != nullptr) {
        OC_ERROR_IF(has_fragment_target,
                    "A fragment shader must use either target() or a return value, not both");
        has_fragment_target = true;
    }
    OC_ERROR_IF(!has_fragment_target,
                "The fragment stage must write at least one target() output");

    RasterPairSetup setup;
    auto merge_uniforms = [&](const Function &function) {
        for (const Variable &uniform : function.uniform_vars()) {
            const auto found = std::find_if(setup.uniforms.begin(), setup.uniforms.end(), [&](const Variable &existing) {
                return existing.final_name() == uniform.final_name();
            });
            if (found == setup.uniforms.end()) {
                setup.uniforms.push_back(uniform);
            } else {
                OC_ERROR_IF(found->type()->hash() != uniform.type()->hash(),
                            "Raster stages use conflicting uniform types for '", uniform.final_name(), "'");
            }
        }
    };
    merge_uniforms(vertex);
    merge_uniforms(fragment);
    auto merge_resources = [&](const Function &function) {
        function.for_each_captured_resource([&](const CapturedResource &resource) {
            const Variable &variable = resource.expression()->variable();
            const auto found = std::find_if(setup.resources.begin(), setup.resources.end(), [&](const Variable &existing) {
                return existing.final_name() == variable.final_name();
            });
            if (found == setup.resources.end()) setup.resources.push_back(variable);
        });
    };
    merge_resources(vertex);
    merge_resources(fragment);
    const UniformLayout uniform_layout = pipeline_uniform_layout(vertex, fragment);
    OC_ERROR_IF(uniform_layout.value_size > 128u,
                "Raster value uniforms need ", uniform_layout.value_size,
                " bytes, more than the 128-byte push constant limit");
    OC_ERROR_IF(uniform_layout.resource_size > 65536u,
                "Raster resource descriptors need ", uniform_layout.resource_size,
                " bytes, more than a Vulkan uniform buffer allows");
    return setup;
}

}// namespace

EmittedSlangPipeline AstToSlangSource::generate_raster_pipeline(
    const Function &vertex, const Function &fragment, const ShaderCompilationContext &context,
    bool obfuscation, bool supports_warp32) noexcept {
    RasterPairSetup setup = prepare_raster_pair(vertex, fragment);
    const vector<Variable> &uniforms = setup.uniforms;
    const vector<Variable> &resources = setup.resources;

    static std::mutex emission_mutex;
    std::lock_guard lock(emission_mutex);
    // Stage is no longer part of the AST hash, so give each side of the pair its
    // own extension hash to keep the two shader identities distinct.
    constexpr uint64_t vertex_stage_hash = 0x1ull;
    constexpr uint64_t fragment_stage_hash = 0x2ull;
    auto emit_stage = [&](const Function &function, EntryKind kind, uint64_t stage_hash) {
        AstToSlangSource emitter{context, obfuscation, supports_warp32};
        emitter.entry_kind_ = kind;
        emitter.entry_function_ = &function;
        emitter.raster_pipeline_uniforms_ = &uniforms;
        emitter.raster_pipeline_resources_ = &resources;
        auto requirements = analyze_function_requirements(function);
        OC_ERROR_IF(requirements.uses_trace, "Raster pipeline shaders cannot use trace operations");
        emitter.reachable_functions_ = std::move(requirements.reachable_functions);
        emitter.emit(function);
        return EmittedSlangSource{string(emitter.scratch().view()), function.func_name(stage_hash),
                                  emitter.requires_half_rte_};
    };
    return {emit_stage(vertex, EntryKind::RASTER_VERTEX, vertex_stage_hash),
            emit_stage(fragment, EntryKind::RASTER_FRAGMENT, fragment_stage_hash)};
}

void AstToSlangSource::emit(const Function &function) noexcept {
    if (!reachable_functions_.contains(&function)) return;
    if (!supports_warp32_) {
        // Native source can hide subgroup operations from the AST checks.
        function.for_each_header([](string_view) {
            OC_ERROR("Vulkan device without warp32 support cannot validate custom shader headers");
        });
    }
    AstToCppSource::emit(function, function.is_kernel() ? context_.description : function.description());
}

// ── Branch pruning (split Slang modules) ─────────────────────────────────────

bool AstToSlangSource::has_host_branches(const Function &function) noexcept {
    auto requirements = analyze_function_requirements(function);
    for (const Function *reachable : requirements.reachable_functions) {
        if (scope_has_host_branch(reachable->body())) return true;
    }
    return false;
}

EmittedSlangPrunedStage AstToSlangSource::generate_pruned(
    const Function &function, const ShaderCompilationContext &context,
    bool obfuscation, bool supports_warp32) noexcept {
    OC_ERROR_IF(function.has_position_output(),
                "Use generate_raster_pruned() for vertex/fragment shader pairs");
    static std::mutex emission_mutex;
    std::lock_guard lock(emission_mutex);
    AstToSlangSource emitter{context, obfuscation, supports_warp32};
    emitter.entry_function_ = &function;
    emitter.entry_kind_ = function.has_raster_interface() ? EntryKind::RASTER_SINGLE : EntryKind::COMPUTE;
    auto requirements = analyze_function_requirements(function);
    OC_ERROR_IF(requirements.uses_trace && context.execution_mode == ShaderExecutionMode::Compute,
                "Slang compute program contains trace operations");
    if (emitter.native_pipeline() && !native_trace_compatible(requirements)) {
        OC_ERROR("Slang ray generation is incompatible with ", requirements.diagnostic_sources.front());
    }
    emitter.reachable_functions_ = std::move(requirements.reachable_functions);
    emitter.pruned_ = true;
    emitter._emit_pruned_stage(function);
    return emitter._pruned_result(function, 0ull);
}

EmittedSlangPrunedPipeline AstToSlangSource::generate_raster_pruned(
    const Function &vertex, const Function &fragment, const ShaderCompilationContext &context,
    bool obfuscation, bool supports_warp32) noexcept {
    RasterPairSetup setup = prepare_raster_pair(vertex, fragment);
    static std::mutex emission_mutex;
    std::lock_guard lock(emission_mutex);
    constexpr uint64_t vertex_stage_hash = 0x1ull;
    constexpr uint64_t fragment_stage_hash = 0x2ull;
    auto emit_stage = [&](const Function &function, EntryKind kind, uint64_t stage_hash) {
        AstToSlangSource emitter{context, obfuscation, supports_warp32};
        emitter.entry_kind_ = kind;
        emitter.entry_function_ = &function;
        emitter.raster_pipeline_uniforms_ = &setup.uniforms;
        emitter.raster_pipeline_resources_ = &setup.resources;
        auto requirements = analyze_function_requirements(function);
        OC_ERROR_IF(requirements.uses_trace, "Raster pipeline shaders cannot use trace operations");
        emitter.reachable_functions_ = std::move(requirements.reachable_functions);
        emitter.pruned_ = true;
        emitter._emit_pruned_stage(function);
        return emitter._pruned_result(function, stage_hash);
    };
    return {emit_stage(vertex, EntryKind::RASTER_VERTEX, vertex_stage_hash),
            emit_stage(fragment, EntryKind::RASTER_FRAGMENT, fragment_stage_hash)};
}

void AstToSlangSource::_emit_pruned_stage(const Function &function) noexcept {
    OC_ERROR_IF(function.is_callable(), "Branch pruning requires a kernel entry");
    {
        SCRATCH_GUARD(pruned_header_types_)
        _emit_comment(function.description());
        _emit_newline();
        function.for_each_header([&](string_view header) {
            current_scratch() << "#include \"" << header << "\"\n";
        });
        function.for_each_embedded_source([&](const EmbeddedShaderFile &file) {
            current_scratch() << "#include \"" << file.name << "\"\n";
        });
        std::function<void(const Function &)> emit_structs = [&](const Function &f) {
            f.for_each_structure([&](const Type *type) { visit(type); });
            f.for_each_custom_func([&](const Function *callee) {
                if (reachable_functions_.contains(callee)) emit_structs(*callee);
            });
        };
        emit_structs(function);
    }

    pruned_module_refs_.push_back({});
    {
        SCRATCH_GUARD(pruned_header_functions_)
        function.for_each_custom_func([&](const Function *callee) { _emit_pruned_callable(callee); });
    }
    {
        SCRATCH_GUARD(pruned_header_prologue_)
        FUNCTION_GUARD(function)
        if (is_raster_entry(function)) {
            OC_ERROR_IF(!function.shared_vars().empty(), "Raster entry points cannot use shared()");
            if (is_pipeline_vertex() || is_pipeline_fragment()) {
                _emit_raster_pipeline_interfaces(function);
            } else {
                _emit_raster_interfaces(function);
            }
        } else {
            _emit_kernel_params(function);
            _emit_uniform_block(function);
            for (const Variable &var : function.shared_vars()) {
                current_scratch() << "groupshared ";
                _emit_variable_define(var);
                current_scratch() << ";";
                _emit_newline();
            }
        }
    }
    pruned_header_refs_ = ocarina::move(pruned_module_refs_.back());
    pruned_module_refs_.pop_back();

    pruned_module_refs_.push_back({});
    {
        Scratch entry;
        {
            SCRATCH_GUARD(entry)
            _emit_pruned_entry(function);
        }
        _flush_pruned_helpers();
        SCRATCH_GUARD(pruned_core_)
        current_scratch() << entry;
    }
    pruned_core_refs_ = ocarina::move(pruned_module_refs_.back());
    pruned_module_refs_.pop_back();
    _flush_pruned_helpers();
}

void AstToSlangSource::_emit_pruned_callable(const Function *function) noexcept {
    if (function == nullptr || !reachable_functions_.contains(function) || has_generated(function)) return;
    function->for_each_custom_func([&](const Function *callee) { _emit_pruned_callable(callee); });
    Scratch source;
    {
        SCRATCH_GUARD(source)
        _emit_function_body(*function);
    }
    _flush_pruned_helpers();
    SCRATCH_GUARD(pruned_header_functions_)
    current_scratch() << source;
}

void AstToSlangSource::_flush_pruned_helpers() noexcept {
    if (storage_functions_.empty()) return;
    pruned_header_helpers_ << storage_functions_;
    storage_functions_.clear();
}

void AstToSlangSource::_emit_pruned_entry(const Function &f) noexcept {
    FUNCTION_GUARD(f)
    if (is_raster_entry(f)) {
        OC_ERROR_IF(!f.shared_vars().empty(), "Raster entry points cannot use shared()");
        if (is_pipeline_vertex() || is_pipeline_fragment()) {
            current_scratch() << (is_pipeline_vertex() ? "[shader(\"vertex\")]" : "[shader(\"fragment\")]");
            _emit_newline();
            current_scratch() << (is_pipeline_vertex() ? "OcarinaVertexOutput" : "OcarinaFragmentOutput") << " main";
            _emit_arguments(f);
            _emit_body(f);
            add_generated(&f);
            _emit_newline();
            return;
        }
        current_scratch() << "[shader(\"fragment\")]";
        _emit_newline();
        current_scratch() << "OcarinaFragmentOutput main";
        _emit_arguments(f);
        _emit_body(f);
        add_generated(&f);
        _emit_newline();
        return;
    }
    if (native_pipeline()) {
        current_scratch() << "[shader(\"raygeneration\")]";
    } else {
        current_scratch() << "[shader(\"compute\")] [numthreads(OC_WORKGROUP_X, OC_WORKGROUP_Y, OC_WORKGROUP_Z)]";
    }
    _emit_newline();
    current_scratch() << "void main";
    _emit_arguments(f);
    _emit_body(f);
    add_generated(&f);
    _emit_newline();
}

string AstToSlangSource::_pruned_externs(const vector<size_t> &refs) const noexcept {
    vector<size_t> sorted = refs;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    string result;
    for (size_t index : sorted) {
        result += string(pruned_branches_[index].returns ? "extern bool branch_" : "extern void branch_") +
                  std::to_string(index) + "(" + pruned_branches_[index].signature + ");\n";
    }
    return result;
}

EmittedSlangPrunedStage AstToSlangSource::_pruned_result(const Function &function, uint64_t stage_hash) noexcept {
    EmittedSlangPrunedStage result;
    string header = string(pruned_header_types_.view());
    // Declare every branch function in the shared header. Callables, storage
    // helpers and specialized callable variants may emit calls while their
    // module reference frame is not the header frame; declaring the complete
    // branch set keeps those generated helpers linkable. Selected definitions
    // are always part of the composite.
    vector<size_t> all_branch_refs;
    all_branch_refs.reserve(pruned_branches_.size());
    for (size_t index = 0u; index < pruned_branches_.size(); ++index) all_branch_refs.push_back(index);
    // Prologue first: raster branch signatures use OcarinaVertexOutput/
    // OcarinaFragmentOutput, which the prologue declares. Helpers and
    // callables then see both the prologue declarations and branch externs.
    header += string(pruned_header_prologue_.view());
    header += _pruned_externs(all_branch_refs);
    header += string(pruned_header_helpers_.view());
    header += string(pruned_header_functions_.view());
    result.header_source = ocarina::move(header);
    string core = "import type_header;\n";
    core += _pruned_externs(pruned_core_refs_);
    core += string(pruned_core_.view());
    result.core_source = ocarina::move(core);
    result.branches.reserve(pruned_branches_.size());
    for (auto &branch : pruned_branches_) {
        result.branches.push_back({ocarina::move(branch.true_module), ocarina::move(branch.false_module), branch.detector});
    }
    result.function_name = function.func_name(stage_hash);
    result.requires_half_rte = requires_half_rte_;
    return result;
}

void AstToSlangSource::_emit_pruned_if(const IfStmt *stmt) noexcept {
    bool true_returns = false;
    bool false_returns = false;
    validate_branch_scope(stmt->true_branch(), 0u, 0u, true_returns);
    validate_branch_scope(stmt->false_branch(), 0u, 0u, false_returns);
    const bool branch_returns = true_returns || false_returns;
    OC_ERROR_IF(branch_returns && !is_raster_entry(current_function()) &&
                    current_function().is_callable() && current_function().return_type() != nullptr,
                "A host-condition $if branch cannot early-return from the value-returning callable '",
                current_function().description(), "'");

    std::set<uint> locals;
    collect_branch_locals(stmt->true_branch(), locals);
    collect_branch_locals(stmt->false_branch(), locals);
    PrunedRefs refs;
    analyze_branch_scope(stmt->true_branch(), locals, refs);
    analyze_branch_scope(stmt->false_branch(), locals, refs);

    struct ParamEntry {
        string name;
        const Type *type{};
        bool written{false};
        bool output{false};
        bool reference{false};
    };
    vector<ParamEntry> entries;
    entries.reserve(refs.params.size() + (refs.uses_output ? 1u : 0u));
    for (const auto &[name, param] : refs.params) {
        if (param.reference && storage_reference_arguments_.contains(param.uid)) {
            OC_ERROR("A host-condition $if branch cannot reference the storage-reference parameter '",
                     param.name, "'");
        }
        entries.push_back({param.name, param.type, param.written, false, param.reference});
    }
    if (refs.uses_output) {
        OC_ERROR_IF(!is_raster_entry(current_function()),
                    "position()/target() is only valid in a raster entry point");
        entries.push_back({"oc_output", nullptr, refs.writes_output, true, false});
    }
    // Custom callable calls receive the dispatch dimensions as trailing
    // arguments from the emitter (their bounds checks need d_dim/d_idx); a
    // branch function must forward the same hidden values.
    OC_ERROR_IF(refs.params.contains("d_dim") || refs.params.contains("d_idx"),
                "A host-condition $if branch cannot reference a variable reserved for dispatch dimensions");
    entries.push_back({"d_dim", Type::of<uint3>(), false, false, false});
    entries.push_back({"d_idx", Type::of<uint3>(), false, false, false});
    std::sort(entries.begin(), entries.end(), [](const ParamEntry &a, const ParamEntry &b) {
        return a.name < b.name;
    });

    Scratch signature_scratch;
    {
        SCRATCH_GUARD(signature_scratch)
        for (size_t i = 0u; i < entries.size(); ++i) {
            if (i != 0u) current_scratch() << ", ";
            if (entries[i].output) {
                current_scratch() << (entries[i].written ? "inout " : "in ");
                current_scratch() << (is_pipeline_vertex() ? "OcarinaVertexOutput" : "OcarinaFragmentOutput");
            } else if (entries[i].reference) {
                // __ref preserves DSL aliasing semantics for callable capture
                // and output arguments (non-buffer references only; buffers
                // are handles and can be passed by value).
                if (!entries[i].type->is_buffer()) current_scratch() << "__ref ";
                else current_scratch() << "in ";
                _emit_type_name(entries[i].type);
            } else {
                current_scratch() << (entries[i].written ? "inout " : "in ");
                _emit_type_name(entries[i].type);
            }
            current_scratch() << " " << entries[i].name;
        }
    }
    Scratch arguments_scratch;
    {
        SCRATCH_GUARD(arguments_scratch)
        for (size_t i = 0u; i < entries.size(); ++i) {
            if (i != 0u) current_scratch() << ", ";
            current_scratch() << entries[i].name;
        }
    }
    const string signature = string(signature_scratch.view());
    const string arguments = string(arguments_scratch.view());

    const size_t index = pruned_branches_.size();
    PrunedBranch branch;
    branch.signature = signature;
    branch.arguments = arguments;
    branch.detector = stmt->condition_detector();
    branch.returns = branch_returns;
    pruned_branches_.push_back(std::move(branch));
    if (!pruned_module_refs_.empty()) pruned_module_refs_.back().push_back(index);

    bool has_reference_parameter = false;
    for (const ParamEntry &entry : entries) {
        if (entry.reference && !entry.type->is_buffer()) has_reference_parameter = true;
    }
    if (has_reference_parameter) {
        // Passing DSL __ref arguments to another __ref function intentionally
        // allows aliases; suppress the same warning as direct callable calls.
        current_scratch() << "#pragma warning(suppress : 30051)\n";
        _emit_indent();
    }
    if (branch_returns) {
        current_scratch() << "if (branch_" << std::to_string(index) << "(" << arguments << ")) ";
        if (pruned_emitting_branch_) {
            OC_ERROR_IF(!pruned_branch_returns_,
                        "A returning host-condition $if branch cannot be nested in a non-returning branch");
            current_scratch() << "return true;";
        } else if (is_raster_entry(current_function())) {
            current_scratch() << "return oc_output;";
        } else {
            current_scratch() << "return;";
        }
    } else {
        // Terminate with ';' here: the call can also appear directly after
        // `else` in an else-if chain, where no statement emitter adds a
        // semicolon.
        current_scratch() << "branch_" << std::to_string(index) << "(" << arguments << ");";
    }

    for (unsigned side = 0u; side < 2u; ++side) {
        const ScopeStmt *scope = side == 0u ? stmt->true_branch() : stmt->false_branch();
        Scratch body_scratch;
        vector<size_t> nested_refs;
        const bool previous_emitting = pruned_emitting_branch_;
        const bool previous_returns = pruned_branch_returns_;
        pruned_emitting_branch_ = true;
        pruned_branch_returns_ = branch_returns;
        {
            SCRATCH_GUARD(body_scratch)
            pruned_module_refs_.push_back({});
            scope->accept(*this);
            nested_refs = ocarina::move(pruned_module_refs_.back());
            pruned_module_refs_.pop_back();
        }
        pruned_emitting_branch_ = previous_emitting;
        pruned_branch_returns_ = previous_returns;
        _flush_pruned_helpers();
        string source = "import type_header;\n";
        source += _pruned_externs(nested_refs);
        // Keep the two modules of a branch distinct even when both bodies are
        // identical (Slang deduplicates identical module sources by content).
        source += "// branch_" + std::to_string(index) + (side == 0u ? " true\n" : " false\n");
        if (branch_returns) {
            // Slang has no goto: a bare DSL return inside the branch returns
            // true from this helper and the caller returns from its function.
            source += "export bool branch_" + std::to_string(index) + "(" + signature + ") {\n";
            source += string(body_scratch.view());
            source += "\nreturn false;\n}\n";
        } else {
            source += "export void branch_" + std::to_string(index) + "(" + signature + ") ";
            source += string(body_scratch.view());
        }
        if (side == 0u) {
            pruned_branches_[index].true_module = ocarina::move(source);
        } else {
            pruned_branches_[index].false_module = ocarina::move(source);
        }
    }
}

void AstToSlangSource::visit(const CallExpr *expr) noexcept {
    const auto op = expr->call_op();
    requires_half_rte_ |= (op == CallOp::FMA || op == CallOp::INVERSE) && is_half_value(expr->type());
    OC_ERROR_IF(!supports_warp32_ && op >= CallOp::WARP_ACTIVE_COUNT_BITS && op <= CallOp::WARP_IS_FIRST_ACTIVE_LANE,
                "Vulkan warp operations require compute ballot subgroups of 32, 64, 96 or 128 lanes to preserve DSL warp32 semantics");
    auto emit_args = [this](const CallExpr *e) {
        const auto op = e->call_op();
        const bool atomic = op == CallOp::ATOMIC_ADD || op == CallOp::ATOMIC_SUB ||
                            op == CallOp::ATOMIC_EXCH || op == CallOp::ATOMIC_CAS;
        current_scratch() << "(";
        uint index = 0;
        for (const auto &arg : e->arguments()) {
            // Free atomics take a resource l-value. In particular, byte-buffer
            // reads normally emit value-returning helpers, which cannot be
            // passed to Slang's inout atomic parameter or written back.
            if (atomic && index == 0u && arg->type()->is_scalar() && _is_storage_reference(arg)) {
                _emit_storage_load(arg);
            } else {
                const bool widen_half = op >= CallOp::MAKE_BOOL2 && op <= CallOp::MAKE_HALF4X4 &&
                                        !is_half_value(e->type()) && is_half_value(arg->type());
                const bool truncate_vector = op >= CallOp::MAKE_BOOL2 && op <= CallOp::MAKE_HALF4 &&
                                             e->arguments().size() == 1 && e->type()->is_vector() &&
                                             arg->type()->is_vector() &&
                                             arg->type()->dimension() > e->type()->dimension();
                if (widen_half) current_scratch() << "oc_half2float(";
                if (truncate_vector) current_scratch() << "(";
                arg->accept(*this);
                // DSL make_float3(float4) drops w. Slang constructors require
                // an explicitly narrowed vector, including inside half casts.
                if (truncate_vector) {
                    current_scratch() << ")." << string_view("xyzw").substr(0, e->type()->dimension());
                }
                if (widen_half) current_scratch() << ")";
            }
            ++index;
            current_scratch() << ",";
        }
        if (!e->arguments().empty()) current_scratch().pop_back();
        current_scratch() << ")";
    };

    string_view func_name = expr->function_name();
    if (!func_name.empty()) {
        OC_ERROR_IF(!supports_warp32_,
                    "Vulkan device without warp32 support cannot validate native shader calls");
        current_scratch() << func_name;
        emit_args(expr);
        return;
    }

    if (op == CallOp::CUSTOM) {
        _emit_custom_call(expr);
        return;
    }
    if (op >= CallOp::MAKE_FLOAT2X2 && op <= CallOp::MAKE_HALF4X4 &&
        expr->arguments().size() == 1 &&
        (expr->argument(0)->type()->is_scalar() || expr->argument(0)->type()->is_matrix())) {
        _emit_matrix_constructor(expr);
        return;
    }
    const auto constructor_arguments = expr->arguments();
    const bool half_constructor = is_half_value(expr->type()) && is_half_constructor(op) &&
        std::any_of(constructor_arguments.begin(), constructor_arguments.end(),
                    [](const Expression *arg) { return !is_half_value(arg->type()); });
    if (half_constructor) {
        current_scratch() << half_conversion_prefix(expr->type());
        for (uint i = 0; i < expr->arguments().size(); ++i) {
            if (i) current_scratch() << ", ";
            const bool half_argument = is_half_value(expr->argument(i)->type());
            const bool truncate_vector = expr->arguments().size() == 1 && expr->type()->is_vector() &&
                                         expr->argument(i)->type()->is_vector() &&
                                         expr->argument(i)->type()->dimension() > expr->type()->dimension();
            if (half_argument) current_scratch() << "oc_half2float(";
            if (truncate_vector) current_scratch() << "(";
            expr->argument(i)->accept(*this);
            if (truncate_vector) current_scratch() << ")." << string_view("xyzw").substr(0, expr->type()->dimension());
            if (half_argument) current_scratch() << ")";
        }
        current_scratch() << ")))";
        return;
    }
    const bool bindless_read = op == CallOp::BINDLESS_ARRAY_BUFFER_READ ||
                               op == CallOp::BINDLESS_ARRAY_BYTE_BUFFER_READ;
    const bool bindless_write = op == CallOp::BINDLESS_ARRAY_BUFFER_WRITE ||
                                op == CallOp::BINDLESS_ARRAY_BYTE_BUFFER_WRITE;
    const bool byte_read = op == CallOp::BYTE_BUFFER_READ;
    const bool byte_write = op == CallOp::BYTE_BUFFER_WRITE;
    if (bindless_read || bindless_write || byte_read || byte_write) {
        const bool store = bindless_write || byte_write;
        const Type *type = store ? expr->arguments().back()->type() : expr->type();
        if (requires_storage_helper(type)) {
            _emit_storage_functions(type);
            current_scratch() << ocarina::format("oc_storage_{}_{}(", store ? "store" : "load", type->hash());
            if (bindless_read || bindless_write) {
                current_scratch() << "oc_bindless_buffer_address(";
                for (uint i = 0; i < 3; ++i) {
                    expr->argument(i)->accept(*this);
                    current_scratch() << ", ";
                }
                const bool bytes = op == CallOp::BINDLESS_ARRAY_BYTE_BUFFER_READ ||
                                   op == CallOp::BINDLESS_ARRAY_BYTE_BUFFER_WRITE;
                current_scratch() << ocarina::format("{}u)", bytes ? 1u : type->size());
            } else {
                current_scratch() << "(";
                expr->argument(0)->accept(*this);
                current_scratch() << ".handle + ";
                expr->argument(0)->accept(*this);
                current_scratch() << ".offset + ";
                expr->argument(1)->accept(*this);
                current_scratch() << ")";
            }
            if (store) {
                current_scratch() << ", ";
                expr->arguments().back()->accept(*this);
            }
            current_scratch() << ")";
            return;
        }
    }

// Slang native builtins keep their name; oc_ wrappers live in slang_device_math.slang.
// Constructors are emitted from the resolved result type, so MAKE_REAL* follows the
// storage precision policy (float16_t under force_f16) instead of a fixed spelling.
    Scratch callable_name;
    {
    SCRATCH_GUARD(callable_name)
#define OC_SLANG_FUNC(name) current_scratch() << #name
#define OC_SLANG_WRAP(name) current_scratch() << "oc_" #name
#define OC_SLANG_CTOR       _emit_type_name(expr->type())
    switch (expr->call_op()) {
        case CallOp::CUSTOM: AstToCppSource::visit(expr); return;
        case CallOp::ALL:              OC_SLANG_FUNC(all);             break;
        case CallOp::ANY:              OC_SLANG_FUNC(any);             break;
        case CallOp::NONE:             OC_SLANG_WRAP(none);            break;
        case CallOp::SELECT:           OC_SLANG_FUNC(select);          break;
        case CallOp::CLAMP:
            if (is_floating_value(expr->type())) { OC_SLANG_WRAP(clamp); }
            else { OC_SLANG_FUNC(clamp); }
            break;
        // ocarina lerp is pbrt-style (t, a, b); Slang lerp is (a, b, t).
        case CallOp::LERP:             OC_SLANG_WRAP(lerp);            break;
        case CallOp::INVERSE_LERP:     OC_SLANG_WRAP(inverse_lerp);    break;
        case CallOp::ABS:              OC_SLANG_FUNC(abs);             break;
        case CallOp::MIN:
            if (is_floating_value(expr->type())) { OC_SLANG_WRAP(min); }
            else { OC_SLANG_FUNC(min); }
            break;
        case CallOp::MAX:
            if (is_floating_value(expr->type())) { OC_SLANG_WRAP(max); }
            else { OC_SLANG_FUNC(max); }
            break;
        case CallOp::IS_INF:           OC_SLANG_FUNC(isinf);           break;
        case CallOp::IS_NAN:           OC_SLANG_FUNC(isnan);           break;
        case CallOp::ACOS:             OC_SLANG_FUNC(acos);            break;
        case CallOp::ASIN:             OC_SLANG_FUNC(asin);            break;
        case CallOp::ATAN:             OC_SLANG_FUNC(atan);            break;
        case CallOp::ACOSH:            OC_SLANG_WRAP(acosh);           break;
        case CallOp::ASINH:            OC_SLANG_WRAP(asinh);           break;
        case CallOp::ATANH:            OC_SLANG_WRAP(atanh);           break;
        case CallOp::ATAN2:            OC_SLANG_FUNC(atan2);           break;
        case CallOp::COPYSIGN:         OC_SLANG_WRAP(copysign);        break;
        case CallOp::COS:              OC_SLANG_FUNC(cos);             break;
        case CallOp::SIN:              OC_SLANG_FUNC(sin);             break;
        case CallOp::TAN:              OC_SLANG_FUNC(tan);             break;
        case CallOp::SINH:             OC_SLANG_FUNC(sinh);            break;
        case CallOp::COSH:             OC_SLANG_FUNC(cosh);            break;
        case CallOp::TANH:             OC_SLANG_WRAP(tanh);            break;
        case CallOp::EXP:              OC_SLANG_FUNC(exp);             break;
        case CallOp::EXP2:             OC_SLANG_FUNC(exp2);            break;
        case CallOp::EXP10:            OC_SLANG_WRAP(exp10);           break;
        case CallOp::LOG:              OC_SLANG_FUNC(log);             break;
        case CallOp::LOG2:             OC_SLANG_FUNC(log2);            break;
        case CallOp::LOG10:            OC_SLANG_FUNC(log10);           break;
        case CallOp::POW:              OC_SLANG_FUNC(pow);             break;
        case CallOp::FMOD:             OC_SLANG_WRAP(fmod);            break;
        case CallOp::MOD:              OC_SLANG_WRAP(mod);             break;
        case CallOp::SQRT:             OC_SLANG_FUNC(sqrt);            break;
        case CallOp::RSQRT:            OC_SLANG_FUNC(rsqrt);           break;
        case CallOp::CEIL:             OC_SLANG_FUNC(ceil);            break;
        case CallOp::FLOOR:            OC_SLANG_FUNC(floor);           break;
        case CallOp::ROUND:            OC_SLANG_WRAP(round);           break;
        case CallOp::FMA:              OC_SLANG_WRAP(fma);             break;
        case CallOp::CROSS:            OC_SLANG_FUNC(cross);           break;
        case CallOp::DOT:              OC_SLANG_FUNC(dot);             break;
        case CallOp::LENGTH:           OC_SLANG_FUNC(length);          break;
        case CallOp::LENGTH_SQUARED:   OC_SLANG_WRAP(length_squared);  break;
        case CallOp::DISTANCE:         OC_SLANG_FUNC(distance);        break;
        case CallOp::DISTANCE_SQUARED: OC_SLANG_WRAP(distance_squared); break;
        case CallOp::NORMALIZE:        OC_SLANG_FUNC(normalize);       break;
        // ocarina face_forward differs from HLSL faceforward in arity and sign.
        case CallOp::FACE_FORWARD:     OC_SLANG_WRAP(face_forward);    break;
        case CallOp::COORDINATE_SYSTEM:   OC_SLANG_WRAP(coordinate_system);   break;
        case CallOp::MAKE_NORMAL_TANGENT: OC_SLANG_WRAP(make_normal_tangent); break;
        case CallOp::DETERMINANT:      OC_SLANG_FUNC(determinant);     break;
        case CallOp::TRANSPOSE:        OC_SLANG_FUNC(transpose);       break;
        case CallOp::INVERSE:          OC_SLANG_WRAP(inverse);         break;
        case CallOp::SQR:              OC_SLANG_WRAP(sqr);             break;
        case CallOp::RCP:              OC_SLANG_FUNC(rcp);             break;
        case CallOp::SIGN:             OC_SLANG_WRAP(sign);            break;
        case CallOp::FRACT:            OC_SLANG_FUNC(frac);            break;
        case CallOp::DEGREES:          OC_SLANG_FUNC(degrees);         break;
        case CallOp::RADIANS:          OC_SLANG_FUNC(radians);         break;
        case CallOp::SATURATE:         OC_SLANG_WRAP(saturate);        break;

        case CallOp::SYNCHRONIZE_BLOCK:         OC_SLANG_WRAP(synchronize_block);         break;
        case CallOp::WARP_ACTIVE_BIT_MASK:      OC_SLANG_WRAP(warp_active_bit_mask);      break;
        case CallOp::WARP_ACTIVE_COUNT_BITS:    OC_SLANG_WRAP(warp_active_count_bits);    break;
        case CallOp::WARP_PREFIX_COUNT_BITS:    OC_SLANG_WRAP(warp_prefix_count_bits);    break;
        case CallOp::WARP_LANE_ID:              OC_SLANG_WRAP(warp_lane_id);              break;
        case CallOp::WARP_SIZE:                 OC_SLANG_WRAP(warp_size);                 break;
        case CallOp::WARP_FIRST_ACTIVE_LANE:    OC_SLANG_WRAP(warp_first_active_lane);    break;
        case CallOp::WARP_IS_FIRST_ACTIVE_LANE: OC_SLANG_WRAP(warp_is_first_active_lane); break;
        case CallOp::SUBGROUP_ACTIVE_SUM:        OC_SLANG_FUNC(WaveActiveSum);             break;
        case CallOp::SUBGROUP_LANE_COUNT:        OC_SLANG_FUNC(WaveGetLaneCount);          break;
        case CallOp::SUBGROUP_IS_FIRST_LANE:     OC_SLANG_FUNC(WaveIsFirstLane);           break;
        case CallOp::SUBGROUP_ACTIVE_COUNT_BITS: OC_SLANG_FUNC(WaveActiveCountBits);       break;

        case CallOp::MAKE_BOOL2:
        case CallOp::MAKE_BOOL3:
        case CallOp::MAKE_BOOL4:
        case CallOp::MAKE_INT2:
        case CallOp::MAKE_INT3:
        case CallOp::MAKE_INT4:
        case CallOp::MAKE_UINT2:
        case CallOp::MAKE_UINT3:
        case CallOp::MAKE_UINT4:
        case CallOp::MAKE_ULONG2:
        case CallOp::MAKE_ULONG3:
        case CallOp::MAKE_ULONG4:
        case CallOp::MAKE_UCHAR2:
        case CallOp::MAKE_UCHAR3:
        case CallOp::MAKE_UCHAR4:
        case CallOp::MAKE_FLOAT2:
        case CallOp::MAKE_FLOAT3:
        case CallOp::MAKE_FLOAT4:
        case CallOp::MAKE_REAL2:
        case CallOp::MAKE_REAL3:
        case CallOp::MAKE_REAL4:
        case CallOp::MAKE_HALF2:
        case CallOp::MAKE_HALF3:
        case CallOp::MAKE_HALF4:
        case CallOp::MAKE_HALF2X2:
        case CallOp::MAKE_HALF2X3:
        case CallOp::MAKE_HALF2X4:
        case CallOp::MAKE_HALF3X2:
        case CallOp::MAKE_HALF3X3:
        case CallOp::MAKE_HALF3X4:
        case CallOp::MAKE_HALF4X2:
        case CallOp::MAKE_HALF4X3:
        case CallOp::MAKE_HALF4X4:
        case CallOp::MAKE_REAL2X2:
        case CallOp::MAKE_REAL2X3:
        case CallOp::MAKE_REAL2X4:
        case CallOp::MAKE_REAL3X2:
        case CallOp::MAKE_REAL3X3:
        case CallOp::MAKE_REAL3X4:
        case CallOp::MAKE_REAL4X2:
        case CallOp::MAKE_REAL4X3:
        case CallOp::MAKE_REAL4X4:
        case CallOp::MAKE_FLOAT2X2:
        case CallOp::MAKE_FLOAT2X3:
        case CallOp::MAKE_FLOAT2X4:
        case CallOp::MAKE_FLOAT3X2:
        case CallOp::MAKE_FLOAT3X3:
        case CallOp::MAKE_FLOAT3X4:
        case CallOp::MAKE_FLOAT4X2:
        case CallOp::MAKE_FLOAT4X3:
        case CallOp::MAKE_FLOAT4X4: OC_SLANG_CTOR; break;

        case CallOp::FLOAT2HALF: OC_SLANG_WRAP(float2half); break;
        case CallOp::HALF2FLOAT: OC_SLANG_WRAP(half2float); break;
        case CallOp::F32TOF16:   OC_SLANG_FUNC(f32tof16);   break;
        case CallOp::F16TOF32:   OC_SLANG_FUNC(f16tof32);   break;

        case CallOp::GEMM: {
            uint id = std::get<uint>(expr->template_arg(0));
            current_scratch() << "oc_tensor_gemm<" << id << ">";
            break;
        }

        case CallOp::ATOMIC_EXCH: OC_SLANG_WRAP(atomicExch); break;
        case CallOp::ATOMIC_ADD:  OC_SLANG_WRAP(atomicAdd);  break;
        case CallOp::ATOMIC_SUB:  OC_SLANG_WRAP(atomicSub);  break;
        case CallOp::ATOMIC_CAS:  OC_SLANG_WRAP(atomicCAS);  break;
        case CallOp::BINDLESS_ARRAY_BUFFER_WRITE: {
            const Type *value = expr->arguments().back()->type();
            current_scratch() << "oc_bindless_array_buffer_write<";
            _emit_type_name(value);
            current_scratch() << ocarina::format(", {}u>", value->size());
            break;
        }
        case CallOp::BINDLESS_ARRAY_BYTE_BUFFER_WRITE: OC_SLANG_WRAP(bindless_array_byte_buffer_write); break;
        case CallOp::BINDLESS_ARRAY_BUFFER_SIZE:       OC_SLANG_WRAP(bindless_array_buffer_size);       break;
        case CallOp::BINDLESS_ARRAY_BYTE_BUFFER_READ: {
            current_scratch() << "oc_bindless_array_byte_buffer_read<";
            _emit_type_name(expr->type());
            current_scratch() << ">";
            break;
        }
        case CallOp::BINDLESS_ARRAY_BUFFER_READ: {
            current_scratch() << "oc_bindless_array_buffer_read<";
            _emit_type_name(expr->type());
            current_scratch() << ocarina::format(", {}u>", expr->type()->size());
            break;
        }
        case CallOp::BYTE_BUFFER_WRITE: OC_SLANG_WRAP(byte_buffer_write); break;
        case CallOp::BYTE_BUFFER_READ: {
            // The integral form reads N packed uints (DSL: oc_byte_buffer_read<N>).
            ocarina::visit(
                [&]<typename T>(T &&t) {
                    if constexpr (is_integral_v<T>) {
                        current_scratch() << "oc_byte_buffer_read<"
                                          << (int(t) == 1 ? string("uint") : ocarina::format("uint{}", int(t)))
                                          << ">";
                    } else {
                        current_scratch() << "oc_byte_buffer_read<";
                        _emit_type_name(t);
                        current_scratch() << ">";
                    }
                },
                expr->template_arg(0));
            break;
        }

        case CallOp::UNREACHABLE:       OC_SLANG_WRAP(unreachable);       break;
        case CallOp::MAKE_RAY:          OC_SLANG_WRAP(make_ray);          break;
        case CallOp::TRACE_OCCLUSION:   OC_SLANG_WRAP(trace_occlusion);   break;
        case CallOp::RAY_OFFSET_ORIGIN: OC_SLANG_WRAP(offset_ray_origin); break;
        case CallOp::TRACE_CLOSEST:     OC_SLANG_WRAP(trace_closest);     break;
        case CallOp::TRACE_CLOSEST_WITH_DISTANCE: OC_SLANG_WRAP(trace_closest_with_distance); break;
        case CallOp::IS_NULL_BUFFER:    OC_SLANG_WRAP(is_null_buffer);    break;
        case CallOp::IS_NULL_TEXTURE:   OC_SLANG_WRAP(is_null_texture);   break;
        case CallOp::BUFFER_SIZE:       OC_SLANG_WRAP(buffer_size);       break;
        case CallOp::BYTE_BUFFER_SIZE:  OC_SLANG_WRAP(buffer_size);       break;

        // Texture ops keep the DSL builtin names and template arguments so the
        // Slang builtins can mirror the resource builtin signatures one-to-one.
        case CallOp::BINDLESS_ARRAY_TEX3D_SAMPLE: {
            uint N = std::get<uint>(expr->template_arg(0));
            current_scratch() << "oc_bindless_array_tex3d_sample<" << N << ">";
            break;
        }
        case CallOp::TEX3D_SAMPLE: {
            uint N = std::get<uint>(expr->template_arg(0));
            current_scratch() << "oc_tex3d_sample_float<" << N << ">";
            break;
        }
        case CallOp::TEX3D_READ: {
            current_scratch() << "oc_tex3d_read_" << expr->type()->name();
            break;
        }
        case CallOp::TEX3D_WRITE: OC_SLANG_WRAP(tex3d_write); break;

        case CallOp::BINDLESS_ARRAY_TEX2D_SAMPLE: {
            uint N = std::get<uint>(expr->template_arg(0));
            current_scratch() << "oc_bindless_array_tex2d_sample<" << N << ">";
            break;
        }
        case CallOp::TEX2D_SAMPLE: {
            uint N = std::get<uint>(expr->template_arg(0));
            current_scratch() << "oc_tex2d_sample_float<" << N << ">";
            break;
        }
        case CallOp::TEX2D_READ: {
            current_scratch() << "oc_tex2d_read_" << expr->type()->name();
            break;
        }
        case CallOp::TEX2D_WRITE: OC_SLANG_WRAP(tex2d_write); break;
        case CallOp::TEX2D_READ_NATIVE:
            current_scratch() << "oc_tex2d_read_native_";
            _emit_type_name(expr->type());
            break;
        case CallOp::TEX2D_WRITE_NATIVE: OC_SLANG_WRAP(tex2d_write_native); break;
        case CallOp::COUNT: break;
        default: OC_ASSERT(0); break;
    }
#undef OC_SLANG_CTOR
#undef OC_SLANG_WRAP
#undef OC_SLANG_FUNC
    }
    if (op >= CallOp::ALL && op <= CallOp::NORMALIZE &&
        !expr->arguments().empty() && expr->argument(0)->type()->is_array()) {
        // DynamicArray builtins share the scalar/vector implementation. Slang's
        // native math and operators do not accept fixed arrays. SELECT's DSL
        // CallExpr currently carries its scalar element type, so obtain its
        // array result from the selected values instead.
        const Type *result = op == CallOp::SELECT ? expr->argument(1)->type() : expr->type();
        if (result && result->is_array()) {
            _emit_array_operation(result, expr->arguments(), callable_name.view());
            return;
        }
    }
    // The resource ABI stores sizes as uint64_t; the DSL permits requesting
    // another integer type without an explicit CastExpr at the call site.
    const bool size_conversion = op == CallOp::BUFFER_SIZE || op == CallOp::BYTE_BUFFER_SIZE;
    if (size_conversion) {
        _emit_type_name(expr->type());
        current_scratch() << "(";
    }
    current_scratch() << callable_name;
    emit_args(expr);
    if (size_conversion) current_scratch() << ")";
}

// ── Expressions ──────────────────────────────────────────────────────────────

void AstToSlangSource::_emit_statements(span<const Statement *const> statements) noexcept {
    for (const Statement *stmt : statements) {
        if (!_should_emit_statement(stmt)) continue;
        // Every void entry point ends with an explicit `return;` node. A raster
        // entry turns it into `return oc_output;`; a compute entry needs no
        // statement at all, so drop it here.
        if (stmt->tag() == Statement::Tag::RETURN &&
            static_cast<const ReturnStmt *>(stmt)->expression() == nullptr &&
            !is_raster_entry(current_function()) && !pruned_emitting_branch_) {
            continue;
        }
        const Expression *expr = nullptr;
        switch (stmt->tag()) {
            case Statement::Tag::EXPR: expr = static_cast<const ExprStmt *>(stmt)->expression(); break;
            case Statement::Tag::ASSIGN: {
                const auto *assign = static_cast<const AssignStmt *>(stmt);
                if (!contains_call(assign->lhs())) expr = assign->rhs();
                break;
            }
            case Statement::Tag::RETURN: expr = static_cast<const ReturnStmt *>(stmt)->expression(); break;
            default: break;
        }
        bool reference_call = false;
        if (expr && expr->tag() == Expression::Tag::CALL) {
            const auto *call = static_cast<const CallExpr *>(expr);
            if (call->call_op() == CallOp::CUSTOM && call->function()) {
                const auto parameters = call->function()->all_arguments();
                uint index = 0u;
                for (const Expression *argument : call->arguments()) {
                    // Leave any nested builtin calls subject to ordinary diagnostics.
                    if (contains_call(argument)) {
                        reference_call = false;
                        break;
                    }
                    const Variable &parameter = parameters[index++];
                    reference_call |= parameter.tag() == Variable::Tag::REFERENCE &&
                                      !parameter.type()->is_buffer() && !_is_storage_reference(argument);
                }
            }
        }
        if (reference_call) {
            // DSL __ref parameters pass actual storage and intentionally allow aliases.
            // Slang E30051 also covers out/inout copy semantics; suppress it only on
            // this direct callable line, including the 2026.10 same-member false positive.
            if (obfuscation_) current_scratch() << "\n";
            _emit_indent();
            current_scratch() << "#pragma warning(suppress : 30051)\n";
        }
        _emit_indent();
        stmt->accept(*this);
        current_scratch() << ";";
        if (reference_call && obfuscation_) current_scratch() << "\n";
        else _emit_newline();
    }
}

void AstToSlangSource::_emit_custom_call(const CallExpr *expr) noexcept {
    const Function &function = *expr->function();
    const auto parameters = function.all_arguments();
    const auto argument_list = expr->arguments();
    const vector<const Expression *> arguments(argument_list.begin(), argument_list.end());
    vector<uint> storage_indices;
    for (uint i = 0; i < arguments.size() && i < parameters.size(); ++i) {
        if (parameters[i].tag() == Variable::Tag::REFERENCE && _is_storage_reference(arguments[i]))
            storage_indices.push_back(i);
    }
    if (storage_indices.empty()) {
        AstToCppSource::visit(expr);
        return;
    }

    // Specialize only the argument representation, never the body semantics.
    // Passing actual addresses preserves overlapping references, read-after-write
    // through other buffers, and nested callable references without copy-back.
    string name = function.func_name() + "_storage";
    for (uint index : storage_indices) name += ocarina::format("_{}", index);
    if (value_helpers_.insert(name).second) {
        auto previous_references = std::move(storage_reference_arguments_);
        storage_reference_arguments_.clear();
        for (uint index : storage_indices) storage_reference_arguments_.insert(parameters[index].uid());
        Scratch specialized_body;
        {
            SCRATCH_GUARD(specialized_body)
            FUNCTION_GUARD(function)
            _emit_type_name(function.return_type());
            current_scratch() << " " << name;
            _emit_arguments(function);
            _emit_body(function);
            current_scratch() << "\n";
        }
        storage_reference_arguments_ = std::move(previous_references);
        // Storage access helpers and nested variants generated while emitting
        // the body precede this definition; the caller is emitted after both.
        storage_functions_ << specialized_body;
    }
    current_scratch() << name << "(";
    for (uint i = 0; i < arguments.size(); ++i) {
        if (std::find(storage_indices.begin(), storage_indices.end(), i) != storage_indices.end())
            _emit_storage_address(arguments[i]);
        else arguments[i]->accept(*this);
        current_scratch() << ", ";
    }
    current_scratch() << "d_dim, d_idx)";
}

void AstToSlangSource::_emit_array_operation(const Type *result,
                                            const list<const Expression *> &arguments,
                                            string_view operation, bool infix, bool prefix) noexcept {
    auto key = hash64(operation, result->hash(), infix, prefix);
    for (const Expression *arg : arguments) key = hash64(key, arg->type()->hash());
    const string name = ocarina::format("oc_array_op_{}", key);
    if (value_helpers_.insert(name).second) {
        SCRATCH_GUARD(storage_functions_)
        _emit_type_name(result);
        current_scratch() << " " << name << "(";
        uint arg_index = 0;
        for (const Expression *arg : arguments) {
            if (arg_index) current_scratch() << ", ";
            _emit_type_name(arg->type());
            current_scratch() << ocarina::format(" a{}", arg_index++);
        }
        current_scratch() << ") {\n";
        _emit_type_name(result);
        current_scratch() << " result;\n";
        current_scratch() << ocarina::format("for (uint i = 0; i < {}u; ++i) {{ result[i] = ", result->dimension());
        auto emit_arg = [&](const Expression *arg, uint index) {
            current_scratch() << ocarina::format("a{}", index);
            if (arg->type()->is_array()) {
                OC_ASSERT(arg->type()->dimension() == 1u || arg->type()->dimension() == result->dimension());
                current_scratch() << (arg->type()->dimension() == 1u ? "[0]" : "[i]");
            }
        };
        auto element_type = [](const Expression *arg) {
            return arg->type()->is_array() ? arg->type()->element() : arg->type();
        };
        const bool matrix_product = infix && operation == "*" && arguments.size() == 2u &&
                                    (element_type(arguments.front())->is_matrix() || element_type(arguments.back())->is_matrix()) &&
                                    !element_type(arguments.front())->is_scalar() && !element_type(arguments.back())->is_scalar();
        if (matrix_product) {
            // Array elements follow the same transposed matrix convention as
            // standalone expressions; Slang's * would multiply component-wise.
            current_scratch() << "mul(";
            emit_arg(arguments.back(), 1u);
            current_scratch() << ", ";
            emit_arg(arguments.front(), 0u);
        } else {
            if (!infix) current_scratch() << operation;
            current_scratch() << "(";
            arg_index = 0;
            for (const Expression *arg : arguments) {
                if (arg_index) current_scratch() << (infix ? operation : string_view{", "});
                emit_arg(arg, arg_index++);
            }
        }
        current_scratch() << "); }\nreturn result;\n}\n";
    }
    current_scratch() << name << "(";
    bool first = true;
    for (const Expression *arg : arguments) {
        if (!first) current_scratch() << ", ";
        first = false;
        arg->accept(*this);
    }
    current_scratch() << ")";
}

void AstToSlangSource::visit(const UnaryExpr *expr) noexcept {
    if (!expr->type()->is_array()) {
        if (expr->op() == UnaryOp::NOT) {
            current_scratch() << "!(";
            _emit_converted_value(expr->type(), expr->operand());
            current_scratch() << ")";
        } else AstToCppSource::visit(expr);
        return;
    }
    constexpr string_view operators[]{"+", "-", "!", "~"};
    _emit_array_operation(expr->type(), {expr->operand()}, operators[uint(expr->op())], false, true);
}

void AstToSlangSource::_emit_matrix_constructor(const CallExpr *expr) noexcept {
    const Type *dst = expr->type();
    const Type *src = expr->argument(0)->type();
    const string name = ocarina::format("oc_matrix_construct_{}_{}", dst->hash(), src->hash());
    if (value_helpers_.insert(name).second) {
        SCRATCH_GUARD(storage_functions_)
        _emit_type_name(dst);
        current_scratch() << " " << name << "(";
        _emit_type_name(src);
        current_scratch() << " value) { return ";
        _emit_type_name(dst);
        current_scratch() << "(";
        const uint columns = dst->dimension(), rows = dst->element()->dimension();
        const bool round_half = is_half_value(dst) && !is_half_value(src);
        const bool widen_half = !is_half_value(dst) && is_half_value(src);
        for (uint c = 0; c < columns; ++c) {
            for (uint r = 0; r < rows; ++r) {
                if (c || r) current_scratch() << ", ";
                const auto *scalar = dst->element()->element();
                if (round_half) current_scratch() << half_conversion_prefix(scalar);
                else {
                    _emit_type_name(scalar);
                    current_scratch() << "(";
                }
                if (widen_half) current_scratch() << "oc_half2float(";
                if (src->is_scalar()) {
                    // DSL's scalar matrix constructor initializes the diagonal
                    // of square matrices; rectangular matrices are all zero.
                    current_scratch() << (columns == rows && c == r ? "value" : "0");
                } else if (c < src->dimension() && r < src->element()->dimension()) {
                    current_scratch() << ocarina::format("value[{}][{}]", c, r);
                } else {
                    // DSL's widening constructors embed the source in identity.
                    current_scratch() << (c == r ? "1" : "0");
                }
                if (widen_half) current_scratch() << ")";
                current_scratch() << (round_half ? ")))" : ")");
            }
        }
        current_scratch() << "); }\n";
    }
    current_scratch() << name << "(";
    expr->argument(0)->accept(*this);
    current_scratch() << ")";
}

void AstToSlangSource::_emit_default_value(const Type *type) noexcept {
    if (type->is_matrix()) {
        const uint columns = type->dimension(), rows = type->element()->dimension();
        _emit_type_name(type);
        current_scratch() << "(";
        for (uint c = 0; c < columns; ++c) {
            for (uint r = 0; r < rows; ++r) {
                if (c || r) current_scratch() << ", ";
                current_scratch() << (columns == rows && c == r ? "1" : "0");
            }
        }
        current_scratch() << ")";
    } else if (type->is_array() || type->is_structure()) {
        current_scratch() << "{";
        const uint count = type->is_array() ? type->dimension() : uint(type->members().size());
        for (uint i = 0; i < count; ++i) {
            if (i) current_scratch() << ", ";
            _emit_default_value(type->is_array() ? type->element() : type->members()[i]);
        }
        current_scratch() << "}";
    } else {
        current_scratch() << "{}";
    }
}

void AstToSlangSource::visit(const SubscriptExpr *expr) noexcept {
    if (!_is_storage_reference(expr)) {
        AstToCppSource::visit(expr);
        return;
    }
    _emit_storage_load(expr);
}

void AstToSlangSource::visit(const MemberExpr *expr) noexcept {
    size_t parameter_offset = 0u;
    if (!expr->type()->is_structure() && !expr->type()->is_array() &&
        _lazy_parameter_offset(expr, parameter_offset)) {
        _emit_parameter_load(expr->type(), parameter_offset);
        return;
    }
    if (!_is_storage_reference(expr)) {
        AstToCppSource::visit(expr);
        return;
    }
    _emit_storage_load(expr);
}

void AstToSlangSource::visit(const RefExpr *expr) noexcept {
    const Variable &var = expr->variable();
    if (var.tag() == Variable::Tag::RASTER_POSITION) {
        current_scratch() << "oc_output.position";
        return;
    }
    if (var.tag() == Variable::Tag::RASTER_TARGET) {
        current_scratch() << "oc_output.target" << static_cast<int>(var.output_index());
        return;
    }
    if (_is_storage_reference(expr)) _emit_storage_load(expr);
    else AstToCppSource::visit(expr);
}

bool AstToSlangSource::_lazy_parameter_offset(const Expression *expr, size_t &offset) noexcept {
    if (&current_function() != lazy_parameter_function_) return false;
    if (expr->tag() == Expression::Tag::REF) {
        const auto *ref = static_cast<const RefExpr *>(expr);
        if (ref->context() != lazy_parameter_function_) return false;
        const auto iter = lazy_parameter_offsets_.find(ref->variable().uid());
        if (iter == lazy_parameter_offsets_.end()) return false;
        offset = iter->second;
        return true;
    }
    if (expr->tag() != Expression::Tag::MEMBER) return false;
    const auto *member = static_cast<const MemberExpr *>(expr);
    if (member->is_swizzle() || !member->parent()->type()->is_structure() ||
        !_lazy_parameter_offset(member->parent(), offset)) return false;
    const auto members = member->parent()->type()->members();
    size_t member_offset = 0u;
    for (uint i = 0u; i <= member->member_index(); ++i) {
        member_offset = mem_offset(member_offset, members[i]->alignment());
        if (i != member->member_index()) member_offset += members[i]->size();
    }
    offset += member_offset;
    return true;
}

void AstToSlangSource::_emit_storage_load(const Expression *expr) noexcept {
    const Type *type = expr->type();
    if (requires_storage_helper(type)) {
        _emit_storage_functions(type);
        current_scratch() << ocarina::format("oc_storage_load_{}(", type->hash());
        _emit_storage_address(expr);
        current_scratch() << ")";
    } else {
        current_scratch() << "(*(";
        _emit_type_name(type);
        current_scratch() << "*)(";
        _emit_storage_address(expr);
        current_scratch() << "))";
    }
}

bool AstToSlangSource::_is_storage_reference(const Expression *expr) const noexcept {
    switch (expr->tag()) {
        case Expression::Tag::REF:
            return storage_reference_arguments_.contains(static_cast<const RefExpr *>(expr)->variable().uid());
        case Expression::Tag::SUBSCRIPT: {
            const auto *subscript = static_cast<const SubscriptExpr *>(expr);
            return subscript->range()->type()->is_buffer() || _is_storage_reference(subscript->range());
        }
        case Expression::Tag::MEMBER: {
            const auto *member = static_cast<const MemberExpr *>(expr);
            // A multi-component swizzle is not necessarily contiguous in storage.
            return (!member->is_swizzle() || member->swizzle_size() == 1) &&
                   _is_storage_reference(member->parent());
        }
        case Expression::Tag::CALL: {
            const auto op = static_cast<const CallExpr *>(expr)->call_op();
            return op == CallOp::BYTE_BUFFER_READ || op == CallOp::BINDLESS_ARRAY_BUFFER_READ ||
                   op == CallOp::BINDLESS_ARRAY_BYTE_BUFFER_READ;
        }
        default: return false;
    }
}

void AstToSlangSource::_emit_storage_address(const Expression *expr) noexcept {
    if (expr->tag() == Expression::Tag::REF) {
        const auto &variable = static_cast<const RefExpr *>(expr)->variable();
        OC_ASSERT(storage_reference_arguments_.contains(variable.uid()));
        current_scratch() << "oc_ref_address_" << variable.final_name();
    } else if (expr->tag() == Expression::Tag::SUBSCRIPT) {
        const auto *subscript = static_cast<const SubscriptExpr *>(expr);
        if (subscript->range()->type()->is_buffer()) {
            _emit_buffer_address(subscript);
            return;
        }
        current_scratch() << "(";
        _emit_storage_address(subscript->range());
        const Type *range_type = subscript->range()->type();
        subscript->for_each_index([&](const Expression *index) {
            current_scratch() << " + uint64_t(";
            index->accept(*this);
            current_scratch() << ocarina::format(") * {}u", range_type->element()->size());
            range_type = range_type->element();
        });
        current_scratch() << ")";
    } else if (expr->tag() == Expression::Tag::MEMBER) {
        const auto *member = static_cast<const MemberExpr *>(expr);
        size_t offset = 0;
        if (member->is_swizzle()) {
            offset = member->swizzle_index(0) * member->parent()->type()->element()->size();
        } else {
            const auto members = member->parent()->type()->members();
            for (uint i = 0; i <= member->member_index(); ++i) {
                offset = mem_offset(offset, members[i]->alignment());
                if (i != member->member_index()) offset += members[i]->size();
            }
        }
        current_scratch() << "(";
        _emit_storage_address(member->parent());
        current_scratch() << ocarina::format(" + {}u)", offset);
    } else {
        const auto *call = static_cast<const CallExpr *>(expr);
        if (call->call_op() == CallOp::BYTE_BUFFER_READ) {
            current_scratch() << "(";
            call->argument(0)->accept(*this);
            current_scratch() << ".handle + ";
            call->argument(0)->accept(*this);
            current_scratch() << ".offset + uint64_t(";
            call->argument(1)->accept(*this);
            current_scratch() << "))";
        } else {
            current_scratch() << "oc_bindless_buffer_address(";
            for (uint i = 0; i < 3; ++i) {
                call->argument(i)->accept(*this);
                current_scratch() << ", ";
            }
            current_scratch() << ocarina::format("{}u)",
                call->call_op() == CallOp::BINDLESS_ARRAY_BYTE_BUFFER_READ ? 1u : call->type()->size());
        }
    }
}

void AstToSlangSource::_emit_buffer_address(const SubscriptExpr *expr) noexcept {
    current_scratch() << "(";
    expr->range()->accept(*this);
    current_scratch() << ".handle + uint64_t(";
    expr->range()->accept(*this);
    current_scratch() << ocarina::format(".offset) * {}u", expr->range()->type()->element()->size());
    const Type *range_type = expr->range()->type();
    expr->for_each_index([&](const Expression *index) {
        current_scratch() << " + uint64_t(";
        index->accept(*this);
        current_scratch() << ocarina::format(") * {}u", range_type->element()->size());
        range_type = range_type->element();
    });
    current_scratch() << ")";
}

void AstToSlangSource::_emit_converted_value(const Type *target, const Expression *value) noexcept {
    const bool half = needs_half_assignment_rounding(target, value);
    const bool widen_half = !is_half_value(target) && is_half_value(value->type());
    const bool convert = !half && target != value->type() && target->is_basic() && value->type()->is_basic();
    if (half) current_scratch() << half_conversion_prefix(target);
    else if (convert) {
        _emit_type_name(target);
        current_scratch() << "(";
    }
    if (widen_half) current_scratch() << "oc_half2float(";
    value->accept(*this);
    if (widen_half) current_scratch() << ")";
    if (half) current_scratch() << ")))";
    else if (convert) current_scratch() << ")";
}

void AstToSlangSource::visit(const IfStmt *stmt) noexcept {
    if (pruned_ && stmt->has_condition_detector()) {
        _emit_pruned_if(stmt);
        return;
    }
    current_scratch() << "if (";
    _emit_converted_value(Type::of<bool>(), stmt->condition());
    current_scratch() << ") ";
    stmt->true_branch()->accept(*this);
    const auto *false_branch = stmt->false_branch();
    const Statement *first_statement = nullptr;
    size_t statement_count = 0u;
    for (const Statement *statement : false_branch->statements()) {
        if (_should_emit_statement(statement)) {
            if (first_statement == nullptr) first_statement = statement;
            ++statement_count;
        }
    }
    if (statement_count == 0u) return;
    current_scratch() << " else ";
    if (statement_count == 1u && first_statement->tag() == Statement::Tag::IF && false_branch->local_vars().empty()) {
        first_statement->accept(*this);
    } else false_branch->accept(*this);
}

void AstToSlangSource::visit(const LoopStmt *stmt) noexcept {
    current_scratch() << "while (true) ";
    stmt->body()->accept(*this);
}

void AstToSlangSource::visit(const AssignStmt *stmt) noexcept {
    const auto *lhs = stmt->lhs();
    auto emit_rhs = [&] { _emit_converted_value(lhs->type(), stmt->rhs()); };
    if (_is_storage_reference(lhs)) {
        const Type *type = lhs->type();
        _emit_storage_functions(type);
        current_scratch() << ocarina::format("oc_storage_store_{}(", type->hash());
        _emit_storage_address(lhs);
        current_scratch() << ", ";
        emit_rhs();
        current_scratch() << ")";
        return;
    }
    if (lhs->tag() == Expression::Tag::MEMBER) {
        const auto *member = static_cast<const MemberExpr *>(lhs);
        if (member->is_swizzle() && _is_storage_reference(member->parent())) {
            // Evaluate the RHS once before updating any component (e.g. xy = yx).
            current_scratch() << "{ uint64_t oc_storage_base = ";
            _emit_storage_address(member->parent());
            current_scratch() << "; ";
            _emit_type_name(lhs->type());
            current_scratch() << " oc_storage_value = ";
            emit_rhs();
            current_scratch() << "; ";
            const Type *type = member->parent()->type()->element();
            _emit_storage_functions(type);
            for (int i = 0; i < member->swizzle_size(); ++i) {
                current_scratch() << ocarina::format("oc_storage_store_{}(oc_storage_base + {}u, oc_storage_value[{}]); ",
                    type->hash(), member->swizzle_index(i) * type->size(), i);
            }
            current_scratch() << "}";
            return;
        }
    }
    lhs->accept(*this);
    current_scratch() << " = ";
    emit_rhs();
}

void AstToSlangSource::visit(const ReturnStmt *stmt) noexcept {
    if (pruned_emitting_branch_) {
        // Bare DSL returns inside a branch function report early termination to
        // the caller; non-bare returns were rejected by branch validation.
        OC_ERROR_IF(!pruned_branch_returns_ || stmt->expression() != nullptr,
                    "Branch-pruned return is only supported as a bare return");
        current_scratch() << "return true;";
        return;
    }
    if (!is_raster_entry(current_function())) {
        AstToCppSource::visit(stmt);
        return;
    }
    const Variable *output = current_function().output_var();
    if (is_pipeline_vertex()) {
        if (stmt->expression() != nullptr) {
            OC_ERROR_IF(output == nullptr, "Vertex shader varying has no OUTPUT variable");
            _emit_type_name(output->type());
            current_scratch() << " oc_raster_result = ";
            stmt->expression()->accept(*this);
            current_scratch() << ";";
            _emit_newline();
            _emit_indent();
            current_scratch() << "oc_output.varying = oc_raster_result;";
            _emit_newline();
            _emit_indent();
        }
        current_scratch() << "return oc_output;";
        return;
    }
    if (stmt->expression() == nullptr) {
        current_scratch() << "return oc_output;";
        return;
    }
    OC_ERROR_IF(output == nullptr, "Raster kernel return requires an OUTPUT expression");
    current_scratch() << "oc_output.";
    _emit_variable_name(*output);
    current_scratch() << " = ";
    stmt->expression()->accept(*this);
    current_scratch() << "; return oc_output;";
}

void AstToSlangSource::_emit_storage_fields(const Type *type, size_t offset,
                                           const string &value, bool load,
                                           size_t root_alignment) noexcept {
    const size_t vector_alignment = storage_vector_alignment(type);
    if (vector_alignment != 0u && root_alignment >= vector_alignment && offset % vector_alignment == 0u) {
        const string pointer = ocarina::format("oc_storage_vector_pointer_{}", offset);
        _emit_indent();
        _emit_type_name(type);
        current_scratch() << "* " << pointer << " = (";
        _emit_type_name(type);
        current_scratch() << ocarina::format("*)(address + {}u);\n", offset);
        if (load) {
            current_scratch() << value << " = spirv_asm { result : $$";
            _emit_type_name(type);
            current_scratch() << ocarina::format(" = OpLoad ${} Aligned {} }};\n", pointer, vector_alignment);
        } else {
            const string copied_value = ocarina::format("oc_storage_vector_value_{}", offset);
            _emit_type_name(type);
            current_scratch() << " " << copied_value << " = " << value << ";\n";
            current_scratch() << ocarina::format("spirv_asm {{ OpStore ${} ${} Aligned {} }};\n",
                pointer, copied_value, vector_alignment);
        }
    } else if (type->is_structure()) {
        size_t member_offset = 0;
        for (uint i = 0; i < type->members().size(); ++i) {
            const Type *member = type->members()[i];
            member_offset = mem_offset(member_offset, member->alignment());
            Scratch name;
            { SCRATCH_GUARD(name) _emit_member_name(type, i); }
            _emit_storage_fields(member, offset + member_offset, value + "." + name.c_str(), load, root_alignment);
            member_offset += member->size();
        }
    } else if (type->is_array() || type->is_vector() || type->is_matrix()) {
        for (uint i = 0; i < type->dimension(); ++i)
            _emit_storage_fields(type->element(), offset + i * type->element()->size(),
                                 value + ocarina::format("[{}]", i), load);
    } else {
        const bool boolean = type->tag() == Type::Tag::BOOL;
        _emit_indent();
        if (load) current_scratch() << value << " = ";
        current_scratch() << "*(";
        if (boolean) current_scratch() << "uint8_t";
        else _emit_type_name(type);
        current_scratch() << ocarina::format("*)(address + {}u)", offset);
        if (load) {
            if (boolean) current_scratch() << " != 0";
        } else {
            current_scratch() << " = ";
            if (boolean) current_scratch() << "uint8_t(";
            current_scratch() << value;
            if (boolean) current_scratch() << ")";
        }
        current_scratch() << ";";
        _emit_newline();
    }
}

void AstToSlangSource::_emit_storage_functions(const Type *type) noexcept {
    if (!storage_types_.insert(type).second) return;
    SCRATCH_GUARD(storage_functions_)
    _emit_type_name(type);
    current_scratch() << ocarina::format(" oc_storage_load_{}(uint64_t address) {{\n", type->hash());
    _emit_type_name(type);
    current_scratch() << " value;\n";
    const size_t alignment = storage_vector_root_alignment(type, 0u);
    const bool vectorized = alignment != 0u;
    auto emit_fields = [&](bool load) {
        if (vectorized) {
            // Helpers also serve byte-buffer accesses, whose root address need
            // not obey the type's alignment. Only the checked path may issue
            // native vector operations; its members retain their host offsets.
            current_scratch() << ocarina::format("if ((address & {}ull) == 0ull) {{\n", alignment - 1u);
            _emit_storage_fields(type, 0u, "value", load, alignment);
            current_scratch() << "} else {\n";
        }
        _emit_storage_fields(type, 0u, "value", load);
        if (vectorized) current_scratch() << "}\n";
    };
    emit_fields(true);
    current_scratch() << "return value;\n}\n";
    current_scratch() << ocarina::format("void oc_storage_store_{}(uint64_t address, ", type->hash());
    _emit_type_name(type);
    current_scratch() << " value) {\n";
    emit_fields(false);
    current_scratch() << "}\n";
}

void AstToSlangSource::visit(const BinaryExpr *expr) noexcept {
    constexpr string_view operators[]{"+", "-", "*", "/", "%", "&", "|", "^", "<<", ">>",
                                       "&&", "||", "<", ">", "<=", ">=", "==", "!="};
    const Type *element = expr->type();
    while (element->is_array() || element->is_vector()) element = element->element();
    const bool signed_remainder = expr->op() == BinaryOp::MOD &&
                                  (element->tag() == Type::Tag::INT || element->tag() == Type::Tag::SHORT ||
                                   element->tag() == Type::Tag::CHAR);
    if (expr->type()->is_array()) {
        _emit_array_operation(expr->type(), {expr->lhs(), expr->rhs()},
                              signed_remainder ? "oc_srem" : operators[uint(expr->op())], !signed_remainder);
        return;
    }
    if (expr->op() == BinaryOp::AND || expr->op() == BinaryOp::OR) {
        current_scratch() << "(";
        _emit_converted_value(expr->type(), expr->lhs());
        current_scratch() << (expr->op() == BinaryOp::AND ? " && " : " || ");
        _emit_converted_value(expr->type(), expr->rhs());
        current_scratch() << ")";
        return;
    }
    if (signed_remainder) {
        current_scratch() << "oc_srem(";
        expr->lhs()->accept(*this);
        current_scratch() << ", ";
        expr->rhs()->accept(*this);
        current_scratch() << ")";
        return;
    }
    // Slang `*` on matrices is component-wise. ocarina matrices are column-major
    // (m[i] is column i) while Slang indexes rows, so the emitted matrix is the
    // transpose of the ocarina one and every matrix product swaps its operands.
    const Type *lhs = expr->lhs()->type();
    const Type *rhs = expr->rhs()->type();
    auto is_floating_scalar = [](const Type *type) {
        return type->tag() == Type::Tag::FLOAT || type->tag() == Type::Tag::REAL || type->tag() == Type::Tag::HALF;
    };
    const bool promote_lhs = lhs->tag() == Type::Tag::BOOL && is_floating_scalar(rhs);
    const bool promote_rhs = rhs->tag() == Type::Tag::BOOL && is_floating_scalar(lhs);
    if (promote_lhs || promote_rhs) {
        // A comparison's result is bool, but its operands still use numeric
        // promotion. Convert only the boolean operand; keep numeric shapes
        // and integer promotion rules unchanged.
        current_scratch() << "(";
        if (promote_lhs) _emit_converted_value(rhs, expr->lhs());
        else expr->lhs()->accept(*this);
        current_scratch() << " " << operators[uint(expr->op())] << " ";
        if (promote_rhs) _emit_converted_value(lhs, expr->rhs());
        else expr->rhs()->accept(*this);
        current_scratch() << ")";
        return;
    }
    bool matrix_product = expr->op() == BinaryOp::MUL &&
                          (lhs->is_matrix() || rhs->is_matrix()) &&
                          !lhs->is_scalar() && !rhs->is_scalar();
    if (!matrix_product) {
        AstToCppSource::visit(expr);
        return;
    }
    current_scratch() << "mul(";
    expr->rhs()->accept(*this);
    current_scratch() << ", ";
    expr->lhs()->accept(*this);
    current_scratch() << ")";
}

void AstToSlangSource::visit(const CastExpr *expr) noexcept {
    if (expr->cast_op() == CastOp::STATIC && is_half_value(expr->type()) && !is_half_value(expr->expression()->type())) {
        current_scratch() << half_conversion_prefix(expr->type());
        if (is_integer_value(expr->expression()->type())) current_scratch() << "oc_integer_to_float(";
        expr->expression()->accept(*this);
        if (is_integer_value(expr->expression()->type())) current_scratch() << ")";
        current_scratch() << ")))";
        return;
    }
    switch (expr->cast_op()) {
        case CastOp::STATIC:
            _emit_type_name(expr->type());
            current_scratch() << "(";
            if (!is_half_value(expr->type()) && is_half_value(expr->expression()->type())) {
                current_scratch() << "oc_half2float(";
                expr->expression()->accept(*this);
                current_scratch() << "))";
                return;
            }
            break;
        case CastOp::BITWISE:
            current_scratch() << "bit_cast<";
            _emit_type_name(expr->type());
            current_scratch() << " >(";
            break;
    }
    expr->expression()->accept(*this);
    current_scratch() << ")";
}

void AstToSlangSource::visit(const LiteralExpr *expr) noexcept {
    // Every non-bool literal is wrapped in its Slang type, so half, 8/16/64-bit
    // and unsigned literals never depend on suffix inference.
    auto print_scalar = [this]<typename T>(T v, string_view name) {
        if constexpr (std::is_same_v<T, bool>) {
            current_scratch() << (v ? "true" : "false");
            return;
        }
        current_scratch() << name << "(";
        if constexpr (ocarina::is_floating_point_v<T> || std::is_same_v<T, half>) {
            float f = static_cast<float>(v);
            if (std::isnan(f)) [[unlikely]] {
                OC_ERROR("nan error!");
            } else if (std::isinf(f)) {
                current_scratch() << (f < 0.f ? "asfloat(0xff800000u)" : "asfloat(0x7f800000u)");
            } else {
                current_scratch() << f;
            }
        } else if constexpr (sizeof(T) == 8) {
            current_scratch() << ocarina::format("{}{}", v, std::is_signed_v<T> ? "ll" : "ull");
        } else if constexpr (std::is_signed_v<T>) {
            current_scratch() << static_cast<int>(v);
        } else {
            current_scratch() << static_cast<uint>(v);
        }
        current_scratch() << ")";
    };
    // By value, like detail::LiteralPrinter: Vector/Matrix indexing may be non-const.
    auto print_vector = [&]<typename V>(V v, const Type *type) {
        constexpr auto dim = ocarina::vector_dimension_v<V>;
        string element = slang_type_name(type->element()->name());
        current_scratch() << slang_type_name(type->name()) << "(";
        for (size_t i = 0; i < dim; ++i) {
            print_scalar(v[i], element);
            if (i + 1 < dim) current_scratch() << ",";
        }
        current_scratch() << ")";
    };
    // Columns are passed in ocarina order, consistent with the transposed
    // matrix convention described in visit(BinaryExpr).
    auto print_matrix = [&]<typename T, size_t N, size_t M>(Matrix<T, N, M> m, const Type *type) {
        current_scratch() << slang_type_name(type->name()) << "(";
        for (size_t i = 0; i < M; ++i) {
            print_vector(m[i], type->element());
            if (i + 1 < M) current_scratch() << ",";
        }
        current_scratch() << ")";
    };
    const Type *type = expr->type();
    ocarina::visit(
        [&]<typename T>(const T &v) {
            const Type *t = type != nullptr ? type : Type::of<T>();
            if constexpr (ocarina::is_scalar_v<T>) {
                print_scalar(v, slang_type_name(t->name()));
            } else if constexpr (ocarina::is_vector_v<T>) {
                print_vector(v, t);
            } else {
                print_matrix(v, t);
            }
        },
        expr->value());
}

// ── Types and declarations ───────────────────────────────────────────────────

void AstToSlangSource::visit(const Type *type) noexcept {
    // Slang has neither alignas nor brace member initializers.
    if (!type->is_structure() ||
        has_generated(type) ||
        type->is_builtin_struct()) {
        return;
    }
    current_scratch() << "struct ";
    _emit_struct_name(type);
    current_scratch() << " {";
    _emit_newline();
    indent_inc();
    size_t offset = 0;
    for (int i = 0; i < static_cast<int>(type->members().size()); ++i) {
        const Type *member = type->members()[i];
        offset = mem_offset(offset, member->alignment());
        _emit_indent();
        current_scratch() << ocarina::format("[[vk::offset({})]] ", offset);
        _emit_type_name(member);
        offset += member->size();
        _emit_space();
        _emit_member_name(type, i);
        current_scratch() << ";";
        _emit_newline();
    }
    indent_dec();
    current_scratch() << "};";
    _emit_newline();
    add_generated(type);
}

void AstToSlangSource::_emit_variable_define(const Variable &v) noexcept {
    if (storage_reference_arguments_.contains(v.uid())) {
        current_scratch() << "uint64_t oc_ref_address_" << v.final_name();
        return;
    }
    // inout has copy-in/copy-out semantics and may assume non-aliasing. __ref
    // preserves DSL reference semantics for overlapping local arguments.
    if (v.tag() == Variable::Tag::REFERENCE && !v.type()->is_buffer()) {
        current_scratch() << "__ref ";
    }
    _emit_type_name(v.type());
    _emit_space();
    _emit_variable_name(v);
}

void AstToSlangSource::_emit_local_var_define(const ScopeStmt *scope) noexcept {
    for (const auto &var : scope->local_vars()) {
        _emit_indent();
        _emit_variable_define(var);
        // DSL matrix default constructors produce identity, including matrices
        // nested in aggregates. Slang's empty initializer would zero them.
        if (var.type()->tag() != Type::Tag::ACCEL) {
            current_scratch() << " = ";
            _emit_default_value(var.type());
        }
        current_scratch() << ";";
        _emit_newline();
    }
}

void AstToSlangSource::_emit_type_name(const Type *type) noexcept {
    if (type == nullptr) {
        current_scratch() << "void";
        return;
    }
    switch (type->tag()) {
        case Type::Tag::BOOL:
        case Type::Tag::FLOAT:
        case Type::Tag::REAL:
        case Type::Tag::HALF:
        case Type::Tag::INT:
        case Type::Tag::UINT:
        case Type::Tag::UCHAR:
        case Type::Tag::CHAR:
        case Type::Tag::SHORT:
        case Type::Tag::USHORT:
        case Type::Tag::ULONG:
        case Type::Tag::VECTOR:
        case Type::Tag::MATRIX:
            current_scratch() << slang_type_name(type->name());
            break;
        case Type::Tag::ARRAY:
            // Type-first array syntax works for parameters, locals, members and returns.
            _emit_type_name(type->element());
            current_scratch() << "[" << type->dimension() << "]";
            break;
        case Type::Tag::STRUCTURE:
            _emit_struct_name(type);
            break;
        case Type::Tag::BUFFER:
            // The space keeps nested generics from lexing as `>>`.
            current_scratch() << "OCBuffer<";
            _emit_type_name(type->element());
            current_scratch() << " >";
            break;
        case Type::Tag::BYTE_BUFFER:
            current_scratch() << "OCBuffer<uint8_t>";
            break;
        case Type::Tag::TEXTURE3D:
        case Type::Tag::TEXTURE2D:
            current_scratch() << "OCTextureDesc";
            break;
        case Type::Tag::BINDLESS_ARRAY:
            current_scratch() << "OCBindlessArrayDesc";
            break;
        case Type::Tag::ACCEL:
            current_scratch() << "uint64_t";
            break;
        case Type::Tag::NONE:
            break;
    }
}

void AstToSlangSource::_emit_struct_name(const Type *type) noexcept {
    OC_ERROR_IF(type->cname().empty());
    if (type->is_builtin_struct()) {
        current_scratch() << type->simple_cname();
    } else {
        SourceEmitter::_emit_struct_name(type);
    }
}

// ── Kernel interface ─────────────────────────────────────────────────────────
// The 32-byte BDA/dispatch/group-base prefix is followed by packed argument words when the
// true argument extent fits in 128 bytes. Larger argument lists retain BDA.
// Both paths reconstruct values at host ABI offsets, independently of Slang's
// aggregate layout rules.

void AstToSlangSource::_emit_kernel_params(const Function &f) noexcept {
    const VkShaderParameterLayout layout{f, context_.description};
    inline_parameters_ = layout.is_inline();
    uniform_parameter_bytes_ = layout.uniform_bytes;
    current_scratch() << "struct OCPushConstants {";
    _emit_newline();
    indent_inc();
    _emit_indent();
    current_scratch() << "uint64_t params;";
    _emit_newline();
    // Scalars, not uint3: std430 would align a uint3 member to 16 bytes.
    _emit_indent();
    current_scratch() << "uint dim_x;";
    _emit_newline();
    _emit_indent();
    current_scratch() << "uint dim_y;";
    _emit_newline();
    _emit_indent();
    current_scratch() << "uint dim_z;";
    _emit_newline();
    _emit_indent();
    current_scratch() << "uint group_base_x;";
    _emit_newline();
    _emit_indent();
    current_scratch() << "uint group_base_y;";
    _emit_newline();
    _emit_indent();
    current_scratch() << "uint group_base_z;";
    _emit_newline();
    if (inline_parameters_ && layout.inline_word_count()) {
        _emit_indent();
        // Push constants use std430: a scalar uint array has a 4-byte stride.
        current_scratch() << "uint words[" << layout.inline_word_count() << "];";
        _emit_newline();
    }
    indent_dec();
    current_scratch() << "};";
    _emit_newline();
    current_scratch() << "[[vk::push_constant]] OCPushConstants oc_push;";
    _emit_newline();
    if (inline_parameters_) {
        if (layout.inline_word_count()) {
            current_scratch() << "uint oc_param_word(uint offset) { return oc_push.words[offset / 4u]; }";
            _emit_newline();
            current_scratch() << "uint64_t oc_param_u64(uint offset) { return uint64_t(oc_param_word(offset)) | (uint64_t(oc_param_word(offset + 4u)) << 32u); }";
            _emit_newline();
            current_scratch() << "uint oc_param_bits(uint word_offset, uint shift) { return oc_param_word(word_offset) >> shift; }";
            _emit_newline();
        }
    } else {
        current_scratch() << "T oc_param<T>(uint offset) { return *(T *)(oc_push.params + offset); }";
        _emit_newline();
        current_scratch() << "uint oc_param_bits(uint word_offset, uint shift) { return oc_param<uint>(word_offset) >> shift; }";
        _emit_newline();
    }
    if (uniform_parameter_bytes_) {
        current_scratch() << "[[vk::binding(0, 1)]] cbuffer OCReadonlyParameters { uint4 oc_nrd_param_words["
                          << uniform_parameter_bytes_ / 16u << "]; };";
        _emit_newline();
        current_scratch() << "uint oc_nrd_uniform_word(uint offset) { return oc_nrd_param_words[offset / 16u][(offset / 4u) % 4u]; }";
        _emit_newline();
    }
    if (native_pipeline()) return;
    // DSL blockIdx/threadIdx are visible in callables too; mirror them as statics.
    current_scratch() << "static uint3 oc_group_id;";
    _emit_newline();
    current_scratch() << "static uint3 oc_group_thread_id;";
    _emit_newline();
    // Emit the block-linear thread index only when a kernel or callable uses it.
    bool thread_id_used = uses_thread_id_;
    for (const Variable &v : f.builtin_vars()) {
        thread_id_used |= v.tag() == Variable::Tag::THREAD_ID;
    }
    if (thread_id_used) {
        current_scratch() << "uint oc_thread_id(uint3 d_dim) {";
        _emit_newline();
        indent_inc();
        _emit_indent();
        current_scratch() << "uint3 block = uint3(OC_WORKGROUP_X, OC_WORKGROUP_Y, OC_WORKGROUP_Z);";
        _emit_newline();
        _emit_indent();
        auto grid = f.grid_dim();
        if (context_.execution_mode == ShaderExecutionMode::Compute && !f.is_raytracing_kernel() &&
            grid.x && grid.y && grid.z)
            current_scratch() << ocarina::format("uint3 grid = uint3({}u, {}u, {}u);", grid.x, grid.y, grid.z);
        else
            current_scratch() << "uint3 grid = d_dim / block + uint3(d_dim % block != uint3(0u));";
        _emit_newline();
        _emit_indent();
        current_scratch() << "return (oc_group_id.x + oc_group_id.y * grid.x + grid.x * grid.y * oc_group_id.z)"
                             " * (block.x * block.y * block.z)"
                             " + oc_group_thread_id.z * (block.x * block.y)"
                             " + oc_group_thread_id.y * block.x + oc_group_thread_id.x;";
        _emit_newline();
        indent_dec();
        current_scratch() << "}";
        _emit_newline();
    }
}

void AstToSlangSource::_emit_raytracing_param(const Function &) noexcept {
    // Raytracing kernels share the push-constant interface emitted from
    // _emit_function().
}

void AstToSlangSource::_emit_function(const Function &f) noexcept {
    if (has_generated(&f)) return;
    Scratch function_source;
    { SCRATCH_GUARD(function_source) _emit_function_body(f); }
    current_scratch() << storage_functions_;
    storage_functions_.clear();
    current_scratch() << function_source;
}

void AstToSlangSource::_emit_function_body(const Function &f) noexcept {
    if (has_generated(&f)) {
        return;
    }
    // Builtin-var emission needs the active function in current_function().
    FUNCTION_GUARD(f)
    if (f.is_callable()) {
        AstToCppSource::_emit_function(f);
        return;
    }
    if (is_raster_entry(f)) {
        OC_ERROR_IF(!f.shared_vars().empty(), "Raster entry points cannot use shared()");
        if (is_pipeline_vertex() || is_pipeline_fragment()) {
            _emit_raster_pipeline_interfaces(f);
            current_scratch() << (is_pipeline_vertex() ? "[shader(\"vertex\")]" : "[shader(\"fragment\")]");
            _emit_newline();
            current_scratch() << (is_pipeline_vertex() ? "OcarinaVertexOutput" : "OcarinaFragmentOutput")
                              << " main";
            _emit_arguments(f);
            _emit_body(f);
            add_generated(&f);
            _emit_newline();
            return;
        }
        _emit_raster_interfaces(f);
        current_scratch() << "[shader(\"fragment\")]";
        _emit_newline();
        current_scratch() << "OcarinaFragmentOutput main";
        _emit_arguments(f);
        _emit_body(f);
        add_generated(&f);
        _emit_newline();
        return;
    }
    _emit_kernel_params(f);
    // Values declared outside the kernel are uniforms for every entry kind; a
    // compute/raytracing entry reads them from the set 2 block emitted here.
    _emit_uniform_block(f);
    for (const auto &var : f.shared_vars()) {
        current_scratch() << "groupshared ";
        _emit_variable_define(var);
        current_scratch() << ";";
        _emit_newline();
    }
    const auto policy = f.storage_policy();
    _emit_comment(ocarina::format("compile policy: policy={}, allow_real_in_storage={}",
                                  precision_policy_name(policy.policy),
                                  policy.allow_real_in_storage ? "true" : "false"));
    _emit_newline();
    if (native_pipeline()) {
        current_scratch() << "[shader(\"raygeneration\")]";
    } else {
        current_scratch() << "[shader(\"compute\")] [numthreads(OC_WORKGROUP_X, OC_WORKGROUP_Y, OC_WORKGROUP_Z)]";
    }
    _emit_newline();
    current_scratch() << "void main";
    _emit_arguments(f);
    _emit_body(f);
    add_generated(&f);
    _emit_newline();
}

void AstToSlangSource::_emit_arguments(const Function &f) noexcept {
    current_scratch() << "(";
    if (is_raster_entry(f)) {
        if (is_pipeline_vertex()) {
            if (!f.input_vars().empty()) current_scratch() << "OcarinaVertexInput oc_input";
        } else if (is_pipeline_fragment()) {
            if (!f.input_vars().empty()) current_scratch() << "OcarinaFragmentInput oc_input";
        } else if (!f.input_vars().empty()) {
            current_scratch() << "OcarinaFragmentInput oc_input";
        }
    } else if (f.is_kernel() && !native_pipeline()) {
        // Kernel arguments come from the push-constant blob, not entry parameters.
        current_scratch() << "uint3 oc_dispatch_thread_id : SV_DispatchThreadID, "
                             "uint3 oc_group_id_in : SV_GroupID, "
                             "uint3 oc_group_thread_id_in : SV_GroupThreadID";
    } else if (f.is_callable()) {
        for (const auto &v : f.all_arguments()) {
            _emit_argument(v);
        }
        current_scratch() << "uint3 d_dim,";
        _emit_newline();
        current_scratch() << "uint3 d_idx";
    }
    current_scratch() << ")";
}

void AstToSlangSource::_emit_raster_interfaces(const Function &f) noexcept {
    const auto inputs = f.input_vars();
    const auto uniforms = f.uniform_vars();
    const Variable *output = f.output_var();
    OC_ERROR_IF(output == nullptr, "Raster kernel has no OUTPUT variable");
    auto require_value_type = [](const Variable &var, string_view role) {
        OC_ERROR_IF(!var.type()->is_basic(),
                    "Raster ", role, " '", var.final_name(),
                    "' must be a scalar/vector/matrix value");
    };

    if (!uniforms.empty()) {
        current_scratch() << "struct OcarinaUniforms {";
        _emit_newline();
        indent_inc();
        for (const Variable &var : uniforms) {
            require_value_type(var, "uniform");
            _emit_indent();
            _emit_type_name(var.type());
            _emit_space();
            _emit_variable_name(var);
            current_scratch() << ";";
            _emit_newline();
        }
        indent_dec();
        current_scratch() << "};";
        _emit_newline();
        current_scratch() << "[[vk::push_constant]] ConstantBuffer<OcarinaUniforms> oc_uniforms;";
        _emit_newline();
    }

    if (!inputs.empty()) {
        current_scratch() << "struct OcarinaFragmentInput {";
        _emit_newline();
        indent_inc();
        uint semantic = 0u;
        for (const Variable &var : inputs) {
            require_value_type(var, "input");
            _emit_indent();
            _emit_type_name(var.type());
            _emit_space();
            _emit_variable_name(var);
            current_scratch() << " : TEXCOORD" << static_cast<int>(semantic++) << ";";
            _emit_newline();
        }
        indent_dec();
        current_scratch() << "};";
        _emit_newline();
    }

    require_value_type(*output, "output");
    current_scratch() << "struct OcarinaFragmentOutput {";
    _emit_newline();
    indent_inc();
    _emit_indent();
    _emit_type_name(output->type());
    _emit_space();
    _emit_variable_name(*output);
    current_scratch() << " : SV_Target0;";
    _emit_newline();
    indent_dec();
    current_scratch() << "};";
    _emit_newline();
}

void AstToSlangSource::_emit_raster_pipeline_interfaces(const Function &f) noexcept {
    OC_ERROR_IF(raster_pipeline_uniforms_ == nullptr,
                "Raster pipeline code generation is missing its shared uniform list");
    auto require_value_type = [](const Variable &var, string_view role) {
        OC_ERROR_IF(!var.type()->is_basic(),
                    "Raster ", role, " '", var.final_name(),
                    "' must be a scalar/vector/matrix value");
    };

    const bool has_resources = raster_pipeline_resources_ != nullptr && !raster_pipeline_resources_->empty();
    if (!raster_pipeline_uniforms_->empty()) {
        current_scratch() << "struct OcarinaUniforms {";
        _emit_newline();
        indent_inc();
        for (const Variable &var : *raster_pipeline_uniforms_) {
            require_value_type(var, "uniform");
            _emit_indent();
            _emit_type_name(var.type());
            _emit_space();
            _emit_variable_name(var);
            current_scratch() << ";";
            _emit_newline();
        }
        indent_dec();
        current_scratch() << "};";
        _emit_newline();
        current_scratch() << "[[vk::push_constant]] ConstantBuffer<OcarinaUniforms> oc_uniforms;";
        _emit_newline();
    }
    // Captured textures/buffers keep their descriptors in a uniform buffer at
    // set 1, mirroring the compute API's read-only parameter block, so the
    // number of resources is not limited by the push-constant budget.
    if (has_resources) {
        current_scratch() << "struct OcarinaResources {";
        _emit_newline();
        indent_inc();
        for (const Variable &var : *raster_pipeline_resources_) {
            _emit_indent();
            _emit_type_name(var.type());
            _emit_space();
            _emit_variable_name(var);
            current_scratch() << ";";
            _emit_newline();
        }
        indent_dec();
        current_scratch() << "};";
        _emit_newline();
        current_scratch() << "[[vk::binding(0, 1)]] ConstantBuffer<OcarinaResources> oc_resources;";
        _emit_newline();
    }
    const auto inputs = f.input_vars();
    if (is_pipeline_vertex()) {
        if (!inputs.empty()) {
            current_scratch() << "struct OcarinaVertexInput {";
            _emit_newline();
            indent_inc();
            uint texcoord = 0u;
            for (size_t i = 0u; i < inputs.size(); ++i) {
                const Variable &var = inputs[i];
                require_value_type(var, "input");
                _emit_indent();
                _emit_type_name(var.type());
                _emit_space();
                _emit_variable_name(var);
                if (i == 0u) {
                    current_scratch() << " : POSITION0;";
                } else {
                    current_scratch() << " : TEXCOORD" << static_cast<int>(texcoord++) << ";";
                }
                _emit_newline();
            }
            indent_dec();
            current_scratch() << "};";
            _emit_newline();
        }

        const Variable *position_var = nullptr;
        for (const Variable &var : f.semantic_outputs()) {
            if (var.tag() == Variable::Tag::RASTER_POSITION) {
                position_var = &var;
                break;
            }
        }
        OC_ERROR_IF(position_var == nullptr, "Vertex shader has no position() output");
        current_scratch() << "struct OcarinaVertexOutput {";
        _emit_newline();
        indent_inc();
        _emit_indent();
        _emit_type_name(position_var->type());
        current_scratch() << " position : SV_Position;";
        _emit_newline();
        if (const Variable *varying = f.output_var()) {
            require_value_type(*varying, "varying");
            _emit_indent();
            _emit_type_name(varying->type());
            current_scratch() << " varying : TEXCOORD0;";
            _emit_newline();
        }
        indent_dec();
        current_scratch() << "};";
        _emit_newline();
        return;
    }

    if (!inputs.empty()) {
        current_scratch() << "struct OcarinaFragmentInput {";
        _emit_newline();
        indent_inc();
        uint semantic = 0u;
        for (const Variable &var : inputs) {
            require_value_type(var, "input");
            _emit_indent();
            _emit_type_name(var.type());
            _emit_space();
            _emit_variable_name(var);
            current_scratch() << " : TEXCOORD" << static_cast<int>(semantic++) << ";";
            _emit_newline();
        }
        indent_dec();
        current_scratch() << "};";
        _emit_newline();
    }

    current_scratch() << "struct OcarinaFragmentOutput {";
    _emit_newline();
    indent_inc();
    if (!f.semantic_outputs().empty()) {
        vector<Variable> targets;
        for (const Variable &var : f.semantic_outputs()) {
            if (var.tag() == Variable::Tag::RASTER_TARGET) {
                targets.push_back(var);
            }
        }
        std::sort(targets.begin(), targets.end(), [](const Variable &a, const Variable &b) {
            return a.output_index() < b.output_index();
        });
        OC_ERROR_IF(targets.empty(), "Fragment shader has no target() output");
        for (const Variable &target : targets) {
            require_value_type(target, "fragment target");
            _emit_indent();
            _emit_type_name(target.type());
            _emit_space();
            current_scratch() << "target" << static_cast<int>(target.output_index());
            current_scratch() << " : SV_Target" << static_cast<int>(target.output_index()) << ";";
            _emit_newline();
        }
    } else {
        const Variable *output = f.output_var();
        OC_ERROR_IF(output == nullptr, "Fragment shader has no output");
        require_value_type(*output, "fragment output");
        _emit_indent();
        _emit_type_name(output->type());
        _emit_space();
        _emit_variable_name(*output);
        current_scratch() << " : SV_Target0;";
        _emit_newline();
    }
    indent_dec();
    current_scratch() << "};";
    _emit_newline();
}

void AstToSlangSource::_emit_raster_locals(const Function &f) noexcept {
    const bool vertex_stage = is_pipeline_vertex();
    const char *output_struct = vertex_stage ? "OcarinaVertexOutput" : "OcarinaFragmentOutput";
    for (const Variable &var : f.input_vars()) {
        _emit_indent();
        _emit_type_name(var.type());
        _emit_space();
        _emit_variable_name(var);
        current_scratch() << " = oc_input.";
        _emit_variable_name(var);
        current_scratch() << ";";
        _emit_newline();
    }
    for (const Variable &var : f.uniform_vars()) {
        _emit_indent();
        _emit_type_name(var.type());
        _emit_space();
        _emit_variable_name(var);
        current_scratch() << " = oc_uniforms.";
        _emit_variable_name(var);
        current_scratch() << ";";
        _emit_newline();
    }
    f.for_each_captured_resource([&](const CapturedResource &resource) {
        const Variable &var = resource.expression()->variable();
        _emit_indent();
        _emit_type_name(var.type());
        _emit_space();
        _emit_variable_name(var);
        current_scratch() << " = oc_resources.";
        _emit_variable_name(var);
        current_scratch() << ";";
        _emit_newline();
    });
    _emit_indent();
    // Compute helpers that take storage references also take the dispatch
    // domain for out-of-bounds reporting. A raster stage has no dispatch, so
    // hand them a single-texel domain; bounds-checked reads are not valid here.
    _emit_indent();
    current_scratch() << "uint3 d_dim = uint3(1u, 1u, 1u);";
    _emit_newline();
    _emit_indent();
    current_scratch() << "uint3 d_idx = uint3(0u, 0u, 0u);";
    _emit_newline();
    current_scratch() << output_struct << " oc_output;";
    _emit_newline();
}

void AstToSlangSource::_emit_builtin_vars_define(const Function &f) noexcept {
    if (is_raster_entry(f)) {
        _emit_raster_locals(f);
        return;
    }
    if (f.is_kernel() && !native_pipeline()) {
        _emit_indent();
        current_scratch() << "uint3 oc_group_base = uint3(oc_push.group_base_x, oc_push.group_base_y, oc_push.group_base_z);";
        _emit_newline();
        _emit_indent();
        current_scratch() << "oc_group_id = oc_group_id_in + oc_group_base;";
        _emit_newline();
        _emit_indent();
        current_scratch() << "oc_group_thread_id = oc_group_thread_id_in;";
        _emit_newline();
        _emit_indent();
        current_scratch() << "uint3 d_dim = uint3(oc_push.dim_x, oc_push.dim_y, oc_push.dim_z);";
        _emit_newline();
        _emit_indent();
        current_scratch() << "uint3 d_idx = oc_dispatch_thread_id + oc_group_base * uint3(OC_WORKGROUP_X, OC_WORKGROUP_Y, OC_WORKGROUP_Z);";
        _emit_newline();
        _emit_indent();
        current_scratch() << "if (any(d_idx >= d_dim)) { return; }";
        _emit_newline();
        _emit_kernel_argument_loads(f);
    } else if (f.is_kernel()) {
        _emit_indent();
        current_scratch() << "uint3 d_idx = DispatchRaysIndex();";
        _emit_newline();
        _emit_indent();
        current_scratch() << "uint3 d_dim = DispatchRaysDimensions();";
        _emit_newline();
        _emit_kernel_argument_loads(f);
    }
    for (const Variable &v : f.builtin_vars()) {
        uses_thread_id_ |= v.tag() == Variable::Tag::THREAD_ID;
    }
    AstToCppSource::_emit_builtin_vars_define(f);
}

void AstToSlangSource::_emit_parameter_load(const Type *type, size_t offset) noexcept {
    if (type->tag() == Type::Tag::ACCEL) {
        _emit_parameter_load(Type::of<uint64_t>(), offset);
    } else if (type->is_structure() || type->is_array()) {
        // Reconstruct aggregates using the RHI layout, rather than the shader
        // compiler's storage layout (which may pad arrays and nested records).
        current_scratch() << "{";
        size_t member_offset = 0;
        uint count = type->is_array() ? type->dimension() : static_cast<uint>(type->members().size());
        for (uint i = 0; i < count; ++i) {
            const Type *member = type->is_array() ? type->element() : type->members()[i];
            member_offset = mem_offset(member_offset, member->alignment());
            if (i) current_scratch() << ", ";
            _emit_parameter_load(member, offset + member_offset);
            member_offset += member->size();
        }
        current_scratch() << "}";
    } else if (type->is_vector() || type->is_matrix()) {
        _emit_type_name(type);
        current_scratch() << "(";
        const Type *element = type->element();
        for (uint i = 0; i < type->dimension(); ++i) {
            if (i) current_scratch() << ", ";
            _emit_parameter_load(element, offset + i * element->size());
        }
        current_scratch() << ")";
    } else if (auto scalar = narrow_scalar_load(type, offset); !scalar.empty()) {
        current_scratch() << scalar;
    } else if (uniform_parameter_bytes_ && offset < uniform_parameter_bytes_) {
        OC_ASSERT(offset % 4u == 0u && offset + 4u <= uniform_parameter_bytes_);
        // The selected original NRD SharedConstants contains only float/int/uint
        // scalar leaves. Preserve the existing vector/matrix constructors above.
        switch (type->tag()) {
            case Type::Tag::FLOAT:
            case Type::Tag::REAL:
                current_scratch() << ocarina::format("asfloat(oc_nrd_uniform_word({}u))", offset);
                break;
            case Type::Tag::INT:
                current_scratch() << ocarina::format("asint(oc_nrd_uniform_word({}u))", offset);
                break;
            case Type::Tag::UINT:
                current_scratch() << ocarina::format("oc_nrd_uniform_word({}u)", offset);
                break;
            default:
                OC_ERROR("Unsupported NRD uniform parameter scalar '{}'", type->name());
                break;
        }
    } else if (inline_parameters_) {
        // Resource descriptors have a host ABI distinct from Type::size().
        // Decode their fields explicitly; a push-constant pointer cannot be
        // converted into a PhysicalStorageBuffer pointer.
        auto fields = [&](std::initializer_list<size_t> widths) {
            current_scratch() << "{";
            bool first = true;
            for (size_t width : widths) {
                if (!first) current_scratch() << ", ";
                first = false;
                _emit_parameter_load(width == 8u ? Type::of<uint64_t>() : Type::of<uint>(), offset);
                offset += width;
            }
            current_scratch() << "}";
        };
        switch (type->tag()) {
            case Type::Tag::BUFFER:
            case Type::Tag::BYTE_BUFFER: fields({8u, 4u, 4u, 8u}); break;
            case Type::Tag::TEXTURE2D:
            case Type::Tag::TEXTURE3D: fields({8u, 8u, 4u, 4u}); break;
            case Type::Tag::BINDLESS_ARRAY: fields({8u, 8u, 8u}); break;
            case Type::Tag::ULONG:
                current_scratch() << ocarina::format("oc_param_u64({}u)", offset);
                break;
            case Type::Tag::INT:
                current_scratch() << ocarina::format("asint(oc_param_word({}u))", offset);
                break;
            case Type::Tag::FLOAT:
            case Type::Tag::REAL:
                current_scratch() << ocarina::format("asfloat(oc_param_word({}u))", offset);
                break;
            case Type::Tag::UINT:
                current_scratch() << ocarina::format("oc_param_word({}u)", offset);
                break;
            default:
                OC_ERROR("Unsupported inline Vulkan parameter type '{}'", type->name());
                break;
        }
    } else {
        current_scratch() << "oc_param<";
        _emit_type_name(type);
        current_scratch() << " >(" << ocarina::format("{}u", offset) << ")";
    }
}

void AstToSlangSource::_emit_uniform_block(const Function &f) noexcept {
    const auto uniforms = f.uniform_vars();
    if (uniforms.empty()) return;
    current_scratch() << "struct OcarinaUniforms {";
    _emit_newline();
    indent_inc();
    for (const Variable &var : uniforms) {
        OC_ERROR_IF(!var.type()->is_basic(),
                    "Uniform '", var.final_name(), "' must be a scalar/vector/matrix value");
        _emit_indent();
        _emit_type_name(var.type());
        _emit_space();
        _emit_variable_name(var);
        current_scratch() << ";";
        _emit_newline();
    }
    indent_dec();
    current_scratch() << "};";
    _emit_newline();
    // set 0 is the global bindless set, set 1 the device parameter block; set 2
    // carries the uniform values for compute and raytracing entries.
    current_scratch() << "[[vk::binding(0, 2)]] ConstantBuffer<OcarinaUniforms> oc_uniforms;";
    _emit_newline();
}

void AstToSlangSource::_emit_kernel_argument_loads(const Function &f) noexcept {
    lazy_parameter_function_ = &f;
    lazy_parameter_offsets_.clear();
    VkReadOnlyParameterLeaves reads{f};
    if (!inline_parameters_) reads.statement(f.body());
    if (inline_parameters_ || !reads.complete) reads.candidates.clear();
    // Branch modules receive referenced values as parameters; a deferred
    // aggregate member load would bypass the entry-side variable.
    if (pruned_) reads.candidates.clear();
    // Same order as the host argument blob: arguments, then captured resources.
    size_t offset = 0;
    auto load = [&](const Variable &arg) {
        const Type *type = arg.type();
        size_t size = VulkanComputeDevice::size(type);
        offset = mem_offset(offset, VulkanComputeDevice::alignment(type));
        if (reads.candidates.contains(arg.uid())) {
            lazy_parameter_offsets_.insert(make_pair(arg.uid(), offset));
            _emit_indent();
            _emit_comment(ocarina::format("deferred read-only aggregate {}: {} bytes at offset {}",
                                          arg.final_name(), size, offset));
            _emit_newline();
            offset += size;
            return;
        }
        _emit_indent();
        _emit_type_name(type);
        _emit_space();
        _emit_variable_name(arg);
        current_scratch() << " = ";
        _emit_parameter_load(type, offset);
        current_scratch() << ";";
        _emit_comment(ocarina::format("{} bytes at offset {}", size, offset));
        _emit_newline();
        offset += size;
    };
    for (const Variable &arg : f.arguments()) {
        load(arg);
    }
    f.for_each_captured_resource([&](const CapturedResource &uniform) {
        load(uniform.expression()->variable());
    });
    // Uniforms are not part of the argument blob: their values sit in the set 2
    // block, so read them by name once at entry.
    for (const Variable &uniform : f.uniform_vars()) {
        _emit_indent();
        _emit_type_name(uniform.type());
        _emit_space();
        _emit_variable_name(uniform);
        current_scratch() << " = oc_uniforms.";
        _emit_variable_name(uniform);
        current_scratch() << ";";
        _emit_newline();
    }
}

void AstToSlangSource::_emit_builtin_var(Variable v) noexcept {
    using Tag = Variable::Tag;
    bool group_scoped = v.tag() == Tag::BLOCK_IDX || v.tag() == Tag::THREAD_IDX || v.tag() == Tag::THREAD_ID;
    if (group_scoped && native_pipeline()) {
        OC_ERROR("Slang raygen shaders have no workgroup: block_idx/thread_idx/thread_id are unavailable");
    }
    _emit_type_name(v.type());
    _emit_space();
    _emit_variable_name(v);
    current_scratch() << " = ";
    switch (v.tag()) {
        case Tag::BLOCK_IDX:
            current_scratch() << "oc_group_id";
            break;
        case Tag::THREAD_IDX:
            current_scratch() << "oc_group_thread_id";
            break;
        case Tag::THREAD_ID:
            current_scratch() << "oc_thread_id(d_dim)";
            break;
        case Tag::DISPATCH_IDX:
            current_scratch() << "d_idx";
            break;
        case Tag::DISPATCH_ID:
            current_scratch() << "d_idx.z * d_dim.x * d_dim.y + d_dim.x * d_idx.y + d_idx.x";
            break;
        case Tag::DISPATCH_DIM:
            current_scratch() << "d_dim";
            break;
        default:
            OC_ASSERT(0);
            break;
    }
}

}// namespace ocarina
