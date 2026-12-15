#include "uniforms.h"

#include "core/util/logging.h"
#include "core/util/util.h"

#include <algorithm>

namespace ocarina {

namespace {

// Appends the value uniforms of one stage, deduplicated by the emitted name so a
// pipeline that shares a uniform across stages declares it once.
void merge_value_uniforms(UniformLayout &layout, const Function &function) {
    for (const Variable &uniform : function.uniform_vars()) {
        const auto found = std::find_if(layout.fields.begin(), layout.fields.end(),
                                        [&](const UniformField &field) {
                                            return field.name == uniform.final_name();
                                        });
        if (found == layout.fields.end()) {
            layout.fields.push_back({uniform.type(), uniform.final_name(), 0u, false});
        } else {
            OC_ERROR_IF(found->type->hash() != uniform.type()->hash(),
                        "Stages use conflicting uniform types for '", uniform.final_name(), "'");
        }
    }
}

// Appends the captured resources of one stage, keyed by the emitted name to stay
// in lockstep with the generated OcarinaResources struct.
void merge_resource_uniforms(UniformLayout &layout, const Function &function) {
    function.for_each_captured_resource([&](const CapturedResource &resource) {
        const Variable &variable = resource.expression()->variable();
        const auto found = std::find_if(layout.fields.begin(), layout.fields.end(),
                                        [&](const UniformField &field) {
                                            return field.resource && field.name == variable.final_name();
                                        });
        if (found == layout.fields.end()) {
            layout.fields.push_back({variable.type(), variable.final_name(), 0u, true});
        }
    });
}

// Values are packed back to back with their natural alignment, then rounded to a
// 16-byte boundary because push constants and constant buffers both require it.
void layout_value_offsets(UniformLayout &layout) {
    uint32_t offset = 0u;
    for (UniformField &field : layout.fields) {
        if (field.resource) continue;
        offset = static_cast<uint32_t>(mem_offset(offset, field.type->alignment()));
        field.offset = offset;
        offset += static_cast<uint32_t>(field.type->size());
    }
    layout.value_size = static_cast<uint32_t>(mem_offset(offset, 16u));
}

// Slang pads each struct member to 16 bytes inside a constant buffer, so the host
// mirrors that with fixed 16-byte resource slots.
void layout_resource_offsets(UniformLayout &layout) {
    uint32_t offset = 0u;
    for (UniformField &field : layout.fields) {
        if (!field.resource) continue;
        offset = static_cast<uint32_t>(mem_offset(offset, 16u));
        field.offset = offset;
        offset += static_cast<uint32_t>(field.type->size());
    }
    layout.resource_size = static_cast<uint32_t>(mem_offset(offset, 16u));
}

}// namespace

UniformLayout uniform_layout(const Function &function) {
    UniformLayout layout;
    merge_value_uniforms(layout, function);
    layout_value_offsets(layout);
    return layout;
}

UniformLayout pipeline_uniform_layout(const Function &vertex, const Function &fragment) {
    UniformLayout layout;
    merge_value_uniforms(layout, vertex);
    merge_value_uniforms(layout, fragment);
    layout_value_offsets(layout);

    merge_resource_uniforms(layout, vertex);
    merge_resource_uniforms(layout, fragment);
    layout_resource_offsets(layout);
    return layout;
}

}// namespace ocarina
