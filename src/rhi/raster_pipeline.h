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
#include "device.h"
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

    // Record one indexed draw of `index_count` indices from `index`. Vertex and
    // index buffers are addressed by their RHI buffer handle (device address).
    [[nodiscard]] RasterDrawCommand *draw(const Texture2D &color, const Texture2D &depth,
                                          handle_ty vertex_buffer, handle_ty index_buffer,
                                          uint32_t index_count, bool index_32bit = true,
                                          bool clear = true) const noexcept;
};

// Derives the vertex input layout from the vertex kernel's parameter list: one
// attribute per input in declaration order, tightly packed (attribute i becomes
// the shader's TEXCOORD i). create_raster_pipeline uses it whenever the caller
// leaves RasterPipelineDesc::vertex_attributes empty.
[[nodiscard]] OC_RHI_API RasterPipelineDesc vertex_input_layout(const Function &vertex) noexcept;

// Create a raster pipeline from the two DSL entry points and the vertex ABI.
template<typename V, typename F>
[[nodiscard]] RasterPipeline create_raster_pipeline(const Device &device, const Kernel<V> &vertex,
                                                    const Kernel<F> &fragment,
                                                    RasterPipelineDesc desc = {},
                                                    const string &description = "") noexcept {
    return device.create<RasterPipeline>(vertex.function(), fragment.function(),
                                         ocarina::move(desc), description);
}

}// namespace ocarina
