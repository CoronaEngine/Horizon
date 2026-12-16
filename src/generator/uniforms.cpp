#include "uniforms.h"
#include "slang/shader_parameters.h"

#include "core/util/logging.h"
#include "core/util/util.h"

#include <algorithm>

namespace ocarina {

void UniformLayout::set_value(std::span<std::byte> destination, const Expression *expression,
                              const void *value, size_t size, const char *stage) const noexcept {
    const auto *reference = dynamic_cast<const VariableExpr *>(expression);
    OC_ERROR_IF(!reference, stage, " uniform must be a variable reference");
    const string name = reference->variable().final_name();
    for (const auto &field : fields) {
        if (field.resource || field.name != name) continue;
        OC_ERROR_IF(field.type->size() != size || field.offset > destination.size() ||
                        size > destination.size() - field.offset,
                    stage, " uniform '", name, "' does not match the shader layout");
        oc_memcpy(destination.data() + field.offset, value, size);
        return;
    }
    OC_ERROR(stage, " uniform '", name, "' is not used");
}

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

// Keep one field per capture, ordered vertex first, then fragment.
void append_resource_uniforms(UniformLayout &layout, const Function &function) {
    function.for_each_captured_resource([&](const CapturedResource &resource) {
        const Variable &variable = resource.expression()->variable();
        layout.fields.push_back({variable.type(), raster_resource_name(variable), 0u, true});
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

// A logical type such as ByteBuffer can have size zero. Pack the descriptor
// consumed by the shader, starting each record on a 16-byte boundary.
void layout_resource_offsets(UniformLayout &layout) {
    uint32_t offset = 0u;
    for (UniformField &field : layout.fields) {
        if (!field.resource) continue;
        offset = static_cast<uint32_t>(mem_offset(offset, 16u));
        field.offset = offset;
        offset += static_cast<uint32_t>(ShaderParameterLayout::size(field.type));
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

    append_resource_uniforms(layout, vertex);
    append_resource_uniforms(layout, fragment);
    layout_resource_offsets(layout);
    return layout;
}

}// namespace ocarina
