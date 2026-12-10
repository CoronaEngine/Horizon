//
// Value uniforms of a raster pipeline: the list and byte layout shared by the
// generated shader struct, the pipeline layout and the host-side binding.
//

#pragma once

#include "ast/function.h"
#include "core/stl.h"

namespace ocarina {

// One value uniform of a raster pipeline, placed the way the emitted
// OcarinaUniforms struct packs it.
struct RasterUniformField {
    const Type *type{};
    string name;
    uint32_t offset{};
};

struct RasterUniformLayout {
    ocarina::vector<RasterUniformField> fields;
    // Bytes of push-constant data the draw must provide.
    uint32_t size{};
};

// Merged value uniforms of the vertex and fragment stages (vertex first, then
// fragment), laid out like the OcarinaUniforms struct both stages declare.
[[nodiscard]] RasterUniformLayout raster_uniform_layout(const Function &vertex,
                                                        const Function &fragment);

}// namespace ocarina
