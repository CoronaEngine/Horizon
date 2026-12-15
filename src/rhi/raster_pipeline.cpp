//
// Raster pipeline resource: creation and draw recording.
//

#include "raster_pipeline.h"

#include "ast/function.h"
#include "core/type.h"

namespace ocarina {

namespace {

// The vertex ABI only has to describe value types the Vulkan vertex input
// understands; anything else must be spelled out by the caller.
[[nodiscard]] bool vertex_format_of(const Type *type, VertexFormat &format) noexcept {
    if (type == Type::of<float>()) {
        format = VertexFormat::FLOAT;
    } else if (type == Type::of<float2>()) {
        format = VertexFormat::FLOAT2;
    } else if (type == Type::of<float3>()) {
        format = VertexFormat::FLOAT3;
    } else if (type == Type::of<float4>()) {
        format = VertexFormat::FLOAT4;
    } else if (type == Type::of<uint>()) {
        format = VertexFormat::UINT;
    } else if (type == Type::of<uint2>()) {
        format = VertexFormat::UINT2;
    } else if (type == Type::of<uint3>()) {
        format = VertexFormat::UINT3;
    } else if (type == Type::of<uint4>()) {
        format = VertexFormat::UINT4;
    } else {
        return false;
    }
    return true;
}

// A caller that spelled out attributes keeps them; otherwise the kernel decides.
[[nodiscard]] RasterPipelineDesc resolve_vertex_layout(const Function &vertex,
                                                       RasterPipelineDesc desc) noexcept {
    if (!desc.vertex_attributes.empty()) {
        return desc;
    }
    RasterPipelineDesc layout = vertex_input_layout(vertex);
    desc.vertex_attributes = ocarina::move(layout.vertex_attributes);
    desc.vertex_stride = layout.vertex_stride;
    return desc;
}

}// namespace

RasterPipelineDesc vertex_input_layout(const Function &vertex) noexcept {
    RasterPipelineDesc layout;
    uint32_t offset = 0u;
    uint32_t location = 0u;
    for (const Variable &input : vertex.input_vars()) {
        VertexFormat format{};
        OC_ERROR_IF(!vertex_format_of(input.type(), format),
                    "Cannot derive the vertex ABI from input '", input.final_name(),
                    "': set RasterPipelineDesc::vertex_attributes explicitly");
        layout.vertex_attributes.push_back({location++, offset, format});
        offset += vertex_format_size(format);
    }
    layout.vertex_stride = offset;
    return layout;
}

RasterPipeline::RasterPipeline(Device::Impl *device, ocarina::shared_ptr<Function> vertex,
                               ocarina::shared_ptr<Function> fragment, RasterPipelineDesc desc,
                               const string &description) noexcept
    : RHIResource(device, Tag::RASTER_PIPELINE,
                  device->create_raster_pipeline(*vertex, *fragment,
                                                 resolve_vertex_layout(*vertex, desc),
                                                 description)) {
    vertex_ = ocarina::move(vertex);
    fragment_ = ocarina::move(fragment);
    uniform_layout_ = pipeline_uniform_layout(*vertex_, *fragment_);
    uniform_bytes_.assign(uniform_layout_.value_size, uint8_t{0});
    resource_bytes_.assign(uniform_layout_.resource_size, uint8_t{0});
}

RasterDrawCommand *RasterPipeline::draw(const Texture2D &color, const Texture2D &depth,
                                        handle_ty vertex_buffer, handle_ty index_buffer,
                                        uint32_t index_count, bool index_32bit,
                                        bool clear, float4 clear_color,
                                        float clear_depth, uint32_t first_index,
                                        int32_t vertex_offset) const noexcept {
    // Captured textures/buffers live in the same block as the value uniforms and
    // are bound by capturing the resource, exactly like compute kernels: no
    // explicit set() call is needed.
    ocarina::vector<uint8_t> uniforms = uniform_bytes_;
    ocarina::vector<uint8_t> resources = resource_bytes_;
    const auto pack_resources = [&](const ocarina::shared_ptr<Function> &function) {
        if (function == nullptr) return;
        function->for_each_captured_resource([&](const CapturedResource &resource) {
            const string name = resource.expression()->variable().final_name();
            for (const UniformField &field : uniform_layout_.fields) {
                if (!field.resource || field.name != name) continue;
                const MemoryBlock &block = resource.block();
                if (block.address != nullptr && field.offset + block.size <= resources.size()) {
                    oc_memcpy(resources.data() + field.offset, block.address, block.size);
                }
                break;
            }
        });
    };
    pack_resources(vertex_);
    pack_resources(fragment_);

    handle_ty pipeline_handle = handle();
    if (valid() && pipeline_handle != 0u && pipeline_handle != InvalidUI64) {
        pipeline_handle = impl()->entry_handle();
    }
    return RasterDrawCommand::create(pipeline_handle, color.handle(), depth.handle(),
                                     vertex_buffer, index_buffer, index_count,
                                     index_32bit, clear, clear_color, clear_depth,
                                     ocarina::move(uniforms), ocarina::move(resources),
                                     first_index, vertex_offset);
}

}// namespace ocarina
