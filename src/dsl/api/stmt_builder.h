//
// Created by Zero on 21/06/2022.
//

#pragma once

#include "../core/func_traits.h"
#include "../core/var.h"
#include "../core/expr.h"
#include "ast/function.h"
#include "operators.h"

namespace ocarina {

inline void comment(const ocarina::string &str) noexcept {
    Function::current()->comment(str);
}

namespace detail {
template<typename Lhs, typename Rhs>
requires(!is_param_struct_v<expr_value_t<Lhs>> && !is_param_struct_v<expr_value_t<Rhs>>)
inline void assign(Lhs &&lhs, Rhs &&rhs) noexcept {
    if constexpr (concepts::assign_able<expr_value_t<Lhs>, expr_value_t<Rhs>>) {
        Function::current()->assign(
            detail::extract_expression(std::forward<Lhs>(lhs)),
            detail::extract_expression(std::forward<Rhs>(rhs)));
    } else if constexpr (std::is_pointer_v<std::remove_cvref_t<Rhs>>) {
        Function::current()->assign(OC_EXPR(lhs), rhs);
    } else if constexpr (std::is_pointer_v<std::remove_cvref_t<Lhs>>) {
        Function::current()->assign(lhs, OC_EXPR(rhs));
    } else {
        static_assert(always_false_v<Lhs, Rhs>, "invalid assignment operator !");
    }
}
}// namespace detail

template<typename T>
[[nodiscard]] inline Var<expr_value_t<T>> eval(T &&x) noexcept {
    return Var(OC_FORWARD(x));
}

template<typename T>
[[nodiscard]] inline Var<expr_value_t<T>> eval(const Expression *expr) noexcept {
    using RawType = expr_value_t<T>;
    return Var<RawType>(Expr<RawType>(expr));
}

template<typename T>
[[nodiscard]] inline Expr<expr_value_t<T>> make_expr(T &&x) noexcept {
    if constexpr (is_expr_v<T>) {
        return make_expr<T>(x.expression());
    } else {
        return Expr<expr_value_t<T>>(std::forward<T>(x));
    }
}

template<typename T>
[[nodiscard]] inline Expr<expr_value_t<T>> make_expr(const Expression *expr) noexcept {
    using RawType = expr_value_t<T>;
    return Expr<RawType>(expr);
}

template<typename T, typename Arg>
[[nodiscard]] inline auto cast(Arg &&arg) {
    if constexpr (is_dsl_v<Arg>) {
        return arg.template cast<T>();
    } else {
        return static_cast<T>(OC_FORWARD(arg));
    }
}

template<typename T, typename Arg>
[[nodiscard]] inline auto as(Arg &&arg) {
    if constexpr (is_dsl_v<Arg>) {
        return arg.template as<T>();
    } else {
        return bit_cast<T>(OC_FORWARD(arg));
    }
}

class Break {
public:
    Break() = default;
    void operator()(const string &str = "", std::source_location = {}) {
        if (!str.empty()) {
            comment(str);
        }
        Function::current()->break_();
    }
};

class Continue {
public:
    Continue() = default;
    void operator()(const string &str = "", std::source_location = {}) {
        if (!str.empty()) {
            comment(str);
        }
        Function::current()->continue_();
    }
};

namespace detail {

class ScopeStmtBuilder {
private:
    string str_{};

public:
    explicit ScopeStmtBuilder(const string &str) : str_(str) {}
    template<typename Body>
    void operator+(Body &&body) noexcept {
        comment("start " + str_);
        auto scope = Function::current()->scope();
        Function::current()->with(scope, OC_FORWARD(body));
        comment("end " + str_);
    }
};

class IfStmtBuilder {
private:
    IfStmt *if_{nullptr};

public:
    IfStmtBuilder() = default;
    explicit IfStmtBuilder(IfStmt *stmt) : if_(stmt) {}

    template<typename Condition>
    requires concepts::bool_able<expr_value_t<Condition>>
    [[nodiscard]] static IfStmtBuilder create(Condition &&condition) noexcept {
        IfStmtBuilder builder(Function::current()->if_(extract_expression(OC_FORWARD(condition))));
        return builder;
    }

    template<typename Condition>
    requires concepts::bool_able<expr_value_t<Condition>>
    [[nodiscard]] static IfStmtBuilder create_with_source_location(const string &str, Condition &&condition) noexcept {
        comment(str);
        return create(OC_FORWARD(condition));
    }

    template<typename TrueBranch>
    IfStmtBuilder &operator/(TrueBranch &&true_branch) noexcept {
        Function::current()->with(if_->true_branch(), std::forward<TrueBranch>(true_branch));
        return *this;
    }

    template<typename Func>
    IfStmtBuilder operator*(Func &&func) noexcept {
        return Function::current()->with(if_->false_branch(), std::forward<Func>(func));
    }

    template<typename FalseBranch>
    void operator%(FalseBranch &&false_branch) noexcept {
        Function::current()->with(if_->false_branch(), std::forward<FalseBranch>(false_branch));
    }

    template<typename Condition, typename TrueBranch>
    IfStmtBuilder elif_(Condition &&condition, TrueBranch &&true_branch) noexcept {
        return (*this) * [&] {
            return detail::IfStmtBuilder::create(std::forward<Condition>(condition));
        } / std::forward<TrueBranch>(true_branch);
    }

    template<typename Condition, typename TrueBranch>
    IfStmtBuilder elif_with_source_location(const string &str, Condition &&condition, TrueBranch &&true_branch) noexcept {
        return (*this) * [&] {
            return detail::IfStmtBuilder::create_with_source_location(str, std::forward<Condition>(condition));
        } / std::forward<TrueBranch>(true_branch);
    }

    template<typename FalseBranch>
    void else_(FalseBranch &&false_branch) noexcept {
        (*this) % std::forward<FalseBranch>(false_branch);
    }

    template<typename FalseBranch>
    void else_with_source_location(const string &str, FalseBranch &&false_branch) noexcept {
        comment(str);
        else_(OC_FORWARD(false_branch));
    }
};
}// namespace detail

template<typename Condition, typename TrueBranch>
detail::IfStmtBuilder if_(Condition &&condition,
                          TrueBranch &&true_branch) noexcept {
    return detail::IfStmtBuilder::create(std::forward<Condition>(condition)) / std::forward<TrueBranch>(true_branch);
}

namespace detail {

class CaseStmtBuilder {
private:
    SwitchCaseStmt *case_stmt_{nullptr};

public:
    explicit CaseStmtBuilder(SwitchCaseStmt *stmt)
        : case_stmt_(stmt) {}

    template<typename CaseExpr>
    requires concepts::integral<CaseExpr>
    [[nodiscard]] static CaseStmtBuilder create(CaseExpr &&case_expr) noexcept {
        CaseStmtBuilder builder(Function::current()->switch_case(extract_expression(std::forward<CaseExpr>(case_expr))));
        return builder;
    }

    template<typename CaseExpr>
    requires concepts::integral<CaseExpr>
    [[nodiscard]] static CaseStmtBuilder create_with_source_location(const string &str, CaseExpr &&case_expr) noexcept {
        comment(str);
        return create(OC_FORWARD(case_expr));
    }

    template<typename Body>
    void operator*(Body &&body) noexcept {
        Function::current()->with(case_stmt_->body(), [&] {
            body(Break{});
        });
    }
};

}// namespace detail

class Case {
public:
    Case() = default;
    template<typename CaseExpr>
    requires concepts::integral<CaseExpr>
    [[nodiscard]] detail::CaseStmtBuilder operator()(const string &str, CaseExpr &&case_expr) {
        return detail::CaseStmtBuilder::create_with_source_location(str, OC_FORWARD(case_expr));
    }

    template<typename CaseExpr, typename Body>
    requires concepts::integral<CaseExpr>
    void operator()(CaseExpr &&t, Body &&body) noexcept {
        detail::CaseStmtBuilder::create(std::forward<CaseExpr>(t)) * std::forward<Body>(body);
    }
};

namespace detail {
class DefaultStmtBuilder {
private:
    SwitchDefaultStmt *default_stmt_{};

public:
    DefaultStmtBuilder() noexcept
        : default_stmt_(Function::current()->switch_default()) {}

    DefaultStmtBuilder(const string &str) noexcept
        : default_stmt_(Function::current()->switch_default()) {
        comment(str);
    }

    template<typename Body>
    void operator*(Body &&body) noexcept {
        Function::current()->with(default_stmt_->body(), [&] {
            body(Break{});
        });
    }
};

}// namespace detail

class Default {
public:
    Default() = default;
    [[nodiscard]] detail::DefaultStmtBuilder operator()(const string &str) noexcept {
        return detail::DefaultStmtBuilder(str);
    }

    template<typename Body>
    requires std::is_invocable_v<Body, Break>
    void operator()(Body &&body) noexcept {
        detail::DefaultStmtBuilder() * std::forward<Body>(body);
    }
};

namespace detail {

class SwitchStmtBuilder {
private:
    SwitchStmt *switch_stmt_{nullptr};

public:
    explicit SwitchStmtBuilder(SwitchStmt *stmt)
        : switch_stmt_(stmt) {}

    template<typename T>
    requires concepts::switch_able<expr_value_t<T>>
    [[nodiscard]] static SwitchStmtBuilder create(T &&t) noexcept {
        SwitchStmtBuilder builder(Function::current()->switch_(t.expression()));
        return builder;
    }

    template<typename T>
    requires concepts::switch_able<expr_value_t<T>>
    [[nodiscard]] static SwitchStmtBuilder create_with_source_location(const string &str, T &&t) noexcept {
        comment(str);
        return create(OC_FORWARD(t));
    }

    template<typename CaseExpr, typename Body>
    SwitchStmtBuilder &case_(CaseExpr &&case_expr, Body &&body) noexcept {
        Function::current()->with(switch_stmt_->body(), [&] {
            CaseStmtBuilder::create(std::forward<CaseExpr>(case_expr)) * std::forward<Body>(body);
        });
        return *this;
    }

    template<typename Body>
    void default_(Body &&body) noexcept {
        Function::current()->with(switch_stmt_->body(), [&] {
            DefaultStmtBuilder() * std::forward<Body>(body);
        });
    }

    template<typename Body>
    SwitchStmtBuilder &operator*(Body &&func) && noexcept {
        Function::current()->with(switch_stmt_->body(), [&] {
            func(Case{}, Default{});
        });
        return *this;
    }
};

}// namespace detail

template<typename T, typename Body>
void switch_(T &&t, Body &&body) noexcept {
    detail::SwitchStmtBuilder::create(std::forward<T>(t)) * std::forward<Body>(body);
}

template<typename T>
decltype(auto) switch_(T &&t) noexcept {
    return detail::SwitchStmtBuilder::create(std::forward<T>(t));
}

template<typename T, typename Body>
void case_(T &&t, Body &&body) noexcept {
    detail::CaseStmtBuilder::create(std::forward<T>(t)) * std::forward<Body>(body);
}

template<typename Body>
void default_(Body &&body) noexcept {
    detail::DefaultStmtBuilder() * std::forward<Body>(body);
}

namespace syntax {
inline void break_(const string &str = "") noexcept {
    if (!str.empty()) {
        comment(str);
    }
    Function::current()->break_();
}

inline void continue_(const string &str = "") noexcept {
    if (!str.empty()) {
        comment(str);
    }
    Function::current()->continue_();
}
}// namespace syntax

namespace detail {
class LoopStmtBuilder {
private:
    LoopStmt *loop_{};

public:
    explicit LoopStmtBuilder(LoopStmt *loop) noexcept : loop_(loop) {}

    static auto create() noexcept {
        return LoopStmtBuilder(Function::current()->loop());
    }

    static auto create_with_source_location(const string &str) noexcept {
        comment(str);
        return LoopStmtBuilder(Function::current()->loop());
    }

    template<typename Func>
    LoopStmtBuilder &operator/(Func &&func) noexcept {
        Function::current()->with(loop_->body(), std::forward<Func>(func));
        return *this;
    }

    template<typename Body>
    void operator*(Body &&body) noexcept {
        Function::current()->with(loop_->body(), [&] {
            body(Continue{}, Break());
        });
    }
};
}// namespace detail

template<typename Body>
void loop(Body &&body) noexcept {
    detail::LoopStmtBuilder::create() * std::forward<Body>(body);
}

template<typename Condition, typename Body>
void while_(Condition &&cond, Body &&body) noexcept {
    detail::LoopStmtBuilder::create() * [&]() noexcept {
        if constexpr (std::is_invocable_v<Condition>) {
            if_(!cond(), [&] {
                syntax::break_();
            });
        } else {
            if_(!cond, [&] {
                syntax::break_();
            });
        }
        body();
    };
}

namespace detail {
template<typename T = int, typename U = T, typename V = U>
class ForStmtBuilder {
private:
    Var<T> var_;
    Var<U> end_;
    Var<V> step_;
    ForStmt *for_stmt_;

public:
    ForStmtBuilder(const Var<T> &begin, const Var<U> &end, const Var<V> &step)
        : var_(begin),
          end_(end),
          step_(step) {
        const BinaryExpr *negative_step = Function::current()->binary(Type::of<bool>(), BinaryOp::LESS,
                                                                      step_.expression(), OC_EXPR(T(0)));
        const BinaryExpr *condition = Function::current()->binary(Type::of<bool>(), BinaryOp::LESS,
                                                                  var_.expression(), end_.expression());
        const BinaryExpr *reduce_cond = Function::current()->binary(Type::of<bool>(), BinaryOp::GREATER,
                                                                    var_.expression(), end_.expression());
        const Expression *final_condition = Function::current()->conditional(Type::of<bool>(), negative_step,
                                                                             reduce_cond, condition);
        for_stmt_ = Function::current()->for_(var_.expression(),
                                              final_condition,
                                              step_.expression());
    }

    auto &set_var_symbol(std::string str) noexcept {
        str = string_replace(str, "&", "_");
        var_.set_symbol(str);
        return *this;
    }

    [[nodiscard]] Var<T> &var() noexcept { return var_; }
    [[nodiscard]] ScopeStmt *body() const noexcept { return for_stmt_->body(); }

    template<typename Body>
    void operator/(Body &&body) noexcept {
        Function::current()->with(for_stmt_->body(), [&]() noexcept {
            body(var_, Continue{}, Break());
        });
    }
};
}// namespace detail

namespace detail {
template<typename Count>
requires ocarina::is_all_integral_expr_v<Count>
auto range(Count &&count) noexcept {
    return detail::ForStmtBuilder<expr_value_t<Count>>(0, make_expr(std::forward<Count>(count)), 1);
}

template<typename Begin, typename End>
requires ocarina::is_all_integral_expr_v<Begin, End>
auto range(Begin &&begin, End &&end) noexcept {
    return detail::ForStmtBuilder<expr_value_t<Begin>,
                                  expr_value_t<End>>(make_expr(std::forward<Begin>(begin)),
                                                     make_expr(std::forward<End>(end)),
                                                     1);
}

template<typename Begin, typename End, typename Step>
requires ocarina::is_all_integral_expr_v<Begin, End, Step>
auto range(Begin &&begin, End &&end, Step &&step) noexcept {
    return detail::ForStmtBuilder<expr_value_t<Begin>, expr_value_t<End>,
                                  expr_value_t<Step>>(make_expr(std::forward<Begin>(begin)),
                                                      make_expr(std::forward<End>(end)),
                                                      make_expr(std::forward<Step>(step)));
}

template<typename... Args>
auto range_with_source_location(const string &str, Args &&...args) noexcept {
    comment(str);
    return range(OC_FORWARD(args)...);
}

// ── Statement-macro contexts ────────────────────────────────────────────────
//
// The control-flow macros expand to C++ `for`/`if` statements that declare one
// of these guards in the loop header. A constructor records the AST node and
// enters its branch scope, the destructor leaves it, and the user's `{ ... }`
// block is the body of that statement. No callable is created or invoked, so a
// debugger's stack shows the DSL body frames instead of an operator() call,
// while the generated AST is identical to the callable form.

class StmtOnce {
private:
    bool done_{false};

public:
    [[nodiscard]] bool once() noexcept {
        if (done_) { return false; }
        done_ = true;
        return true;
    }
};

// `$if`: records the then branch on the first pass and the else branch on the
// second, exactly like Helicon's `$IF`: the enclosing `for` runs twice, the
// condition reports true on the then pass and false on the else pass, so the
// `else` statement written after the macro becomes the second pass. A missing
// `$else` simply records nothing on the second pass.
class IfContext {
private:
    Function *function_{};
    IfStmt *if_{};
    ocarina::vector<ScopeStmt *> scopes_{};
    uint8_t phase_{0};

    void enter(ScopeStmt *scope) {
        function_->push_scope(scope);
        scopes_.push_back(scope);
    }

public:
    template<typename Condition>
    requires concepts::bool_able<expr_value_t<Condition>>
    IfContext(const string &location, Condition &&condition)
        : function_(Function::current()) {
        comment(location);
        if_ = function_->if_(extract_expression(OC_FORWARD(condition)));
        enter(if_->true_branch());
    }

    ~IfContext() {
        while (!scopes_.empty()) { leave(); }
    }

    void leave() {
        OC_ASSERT(!scopes_.empty());
        function_->pop_scope();
        scopes_.pop_back();
    }

    // `$else` / `$elif`: leave the then branch, record the else branch instead.
    void begin_else() {
        leave();
        enter(if_->false_branch());
    }

    // for-loop condition: then pass, else pass, done.
    [[nodiscard]] bool next() noexcept {
        if (phase_ == 0) {
            phase_ = 1;
            return true;
        }
        if (phase_ == 1) {
            phase_ = 2;
            return true;
        }
        return false;
    }

    // if-condition: true while recording the then branch. Takes the else pass
    // down the `else` statement, which records the other branch.
    [[nodiscard]] bool branch() noexcept { return phase_ == 1; }
};

class ElseContext {
private:
    IfContext *if_context_{};
    StmtOnce once_{};

public:
    explicit ElseContext(IfContext &if_context) : if_context_(&if_context) {
        if_context_->begin_else();
    }
    ~ElseContext() { if_context_->leave(); }
    [[nodiscard]] bool once() noexcept { return once_.once(); }
};

// `$for`: `begin()` enters the loop body before the loop variable copy is
// declared, so the copy lands in the body exactly like the callable form did.
template<typename Builder>
class ForContext {
private:
    Builder builder_;
    Function *function_{};
    StmtOnce once_{};
    StmtOnce body_once_{};
    bool body_entered_{false};

public:
    ForContext(const string &symbol, Builder &&builder)
        : builder_(OC_FORWARD(builder)), function_(Function::current()) {
        builder_.set_var_symbol(symbol);
    }

    ~ForContext() {
        if (body_entered_) { function_->pop_scope(); }
    }

    [[nodiscard]] bool begin() noexcept {
        if (!once_.once()) { return false; }
        function_->push_scope(builder_.body());
        body_entered_ = true;
        return true;
    }

    [[nodiscard]] bool enter_body() noexcept { return body_once_.once(); }

    [[nodiscard]] auto &var() noexcept { return builder_.var(); }
};

template<typename... Args>
auto make_for_context(const string &location, const string &symbol, Args &&...args) noexcept {
    comment(location);
    return ForContext<decltype(detail::range(OC_FORWARD(args)...))>(symbol,
                                                                    detail::range(OC_FORWARD(args)...));
}

class WhileContext {
private:
    Function *function_{};
    StmtOnce once_{};

public:
    explicit WhileContext(const string &location)
        : function_(Function::current()) {
        comment(location);
        LoopStmt *loop = function_->loop();
        function_->push_scope(loop->body());
    }

    // Runs as the `if` condition of the single loop-body pass, i.e. after the
    // loop body scope is active: the condition's temporary assignments land
    // inside the loop, so the device re-evaluates them every iteration.
    // `if (!(condition)) break;` is recorded before the user's body.
    template<typename Condition>
    [[nodiscard]] bool begin(Condition &&condition) {
        IfStmt *check = function_->if_(extract_expression(!OC_FORWARD(condition)));
        function_->push_scope(check->true_branch());
        function_->break_();
        function_->pop_scope();
        return true;
    }

    [[nodiscard]] bool once() noexcept { return once_.once(); }
    ~WhileContext() { function_->pop_scope(); }
};

class LoopContext {
private:
    Function *function_{};
    StmtOnce once_{};

public:
    explicit LoopContext(const string &location)
        : function_(Function::current()) {
        comment(location);
        LoopStmt *loop = function_->loop();
        function_->push_scope(loop->body());
    }

    ~LoopContext() { function_->pop_scope(); }
    [[nodiscard]] bool once() noexcept { return once_.once(); }
};

class SwitchContext {
private:
    Function *function_{};
    StmtOnce once_{};

public:
    template<typename T>
    requires concepts::switch_able<expr_value_t<T>>
    SwitchContext(const string &location, T &&value)
        : function_(Function::current()) {
        comment(location);
        SwitchStmt *stmt = function_->switch_(extract_expression(OC_FORWARD(value)));
        function_->push_scope(stmt->body());
    }

    ~SwitchContext() { function_->pop_scope(); }
    [[nodiscard]] bool once() noexcept { return once_.once(); }
};

class CaseContext {
private:
    Function *function_{};
    StmtOnce once_{};

public:
    template<typename CaseExpr>
    requires concepts::integral<CaseExpr>
    CaseContext(SwitchContext &, const string &location, CaseExpr &&value)
        : function_(Function::current()) {
        comment(location);
        SwitchCaseStmt *stmt = function_->switch_case(extract_expression(OC_FORWARD(value)));
        function_->push_scope(stmt->body());
    }

    ~CaseContext() { function_->pop_scope(); }
    [[nodiscard]] bool once() noexcept { return once_.once(); }
};

class DefaultContext {
private:
    Function *function_{};
    StmtOnce once_{};

public:
    DefaultContext(SwitchContext &, const string &location)
        : function_(Function::current()) {
        comment(location);
        SwitchDefaultStmt *stmt = function_->switch_default();
        function_->push_scope(stmt->body());
    }

    ~DefaultContext() { function_->pop_scope(); }
    [[nodiscard]] bool once() noexcept { return once_.once(); }
};

class ScopeContext {
private:
    Function *function_{};
    string location_;
    StmtOnce once_{};

public:
    explicit ScopeContext(string location)
        : function_(Function::current()), location_(ocarina::move(location)) {
        comment("start " + location_);
        function_->push_scope(function_->scope());
    }

    ~ScopeContext() {
        function_->pop_scope();
        comment("end " + location_);
    }

    [[nodiscard]] bool once() noexcept { return once_.once(); }
};

}// namespace detail

template<typename Count, typename Body>
requires concepts::integral<expr_value_t<Count>>
void for_range(Count &&count, Body &&body) noexcept {
    detail::range(std::forward<Count>(count)) / std::forward<Body>(body);
}

template<typename Begin, typename End, typename Body>
requires ocarina::is_all_integral_expr_v<Begin, End>
void for_range(Begin &&begin, End &&end, Body &&body) noexcept {
    detail::range(std::forward<Begin>(begin),
                  std::forward<End>(end)) /
        std::forward<Body>(body);
}

template<typename Begin, typename End, typename Step, typename Body>
requires ocarina::is_all_integral_expr_v<Begin, End, Step>
void for_range(Begin &&begin, End &&end, Step &&step, Body &&body) noexcept {
    detail::range(std::forward<Begin>(begin),
                  std::forward<End>(end),
                  std::forward<Step>(step)) /
        std::forward<Body>(body);
}

inline void include(string_view fn) noexcept {
    Function::current()->add_header(fn);
}

template<typename... Args>
void configure_block(Args &&...args) noexcept {
    Function::current()->set_block_dim(OC_FORWARD(args)...);
}

template<typename... Args>
void configure_grid(Args &&...args) noexcept {
    Function::current()->set_grid_dim(OC_FORWARD(args)...);
}

template<typename... Args>
void configure(Args &&...args) noexcept {
    Function::current()->configure(OC_FORWARD(args)...);
}

template<typename T>
void return_(T &&ret) noexcept {
    Function::current()->return_(OC_EXPR(ret));
}

inline void return_() noexcept {
    Function::current()->return_(nullptr);
}

}// namespace ocarina
