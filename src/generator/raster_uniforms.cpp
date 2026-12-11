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
                layout.fields.push_back({uniform.type(), uniform.final_name(), 0u, false});
            } else {
                OC_ERROR_IF(found->type->hash() != uniform.type()->hash(),
                            "Raster stages use conflicting uniform types for '",
                            uniform.final_name(), "'");
            }
        }
    };
    merge(vertex);
    merge(fragment);

    // Match the emitted struct exactly: every capture a stage declares gets a
    // field, so the local loads and the block layout always agree.
    const auto merge_resource = [&](const Function &function) {
        function.for_each_captured_resource([&](const CapturedResource &resource) {
            const Variable &variable = resource.expression()->variable();
            const auto found = std::find_if(layout.fields.begin(), layout.fields.end(),
                                            [&](const RasterUniformField &field) {
                                                return field.resource && field.name == variable.final_name();
                                            });
            if (found == layout.fields.end()) {
                layout.fields.push_back({variable.type(), variable.final_name(), 0u, true});
            }
        });
    };
    merge_resource(vertex);
    merge_resource(fragment);

    // Values live in the push-constant block, resources in the set 1 UBO, so a
    // scene is not limited by the 128-byte push-constant budget.
    uint32_t offset = 0u;
    for (RasterUniformField &field : layout.fields) {
        if (field.resource) continue;
        offset = static_cast<uint32_t>(mem_offset(offset, field.type->alignment()));
        field.offset = offset;
        offset += static_cast<uint32_t>(field.type->size());
    }
    layout.value_size = static_cast<uint32_t>(mem_offset(offset, 16u));

    offset = 0u;
    for (RasterUniformField &field : layout.fields) {
        if (!field.resource) continue;
        // Slang pads each struct member to 16 bytes inside a constant buffer, so
        // the host mirrors that with fixed 16-byte resource slots.
        offset = static_cast<uint32_t>(mem_offset(offset, 16u));
        field.offset = offset;
        offset += static_cast<uint32_t>(field.type->size());
    }
    layout.resource_size = static_cast<uint32_t>(mem_offset(offset, 16u));
    return layout;
}

}// namespace ocarina
