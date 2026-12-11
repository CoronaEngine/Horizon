//
// Uniforms of a raster pipeline, split the way the compute API splits them:
//   push constants: scalar/vector/matrix value uniforms (OcarinaUniforms)
//   set 1 UBO:      captured resource descriptors (OcarinaResources)
//   set 0:          the device global bindless set
//

#pragma once

#include "ast/function.h"
#include "core/stl.h"

namespace ocarina {

// One uniform of a raster pipeline: either a value pushed with the draw or a
// captured resource descriptor read from the resource block.
struct RasterUniformField {
    const Type *type{};
    string name;
    uint32_t offset{};
    bool resource{};
};

struct RasterUniformLayout {
    ocarina::vector<RasterUniformField> fields;
    // Bytes of push-constant data the draw must provide.
    uint32_t value_size{};
    // Bytes of the set 1 uniform buffer holding the resource descriptors.
    uint32_t resource_size{};
};

// Value uniforms first (vertex stage, then fragment), then captured resources,
// laid out like the OcarinaUniforms/OcarinaResources structs both stages declare.
[[nodiscard]] RasterUniformLayout raster_uniform_layout(const Function &vertex,
                                                        const Function &fragment);

}// namespace ocarina
