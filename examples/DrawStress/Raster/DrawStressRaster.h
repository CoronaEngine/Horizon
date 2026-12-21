#pragma once

#include "../../RasterExamples/RasterExampleSupport.h"

#include <cstdint>
#include <vector>

// One indexed indirect command per cube. The vertex kernel reads each cube's
// clip-space matrix from a captured storage buffer.
class DrawStressRaster final {
public:
    explicit DrawStressRaster(void *native_window,
                              ocarina_example::RasterMode mode = ocarina_example::RasterMode::Raster);
    void run(float seconds);

private:
    static constexpr int dim = 40;
    static constexpr int draw_count = dim * dim * dim;

    raster_example::Host host_;
    ocarina::RasterProgram program_;
    ::RasterPipeline<> pipeline_;
    HardwareBuffer vertex_buffer_;
    HardwareBuffer index_buffer_;
    HardwareBuffer command_buffer_;
    HardwareBuffer matrix_buffer_;
    std::vector<ocarina::float4x4> matrices_;
    ktm::fmat4x4 view_projection_{};
    std::vector<ktm::fvec4> translations_;
};
