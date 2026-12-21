#pragma once

#include "ast/shader_library.h"
#include "stmt_builder.h"
#include "../types/struct.h"

// #include OCARINA_HLSL(shaders/lighting.hlsl) selects its generated proxy.
#define OCARINA_STRINGIZE_(path) #path
#define OCARINA_SHADER(path) OCARINA_STRINGIZE_(path.hpp)
#define OCARINA_GLSL(path) OCARINA_STRINGIZE_(path.hpp)
#define OCARINA_HLSL(path) OCARINA_STRINGIZE_(path.hpp)
#define OCARINA_SLANG(path) OCARINA_STRINGIZE_(path.hpp)

namespace ocarina::detail {

template<typename T>
concept external_value = is_basic_v<expr_value_t<swizzle_decay_t<T>>> ||
                         (is_dsl_v<T> && is_builtin_struct_v<expr_value_t<T>>);

// Generated proxies supply the concrete DSL parameter types and the module's
// qualified symbol. Keep the Eval return intact for expressions in a $for header.
template<typename Ret, typename... Args>
requires((std::is_void_v<Ret> || (is_var_v<Ret> && external_value<Ret>)) && (external_value<Args> && ...))
inline auto external_call(const std::shared_ptr<const ShaderLibrary> &library,
                          string_view qualified_name, const Args &...args) noexcept {
    auto *current = Function::current();
    OC_ERROR_IF(!current || !Function::is_building_ast(), "External call outside a shader: ", qualified_name);
    const auto *expr = current->call_external(
        Type::of<expr_value_t<Ret>>(), library, qualified_name,
        {{Type::of<expr_value_t<swizzle_decay_t<Args>>>(), OC_EXPR(decay_swizzle(args))}...});
    if constexpr (std::is_void_v<Ret>) {
        current->expr_statement(expr);
    } else {
        return eval<Ret>(expr);
    }
}

}// namespace ocarina::detail
