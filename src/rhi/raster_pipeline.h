//
// Raster pipeline: the drawing half of the Ocarina RHI.
//
// Compute records a dispatch; raster records one indexed draw into a colour
// attachment (plus an optional depth attachment). A pipeline is built from the
// two entry-point kernels the DSL produces, and the vertex ABI is derived from
// the vertex kernel's parameter list unless the caller overrides it.
//
// Resource model (identical to compute):
//   set 0  device global bindless set: sampled textures, samplers, buffers
//   set 1  OcarinaResources: captured resource descriptors, one 16-byte slot each
//   push   OcarinaUniforms: value uniforms (scalars, vectors, matrices)
//
// Usage:
//   ocarina::RasterPipeline pipeline = device.compile_raster(vertex, fragment, {}, "name");
//   pipeline.set(view_projection, matrix);        // value uniform, keyed by the Var
//   stream << pipeline.draw(color, depth, vertices, indices, index_count) << commit();
//

#pragma once

#include "command.h"
#include "core/header.h"
#include "core/stl.h"
#include "core/util/logging.h"
#include "core/util/util.h"
#include "device.h"
#include "generator/uniforms.h"
#include "graphics_descriptions.h"
#include "resources/buffer.h"
#include "resources/texture.h"

namespace ocarina {

// A compiled vertex+fragment pair plus its render passes and pipelines.
// Attachments are resolved lazily: the first draw against a (colour, depth)
// pair creates the render passes, framebuffer and graphics pipeline for it.
class OC_RHI_API RasterPipeline : public RHIResource {
public:
    class Impl {
    public:
        virtual ~Impl() = default;
        virtual void launch(handle_ty stream, RasterDrawCommand *cmd) noexcept = 0;
        // Branch pruning returns the pipeline variant selected for the current
        // host conditions; plain pipelines return themselves.
        [[nodiscard]] virtual handle_ty entry_handle() const noexcept {
            return reinterpret_cast<handle_ty>(const_cast<Impl *>(this));
        }
        virtual void destroy() noexcept { delete this; }
    };

    using RHIResource::RHIResource;

    RasterPipeline() = default;
    RasterPipeline(Device::Impl *device, ocarina::shared_ptr<Function> vertex,
                   ocarina::shared_ptr<Function> fragment, RasterPipelineDesc desc,
                   const string &description) noexcept;

    [[nodiscard]] Impl *impl() noexcept { return reinterpret_cast<Impl *>(handle_); }
    [[nodiscard]] const Impl *impl() const noexcept { return reinterpret_cast<const Impl *>(handle_); }

    // Bind a value uniform before recording draws. `uniform` must be one of the
    // Vars the kernels captured from outside the lambda; the value type has to
    // match the Var exactly. Binding is by Var, so the call order does not matter
    // and a Var the pipeline never uses reports an error.
    template<typename T>
    void set(const Var<T> &uniform, const T &value) noexcept {
        const auto *reference = dynamic_cast<const VariableExpr *>(uniform.expression());
        OC_ERROR_IF(reference == nullptr, "A raster uniform must be a variable reference");
        const string name = reference->variable().final_name();
        for (const UniformField &field : uniform_layout_.fields) {
            if (field.resource || field.name != name) continue;
            OC_ERROR_IF(field.type->size() != sizeof(T),
                        "Raster uniform '", name, "' does not match the shader type");
            oc_memcpy(uniform_bytes_.data() + field.offset, &value, sizeof(T));
            return;
        }
        OC_ERROR("Raster uniform '", name, "' is not used by the pipeline");
    }

    // Record one indexed draw. The command snapshots the currently bound
    // uniforms and captured-resource descriptors, so set() after this call only
    // affects later draws.
    //
    //   color, depth      render targets; depth may be a default Texture2D
    //   vertex_buffer     RHI buffer handle (device address of the vertex data)
    //   index_buffer      RHI buffer handle (16- or 32-bit indices)
    //   index_count       indices this draw consumes
    //   clear             clear the targets first, otherwise load them
    //   first_index       offset into the index buffer (shared-buffer draws)
    //   vertex_offset     added to every index (shared-buffer draws)
    [[nodiscard]] RasterDrawCommand *draw(const Texture2D &color, const Texture2D &depth,
                                          handle_ty vertex_buffer, handle_ty index_buffer,
                                          uint32_t index_count, bool index_32bit = true,
                                          bool clear = true,
                                          float4 clear_color = {0.f, 0.f, 0.f, 1.f},
                                          float clear_depth = 1.f,
                                          uint32_t first_index = 0u,
                                          int32_t vertex_offset = 0) const noexcept;

    // Typed overload: forwards the buffers' RHI handles.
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
    // Layout shared by the generated shader and the host-side packing.
    UniformLayout uniform_layout_;
    // Push-constant block (values) and set 1 block (captured descriptors).
    ocarina::vector<uint8_t> uniform_bytes_;
    ocarina::vector<uint8_t> resource_bytes_;
    // Kept alive: draw() reads their captured-resource descriptors.
    ocarina::shared_ptr<Function> vertex_;
    ocarina::shared_ptr<Function> fragment_;
};

// ── Pipeline creation ────────────────────────────────────────────────────────

// Create a raster pipeline from the two DSL entry points. The vertex ABI is
// derived from the vertex kernel's parameters unless `desc` overrides it.
template<typename V, typename F>
RasterPipeline Device::compile_raster(const Kernel<V> &vertex, const Kernel<F> &fragment,
                                      RasterPipelineDesc desc, const string &description) const noexcept {
    return create<RasterPipeline>(vertex.function(), fragment.function(),
                                  ocarina::move(desc), description);
}

// Compile the same pipeline asynchronously; the returned handle is usable once
// the task completes, like async_compile for compute shaders.
template<typename V, typename F>
auto Device::async_compile_raster(Kernel<V> &&vertex, Kernel<F> &&fragment,
                                  RasterPipelineDesc desc, const string &description) const noexcept {
    return async([this, vertex = ocarina::move(vertex), fragment = ocarina::move(fragment),
                  desc = ocarina::move(desc), description]() mutable {
        return compile_raster(vertex, fragment, ocarina::move(desc), description);
    });
}

// Sugar for device.compile_raster(...), kept for symmetry with the older entry.
template<typename V, typename F>
[[nodiscard]] RasterPipeline create_raster_pipeline(const Device &device, const Kernel<V> &vertex,
                                                    const Kernel<F> &fragment,
                                                    RasterPipelineDesc desc = {},
                                                    const string &description = "") noexcept {
    return device.compile_raster(vertex, fragment, ocarina::move(desc), description);
}

// ── Vertex ABI derivation ────────────────────────────────────────────────────

// One attribute per vertex-kernel parameter, in declaration order and tightly
// packed: parameter i becomes the shader input at TEXCOORD i. The format comes
// from the parameter type (Float/Float2..4/Uint/Uint2..4). compile_raster uses
// this whenever RasterPipelineDesc::vertex_attributes is left empty.
[[nodiscard]] OC_RHI_API RasterPipelineDesc vertex_input_layout(const Function &vertex) noexcept;

}// namespace ocarina
