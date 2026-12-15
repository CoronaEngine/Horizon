#include "tests/backend_test.h"
#include "dsl/dsl.h"
#include "rhi/context.h"
#include "rhi/raster_pipeline.h"

#include <cstdlib>
#include <iostream>
#include <vector>

using namespace ocarina;

namespace {

struct Vertex {
    float position[3];
    float uv[2];
};

bool failures = false;

void check(bool condition, const char *what) {
    if (condition) return;
    if (!failures) std::cerr << "raster branch pruning: " << what << std::endl;
    failures = true;
}

}// namespace

int main() {
    Device device = create_test_device();
    constexpr uint32_t width = 64u;
    constexpr uint32_t height = 64u;
    Texture2D color = device.create_texture2d(make_uint2(width, height), PixelStorage::BYTE4,
                                              TextureUsageFlags::RenderTarget, "branch_color");
    Texture2D depth = device.create_texture2d(make_uint2(width, height), PixelStorage::D32F,
                                              TextureUsageFlags::DepthStencil, "branch_depth");

    // Host conditions in both raster stages: the vertex branch moves the
    // triangle offscreen, the fragment branch picks a red or a blue target.
    bool host_shift = false;
    bool host_red = true;

    Kernel vertex = [&](Float3 pos, Float2 uv) -> Float2 {
        $if(host_shift) {
            position() = make_float4(pos.x + 10.f, pos.y, 0.5f, 1.f);
        }
        $else {
            position() = make_float4(pos.x, pos.y, 0.5f, 1.f);
        }
        return uv;
    };
    Kernel fragment = [&](Float2 uv) {
        // Each branch writes target() directly; position()/target() become an
        // inout OcarinaVertexOutput/OcarinaFragmentOutput branch parameter.
        $if(host_red) {
            target() = make_float4(1.f, uv.y * 0.25f, 0.05f, 1.f);
        }
        $else {
            target() = make_float4(uv.x * 0.25f, 0.05f, 1.f, 1.f);
        }
    };

    RasterPipeline pipeline = device.compile_raster(vertex, fragment, {}, "branch-pruning-raster");

    std::vector<Vertex> vertices{
        {{-1.f, -1.f, 0.f}, {0.f, 0.f}},
        {{3.f, -1.f, 0.f}, {2.f, 0.f}},
        {{-1.f, 3.f, 0.f}, {0.f, 2.f}},
    };
    std::vector<uint32_t> indices{0u, 1u, 2u};
    Buffer<Vertex> vertex_buffer = device.create_buffer<Vertex>(vertices.size(), "branch_vertices");
    Buffer<uint32_t> index_buffer = device.create_buffer<uint32_t>(indices.size(), "branch_indices");
    Stream stream = device.create_stream();
    stream << vertex_buffer.upload(vertices.data()) << index_buffer.upload(indices.data()) << commit();

    vector<uint8_t> pixels(size_t(width) * height * 4u);
    auto draw = [&]() {
        stream << pipeline.draw(color, depth, vertex_buffer, index_buffer, 3u, true, true,
                                make_float4(0.f, 0.f, 0.f, 1.f)) << commit();
        stream.wait();
        stream << color.download_sync(pixels.data()) << commit();
        stream.wait();
    };
    auto center = [&]() -> const uint8_t * {
        return &pixels[(size_t(height / 2u) * width + width / 2u) * 4u];
    };

    // The true vertex branch moves every clip position beyond the right edge;
    // the target must stay at the black clear value.
    host_shift = true;
    host_red = true;
    draw();
    const uint8_t *pixel = center();
    check(pixel[0] < 8u && pixel[1] < 8u && pixel[2] < 8u,
          "vertex true branch should move the triangle offscreen");

    // Normal vertex, fragment true branch: red target.
    host_shift = false;
    host_red = true;
    draw();
    pixel = center();
    check(pixel[0] > 200u && pixel[2] < 64u, "fragment true branch should render red");

    // Normal vertex, fragment false branch: blue target.
    host_red = false;
    draw();
    pixel = center();
    check(pixel[2] > 200u && pixel[0] < 64u, "fragment false branch should render blue");

    // Switching back must reuse the red variant.
    host_red = true;
    draw();
    pixel = center();
    check(pixel[0] > 200u && pixel[2] < 64u, "switching back should render red again");

    std::cout << (failures ? "raster branch pruning failed" : "raster branch pruning checks passed")
              << std::endl;
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
