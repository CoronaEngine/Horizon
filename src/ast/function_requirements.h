#pragma once

#include "core/header.h"
#include "core/stl.h"
#include "shader_library.h"

namespace ocarina {

class Function;

struct FunctionRequirements {
    bool has_host_branches{};
    uint64_t expression_types{};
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

[[nodiscard]] OC_AST_API FunctionRequirements analyze_function_requirements(const Function &function, bool collect_types = false) noexcept;

}// namespace ocarina
