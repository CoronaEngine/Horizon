#include "DrawStressRaster.h"

#include <glm/gtc/matrix_transform.hpp>

#include <array>
#include <cmath>
#include <vector>

namespace {

// Unit cube: eight corners and the twelve triangles of the ray-traced example.
constexpr std::array<uint32_t, 36> kCubeIndices = {
    0, 1, 2, 1, 3, 2,
    4, 6, 5, 5, 6, 7,
    0, 2, 4, 4, 2, 6,
    1, 5, 3, 5, 7, 3,
    0, 4, 1, 4, 5, 1,
    2, 3, 6, 6, 3, 7};

[[nodiscard]] std::array<glm::vec3, 8> cube_corners() {
    std::array<glm::vec3, 8> corners{};
    for (uint32_t i = 0; i < corners.size(); ++i) {
        corners[i] = glm::vec3((i & 1) ? 1.f : -1.f, (i & 2) ? -1.f : 1.f, (i & 4) ? 1.f : -1.f);
    }
    return corners;
}

}// namespace

DrawStressRaster::DrawStressRaster(void *native_window)
    : ExampleBase(native_window), host_(native_window) {
    const auto corners = cube_corners();
    const glm::mat4 view = glm::lookAt(glm::vec3(0.f, 0.f, -35.f), glm::vec3(0.f),
                                       glm::vec3(0.f, 1.f, 0.f));
    const glm::mat4 projection = raster_example::perspective(
        60.f, static_cast<float>(raster_example::width) / static_cast<float>(raster_example::height), 0.1f, 100.f);
    const glm::mat4 view_projection = projection * view;

    // One indexed draw covers the whole cloud: 64000 cubes, about 1.5M
    // triangles. The scene is static; the ray-traced example animates the cubes
    // through per-instance transforms, which the raster ABI cannot express
    // without per-draw uniform data.
    const uint32_t cube_count = static_cast<uint32_t>(dim) * dim * dim;
    std::vector<ocarina::float4> vertices;
    std::vector<uint32_t> indices;
    vertices.reserve(static_cast<size_t>(cube_count) * 16u);
    indices.reserve(static_cast<size_t>(cube_count) * kCubeIndices.size());

    for (int z = 0; z < dim; ++z) {
        for (int y = 0; y < dim; ++y) {
            for (int x = 0; x < dim; ++x) {
                const glm::vec3 centre(0.6f * (static_cast<float>(x) - 0.5f * dim),
                                       0.6f * (static_cast<float>(y) - 0.5f * dim),
                                       -15.f + 0.6f * static_cast<float>(z));
                const glm::vec3 tint = glm::vec3(
                    0.55f + 0.45f * std::abs(std::sin(static_cast<float>(x * 7 + y * 13 + z * 29))),
                    0.55f + 0.45f * std::abs(std::sin(static_cast<float>(x * 11 + y * 3 + z * 17) + 1.f)),
                    0.55f + 0.45f * std::abs(std::sin(static_cast<float>(x * 5 + y * 19 + z * 23) + 2.f)));
                const uint32_t base = static_cast<uint32_t>(vertices.size() / 2);
                for (const glm::vec3 &corner : corners) {
                    const glm::vec3 world = centre + 0.25f * corner;
                    // Same colour derivation as the ray-traced example, tinted
                    // per cube so the field is not uniform.
                    const glm::vec3 local = corner * glm::vec3(0.5f, -0.5f, -0.5f) + glm::vec3(0.5f);
                    const glm::vec3 color = glm::clamp(local * tint, glm::vec3(0.f), glm::vec3(1.f));
                    vertices.push_back(raster_example::to_clip(view_projection, world));
                    vertices.push_back(ocarina::make_float4(color.x, color.y, color.z, 1.f));
                }
                for (const uint32_t index : kCubeIndices) {
                    indices.push_back(base + index);
                }
            }
        }
    }

    index_count_ = static_cast<uint32_t>(indices.size());
    vertex_buffer_ = host_.device.create_buffer<ocarina::float4>(vertices.size(), "drawstress_raster_vertices");
    index_buffer_ = host_.device.create_buffer<uint32_t>(indices.size(), "drawstress_raster_indices");
    host_.stream << vertex_buffer_.upload(vertices.data())
                 << index_buffer_.upload(indices.data())
                 << ocarina::commit();
    ocarina::Kernel vertex = [](ocarina::Float4 clip, ocarina::Float4 color) -> ocarina::Float4 {
        ocarina::position() = clip;
        return color;
    };
    ocarina::Kernel fragment = [&](ocarina::Float4 color) { ocarina::target() = color * tint_; };
    pipeline_ = host_.device.compile_raster(vertex, fragment, {},
                                            "drawstress_raster");
}

void DrawStressRaster::run(float) {
    pipeline_.set(tint_, ocarina::make_float4(1.f, 0.98f, 0.92f, 1.f));
    raster_example::present(host_, pipeline_, vertex_buffer_, index_buffer_, index_count_);
}
