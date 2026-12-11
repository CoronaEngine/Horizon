#include "BaselineRaster.h"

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
#include <vector>

namespace {

void accumulate_normal(glm::vec3 &normal, const glm::vec3 &a, const glm::vec3 &b, const glm::vec3 &c) {
    const glm::vec3 face = glm::cross(b - a, c - a);
    if (glm::length(face) > 0.f) normal += glm::normalize(face);
}

}// namespace

BaselineRaster::BaselineRaster(void *native_window)
    : ExampleBase(native_window), host_(native_window) {
    const auto assets = std::filesystem::path(__FILE__).parent_path().parent_path() / "assets";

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
                        texcoords_.emplace_back(key[3], key[4]);
                        normals_.emplace_back(0.f);
                    }
                    corners[corner] = found->second;
                }
                for (const uint32_t corner : corners) {
                    accumulate_normal(normals_[corner], positions_[corners[0]], positions_[corners[1]], positions_[corners[2]]);
                }
                indices_.insert(indices_.end(), corners.begin(), corners.end());
            }
        }
    }
    for (glm::vec3 &normal : normals_) {
        if (glm::length(normal) > 0.f) normal = glm::normalize(normal);
    }

    // The albedo texture is sampled by the fragment kernel: the kernel captures
    // the RHI texture and the draw packs its descriptor automatically.
    int tex_width = 0, tex_height = 0, channels = 0;
    if (unsigned char *pixels = stbi_load((assets / "textures/viking_room.png").string().c_str(),
                                          &tex_width, &tex_height, &channels, 4)) {
        albedo_texture_ = host_.device.create_texture2d(ocarina::make_uint2(tex_width, tex_height),
                                                        ocarina::PixelStorage::BYTE4, {}, "viking_room");
        host_.stream << albedo_texture_.upload(pixels) << ocarina::commit();
        stbi_image_free(pixels);
    }

    // Clip-space position plus (u, v, shade, 1) in one varying: the fragment
    // samples the captured texture and applies the per-frame tint uniform.
    ocarina::Kernel vertex = [](ocarina::Float4 clip, ocarina::Float4 uv_shade) -> ocarina::Float4 {
        ocarina::position() = clip;
        return uv_shade;
    };
    ocarina::Kernel fragment = [&](ocarina::Float4 uv_shade) {
        const ocarina::Float3 texel = albedo_texture_.sample(4, uv_shade.xy()).as_vec4().xyz();
        ocarina::target() = ocarina::make_float4(texel * uv_shade.z, 1.f) * tint_;
    };

    index_count_ = static_cast<uint32_t>(indices_.size());
    position_buffer_ = host_.device.create_buffer<ocarina::float4>(positions_.size() * 2, "baseline_raster_vertices");
    index_buffer_ = host_.device.create_buffer<uint32_t>(indices_.size(), "baseline_raster_indices");
    host_.stream << index_buffer_.upload(indices_.data()) << ocarina::commit();
    pipeline_ = host_.device.compile_raster(vertex, fragment, {}, "baseline_raster");
}

void BaselineRaster::run(float seconds) {
    const float angle = glm::radians(45.f) - seconds * glm::half_pi<float>();
    const float radius = std::sqrt(8.f);
    const glm::vec3 eye(radius * std::cos(angle), radius * std::sin(angle), 2.f);
    const glm::mat4 view = glm::lookAt(eye, glm::vec3(0.f), glm::vec3(0.f, 0.f, 1.f));
    const glm::mat4 transform = raster_example::perspective(45.f,
                                                            static_cast<float>(raster_example::width) /
                                                                static_cast<float>(raster_example::height),
                                                            0.1f, 100.f) * view;
    const glm::vec3 light = glm::normalize(glm::vec3(0.4f, 0.7f, 0.6f));

    frame_vertices_.resize(positions_.size() * 2);
    for (size_t i = 0; i < positions_.size(); ++i) {
        const float diffuse = std::max(glm::dot(normals_[i], light), 0.f);
        frame_vertices_[2 * i] = raster_example::to_clip(transform, positions_[i]);
        frame_vertices_[2 * i + 1] = ocarina::make_float4(texcoords_[i].x, texcoords_[i].y,
                                                          0.25f + 0.75f * diffuse, 1.f);
    }
    pipeline_.set(tint_, ocarina::make_float4(1.f, 0.98f, 0.95f, 1.f));
    raster_example::render(host_, pipeline_, position_buffer_, frame_vertices_, index_buffer_, index_count_);
}
