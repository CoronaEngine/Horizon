#pragma once

#include "dsl/compiler/compute.h"
#include <Horizon.h>
#include "dsl/arguments/software_scene.h"
#include "math/ktm_bridge.h"

namespace ocarina::test {

using NativeTrace = ::RayTracePipeline<>;
using NativeAS = NativeTrace::AccelerationStructure;
inline constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;

inline bool has_tracing(TraceCapabilities caps) {
    return caps.ray_query || caps.ray_tracing_pipeline || caps.software;
}

// The input is a list of Triangle records, not individual indices.
inline NativeAS::TriangleRange triangle_range(size_t vertices, size_t triangles) {
    return {0, 0, sizeof(float3), detail::checked_dimension(vertices), detail::checked_dimension(triangles * 3)};
}

inline std::vector<NativeTrace::Instance> instances(const NativeAS &mesh, std::span<const float4x4> transforms) {
    std::vector<NativeTrace::Instance> result;
    for (const auto &transform : transforms)
        result.push_back({mesh, bridge::as_ktm(transform), uint32_t(result.size())});
    return result;
}

// CPU-side layout for multiple transformed instances of the same TinyBVH mesh.
inline SoftwareSceneData software_scene(const SoftwareMeshData &mesh, std::span<const float4x4> transforms) {
    std::vector<SoftwareInstance> items;
    items.reserve(transforms.size());
    for (const auto &transform : transforms) items.push_back({0, transform});
    return build_software_scene({&mesh, 1}, items);
}

}// namespace ocarina::test
