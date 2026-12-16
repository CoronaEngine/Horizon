#pragma once

#include "../../ExampleBase.h"
#include "../../RasterExamples/RasterExampleSupport.h"

#include <ktm/ktm.h>

#include <cstdint>
#include <vector>

// Raster-API variant of the Baseline example: the viking room model rendered
// through the Ocarina raster pipeline instead of a ray tracer.
class BaselineRaster final : public ExampleBase {
public:
    explicit BaselineRaster(void *native_window);
    ~BaselineRaster() override = default;
    void run(float seconds) override;

private:
    raster_example::Host host_;
    ocarina::RasterProgram program_;
    ::RasterPipeline<> pipeline_;
    HardwareBuffer position_buffer_;
    HardwareBuffer index_buffer_;
    HardwareImage albedo_texture_;

    std::vector<ktm::fvec3> positions_;
    std::vector<ktm::fvec2> texcoords_;
    std::vector<uint32_t> indices_;
    std::vector<ocarina::float4> frame_vertices_;
    uint32_t index_count_{0};
};
