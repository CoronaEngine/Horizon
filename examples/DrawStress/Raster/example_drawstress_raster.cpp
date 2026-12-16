#include "DrawStressRaster.h"

#include <ktm/ktm.h>
#include "math/ktm_bridge.h"

#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

ocarina::float4x4 to_ocarina(const ktm::fmat4x4 &matrix) {
    return ocarina::float4x4{ocarina::make_float4(matrix[0].x, matrix[0].y, matrix[0].z, matrix[0].w),
                             ocarina::make_float4(matrix[1].x, matrix[1].y, matrix[1].z, matrix[1].w),
                             ocarina::make_float4(matrix[2].x, matrix[2].y, matrix[2].z, matrix[2].w),
                             ocarina::make_float4(matrix[3].x, matrix[3].y, matrix[3].z, matrix[3].w)};
}

}// namespace

DrawStressRaster::DrawStressRaster(void *native_window)
    : ExampleBase(native_window), host_(native_window) {
    constexpr float spacing = 0.6f;

    // Static geometry: eight corners per cube, each carrying its cube index.
    std::vector<ocarina::float4> vertices;
    vertices.reserve(static_cast<size_t>(draw_count) * 8u);
    for (int cube = 0; cube < draw_count; ++cube) {
        for (uint32_t corner = 0; corner < 8u; ++corner) {
            const float x = (corner & 1u) ? 1.f : -1.f;
            const float y = (corner & 2u) ? -1.f : 1.f;
            const float z = (corner & 4u) ? -1.f : 1.f;
            float bits = 0.f;
            const uint32_t index = static_cast<uint32_t>(cube);
            std::memcpy(&bits, &index, sizeof(bits));
            vertices.push_back(ocarina::make_float4(x, y, z, bits));
        }
    }
    constexpr std::array<uint32_t, 36> cube_indices = {
        0, 1, 2, 1, 3, 2,
        4, 6, 5, 5, 6, 7,
        0, 2, 4, 4, 2, 6,
        1, 5, 3, 5, 7, 3,
        0, 4, 1, 4, 5, 1,
        2, 3, 6, 6, 3, 7};
    std::vector<uint32_t> indices;
    indices.reserve(static_cast<size_t>(draw_count) * cube_indices.size());
    for (int cube = 0; cube < draw_count; ++cube) {
        for (const uint32_t index : cube_indices) indices.push_back(static_cast<uint32_t>(cube) * 8u + index);
    }
    index_count_ = static_cast<uint32_t>(indices.size());

    // Left-handed camera at (0, 0, -35) looking at the origin, as in the Slang
    // and EDSL versions, including their clip-space Y flip.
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
    host_.gpu << vertex_buffer_.createDeviceLocal(HardwareBuffer::Usage::VertexBuffer, vertices.data(),
                                                  vertices.size(), sizeof(ocarina::float4))
              << index_buffer_.createDeviceLocal(HardwareBuffer::Usage::IndexBuffer, indices.data(),
                                                 indices.size(), sizeof(uint32_t));
    host_.gpu.commit().wait();

    ocarina::Kernel vertex = [&](ocarina::Float3 corner, ocarina::Uint cube) -> ocarina::Float3 {
        const ocarina::Float4x4 mvp = ocarina::Buffer<ocarina::float4x4>{matrix_buffer_}.read(cube, false);
        ocarina::position() = mvp * ocarina::make_float4(corner, 1.f);
        return ocarina::make_float3((corner.x + 1.f) * 0.5f, (1.f - corner.y) * 0.5f, (1.f - corner.z) * 0.5f);
    };
    ocarina::Kernel fragment = [](ocarina::Float3 color) {
        ocarina::target() = ocarina::make_float4(color, 1.f);
    };
    program_ = ocarina::compile_raster(vertex, fragment, ComputePipeline<>::capabilities(), "drawstress_raster");
    pipeline_ = ::RasterPipeline<>(program_.variant(), {.blend = ::RasterPipeline<>::Blend::Opaque});
}

void DrawStressRaster::run(float seconds) {
    // Per-axis angles: every cube on a given axis shares sin/cos, exactly like
    // the Slang version, so the two grids animate in lockstep.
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
    host_.gpu << HardwareBuffer(matrices_, HardwareBuffer::Usage::StorageBuffer).copyTo(matrix_buffer_)
              << pipeline_.drawIndexed({host_.color, host_.depth, vertex_buffer_, index_buffer_, index_count_,
                                        true, true, {0.19f, 0.19f, 0.19f, 1.f}},
                                       args.push, args.bindings, args.uniform);
    raster_example::finish_frame(host_);
}
