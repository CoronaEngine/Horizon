//
// Created by Zero on 20/06/2022.
//

#pragma once

#include "stmt_builder.h"

#define $source_location ocarina::format("{},{}", __FILE__, __LINE__)

#define $sign_source_location ocarina::comment($source_location);

// Control statements are ordinary C++ statements: the macro declares an RAII
// guard in a `for` header and the user's `{ ... }` block is its body, so no
// lambda is created (and none appears in a debugger's call stack). The guards
// record the same AST nodes the callable builders do.
//   $if (c) { a } $else { b }
//   $if (c) { a } $else $if (d) { b } $else { c }
//   $for (Uint i = 0; i < n; i += 1) { ... }      native for header
//   $while (c) { ... }     $loop { ... }
// A native `else` must not follow `$if` (the branch is recorded on the second
// pass); write `$else { ... }` or `$else $if (...) { ... }` instead.
// A `$if` whose condition is a host-C++ bool expression (no DSL Var) is a
// branch-pruning candidate: the Slang generator emits each branch as a separate
// module and the host re-evaluates the condition at runtime to pick one.
#define $if(...)                                                                                                \
    for (::ocarina::detail::IfContext _oc_if("if: " + $source_location, __VA_ARGS__,                            \
                                             [&]() -> bool {                                                    \
                                                 using OC_IfCondition =                                         \
                                                     std::remove_cvref_t<decltype(__VA_ARGS__)>;                \
                                                 if constexpr (::ocarina::is_dsl_v<OC_IfCondition>) {           \
                                                     return false;                                              \
                                                 } else {                                                       \
                                                     return static_cast<bool>(__VA_ARGS__);                     \
                                                 }                                                              \
                                             });                                                                \
         _oc_if.next();)                                                                                        \
        if (_oc_if.branch())

#define $else else for (::ocarina::detail::ElseContext _oc_else(_oc_if); _oc_else.once();)

#define $comment(...) ::ocarina::comment(#__VA_ARGS__);

#define $switch(...)                                                                               \
    for (::ocarina::detail::SwitchContext _oc_switch("switch: " + $source_location, __VA_ARGS__);  \
         _oc_switch.once();)

#define $case(...)                                                                                 \
    for (::ocarina::detail::CaseContext _oc_case(_oc_switch, "switch case: " + $source_location,   \
                                                 __VA_ARGS__);                                     \
         _oc_case.once();)

#define $break ::ocarina::syntax::break_("break: " + $source_location)
#define $default                                                                                   \
    for (::ocarina::detail::DefaultContext _oc_default(_oc_switch,                                 \
                                                       "default: " + $source_location);            \
         _oc_default.once();)
#define $continue ::ocarina::syntax::continue_("continue: " + $source_location)

#define $super_break ::ocarina::syntax::break_("break: " + $source_location)
#define $super_continue ::ocarina::syntax::continue_("break: " + $source_location)

#define $loop                                                                                      \
    for (::ocarina::detail::LoopContext _oc_loop("loop: " + $source_location); _oc_loop.once();)

#define $while(...)                                                                                \
    for (::ocarina::detail::WhileContext _oc_while("while: " + $source_location); _oc_while.once();) \
        if (_oc_while.begin(__VA_ARGS__))

// The header clauses are written as in C++: `$for (Uint i = 0; i < n; i += 1)`.
// `i` must be a DSL variable (Uint/Int/...) and the condition a device bool
// expression; the step must update that variable (`i += 1`, `i -= 1`, `++i`).
#define $for(...)                                                                                  \
    for (::ocarina::detail::ForContext _oc_for("for: " + $source_location); _oc_for.once();)        \
        for (__VA_ARGS__)                                                                          \
            if (::ocarina::detail::ForBodyGuard _oc_for_body = _oc_for)

#define $return(...) ::ocarina::return_(__VA_ARGS__)

#define $scope                                                                                     \
    for (::ocarina::detail::ScopeContext _oc_scope("scope " + $source_location); _oc_scope.once();)

#define $outline ::ocarina::detail::CallableOutlineBuilder("callable " + $source_location) % [&]() noexcept

#define $debug(...) Env::printer().set_description("debug " + $source_location).debug(__VA_ARGS__);
#define $info(...) Env::printer().set_description("info " + $source_location).info(__VA_ARGS__);
#define $warn(...) Env::printer().set_description("warn " + $source_location).warn(__VA_ARGS__);
#define $err(...) Env::printer().set_description("err " + $source_location).err(__VA_ARGS__);

#define $debug_if(cond, fmt, ...)         \
    $if(cond) {                           \
        $debug(string(fmt), __VA_ARGS__); \
    };
#define $info_if(cond, fmt, ...)         \
    $if(cond) {                          \
        $info(string(fmt), __VA_ARGS__); \
    };
#define $warn_if(cond, fmt, ...)         \
    $if(cond) {                          \
        $warn(string(fmt), __VA_ARGS__); \
    };
#define $err_if(cond, fmt, ...)         \
    $if(cond) {                         \
        $err(string(fmt), __VA_ARGS__); \
    };

#define $debug_with_location(...) Env::printer().set_description("debug " + $source_location).debug_with_location(__VA_ARGS__);
#define $info_with_location(...) Env::printer().set_description("info " + $source_location).info_with_location(__VA_ARGS__);
#define $warn_with_location(...) Env::printer().set_description("warn " + $source_location).warn_with_location(__VA_ARGS__);
#define $err_with_location(...) Env::printer().set_description("err " + $source_location).err_with_location(__VA_ARGS__);

#define $debug_with_location_if(cond, fmt, ...)         \
    $if(cond) {                                         \
        $debug_with_location(string(fmt), __VA_ARGS__); \
    };
#define $info_with_location_if(cond, fmt, ...)         \
    $if(cond) {                                        \
        $info_with_location(string(fmt), __VA_ARGS__); \
    };
#define $warn_with_location_if(cond, fmt, ...)         \
    $if(cond) {                                        \
        $warn_with_location(string(fmt), __VA_ARGS__); \
    };
#define $err_with_location_if(cond, fmt, ...)         \
    $if(cond) {                                       \
        $err_with_location(string(fmt), __VA_ARGS__); \
    };

#define $condition_execute Env::debugger().set_description("condition execute " + $source_location) *[&]() noexcept

#define $condition_debug(...) \
    $condition_execute { $debug(__VA_ARGS__); }
#define $condition_debug_with_location(...) \
    $condition_execute { $debug_with_location(__VA_ARGS__); }

#define $condition_info(...) \
    $condition_execute { $info(__VA_ARGS__); }
#define $condition_info_with_location(...) \
    $condition_execute { $info_with_location(__VA_ARGS__); }

#define $condition_warn(...) \
    $condition_execute { $warn(__VA_ARGS__); }
#define $condition_warn_with_location(...) \
    $condition_execute { $warn_with_location(__VA_ARGS__); }

#define $condition_err(...) \
    $condition_execute { $err(__VA_ARGS__); }
#define $condition_err_with_location(...) \
    $condition_execute { $err_with_location(__VA_ARGS__); }

#define $debug_with_traceback(fmt, ...) \
    $debug(fmt + string(" with ") + traceback_string(), __VA_ARGS__);
#define $info_with_traceback(fmt, ...) \
    $info(fmt + string(" with ") + traceback_string(), __VA_ARGS__);
#define $warn_with_traceback(fmt, ...) \
    $warn(fmt + string(" with ") + traceback_string(), __VA_ARGS__);
#define $err_with_traceback(fmt, ...) \
    $err(fmt + string(" with ") + traceback_string(), __VA_ARGS__);