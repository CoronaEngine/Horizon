//
// Created by Zero on 02/05/2022.
//

#pragma once

#include <utility>
#include "../core/func_traits.h"
#include "core/stl.h"
#include "math/basic_types.h"
#include "../core/var.h"
#include "builtin.h"
#include "../core/expr.h"
#include "stmt_builder.h"
#include "../core/type_trait.h"

namespace ocarina {

namespace detail {
template<typename T>
struct definition_to_prototype {
    static_assert(always_false_v<T>, "Invalid type in function definition.");
};

template<typename T>
struct definition_to_prototype<Var<T>> {
    using type = T;
};

template<typename T>
struct definition_to_prototype<const Var<T> &> {
    using type = T;
};

template<typename T>
struct definition_to_prototype<Var<T> &> {
    using type = T &;
};

template<typename T>
using definition_to_prototype_t = typename definition_to_prototype<T>::type;

template<typename T>
struct prototype_to_creation_tag {
    using type = ArgumentCreation;
};

template<typename T>
struct prototype_to_creation_tag<const T &> {
    using type = ArgumentCreation;
};

template<typename T>
struct prototype_to_creation_tag<T &> {
    using type = ReferenceArgumentCreation;
};

template<typename T>
using prototype_to_creation_tag_t = typename detail::prototype_to_creation_tag<T>::type;
}// namespace detail

template<typename T>
class Callable {
    static_assert(always_false_v<T>);
};

template<typename T>
struct is_callable : std::false_type {};

namespace detail {
template<typename T>
struct prototype_to_callable_invocation {
    using type = Var<T>;
};

template<typename T>
struct prototype_to_callable_invocation<const T &> {
    using type = Var<T>;
};

template<typename T>
struct prototype_to_callable_invocation<T &> {
    using type = Var<T> &;
};
}// namespace detail

template<typename T>
using prototype_to_callable_invocation_t = typename detail::prototype_to_callable_invocation<T>::type;

template<typename T>
struct is_callable<Callable<T>> : std::true_type {};

namespace detail {

template<typename T, typename... A>
[[nodiscard]] auto tuple_insert(ocarina::tuple<A...> &&lst, T &&t) {
    using ret_type = ocarina::tuple<T, A...>;
    auto func = []<typename TT, typename... AA, size_t... i>(TT &&t,
                                                             ocarina::tuple<AA...> &&lst,
                                                             std::index_sequence<i...>)
        -> ret_type {
        return ret_type(OC_FORWARD(t), std::move(ocarina::get<i>(OC_FORWARD(lst)))...);
    };
    return func(OC_FORWARD(t), OC_FORWARD(lst), std::index_sequence_for<A...>());
}

[[nodiscard]] inline ocarina::tuple<> create_argument_definition_impl(ocarina::tuple<> *var_tuple,
                                                                      ocarina::tuple<> *tag_tuple) {
    return {};
}

template<typename Var, typename... RestVar, typename Tag, typename... RestTag>
[[nodiscard]] auto create_argument_definition_impl(ocarina::tuple<Var, RestVar...> *var_tuple,
                                                   ocarina::tuple<Tag, RestTag...> *tag_tuple) {
    // Construction registers the formal with Function::current(). Sequence it
    // before recursion so every compiler uses the invocation's argument order.
    Var first{Tag{}};
    auto rest = create_argument_definition_impl(static_cast<tuple<RestVar...> *>(nullptr),
                                                static_cast<tuple<RestTag...> *>(nullptr));
    return tuple_insert(std::move(rest), std::move(first));
}

}// namespace detail

template<typename VarTuple, typename TagTuple>
[[nodiscard]] auto create_argument_definition() {
    return detail::create_argument_definition_impl(static_cast<VarTuple *>(nullptr), static_cast<TagTuple *>(nullptr));
}

namespace detail {
template<typename... Args, typename Func, size_t... i>
auto create(Func &&func, ocarina::index_sequence<i...>) {
    static_assert(std::is_invocable_v<Func, detail::prototype_to_var_t<Args>...>);
    using var_tuple = ocarina::tuple<Var<std::remove_cvref_t<Args>>...>;
    using tag_tuple = ocarina::tuple<detail::prototype_to_creation_tag_t<Args>...>;
    auto args = create_argument_definition<var_tuple, tag_tuple>();
    return func(std::forward<detail::prototype_to_var_t<Args>>(ocarina::get<i>(args))...);
}

template<typename T>
struct input_argument_tag {
    using type = InputArgumentCreation;
};

// Reference parameters keep the storage-reference ABI: they are addresses, not
// values, so they are not part of the value parameter list.
template<typename T>
struct input_argument_tag<T &> {
    using type = ReferenceArgumentCreation;
};

template<typename... Args, typename Func, size_t... i>
auto create_inputs(Func &&func, ocarina::index_sequence<i...>) {
    static_assert(std::is_invocable_v<Func, detail::prototype_to_var_t<Args>...>);
    using var_tuple = ocarina::tuple<Var<std::remove_cvref_t<Args>>...>;
    using tag_tuple = ocarina::tuple<typename input_argument_tag<Args>::type...>;
    auto args = create_argument_definition<var_tuple, tag_tuple>();
    auto name_inputs = [&]<size_t... j>(ocarina::index_sequence<j...>) noexcept {
        ((ocarina::get<j>(args).set_name(j == 0u ? string{"input"}
                                                  : string{"input"} + std::to_string(j))), ...);
    };
    name_inputs(ocarina::index_sequence_for<Args...>{});
    return func(std::forward<detail::prototype_to_var_t<Args>>(ocarina::get<i>(args))...);
}
}// namespace detail

class FuncWrapper {
protected:
    mutable ocarina::shared_ptr<Function> function_;
    FuncWrapper() = default;
    explicit FuncWrapper(ocarina::shared_ptr<Function> f) : function_(std::move(f)) {}

public:
    [[nodiscard]] ocarina::shared_ptr<Function> &function() const noexcept { return function_; }
    void set_description(const std::string &desc) noexcept {
        function()->set_description(desc);
    }
};

namespace detail {

template<typename Ret, typename... Args>
struct dsl_function<function_signature<Ret, Args...>> {
    using type = function_signature<
        expr_value_t<Ret>,
        definition_to_prototype_t<Args>...>;
};

template<typename T>
struct dsl_function<Callable<T>> {
    using type = T;
};

template<typename T>
using dsl_function_t = typename dsl_function<std::remove_cvref_t<T>>::type;

struct allow_capture_tag_t {};
inline constexpr allow_capture_tag_t allow_capture_tag{};

}// namespace detail

template<typename Ret, typename... Args>
class Callable<Ret(Args...)> : public FuncWrapper {
    static_assert(std::negation_v<std::disjunction<std::is_pointer<Args>...>>);

public:
    using signature = canonical_signature_t<Ret(Args...)>;

private:
    template<typename Func>
    void _init(Func &&func) noexcept {
        function_ = Function::define_callable([&] {
            if constexpr (std::is_same_v<void, Ret>) {
                detail::create<Args...>(OC_FORWARD(func), ocarina::index_sequence_for<Args...>());
            } else {
                decltype(auto) ret = detail::create<Args...>(OC_FORWARD(func), ocarina::index_sequence_for<Args...>());
                Function::current()->return_(ret.expression());
            }
        });
    }
    // Capturing callables may contain host-condition detectors that reference
    // the closure's captured host values. Keep the closure alive with the
    // callable's Function, mirroring Kernel.
    template<typename Func>
    void _init_owned(ocarina::shared_ptr<std::remove_cvref_t<Func>> owner) noexcept {
        function_ = Function::define_callable([&] {
            Function::current()->set_host_owner(owner);
            if constexpr (std::is_same_v<void, Ret>) {
                detail::create<Args...>(*owner, ocarina::index_sequence_for<Args...>());
            } else {
                decltype(auto) ret = detail::create<Args...>(*owner, ocarina::index_sequence_for<Args...>());
                Function::current()->return_(ret.expression());
            }
        });
    }

public:
    Callable() = default;
    template<typename Func>
    Callable(Func &&func) noexcept {
        static_assert(!std::is_class_v<std::decay_t<Func>> || std::is_empty_v<std::decay_t<Func>>,
                      "Callable must not capture any variables. "
                      "If you need captures, use Lambda instead.");
        _init(OC_FORWARD(func));
    }
    template<typename Func>
    Callable(Func &&func, detail::allow_capture_tag_t) noexcept {
        auto owner = ocarina::make_shared<std::remove_cvref_t<Func>>(OC_FORWARD(func));
        _init_owned<Func>(ocarina::move(owner));
    }

    auto operator()(prototype_to_callable_invocation_t<Args>... args) const noexcept {
        Function::current()->update_captured_resources(function_.get());
        list<const Expression *> arguments{(OC_EXPR(args))...};

        function_->for_each_captured_resource([&](const CapturedResource &captured_resource) {
            const CapturedResource *var = Function::current()->get_captured_resource_by_handle(captured_resource.handle_ptr());
            arguments.push_back(var->expression());
        });

        const CallExpr *expr = Function::current()->call(Type::of<Ret>(), function_, arguments);
        comment(ocarina::format("call function {}", function()->description()));
        if constexpr (!std::is_same_v<std::remove_cvref_t<Ret>, void>) {
            return eval<Ret>(expr);
        } else {
            Function::current()->expr_statement(expr);
        }
    }
};

template<typename T>
Callable(T &&) -> Callable<detail::dsl_function_t<T>>;

template<typename T>
Callable(T &&, detail::allow_capture_tag_t) -> Callable<detail::dsl_function_t<T>>;

namespace detail {
template<typename Func>
auto callable_wrap(Func &&func, const string &desc = "") {
    Callable callable{OC_FORWARD(func), allow_capture_tag};
    callable.function()->set_description(desc);
    callable.function()->set_allow_dsl_capture(true);
    return callable();
}
}// namespace detail

template<typename F>
class Lambda {
private:
    string desc_;
    std::function<F> func_;

public:
    template<typename Func>
    Lambda(Func &&f) noexcept
        : func_(std::forward<Func>(f)) {}
    template<typename Func>
    Lambda(Func &&f, const string &str) noexcept
        : func_(std::forward<F>(f)), desc_(str) {}
    Lambda(Lambda &&) noexcept = default;
    Lambda(const Lambda &) noexcept = default;
    Lambda &operator=(Lambda &&) noexcept = default;
    Lambda &operator=(const Lambda &) noexcept = default;
    void set_description(const string &desc) noexcept { desc_ = desc; }

    template<typename... Args>
    requires std::is_invocable_v<F, Args...>
    auto operator()(Args &&...args) const noexcept {
        using ret_type = decltype(func_(OC_FORWARD(args)...));
        // The callable host_owner may retain host-condition detectors that
        // reference by-value captures. Execute a heap-held copy of the closure
        // so those captures stay alive as long as the generated callable
        // Function does.
        if constexpr (std::is_same_v<ret_type, void>) {
            auto body = std::make_shared<std::function<F>>(func_);
            detail::callable_wrap([&, body] {
                (*body)(OC_FORWARD(args)...);
            },
                                  desc_);
        } else {
            optional<ret_type> ret;
            auto body = std::make_shared<std::function<F>>(func_);
            detail::callable_wrap([&, body] {
                ret.emplace((*body)(OC_FORWARD(args)...));
            },
                                  desc_);
            return ret.value();
        }
    }
};

template<typename T>
Lambda(T &&) -> Lambda<canonical_signature_t<std::remove_cvref_t<T>>>;

namespace detail {
struct CallableOutlineBuilder {
public:
    string desc;
    explicit CallableOutlineBuilder(string str) : desc(std::move(str)) {}
    template<typename F>
    auto operator%(F &&body) && noexcept {
        auto ret = Lambda(OC_FORWARD(body));
        ret.set_description(desc);
        return ret();
    }
};
}// namespace detail

template<typename Func>
auto outline(Func &&func, const string &desc = "") {
    return detail::CallableOutlineBuilder(desc) % OC_FORWARD(func);
}

template<typename Func>
auto outline(const string &desc, Func &&func) {
    return outline(OC_FORWARD(func), desc);
}

template<typename T>
class Kernel {
    static_assert(always_false_v<T>);
};

template<typename T>
struct is_kernel : std::false_type {};

template<typename T>
struct is_kernel<Kernel<T>> : std::true_type {};

OC_DSL_API void clear_global_vars() noexcept; // implement in env.cpp

// The single Ocarina entry-point kind. A Kernel describes one shader body: its
// parameters are the entry inputs, and a non-void return value is the entry
// output. Which Slang stage the body becomes -- compute, raytracing, a unified
// raster pass, or one side of a vertex/fragment pair -- is a code-generation
// decision (AstToSlangSource::generate / generate_raster_pipeline). Building the
// AST never needs it: position(), target() and shared() create their nodes
// directly, and the emitter validates that the chosen stage accepts them.
template<typename Ret, typename... Args>
class Kernel<Ret(Args...)> : public FuncWrapper {
private:
    using signature = canonical_signature_t<Ret(Args...)>;

public:
    Kernel() = default;
    template<typename Func>
    Kernel(Func &&func) noexcept {
        // Keep the host callable alive: host-condition `$if` detectors capture
        // its captures by reference for runtime branch pruning.
        auto owner = ocarina::make_shared<std::remove_cvref_t<Func>>(OC_FORWARD(func));
        function_ = Function::define_kernel([&] {
            Function::current()->set_host_owner(owner);
            if constexpr (std::is_void_v<Ret>) {
                detail::create_inputs<Args...>(*owner, ocarina::index_sequence_for<Args...>());
                Function::current()->return_(nullptr);
            } else {
                decltype(auto) ret = detail::create_inputs<Args...>(
                    *owner, ocarina::index_sequence_for<Args...>());
                static_assert(is_var_v<decltype(ret)>,
                              "A non-void Ocarina Kernel must return a Var<T> "
                              "(for example Float4 or Var<Vector<float, 4>>).");
                Function::current()->return_(ret.expression());
            }
            clear_global_vars();
        });
    }

    template<typename... A>
    requires std::is_invocable_v<signature, expr_value_t<A>...>
    auto operator()(A &&...args) const noexcept {
        OC_ERROR("Kernel invoke error");
    }
};

template<typename T>
Kernel(T &&) -> Kernel<detail::dsl_function_t<std::remove_cvref_t<T>>>;

}// namespace ocarina
