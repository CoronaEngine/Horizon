#include "ast/function.h"
#include "backends/vulkan_compute/ast_to_slang_source.h"
#include "dsl/dsl.h"

#include <cstdlib>
#include <iostream>

using namespace ocarina;

namespace {

void check(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "control flow: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

[[nodiscard]] bool contains(const string &source, const char *needle) {
    return source.find(needle) != string::npos;
}

}// namespace

// The statement macros must build the same AST as the callable builders without
// creating a lambda per statement: `$if`/`$else`, `$for`, `$while`, `$loop` and
// `$switch` all expand to plain C++ statements with RAII guards, and `$for`
// takes a native `for (init; cond; step)` header.
int main() {
    Kernel kernel = [&](BufferVar<uint32_t> output) {
        const Uint index = dispatch_idx().x;
        Uint branch = 0u;
        // Loop headers may use expression initializers and a plain Bool var as
        // the condition: the pure condition stays re-evaluated by the device and
        // the init materializes the loop variable.
        Uint base = index + 1u;
        Bool more = index < 8u;

        $if(index == 0u) {
            branch = 1u;
        }
        $else $if(index == 1u) {
            branch = 2u;
        }
        $else {
            branch = 3u;
        }

        $for (Uint i = 0u; i < 4u; i += 1u) {
            branch += i;
            $if(i == 2u) {
                $continue;
            }
        }

        $for (Uint i = 0u; i < 2u; ++i) {
            branch += i;
        }

        $for (Uint j = base + 1u; j < base + 4u; j += 1u) {
            branch += j;
        }

        $for (Uint k = 0u; more; k += 1u) {
            branch += k;
        }

        $while(branch > 100u) {
            branch -= 1u;
        }

        $loop {
            branch += 1u;
            $if(branch > 200u) {
                $break;
            }
        }

        $switch(index % 4u) {
            $case(0u) {
                branch = 4u;
                $break;
            }
            $default {
                branch += 5u;
                $break;
            }
        }

        // eval() results are usable like ordinary Vars: assignment to an auto
        // result and compound assignment both still record AST statements.
        auto derived = branch + 1u;
        derived += 2u;
        branch = derived;

        output.write(index, branch);
    };

    check(kernel.function()->is_kernel(), "the lambda must build a kernel");

    const ShaderCompilationContext context{{}, ShaderExecutionMode::Compute, "control-flow-test"};
    const auto emitted = AstToSlangSource::generate(*kernel.function(), context, false, false);
    std::cout << emitted.source << std::endl;

    // if / else-if / else: `else $if` nests the next IfStmt in the else branch
    // (the preceding comment keeps it a block).
    check(contains(emitted.source, "if ("), "missing if statement");
    check(contains(emitted.source, "} else {"), "missing else branch");
    check(contains(emitted.source, "for (;"), "missing for statement");
    check(contains(emitted.source, "while (true)"), "missing loop statement");
    check(contains(emitted.source, "switch ("), "missing switch statement");
    check(contains(emitted.source, "case uint(0u):"), "missing switch case");
    check(contains(emitted.source, "default:"), "missing switch default");
    check(contains(emitted.source, "break;"), "missing break statement");
    check(contains(emitted.source, "continue;"), "missing continue statement");

    // The RAII guards record the branches exactly once: the first if owns an
    // else branch that holds the else-if if, whose own else branch holds the
    // final assignment.
    const IfStmt *first_if = nullptr;
    for (const Statement *statement : kernel.function()->body()->statements()) {
        if (auto *stmt = dynamic_cast<const IfStmt *>(statement)) {
            first_if = stmt;
            break;
        }
    }
    check(first_if != nullptr, "the first $if did not create an IfStmt");
    check(!first_if->false_branch()->statements().empty(), "the $else branch is empty");

    const IfStmt *else_if = nullptr;
    for (const Statement *statement : first_if->false_branch()->statements()) {
        if (auto *stmt = dynamic_cast<const IfStmt *>(statement)) {
            else_if = stmt;
            break;
        }
    }
    check(else_if != nullptr, "the $else $if did not nest an IfStmt in the else branch");
    check(!else_if->false_branch()->statements().empty(), "the chained $else branch is empty");

    // `$for (init; cond; step)`: four ForStmt nodes, each with its loop variable,
    // condition and increment resolved from the native header.
    size_t for_count = 0u;
    for (const Statement *statement : kernel.function()->body()->statements()) {
        if (auto *for_stmt = dynamic_cast<const ForStmt *>(statement)) {
            ++for_count;
            check(for_stmt->var() != nullptr, "the $for header did not resolve the loop variable");
            check(for_stmt->condition() != nullptr, "the $for header did not capture the condition");
            check(for_stmt->step() != nullptr, "the $for header did not resolve the step");
            check(dynamic_cast<const RefExpr *>(for_stmt->var()) != nullptr,
                  "the loop variable must be a real local (not a raw expression)");
            // The condition must stay a device expression, not a hoisted local:
            // a Bool variable condition is a plain RefExpr, expression
            // conditions are operators over the loop variable.
            check(!dynamic_cast<const LiteralExpr *>(for_stmt->condition()),
                  "the loop condition must not collapse to a literal");
        }
    }
    check(for_count == 4u, "the $for loops did not become ForStmt nodes");

    return EXIT_SUCCESS;
}
