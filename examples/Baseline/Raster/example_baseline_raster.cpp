#include "BaselineRaster.h"
#include OCARINA_SLANG(Baseline/Slang/shaders/baseline.slang)

#include <ktm/ktm.h>
#include "math/ktm_bridge.h"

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

BaselineRaster::BaselineRaster(void *native_window, ocarina_example::RasterMode mode)
    : host_(native_window) {
    using ocarina_example::RasterMode;
    const auto assets = std::filesystem::path(__FILE__).parent_path().parent_path() / "assets";

    using Vertex = std::array<float, 5>; // Tightly packed position xyz and texture uv.
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    {
        tinyobj::attrib_t attrib;
        std::vector<tinyobj::shape_t> shapes;
        std::vector<tinyobj::material_t> materials;
        const auto filename = (assets / "models/viking_room.obj").string();
        const auto material_dir = (assets / "models/").string();
        tinyobj::LoadObj(&attrib, &shapes, &materials, nullptr, nullptr,
                         filename.c_str(), material_dir.c_str());

        std::map<Vertex, uint32_t> unique;
        for (const auto &shape : shapes) {
            for (size_t face = 0; face + 2 < shape.mesh.indices.size(); face += 3) {
                std::array<uint32_t, 3> corners{};
                for (size_t corner = 0; corner < 3; ++corner) {
                    const auto &index = shape.mesh.indices[face + corner];
                    const size_t p = 3 * static_cast<size_t>(index.vertex_index);
                    Vertex key{attrib.vertices[p], attrib.vertices[p + 1], attrib.vertices[p + 2], 0.f, 0.f};
                    if (index.texcoord_index >= 0) {
                        const size_t uv = 2 * static_cast<size_t>(index.texcoord_index);
                        key[3] = attrib.texcoords[uv];
                        key[4] = 1.f - attrib.texcoords[uv + 1];
                    }
                    const auto [found, inserted] = unique.emplace(key, static_cast<uint32_t>(vertices.size()));
                    if (inserted) vertices.push_back(key);
                    corners[corner] = found->second;
                }
                indices.insert(indices.end(), corners.begin(), corners.end());
            }
        }
    }

    // Capturing the albedo texture binds its sampled descriptor at draw time.
    int tex_width = 0, tex_height = 0, channels = 0;
    if (unsigned char *pixels = stbi_load((assets / "textures/viking_room.png").string().c_str(),
                                          &tex_width, &tex_height, &channels, 4)) {
        albedo_texture_ = HardwareImage(HardwareImage::CreateInfo{
            .width = static_cast<uint32_t>(tex_width), .height = static_cast<uint32_t>(tex_height),
            .format = HardwareImage::Format::RGBA8_SRGB, .linearFiltering = true, .mirroredRepeat = true});
        host_.gpu << albedo_texture_.copyFrom(pixels);
        stbi_image_free(pixels);
    }

    index_count_ = static_cast<uint32_t>(indices.size());
    host_.gpu << index_buffer_.createDeviceLocal(HardwareBuffer::Usage::IndexBuffer, indices.data(),
                                                 indices.size(), sizeof(uint32_t));
    ocarina::Kernel fragment = [this](ocarina::Float4 uv) {
        const ocarina::Float3 texel = ocarina::Texture2D{albedo_texture_}.sample(4, uv.xy()).as_vec4().xyz();
        ocarina::target() = ocarina::make_float4(texel, 1.f);
    };
    const auto caps = ComputePipeline<>::capabilities();
    if (mode == RasterMode::Raster) {
        // The original raster path uploads CPU-transformed clip positions each frame.
        positions_.reserve(vertices.size());
        texcoords_.reserve(vertices.size());
        for (const auto &v : vertices) {
            positions_.emplace_back(v[0], v[1], v[2]);
            texcoords_.emplace_back(v[3], v[4]);
        }
        position_buffer_ = HardwareBuffer::deviceLocal(static_cast<uint32_t>(vertices.size() * 2),
                                                       sizeof(ocarina::float4), HardwareBuffer::Usage::VertexBuffer);
        ocarina::Kernel vertex = [](ocarina::Float4 clip, ocarina::Float4 uv) -> ocarina::Float4 {
            ocarina::position() = clip;
            return uv;
        };
        program_ = ocarina::compile_raster(vertex, fragment, caps, "baseline_raster");
    } else {
        // The indirect paths upload the object-space geometry and command once.
        const ::RasterPipeline<>::IndexedIndirectPacket command{.indexCount = index_count_};
        host_.gpu << position_buffer_.createDeviceLocal(HardwareBuffer::Usage::VertexBuffer, vertices.data(),
                                                        vertices.size(), sizeof(Vertex))
                  << command_buffer_.createDeviceLocal(HardwareBuffer::Usage::RasterIndirect, &command, 1, sizeof(command));
        ocarina::Kernel vertex = [this, mode](ocarina::Float3 pos, ocarina::Float2 uv) -> ocarina::Float4 {
            if (mode == RasterMode::Slang) {
                ocarina::position() = ocarina::shader_library::baseline_slang::projectVertex(pos, transform_uniform_);
            } else {
                ocarina::position() = transform_uniform_ * ocarina::make_float4(pos, 1.f);
            }
            return ocarina::make_float4(uv.x, uv.y, 0.f, 1.f);
        };
        program_ = ocarina::compile_raster(vertex, fragment, caps,
                                           mode == RasterMode::Slang ? "baseline_slang" : "baseline_edsl");
    }
    host_.gpu.commit().wait();
    pipeline_ = ::RasterPipeline<>(program_.variant(), {.blend = ::RasterPipeline<>::Blend::Opaque});
}

void BaselineRaster::run(float seconds) {
    // Rotate the model around Z while keeping the camera fixed.
    const ktm::fmat4x4 model = ktm::rotate3d_z(seconds * ktm::radians(90.f));
    const ktm::fmat4x4 view = ktm::look_at_rh(ktm::fvec3(2.f, 2.f, 2.f), ktm::fvec3(0.f), ktm::fvec3(0.f, 0.f, 1.f));
    const ktm::fmat4x4 transform = raster_example::perspective_rh(45.f,
                                                            static_cast<float>(raster_example::width) /
                                                                static_cast<float>(raster_example::height),
                                                            0.1f, 10.f) * view * model;

    const ::RasterPipeline<>::DrawInfo draw{host_.color, host_.depth, position_buffer_, index_buffer_, index_count_};
    if (command_buffer_) {
        program_.set(transform_uniform_, ocarina::bridge::from_ktm(transform));
        const auto args = program_.parameters();
        host_.gpu << pipeline_.drawIndexedIndirect({draw, command_buffer_, 1u}, args.push, args.bindings, args.uniform,
                                                  args.arguments, args.address_offset, args.pointers);
    } else {
        frame_vertices_.resize(positions_.size() * 2);
        for (size_t i = 0; i < positions_.size(); ++i) {
            frame_vertices_[2 * i] = raster_example::to_clip(transform, positions_[i]);
            frame_vertices_[2 * i + 1] = ocarina::make_float4(texcoords_[i].x, texcoords_[i].y, 0.f, 1.f);
        }
        const auto args = program_.parameters();
        host_.gpu << HardwareBuffer(frame_vertices_, HardwareBuffer::Usage::StorageBuffer).copyTo(position_buffer_)
                  << pipeline_.drawIndexed(draw, args.push, args.bindings, args.uniform);
    }
    raster_example::finish_frame(host_);
}
