//
// Raster pipeline resources for the Ocarina RHI.
//
// Compute records a dispatch; raster records an indexed draw into a colour (and
// optional depth) render target. A raster pipeline is created from the two
// entry-point kernels the DSL emits, together with the vertex ABI and
// fixed-function state (RasterPipelineDesc) the backend needs.
//

#pragma once

#include "core/header.h"
#include "core/stl.h"
#include "command.h"
#include "core/util/logging.h"
#include "core/util/util.h"
#include "device.h"
#include "generator/raster_uniforms.h"
#include "graphics_descriptions.h"
#include "resources/buffer.h"
#include "resources/texture.h"

namespace ocarina {

class OC_RHI_API RasterPipeline : public RHIResource {
public:
    class Impl {
    public:
        virtual ~Impl() = default;
        virtual void launch(handle_ty stream, RasterDrawCommand *cmd) noexcept = 0;
    };

    using RHIResource::RHIResource;

    RasterPipeline() = default;
    RasterPipeline(Device::Impl *device, ocarina::shared_ptr<Function> vertex,
                   ocarina::shared_ptr<Function> fragment, RasterPipelineDesc desc,
                   const string &description) noexcept;

    [[nodiscard]] Impl *impl() noexcept { return reinterpret_cast<Impl *>(handle_); }
    [[nodiscard]] const Impl *impl() const noexcept { return reinterpret_cast<const Impl *>(handle_); }

    // Bind a value uniform: one of the Vars the kernels captured from outside,
    // which form the shader's uniform block. Values are packed with the layout
    // shared by both stages and pushed with the draw.
    template<typename T>
    void set(const Var<T> &uniform, const T &value) noexcept {
        const auto *reference = dynamic_cast<const VariableExpr *>(uniform.expression());
        OC_ERROR_IF(reference == nullptr, "A raster uniform must be a variable reference");
        const string name = reference->variable().final_name();
        for (const RasterUniformField &field : uniform_layout_.fields) {
            if (field.resource || field.name != name) continue;
            OC_ERROR_IF(field.type->size() != sizeof(T),
                        "Raster uniform '", name, "' does not match the shader type");
            oc_memcpy(uniform_bytes_.data() + field.offset, &value, sizeof(T));
            return;
        }
        OC_ERROR("Raster uniform '", name, "' is not used by the pipeline");
    }

    [[nodiscard]] const ocarina::vector<uint8_t> &uniforms() const noexcept { return uniform_bytes_; }

    // Record one indexed draw of `index_count` indices from `index`. Vertex and
    // index buffers are addressed by their RHI buffer handle (device address).
    // The clear values belong to this draw, not to the pipeline.
    [[nodiscard]] RasterDrawCommand *draw(const Texture2D &color, const Texture2D &depth,
                                          handle_ty vertex_buffer, handle_ty index_buffer,
                                          uint32_t index_count, bool index_32bit = true,
                                          bool clear = true,
                                          float4 clear_color = {0.f, 0.f, 0.f, 1.f},
                                          float clear_depth = 1.f,
                                          uint32_t first_index = 0u,
                                          int32_t vertex_offset = 0) const noexcept;

    // Typed overload: the buffers already carry their device addresses.
    template<typename TV, typename TI>
    [[nodiscard]] RasterDrawCommand *draw(const Texture2D &color, const Texture2D &depth,
                                          const Buffer<TV> &vertices, const Buffer<TI> &indices,
                                          uint32_t index_count, bool index_32bit = true,
                                          bool clear = true,
                                          float4 clear_color = {0.f, 0.f, 0.f, 1.f},
                                          float clear_depth = 1.f,
                                          uint32_t first_index = 0u,
                                          int32_t vertex_offset = 0) const noexcept {
        return draw(color, depth, vertices.handle(), indices.handle(), index_count,
                    index_32bit, clear, clear_color, clear_depth, first_index, vertex_offset);
    }

private:
    RasterUniformLayout uniform_layout_;
    ocarina::vector<uint8_t> uniform_bytes_;
    ocarina::vector<uint8_t> resource_bytes_;
    ocarina::shared_ptr<Function> vertex_;
    ocarina::shared_ptr<Function> fragment_;
};

// Derives the vertex input layout from the vertex kernel's parameter list: one
// attribute per input in declaration order, tightly packed (attribute i becomes
// the shader's TEXCOORD i). create_raster_pipeline uses it whenever the caller
// leaves RasterPipelineDesc::vertex_attributes empty.
[[nodiscard]] OC_RHI_API RasterPipelineDesc vertex_input_layout(const Function &vertex) noexcept;

// Create a raster pipeline from the two DSL entry points and the vertex ABI.
template<typename V, typename F>
RasterPipeline Device::compile_raster(const Kernel<V> &vertex, const Kernel<F> &fragment,
                                      RasterPipelineDesc desc, const string &description) const noexcept {
    return create<RasterPipeline>(vertex.function(), fragment.function(),
                                  ocarina::move(desc), description);
}

template<typename V, typename F>
auto Device::async_compile_raster(Kernel<V> &&vertex, Kernel<F> &&fragment,
                                  RasterPipelineDesc desc, const string &description) const noexcept {
    return async([this, vertex = ocarina::move(vertex), fragment = ocarina::move(fragment),
                  desc = ocarina::move(desc), description]() mutable {
        return compile_raster(vertex, fragment, ocarina::move(desc), description);
    });
}

// Sugar for device.compile_raster(...), kept for symmetry with the old entry.
template<typename V, typename F>
[[nodiscard]] RasterPipeline create_raster_pipeline(const Device &device, const Kernel<V> &vertex,
                                                    const Kernel<F> &fragment,
                                                    RasterPipelineDesc desc = {},
                                                    const string &description = "") noexcept {
    return device.compile_raster(vertex, fragment, ocarina::move(desc), description);
}

}// namespace ocarina
