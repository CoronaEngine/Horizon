//
// Uniform blocks shared by every Ocarina entry point.
//
// The DSL classifies variables the same way for all stages:
//   uniform  a Var declared outside the kernel lambda
//   input    a kernel parameter (or a vertex attribute for raster)
//   output   the returned value or an SV semantic (raster only)
//
// This header owns the byte layout of the *uniform* block, which every stage
// consumes the same way:
//   raster               push constants (values) + set 3 UBO (captured resources)
//   compute / raytracing set 3 UBO (values); resources travel with the arguments
//

#pragma once

#include "ast/function.h"
#include "core/stl.h"
#include <span>

namespace ocarina {

// One field of a uniform block: either a value pushed/bound with the draw or a
// captured resource descriptor read from the resource block.
struct UniformField {
    const Type *type{};
    string name;
    uint32_t offset{};
    bool resource{};
};

struct UniformLayout {
    ocarina::vector<UniformField> fields;
    // Bytes of value data: push constants for raster, the set 3 UBO for compute.
    uint32_t value_size{};
    // Bytes of the set 3 resource-descriptor block (raster only).
    uint32_t resource_size{};

    void set_value(std::span<std::byte> destination, const Expression *expression,
                   const void *value, size_t size, const char *stage) const noexcept;
};

// Value uniforms of one entry point (compute and raytracing), in declaration
// order. Captured resources are not part of it: they travel with the argument
// blob and are read through the bindless set.
[[nodiscard]] UniformLayout uniform_layout(const Function &function);

// Resource UIDs are local to each Function. Qualify the shared block fields
// by raster stage without renaming the AST variables used inside each entry.
[[nodiscard]] inline string raster_resource_name(const Variable &variable) {
    const auto *stage = variable.context();
    return string{stage->has_position_output() ? "oc_vs_" : "oc_fs_"} + std::to_string(variable.uid());
}

// Raster pipeline layout: value uniforms of both stages (vertex first, then
// fragment), followed by their captured resources, matching the
// OcarinaUniforms/OcarinaResources structs the two stages declare.
[[nodiscard]] UniformLayout pipeline_uniform_layout(const Function &vertex,
                                                        const Function &fragment);

}// namespace ocarina
