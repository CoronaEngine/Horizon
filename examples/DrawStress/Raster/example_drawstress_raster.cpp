#include "DrawStressRaster.h"

#include <glm/gtc/matrix_transform.hpp>

#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

ocarina::float4x4 to_ocarina(const glm::mat4 &matrix) {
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
    // and EDSL versions, including their Vulkan Y flip.
    const glm::mat4 view = glm::lookAtLH(glm::vec3(0.f, 0.f, -35.f), glm::vec3(0.f), glm::vec3(0.f, 1.f, 0.f));
    const glm::mat4 projection = raster_example::perspective_lh(
        60.f, static_cast<float>(raster_example::width) / static_cast<float>(raster_example::height), 0.1f, 100.f);
    view_projection_ = projection * view;
    const glm::vec3 base(-spacing * dim / 2.f, -spacing * dim / 2.f, -15.f);
    translations_.resize(dim);
    for (int i = 0; i < dim; ++i) {
        translations_[i] = view_projection_ * glm::vec4(base + float(i) * spacing, 1.f);
    }

    matrices_.resize(static_cast<size_t>(draw_count), ocarina::make_float4x4(1.f));

    vertex_buffer_ = host_.device.create_buffer<ocarina::float4>(vertices.size(), "drawstress_vertices");
    index_buffer_ = host_.device.create_buffer<uint32_t>(indices.size(), "drawstress_indices");
    matrix_buffer_ = host_.device.create_buffer<ocarina::float4x4>(matrices_.size(), "drawstress_matrices");
    host_.stream << vertex_buffer_.upload(vertices.data())
                 << index_buffer_.upload(indices.data()) << ocarina::commit();

    ocarina::Kernel vertex = [&](ocarina::Float3 corner, ocarina::Uint cube) -> ocarina::Float3 {
        const ocarina::Float4x4 mvp = matrix_buffer_.read(cube, false);
        ocarina::position() = mvp * ocarina::make_float4(corner, 1.f);
        return ocarina::make_float3((corner.x + 1.f) * 0.5f, (1.f - corner.y) * 0.5f, (1.f - corner.z) * 0.5f);
    };
    ocarina::Kernel fragment = [](ocarina::Float3 color) {
        ocarina::target() = ocarina::make_float4(color, 1.f);
    };
    pipeline_ = host_.device.compile_raster(vertex, fragment, {}, "drawstress_raster");
}

void DrawStressRaster::run(float seconds) {
    // Per-axis angles: every cube on a given axis shares sin/cos, exactly like
    // the Slang version, so the two grids animate in lockstep.
    std::array<glm::vec3, dim> sine{}, cosine{};
    for (int i = 0; i < dim; ++i) {
        const glm::vec3 angles = glm::vec3(seconds) + float(i) * glm::vec3(0.21f, 0.37f, 0.13f);
        sine[i] = glm::vec3(std::sin(angles.x), std::sin(angles.y), std::sin(angles.z));
        cosine[i] = glm::vec3(std::cos(angles.x), std::cos(angles.y), std::cos(angles.z));
    }
    const glm::vec4 axis_projection(view_projection_[0].x, view_projection_[1].y,
                                    view_projection_[2].z, view_projection_[2].w);
    const auto project_axis = [&](float x, float y, float z) {
        return axis_projection * (0.25f * glm::vec4(x, y, z, z));
    };

    size_t index = 0;
    for (int z = 0; z < dim; ++z) {
        const float sz = sine[z].z, cz = cosine[z].z;
        for (int y = 0; y < dim; ++y) {
            const float sy = sine[y].y, cy = cosine[y].y;
            const glm::vec4 axis_x = project_axis(cz * cy, cy * sz, -sy);
            glm::vec4 translation = translations_[z];
            translation.y = translations_[y].y;
            for (int x = 0; x < dim; ++x) {
                const float sx = sine[x].x, cx = cosine[x].x;
                translation.x = translations_[x].x;
                glm::mat4 matrix(1.f);
                matrix[0] = axis_x;
                matrix[1] = project_axis(cz * sy * sx - cx * sz, cz * cx + sz * sy * sx, cy * sx);
                matrix[2] = project_axis(sz * sx + cz * cx * sy, cx * sz * sy - cz * sx, cy * cx);
                matrix[3] = translation;
                matrices_[index++] = to_ocarina(matrix);
            }
        }
    }

    const ocarina::Texture2D &target = host_.swapchain.begin_frame(host_.stream);
    host_.stream << matrix_buffer_.upload(matrices_.data())
                 << pipeline_.draw(target, host_.depth, vertex_buffer_, index_buffer_, index_count_,
                                   true, true, ocarina::make_float4(0.19f, 0.19f, 0.19f, 1.f))
                 << ocarina::commit();
    raster_example::finish_frame(host_);
}
