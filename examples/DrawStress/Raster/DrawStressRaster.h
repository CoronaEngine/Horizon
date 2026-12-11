#pragma once

#include "../../ExampleBase.h"
#include "../../RasterExamples/RasterExampleSupport.h"

#include "rhi/resources/buffer.h"

#include <cstdint>

// Raster-API variant of the DrawStress example: dim^3 cubes rasterized in one
// indexed draw instead of being ray traced through an acceleration structure.
class DrawStressRaster final : public ExampleBase {
public:
    explicit DrawStressRaster(void *native_window);
    ~DrawStressRaster() override = default;
    void run(float) override;

private:
    static constexpr int dim = 40;

    raster_example::Host host_;
    ocarina::RasterPipeline pipeline_;
    ocarina::Buffer<ocarina::float4> vertex_buffer_;
    ocarina::Buffer<uint32_t> index_buffer_;
    ocarina::Float4 tint_;
    uint32_t index_count_{0};
};
