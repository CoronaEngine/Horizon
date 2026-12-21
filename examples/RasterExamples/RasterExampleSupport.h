#pragma once

#include "RasterOutput.h"
#include "dsl/compiler/raster.h"

#include <ktm/ktm.h>

#include <cmath>

namespace raster_example {

using ocarina::float4;

// Right-handed projection with z in [0, w] and y down.
[[nodiscard]] inline ktm::fmat4x4 perspective_rh(float fov_y_degrees, float aspect,
                                                float near_z, float far_z) noexcept {
    const float top = near_z * ktm::tan(ktm::radians(fov_y_degrees) * 0.5f);
    const float right = top * aspect;
    ktm::fmat4x4 projection = ktm::frustum_rh(-right, right, top, -top, near_z, far_z);
    projection[1][1] *= -1.f; // Flip clip-space Y.
    return projection;
}

// Left-handed perspective used by the Disney and DrawStress examples.
[[nodiscard]] inline ktm::fmat4x4 perspective_lh(float fov_y_degrees, float aspect,
                                                float near_z, float far_z) noexcept {
    ktm::fmat4x4 projection = ktm::perspective_lh(ktm::radians(fov_y_degrees), aspect, near_z, far_z);
    projection[1][1] *= -1.f; // Flip clip-space Y.
    return projection;
}

[[nodiscard]] inline float4 to_clip(const ktm::fmat4x4 &transform, const ktm::fvec3 &position) noexcept {
    const ktm::fvec4 clip = transform * ktm::fvec4(position, 1.f);
    return ocarina::make_float4(clip.x, clip.y, clip.z, clip.w);
}
}// namespace raster_example
