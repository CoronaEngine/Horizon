#include "raster_uniforms.h"

#include "core/util/logging.h"
#include "core/util/util.h"

#include <algorithm>

namespace ocarina {

RasterUniformLayout raster_uniform_layout(const Function &vertex, const Function &fragment) {
    RasterUniformLayout layout;
    const auto merge = [&](const Function &function) {
        for (const Variable &uniform : function.uniform_vars()) {
            const auto found = std::find_if(layout.fields.begin(), layout.fields.end(),
                                            [&](const RasterUniformField &field) {
                                                return field.name == uniform.final_name();
                                            });
            if (found == layout.fields.end()) {
                layout.fields.push_back({uniform.type(), uniform.final_name(), 0u});
            } else {
                OC_ERROR_IF(found->type->hash() != uniform.type()->hash(),
                            "Raster stages use conflicting uniform types for '",
                            uniform.final_name(), "'");
            }
        }
    };
    merge(vertex);
    merge(fragment);
    // Dedup by descriptor address: the same resource can be captured once per
    // stage or once per child function, with different generated names.
    ocarina::vector<const void *> seen_resources;
    const auto merge_resource = [&](const Function &function) {
        function.for_each_captured_resource([&](const CapturedResource &resource) {
            const void *handle = resource.handle_ptr();
            if (std::find(seen_resources.begin(), seen_resources.end(), handle) != seen_resources.end()) return;
            seen_resources.push_back(handle);
            const Variable &variable = resource.expression()->variable();
            layout.fields.push_back({variable.type(), variable.final_name(), 0u});
        });
    };
    merge_resource(vertex);
    merge_resource(fragment);

    uint32_t offset = 0u;
    for (RasterUniformField &field : layout.fields) {
        offset = static_cast<uint32_t>(mem_offset(offset, field.type->alignment()));
        field.offset = offset;
        offset += static_cast<uint32_t>(field.type->size());
    }
    // Push constants are byte-addressed; keep the range a multiple of 16 so a
    // matrix uniform never straddles the rounded end.
    layout.size = static_cast<uint32_t>(mem_offset(offset, 16u));
    return layout;
}

}// namespace ocarina
