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
//   raster               push constants (values) + set 1 UBO (captured resources)
//   compute / raytracing set 2 UBO (values); resources travel with the arguments
//

#pragma once

#include "ast/function.h"
#include "core/stl.h"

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
    // Bytes of value data: push constants for raster, the set 2 UBO for compute.
    uint32_t value_size{};
    // Bytes of the set 1 resource-descriptor block (raster only).
    uint32_t resource_size{};
};

// Value uniforms of one entry point (compute and raytracing), in declaration
// order. Captured resources are not part of it: they travel with the argument
// blob and are read through the bindless set.
[[nodiscard]] UniformLayout uniform_layout(const Function &function);

// Raster pipeline layout: value uniforms of both stages (vertex first, then
// fragment), followed by their captured resources, matching the
// OcarinaUniforms/OcarinaResources structs the two stages declare.
[[nodiscard]] UniformLayout pipeline_uniform_layout(const Function &vertex,
                                                        const Function &fragment);

}// namespace ocarina
