//
// Raster pipeline resource: creation and draw recording.
//

#include "raster_pipeline.h"

namespace ocarina {

RasterPipeline::RasterPipeline(Device::Impl *device, ocarina::shared_ptr<Function> vertex,
                               ocarina::shared_ptr<Function> fragment, RasterPipelineDesc desc,
                               const string &description) noexcept
    : RHIResource(device, Tag::RASTER_PIPELINE,
                  device->create_raster_pipeline(*vertex, *fragment, desc, description)) {}

RasterDrawCommand *RasterPipeline::draw(const Texture2D &color, const Texture2D &depth,
                                        handle_ty vertex_buffer, handle_ty index_buffer,
                                        uint32_t index_count, bool index_32bit,
                                        bool clear) const noexcept {
    return RasterDrawCommand::create(handle(), color.handle(), depth.handle(),
                                     vertex_buffer, index_buffer, index_count,
                                     index_32bit, clear);
}

}// namespace ocarina
