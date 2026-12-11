#pragma once

#include "../../ExampleBase.h"
#include "../../RasterExamples/RasterExampleSupport.h"

#include "rhi/resources/buffer.h"

#include <cstdint>
#include <vector>

// Raster-API variant of the Disney example: the material sphere grid rendered
// through the Ocarina raster pipeline instead of a ray tracer.
class DisneyRaster final : public ExampleBase {
public:
    explicit DisneyRaster(void *native_window);
    ~DisneyRaster() override = default;
    void run(float) override;

private:
    raster_example::Host host_;
    ocarina::RasterPipeline pipeline_;
    ocarina::Buffer<ocarina::float4> vertex_buffer_;
    ocarina::Buffer<uint32_t> index_buffer_;
    ocarina::Float4 tint_;
    uint32_t index_count_{0};
};
