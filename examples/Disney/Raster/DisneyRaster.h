#pragma once

#include "../../RasterExamples/RasterExampleSupport.h"

#include <ktm/ktm.h>

#include <array>
#include <cstdint>
#include <vector>

// All three modes draw the same material grid. Raster specializes the clearcoat
// branch per sphere. Edsl and Slang share a sphere mesh across indirect draws.
class DisneyRaster final {
public:
    explicit DisneyRaster(void *native_window, ocarina_example::RasterMode mode = ocarina_example::RasterMode::Raster);
    void run(float seconds);

private:
    static constexpr int rows = 10;
    static constexpr int columns = 11;
    static constexpr int instance_count = rows * columns;
    static constexpr int slices = 48;
    static constexpr int stacks = 24;
    static constexpr uint32_t vertices_per_instance = (slices + 1) * (stacks + 1);
    static constexpr uint32_t indices_per_instance = 2u * slices * stacks * 3u;

    raster_example::Host host_;
    ocarina::RasterProgram program_;
    std::array<::RasterPipeline<>, 2> pipelines_;
    HardwareBuffer vertex_buffer_;
    HardwareBuffer index_buffer_;
    HardwareBuffer command_buffer_;
    ocarina_example::RasterMode mode_;
    HardwareBuffer material_buffer_;
    HardwareImage radiance_atlas_;
    HardwareImage irradiance_atlas_;
    // Host-known material feature for the clearcoat branch-pruning `$if`.
    std::vector<uint8_t> material_clearcoat_;

    ocarina::Float4x4 view_projection_;
    ocarina::Float4 cam_pos_;
    ocarina::Float4 light_dir_;
    ocarina::Uint material_index_;
    ocarina::float4x4 view_projection_value_{};
    ocarina::float4 cam_pos_value_{};
    ocarina::float4 light_dir_value_{};
    // Evaluate this host condition once for each pipeline during setup.
    bool host_clearcoat_{false};
};
