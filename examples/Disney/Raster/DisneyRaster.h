#pragma once

#include "../../ExampleBase.h"
#include "../../RasterExamples/RasterExampleSupport.h"

#include "rhi/resources/buffer.h"
#include "rhi/resources/texture.h"

#include <ktm/ktm.h>

#include <cstdint>
#include <vector>

// Raster-API variant of the Disney example: the material sphere grid shaded with
// the Disney BRDF evaluated per pixel. Each instance is one draw so the fragment
// kernel can fetch its own material from a captured storage buffer.
class DisneyRaster final : public ExampleBase {
public:
    explicit DisneyRaster(void *native_window);
    ~DisneyRaster() override = default;
    void run(float) override;

private:
    static constexpr int rows = 10;
    static constexpr int columns = 11;
    static constexpr int instance_count = rows * columns;
    static constexpr int slices = 48;
    static constexpr int stacks = 24;
    static constexpr uint32_t vertices_per_instance = (slices + 1) * (stacks + 1);
    static constexpr uint32_t indices_per_instance = 2u * slices * stacks * 3u;

    raster_example::Host host_;
    ocarina::RasterPipeline pipeline_;
    ocarina::Buffer<ocarina::float4> vertex_buffer_;
    ocarina::Buffer<uint32_t> index_buffer_;
    ocarina::Buffer<ocarina::float4> material_buffer_;
    ocarina::Texture2D radiance_atlas_;
    ocarina::Texture2D irradiance_atlas_;
    // Host-known material feature for the clearcoat branch-pruning `$if`.
    std::vector<uint8_t> material_clearcoat_;

    ocarina::Float4x4 view_projection_;
    ocarina::Float4 cam_pos_;
    ocarina::Float4 light_dir_;
    ocarina::Uint material_index_;
    ocarina::float4x4 view_projection_value_{};
    ocarina::float4 cam_pos_value_{};
    ocarina::float4 light_dir_value_{};
    // Updated before each draw; the fragment kernel's branch-pruning detector
    // reads it to select the clearcoat variant.
    bool host_clearcoat_{false};

    uint32_t index_count_{0};
};
