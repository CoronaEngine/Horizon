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
// creating a lambda per statement: `$if`/`$else`/`$elif`, `$for`, `$while`,
// `$loop` and `$switch` all expand to plain C++ statements with RAII guards.
int main() {
    Kernel kernel = [&](BufferVar<uint32_t> output) {
        const Uint index = dispatch_idx().x;
        Uint branch = 0u;

        $if(index == 0u) {
            branch = 1u;
        }
        $elif(index == 1u) {
            branch = 2u;
        }
        $else {
            branch = 3u;
        };

        $for(i, 0u, 4u) {
            branch += i;
            $if(i == 2u) {
                $continue;
            };
        };

        $while(branch > 100u) {
            branch -= 1u;
        };

        $loop {
            branch += 1u;
            $if(branch > 200u) {
                $break;
            };
        };

        $switch(index % 4u) {
            $case(0u) {
                branch = 4u;
                $break;
            };
            $default {
                branch += 5u;
                $break;
            };
        };

        output.write(index, branch);
    };

    check(kernel.function()->is_kernel(), "the lambda must build a kernel");

    const ShaderCompilationContext context{{}, ShaderExecutionMode::Compute, "control-flow-test"};
    const auto emitted = AstToSlangSource::generate(*kernel.function(), context, false, false);
    std::cout << emitted.source << std::endl;

    // if / elif / else: the elif chain is `$else $if`, so the generated else body
    // holds the nested if (the preceding comment keeps it a block).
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
    // else branch that holds the elif if, whose own else branch holds the final
    // assignment.
    const IfStmt *first_if = nullptr;
    for (const Statement *statement : kernel.function()->body()->statements()) {
        if (auto *stmt = dynamic_cast<const IfStmt *>(statement)) {
            first_if = stmt;
            break;
        }
    }
    check(first_if != nullptr, "the first $if did not create an IfStmt");
    check(!first_if->false_branch()->statements().empty(), "the $else branch is empty");

    const IfStmt *elif = nullptr;
    for (const Statement *statement : first_if->false_branch()->statements()) {
        if (auto *stmt = dynamic_cast<const IfStmt *>(statement)) {
            elif = stmt;
            break;
        }
    }
    check(elif != nullptr, "the $elif did not nest an IfStmt in the else branch");
    check(!elif->false_branch()->statements().empty(), "the chained $else branch is empty");

    return EXIT_SUCCESS;
}
