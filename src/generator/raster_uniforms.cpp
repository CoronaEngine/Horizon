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
    const auto merge_resource = [&](const Function &function) {
        function.for_each_captured_resource([&](const CapturedResource &resource) {
            const Variable &variable = resource.expression()->variable();
            const auto found = std::find_if(layout.fields.begin(), layout.fields.end(),
                                            [&](const RasterUniformField &field) {
                                                return field.name == variable.final_name();
                                            });
            if (found == layout.fields.end()) {
                layout.fields.push_back({variable.type(), variable.final_name(), 0u});
            }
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
