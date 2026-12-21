#pragma once

#include "core/header.h"
#include "core/stl.h"
#include "shader_library.h"

namespace ocarina {

class Function;

struct FunctionRequirements {
    bool uses_trace{};
    bool requires_compute_workgroups{};
    bool uses_warp{};
    bool uses_subgroup{};
    bool uses_subgroup_arithmetic{};
    bool uses_subgroup_ballot{};
    vector<string> diagnostic_sources;
    unordered_set<const Function *> reachable_functions;
    vector<std::shared_ptr<const ShaderLibrary>> libraries;
};

[[nodiscard]] OC_AST_API FunctionRequirements analyze_function_requirements(const Function &function) noexcept;

}// namespace ocarina
