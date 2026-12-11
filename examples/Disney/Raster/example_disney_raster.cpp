#include "DisneyRaster.h"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

namespace {

constexpr int kStacks = 24;
constexpr int kSlices = 48;
constexpr int kRows = 10;
constexpr int kColumns = 11;
constexpr float kRadius = 0.42f;
constexpr float kSpacing = 1.12f;

struct Material {
    glm::vec3 base_color;
    float roughness;
};

// The same Disney material test grid as the ray-traced example: each column
// changes one parameter, each row varies it from 0 to 1.
Material material_at(int column, int row) {
    const float t = static_cast<float>(row) / static_cast<float>(kRows - 1);
    switch (column) {
        case 0: return {{1.00f, 1.00f, 1.00f}, 0.5f};
        case 1: return {{1.00f, 0.86f, 0.12f}, 0.5f};
        case 2: return {{0.92f, 0.12f, 0.12f}, 0.5f};
        case 3: return {{0.92f, 0.12f, 0.12f}, 0.5f};
        case 4: return {{0.42f, 0.32f, 0.92f}, 0.15f + 0.75f * t};
        case 5: return {{0.92f, 0.18f, 0.78f}, 0.5f};
        case 6: return {{0.62f, 0.18f, 0.14f}, 0.5f};
        case 7: return {{0.62f, 0.18f, 0.14f}, 0.5f};
        case 8: return {{0.10f, 0.34f, 0.40f}, 0.5f};
        default: return {{0.10f, 0.34f, 0.40f}, 0.5f};
    }
}

}// namespace

DisneyRaster::DisneyRaster(void *native_window)
    : ExampleBase(native_window), host_(native_window) {
    // Unit sphere in object space, Y up; every instance is a uniform scale of it.
    std::vector<glm::vec3> sphere_positions;
    std::vector<glm::vec3> sphere_normals;
    std::vector<uint32_t> sphere_indices;
    for (int y = 0; y <= kStacks; ++y) {
        const float phi = static_cast<float>(y) / static_cast<float>(kStacks) * glm::pi<float>();
        for (int x = 0; x <= kSlices; ++x) {
            const float theta = static_cast<float>(x) / static_cast<float>(kSlices) * glm::two_pi<float>();
            const glm::vec3 normal(std::sin(phi) * std::cos(theta), std::cos(phi), std::sin(phi) * std::sin(theta));
            sphere_positions.push_back(normal);
            sphere_normals.push_back(normal);
        }
    }
    for (int y = 0; y < kStacks; ++y) {
        for (int x = 0; x < kSlices; ++x) {
            const uint32_t top = static_cast<uint32_t>(y * (kSlices + 1) + x);
            const uint32_t bottom = top + static_cast<uint32_t>(kSlices + 1);
            sphere_indices.push_back(top);
            sphere_indices.push_back(bottom);
            sphere_indices.push_back(top + 1);
            sphere_indices.push_back(top + 1);
            sphere_indices.push_back(bottom);
            sphere_indices.push_back(bottom + 1);
        }
    }

    // Static camera and light, matching the ray-traced example's view direction.
    // Same left-handed camera as the Slang/EDSL Disney examples.
    const float yaw = glm::pi<float>();
    const float pitch = 0.42f * glm::pi<float>();
    const glm::vec3 eye = 13.5f * glm::vec3(std::sin(pitch) * std::sin(yaw),
                                            std::cos(pitch),
                                            std::sin(pitch) * std::cos(yaw));
    const glm::mat4 view = glm::lookAtLH(eye, glm::vec3(0.f), glm::vec3(0.f, 1.f, 0.f));
    const glm::mat4 projection = raster_example::perspective_lh(
        45.f, static_cast<float>(raster_example::width) / static_cast<float>(raster_example::height), 0.1f, 100.f);
    const glm::mat4 view_projection = projection * view;
    const glm::vec3 light = glm::normalize(glm::vec3(-0.35f, 0.55f, -0.75f));

    std::vector<ocarina::float4> vertices;
    std::vector<uint32_t> indices;
    for (int column = 0; column < kColumns; ++column) {
        const float x = (static_cast<float>(column) - (kColumns - 1) * 0.5f) * kSpacing;
        for (int row = 0; row < kRows; ++row) {
            const float y = ((kRows - 1) * 0.5f - static_cast<float>(row)) * kSpacing;
            const Material material = material_at(column, row);
            const uint32_t base = static_cast<uint32_t>(vertices.size() / 2);
            for (size_t i = 0; i < sphere_positions.size(); ++i) {
                const glm::vec3 world = glm::vec3(x, y, 0.f) + kRadius * sphere_positions[i];
                const glm::vec3 normal = sphere_normals[i];
                const glm::vec3 view_direction = glm::normalize(eye - world);
                const float diffuse = std::max(glm::dot(normal, light), 0.f);
                const glm::vec3 half_vector = glm::normalize(light + view_direction);
                const float shininess = 8.f + (1.f - material.roughness) * 120.f;
                const float specular = std::pow(std::max(glm::dot(normal, half_vector), 0.f), shininess) *
                                       (1.f - material.roughness);
                const glm::vec3 color = material.base_color * (0.15f + 0.85f * diffuse) +
                                        0.8f * specular * glm::vec3(1.f);
                vertices.push_back(raster_example::to_clip(view_projection, world));
                vertices.push_back(ocarina::make_float4(color.x, color.y, color.z, 1.f));
            }
            for (const uint32_t index : sphere_indices) {
                indices.push_back(base + index);
            }
        }
    }

    index_count_ = static_cast<uint32_t>(indices.size());
    vertex_buffer_ = host_.device.create_buffer<ocarina::float4>(vertices.size(), "disney_raster_vertices");
    index_buffer_ = host_.device.create_buffer<uint32_t>(indices.size(), "disney_raster_indices");
    host_.stream << vertex_buffer_.upload(vertices.data())
                 << index_buffer_.upload(indices.data())
                 << ocarina::commit();
    ocarina::Kernel vertex = [](ocarina::Float4 clip, ocarina::Float4 color) -> ocarina::Float4 {
        ocarina::position() = clip;
        return color;
    };
    ocarina::Kernel fragment = [&](ocarina::Float4 color) { ocarina::target() = color * tint_; };
    pipeline_ = host_.device.compile_raster(vertex, fragment, {},
                                            "disney_raster");
}

void DisneyRaster::run(float) {
    // The scene is static: the geometry and its shading were baked once.
    pipeline_.set(tint_, ocarina::make_float4(1.f, 0.98f, 0.92f, 1.f));
    // The Slang and EDSL versions clear to mid grey.
    const ocarina::Texture2D &target = host_.swapchain.begin_frame(host_.stream);
    host_.stream << pipeline_.draw(target, host_.depth, vertex_buffer_, index_buffer_, index_count_,
                                   true, true, ocarina::make_float4(0.5f, 0.5f, 0.5f, 1.f))
                 << ocarina::commit();
    raster_example::finish_frame(host_);
}
