#pragma once

#include "../../ExampleBase.h"
#include "../../RasterExamples/RasterExampleSupport.h"

#include "rhi/resources/buffer.h"
#include "rhi/resources/texture.h"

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
    ocarina::RasterPipeline pipeline_;
    ocarina::Buffer<ocarina::float4> position_buffer_;
    ocarina::Buffer<uint32_t> index_buffer_;
    ocarina::Texture2D albedo_texture_;
    ocarina::Float4 tint_;

    std::vector<ktm::fvec3> positions_;
    std::vector<ktm::fvec3> normals_;
    std::vector<ktm::fvec2> texcoords_;
    std::vector<uint32_t> indices_;
    std::vector<ocarina::float4> frame_vertices_;
    uint32_t index_count_{0};
};
