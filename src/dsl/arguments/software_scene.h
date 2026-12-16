#pragma once

#include "scene.h"
#include "math/geometry.h"

namespace ocarina {

// Host data for the corresponding records in slang_software_bvh.slang.
// Upload each byte array to a storage buffer before constructing the Accel argument.
struct SoftwareMeshData {
    std::vector<std::byte> bytes;
    uint32_t triangle_offset{};
    float3 minimum{}, maximum{};
};

struct SoftwareInstance {
    uint32_t mesh;
    float4x4 transform;
};

struct SoftwareSceneData {
    std::vector<std::byte> bytes;
    uint32_t index_offset{}, instance_offset{};
    struct MeshLayout {
        uint32_t triangle_offset, bytes;
    };
    std::vector<MeshLayout> meshes;
};

[[nodiscard]] SoftwareMeshData build_software_mesh(std::span<const float3> vertices,
                                                   std::span<const Triangle> triangles);
[[nodiscard]] SoftwareSceneData build_software_scene(std::span<const SoftwareMeshData> meshes,
                                                     std::span<const SoftwareInstance> instances);

}// namespace ocarina
