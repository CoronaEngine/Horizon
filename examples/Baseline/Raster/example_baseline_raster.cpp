#include "BaselineRaster.h"

#include "math/ktm_bridge.h"

#include <glm/gtc/matrix_transform.hpp>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include <stb_image.h>
#undef STBI_ONLY_PNG
#undef STB_IMAGE_IMPLEMENTATION
#undef STB_IMAGE_STATIC
#include <tiny_obj_loader.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <map>

namespace {

// Accumulates the face normal on every corner so the shading below can use
// smooth vertex normals.
void accumulate_normal(glm::vec3 &normal, const glm::vec3 &a, const glm::vec3 &b, const glm::vec3 &c) {
    const glm::vec3 face = glm::cross(b - a, c - a);
    if (glm::length(face) > 0.f) normal += glm::normalize(face);
}

}// namespace

BaselineRaster::BaselineRaster(void *native_window)
    : ExampleBase(native_window), host_(native_window) {
    const auto assets = std::filesystem::path(__FILE__).parent_path().parent_path() / "assets";

    std::vector<glm::vec2> texcoords;
    {
        tinyobj::attrib_t attrib;
        std::vector<tinyobj::shape_t> shapes;
        std::vector<tinyobj::material_t> materials;
        const auto filename = (assets / "models/viking_room.obj").string();
        const auto material_dir = (assets / "models/").string();
        tinyobj::LoadObj(&attrib, &shapes, &materials, nullptr, nullptr,
                         filename.c_str(), material_dir.c_str());

        using Key = std::array<float, 5>;// position xyz + uv
        std::map<Key, uint32_t> unique;
        for (const auto &shape : shapes) {
            for (size_t face = 0; face + 2 < shape.mesh.indices.size(); face += 3) {
                std::array<uint32_t, 3> corners{};
                for (size_t corner = 0; corner < 3; ++corner) {
                    const auto &index = shape.mesh.indices[face + corner];
                    const size_t p = 3 * static_cast<size_t>(index.vertex_index);
                    Key key{attrib.vertices[p], attrib.vertices[p + 1], attrib.vertices[p + 2], 0.f, 0.f};
                    if (index.texcoord_index >= 0) {
                        const size_t uv = 2 * static_cast<size_t>(index.texcoord_index);
                        key[3] = attrib.texcoords[uv];
                        key[4] = 1.f - attrib.texcoords[uv + 1];
                    }
                    const auto [found, inserted] = unique.emplace(key, static_cast<uint32_t>(positions_.size()));
                    if (inserted) {
                        positions_.emplace_back(key[0], key[1], key[2]);
                        texcoords.emplace_back(key[3], key[4]);
                        normals_.emplace_back(0.f);
                    }
                    corners[corner] = found->second;
                }
                accumulate_normal(normals_[corners[0]], positions_[corners[0]], positions_[corners[1]], positions_[corners[2]]);
                accumulate_normal(normals_[corners[1]], positions_[corners[0]], positions_[corners[1]], positions_[corners[2]]);
                accumulate_normal(normals_[corners[2]], positions_[corners[0]], positions_[corners[1]], positions_[corners[2]]);
                indices_.push_back(corners[0]);
                indices_.push_back(corners[1]);
                indices_.push_back(corners[2]);
            }
        }
    }
    for (glm::vec3 &normal : normals_) {
        if (glm::length(normal) > 0.f) normal = glm::normalize(normal);
    }

    // Raster shading samples the albedo texture on the host and keeps it as a
    // per-vertex colour: the raster ABI has no texture binding yet.
    albedo_.resize(positions_.size(), ocarina::make_float4(0.8f, 0.8f, 0.8f, 1.f));
    int tex_width = 0, tex_height = 0, channels = 0;
    if (unsigned char *pixels = stbi_load((assets / "textures/viking_room.png").string().c_str(),
                                          &tex_width, &tex_height, &channels, 3)) {
        for (size_t i = 0; i < positions_.size(); ++i) {
            const int x = std::clamp(static_cast<int>(texcoords[i].x * static_cast<float>(tex_width)), 0, tex_width - 1);
            const int y = std::clamp(static_cast<int>(texcoords[i].y * static_cast<float>(tex_height)), 0, tex_height - 1);
            const int index = (y * tex_width + x) * 3;
            albedo_[i] = ocarina::make_float4(pixels[index] / 255.f, pixels[index + 1] / 255.f,
                                              pixels[index + 2] / 255.f, 1.f);
        }
        stbi_image_free(pixels);
    }

    index_count_ = static_cast<uint32_t>(indices_.size());
    vertex_buffer_ = host_.device.create_buffer<ocarina::float4>(positions_.size() * 2, "baseline_raster_vertices");
    index_buffer_ = host_.device.create_buffer<uint32_t>(indices_.size(), "baseline_raster_indices");
    host_.stream << index_buffer_.upload(indices_.data()) << ocarina::commit();
    pipeline_ = host_.device.compile_raster(raster_example::vertex_kernel(),
                                            raster_example::fragment_kernel(), {},
                                            "baseline_raster");
}

void BaselineRaster::run(float seconds) {
    // The raster ABI has no per-draw uniform block yet, so the model/view and
    // the lighting are applied on the host and uploaded as vertex attributes.
    // The viking room asset is Z-up; the ray-traced Baseline example orbits the
    // camera in the XY plane at z = 2, so the raster version matches it.
    const float angle = glm::radians(45.f) - seconds * glm::half_pi<float>();
    const float radius = std::sqrt(8.f);
    const glm::vec3 eye(radius * std::cos(angle), radius * std::sin(angle), 2.f);
    const glm::mat4 model(1.f);
    const glm::mat4 view = glm::lookAt(eye, glm::vec3(0.f), glm::vec3(0.f, 0.f, 1.f));
    const glm::mat4 transform = raster_example::perspective(45.f,
                                                            static_cast<float>(raster_example::width) /
                                                                static_cast<float>(raster_example::height),
                                                            0.1f, 100.f) *
                                view * model;
    const glm::mat3 normal_matrix(model);
    const glm::vec3 light = glm::normalize(glm::vec3(0.4f, 0.7f, 0.6f));

    frame_vertices_.resize(positions_.size() * 2);
    for (size_t i = 0; i < positions_.size(); ++i) {
        const glm::vec3 normal = glm::normalize(normal_matrix * normals_[i]);
        const float diffuse = std::max(glm::dot(normal, light), 0.f);
        const float shade = 0.25f + 0.75f * diffuse;
        frame_vertices_[2 * i] = raster_example::to_clip(transform, positions_[i]);
        frame_vertices_[2 * i + 1] = ocarina::make_float4(albedo_[i].x * shade, albedo_[i].y * shade,
                                                          albedo_[i].z * shade, 1.f);
    }
    raster_example::render(host_, pipeline_, vertex_buffer_, frame_vertices_, index_buffer_, index_count_);
}
