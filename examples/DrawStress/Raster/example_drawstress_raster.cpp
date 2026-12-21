#include "DrawStressRaster.h"
#include OCARINA_SLANG(DrawStress/Slang/shaders/drawstress.slang)

#include <ktm/ktm.h>
#include "math/ktm_bridge.h"

#include <array>
#include <cmath>
#include <vector>

namespace {

ocarina::float4x4 to_ocarina(const ktm::fmat4x4 &matrix) {
    return ocarina::float4x4{ocarina::make_float4(matrix[0].x, matrix[0].y, matrix[0].z, matrix[0].w),
                             ocarina::make_float4(matrix[1].x, matrix[1].y, matrix[1].z, matrix[1].w),
                             ocarina::make_float4(matrix[2].x, matrix[2].y, matrix[2].z, matrix[2].w),
                             ocarina::make_float4(matrix[3].x, matrix[3].y, matrix[3].z, matrix[3].w)};
}

}// namespace

DrawStressRaster::DrawStressRaster(void *native_window, ocarina_example::RasterMode mode)
    : host_(native_window) {
    using ocarina_example::RasterMode;
    constexpr float spacing = 0.6f;

    // All 64,000 commands share one cube's indices.
    constexpr std::array<uint32_t, 36> cube_indices = {
        0, 1, 2, 1, 3, 2,
        4, 6, 5, 5, 6, 7,
        0, 2, 4, 4, 2, 6,
        1, 5, 3, 5, 7, 3,
        0, 4, 1, 4, 5, 1,
        2, 3, 6, 6, 3, 7};
    using Packet = ::RasterPipeline<>::IndexedIndirectPacket;
    std::vector<Packet> commands(draw_count, Packet{.indexCount = static_cast<uint32_t>(cube_indices.size())});
    if (mode == RasterMode::Raster) {
        // The original raster path stores a matrix index alongside each corner.
        struct Vertex {
            float x, y, z;
            uint32_t cube;
        };
        static_assert(sizeof(Vertex) == 16u);
        std::vector<Vertex> vertices;
        vertices.reserve(static_cast<size_t>(draw_count) * 8u);
        for (uint32_t cube = 0; cube < draw_count; ++cube) {
            commands[cube].vertexOffset = static_cast<int32_t>(vertices.size());
            for (uint32_t corner = 0; corner < 8u; ++corner) {
                const float x = (corner & 1u) ? 1.f : -1.f;
                const float y = (corner & 2u) ? -1.f : 1.f;
                const float z = (corner & 4u) ? -1.f : 1.f;
                vertices.push_back({x, y, z, cube});
            }
        }
        host_.gpu << vertex_buffer_.createDeviceLocal(HardwareBuffer::Usage::VertexBuffer, vertices.data(),
                                                      vertices.size(), sizeof(Vertex));
    } else {
        // draw_id() selects the matrix, so every packet can reference the same eight corners.
        constexpr std::array<uint32_t, 8> corners{0, 1, 2, 3, 4, 5, 6, 7};
        host_.gpu << vertex_buffer_.createDeviceLocal(HardwareBuffer::Usage::VertexBuffer, corners.data(),
                                                      corners.size(), sizeof(uint32_t));
    }

    // Left-handed camera at (0, 0, -35) looking at the origin.
    const ktm::fmat4x4 view = ktm::look_at_lh(ktm::fvec3(0.f, 0.f, -35.f), ktm::fvec3(0.f), ktm::fvec3(0.f, 1.f, 0.f));
    const ktm::fmat4x4 projection = raster_example::perspective_lh(
        60.f, static_cast<float>(raster_example::width) / static_cast<float>(raster_example::height), 0.1f, 100.f);
    view_projection_ = projection * view;
    const ktm::fvec3 base(-spacing * dim / 2.f, -spacing * dim / 2.f, -15.f);
    translations_.resize(dim);
    for (int i = 0; i < dim; ++i) {
        translations_[i] = view_projection_ * ktm::fvec4(base + float(i) * spacing, 1.f);
    }

    matrices_.resize(static_cast<size_t>(draw_count), ocarina::make_float4x4(1.f));

    matrix_buffer_ = HardwareBuffer::deviceLocal(draw_count, sizeof(ocarina::float4x4), HardwareBuffer::Usage::StorageBuffer);
    host_.gpu << index_buffer_.createDeviceLocal(HardwareBuffer::Usage::IndexBuffer, cube_indices.data(),
                                                 cube_indices.size(), sizeof(uint32_t))
              << command_buffer_.createDeviceLocal(HardwareBuffer::Usage::RasterIndirect, commands.data(),
                                                   commands.size(), sizeof(Packet));
    host_.gpu.commit().wait();

    ocarina::Kernel fragment = [](ocarina::Float3 color) {
        ocarina::target() = ocarina::make_float4(color, 1.f);
    };
    const auto caps = ComputePipeline<>::capabilities();
    const ocarina::Buffer<ocarina::float4x4> transforms{matrix_buffer_};
    if (mode == RasterMode::Raster) {
        ocarina::Kernel vertex = [transforms](ocarina::Float3 corner, ocarina::Uint cube) -> ocarina::Float3 {
            const ocarina::Float4x4 mvp = transforms.read(cube, false);
            ocarina::position() = mvp * ocarina::make_float4(corner, 1.f);
            return ocarina::make_float3((corner.x + 1.f) * 0.5f, (1.f - corner.y) * 0.5f, (1.f - corner.z) * 0.5f);
        };
        program_ = ocarina::compile_raster(vertex, fragment, caps, "drawstress_raster");
    } else {
        ocarina::Kernel vertex = [transforms, mode](ocarina::Uint corner) -> ocarina::Float3 {
            const ocarina::Float4x4 mvp = transforms.read(ocarina::draw_id(), false);
            if (mode == RasterMode::Slang) {
                using Cube = ocarina::shader_library::drawstress_slang;
                const ocarina::Float3 color = Cube::cornerColor(corner);
                ocarina::position() = Cube::projectCorner(color, mvp);
                return color;
            }
            const ocarina::Float3 color = ocarina::make_float3(ocarina::cast<float>(corner & 1u),
                                                               ocarina::cast<float>((corner >> 1u) & 1u),
                                                               ocarina::cast<float>((corner >> 2u) & 1u));
            const ocarina::Float3 pos = color * ocarina::make_float3(2.f, -2.f, -2.f) +
                                        ocarina::make_float3(-1.f, 1.f, 1.f);
            ocarina::position() = mvp * ocarina::make_float4(pos, 1.f);
            return color;
        };
        program_ = ocarina::compile_raster(vertex, fragment, caps,
                                           mode == RasterMode::Slang ? "drawstress_slang" : "drawstress_edsl");
    }
    pipeline_ = ::RasterPipeline<>(program_.variant(), {.blend = ::RasterPipeline<>::Blend::Opaque});
}

void DrawStressRaster::run(float seconds) {
    // Cubes with the same coordinate share that axis's rotation.
    std::array<ktm::fvec3, dim> sine{}, cosine{};
    for (int i = 0; i < dim; ++i) {
        const ktm::fvec3 angles = ktm::fvec3(seconds) + float(i) * ktm::fvec3(0.21f, 0.37f, 0.13f);
        sine[i] = ktm::fvec3(std::sin(angles.x), std::sin(angles.y), std::sin(angles.z));
        cosine[i] = ktm::fvec3(std::cos(angles.x), std::cos(angles.y), std::cos(angles.z));
    }
    const ktm::fvec4 axis_projection(view_projection_[0].x, view_projection_[1].y,
                                    view_projection_[2].z, view_projection_[2].w);
    const auto project_axis = [&](float x, float y, float z) {
        return axis_projection * (0.25f * ktm::fvec4(x, y, z, z));
    };

    size_t index = 0;
    for (int z = 0; z < dim; ++z) {
        const float sz = sine[z].z, cz = cosine[z].z;
        for (int y = 0; y < dim; ++y) {
            const float sy = sine[y].y, cy = cosine[y].y;
            const ktm::fvec4 axis_x = project_axis(cz * cy, cy * sz, -sy);
            ktm::fvec4 translation = translations_[z];
            translation.y = translations_[y].y;
            for (int x = 0; x < dim; ++x) {
                const float sx = sine[x].x, cx = cosine[x].x;
                translation.x = translations_[x].x;
                const ktm::fmat4x4 matrix(axis_x,
                                           project_axis(cz * sy * sx - cx * sz, cz * cx + sz * sy * sx, cy * sx),
                                           project_axis(sz * sx + cz * cx * sy, cx * sz * sy - cz * sx, cy * cx),
                                           translation);
                matrices_[index++] = to_ocarina(matrix);
            }
        }
    }

    const auto args = program_.parameters();
    const ::RasterPipeline<>::DrawInfo draw{.color = host_.color, .depth = host_.depth,
                                            .vertices = vertex_buffer_, .indices = index_buffer_,
                                            .clearColor = {0.19f, 0.19f, 0.19f, 1.f}};
    host_.gpu << HardwareBuffer(matrices_, HardwareBuffer::Usage::StorageBuffer).copyTo(matrix_buffer_)
              << pipeline_.drawIndexedIndirect({draw, command_buffer_, draw_count},
                                               args.push, args.bindings, args.uniform,
                                               args.arguments, args.address_offset, args.pointers);
    raster_example::finish_frame(host_);
}
