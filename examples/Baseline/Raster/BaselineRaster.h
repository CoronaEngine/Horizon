#pragma once

#include "../../RasterExamples/RasterExampleSupport.h"

#include <ktm/ktm.h>

#include <cstdint>
#include <vector>

// The three raster modes share Viking Room geometry, texture and camera.
class BaselineRaster final {
public:
    explicit BaselineRaster(void *native_window,
                            ocarina_example::RasterMode mode = ocarina_example::RasterMode::Raster);
    void run(float seconds);

private:
    raster_example::Host host_;
    ocarina::RasterProgram program_;
    ::RasterPipeline<> pipeline_;
    HardwareBuffer position_buffer_;
    HardwareBuffer index_buffer_;
    HardwareBuffer command_buffer_;
    HardwareImage albedo_texture_;
    ocarina::Float4x4 transform_uniform_;

    std::vector<ktm::fvec3> positions_;
    std::vector<ktm::fvec2> texcoords_;
    std::vector<ocarina::float4> frame_vertices_;
    uint32_t index_count_{0};
};
