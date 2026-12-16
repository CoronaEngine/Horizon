#pragma once

#include "../../ExampleBase.h"
#include "../../RasterExamples/RasterExampleSupport.h"

#include <cstdint>
#include <vector>

// Raster-API variant of the DrawStress example: the same 40^3 animated cubes as
// the Slang version, with one draw and a per-cube clip-space matrix that the
// vertex kernel reads from a captured storage buffer.
class DrawStressRaster final : public ExampleBase {
public:
    explicit DrawStressRaster(void *native_window);
    ~DrawStressRaster() override = default;
    void run(float) override;

private:
    static constexpr int dim = 40;
    static constexpr int draw_count = dim * dim * dim;

    raster_example::Host host_;
    ocarina::RasterProgram program_;
    ::RasterPipeline<> pipeline_;
    HardwareBuffer vertex_buffer_;
    HardwareBuffer index_buffer_;
    HardwareBuffer matrix_buffer_;
    std::vector<ocarina::float4x4> matrices_;
    ktm::fmat4x4 view_projection_{};
    std::vector<ktm::fvec4> translations_;
    uint32_t index_count_{0};
};
