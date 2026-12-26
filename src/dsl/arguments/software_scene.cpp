#include "software_scene.h"
#include "software_clipmap.h"
#include "software_clip_world.h"
#include "generator/slang/software_trace_config.h"

#define NO_DOUBLE_PRECISION_SUPPORT
#define TINYBVH_IMPLEMENTATION
#include <tiny_bvh.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace ocarina {
namespace {

// These records are shared with slang_software_bvh.slang. Pointers stay zero
// until HardwareWrapper resolves the binding and argument-relative patches.
struct MeshHeader {
    uint64_t nodes, triangles;
};
struct SceneHeader {
    uint64_t nodes, indices, instances, meshes;
};
struct InstanceRecord {
    uint64_t mesh_index, padding;
    float world_to_object[12];
};
static_assert(sizeof(MeshHeader) == 16 && sizeof(SceneHeader) == 32 && sizeof(InstanceRecord) == 64);
static_assert(sizeof(tinybvh::BVH::BVHNode) == 32 && sizeof(tinybvh::bvhvec4) == 16);
constexpr uint32_t stack_size = 64;
constexpr size_t aligned16(size_t size) { return (size + 15u) & ~size_t(15u); }

}// namespace

#include "software_sdf.inl"
#include "software_clip_world.inl"

SoftwareMeshData build_software_mesh(std::span<const float3> vertices, std::span<const Triangle> triangles) {
    if (detail::software_clipmap_enabled()) return detail::build_clip_mesh(vertices, triangles);
    if (auto resolution = detail::software_sdf_resolution())
        return build_sdf_mesh(vertices, triangles, resolution);
    SoftwareMeshData result;
    if (triangles.empty()) return result;
    std::vector<tinybvh::bvhvec4> geometry(detail::checked_dimension(triangles.size() * 3u));
    size_t next = 0;
    for (auto [i, j, k] : triangles) {
        for (auto index : {i, j, k}) {
            if (index >= vertices.size()) throw std::out_of_range("Triangle index exceeds vertex view");
            const auto &v = vertices[index];
            geometry[next++] = tinybvh::bvhvec4(v.x, v.y, v.z, 0.f);
        }
    }

    tinybvh::BVH8_CWBVH bvh;
    bvh.Build(geometry.data(), detail::checked_dimension(triangles.size()));
    if (bvh.bvh8.bvh.Depth() >= stack_size) throw std::length_error("Software mesh exceeds traversal stack depth");
    const auto lo = bvh.bvh8.bvh.aabbMin, hi = bvh.bvh8.bvh.aabbMax;
    result.minimum = make_float3(lo.x, lo.y, lo.z);
    result.maximum = make_float3(hi.x, hi.y, hi.z);

    result.triangle_offset = detail::checked_dimension(bvh.usedBlocks * sizeof(tinybvh::bvhvec4));
    result.bytes.resize(detail::checked_dimension(result.triangle_offset + bvh.usedTriBlocks * sizeof(tinybvh::bvhvec4)));
    std::memcpy(result.bytes.data(), bvh.bvh8Data, result.triangle_offset);
    std::memcpy(result.bytes.data() + result.triangle_offset, bvh.bvh8Tris, result.bytes.size() - result.triangle_offset);
    return result;
}

SoftwareSceneData build_software_scene(std::span<const SoftwareMeshData> meshes,
                                       std::span<const SoftwareInstance> instances) {
    if (detail::software_clipmap_enabled()) return detail::build_clip_scene(meshes, instances);
    SoftwareSceneData result;
    if (instances.empty()) return result;
    const auto instance_count = detail::checked_dimension(instances.size());
    for (const auto &mesh : meshes)
        result.meshes.push_back({mesh.triangle_offset, detail::checked_dimension(mesh.bytes.size())});
    std::vector<tinybvh::bvhvec4> bounds(instances.size() * 2u);
    std::vector<InstanceRecord> records(instances.size());
    for (size_t i = 0; i < instances.size(); ++i) {
        const auto &source = instances[i];
        if (source.mesh >= meshes.size()) throw std::out_of_range("Instance references a missing software mesh");
        const auto &mesh = meshes[source.mesh];
        const auto inv = inverse(source.transform);
        auto &record = records[i];
        record.mesh_index = source.mesh;
        for (uint r = 0; r < 3; ++r)
            for (uint c = 0; c < 4; ++c) record.world_to_object[r * 4u + c] = inv[c][r];
        auto lo = make_float3(std::numeric_limits<float>::max());
        auto hi = -lo;
        for (uint corner = 0; corner < 8; ++corner) {
            const auto p = source.transform * make_float4(corner & 1 ? mesh.maximum.x : mesh.minimum.x,
                                                          corner & 2 ? mesh.maximum.y : mesh.minimum.y,
                                                          corner & 4 ? mesh.maximum.z : mesh.minimum.z, 1.f);
            lo = min(lo, p.xyz());
            hi = max(hi, p.xyz());
        }
        bounds[2u * i] = tinybvh::bvhvec4(lo.x, lo.y, lo.z, 0.f);
        bounds[2u * i + 1u] = tinybvh::bvhvec4(hi.x, hi.y, hi.z, 0.f);
    }

    tinybvh::BVH tlas;
    tlas.BuildAABB(bounds.data(), instance_count);
    if (tlas.Depth() >= stack_size) throw std::length_error("Software scene exceeds traversal stack depth");
    result.index_offset = detail::checked_dimension(tlas.usedNodes * sizeof(tinybvh::BVH::BVHNode));
    result.instance_offset = detail::checked_dimension(aligned16(result.index_offset + tlas.idxCount * sizeof(uint32_t)));
    result.bytes.resize(detail::checked_dimension(result.instance_offset + records.size() * sizeof(InstanceRecord)));
    std::memcpy(result.bytes.data(), tlas.bvhNode, result.index_offset);
    std::memcpy(result.bytes.data() + result.index_offset, tlas.primIdx, tlas.idxCount * sizeof(uint32_t));
    std::memcpy(result.bytes.data() + result.instance_offset, records.data(), records.size() * sizeof(InstanceRecord));
    return result;
}

Accel::Accel(const SoftwareSceneData &layout, const HardwareBuffer &scene, std::span<const HardwareBuffer> meshes)
    : Accel() {
    if (layout.bytes.empty()) return;
    if (!scene || scene.getElementCount() * scene.getElementSize() < layout.bytes.size() ||
        meshes.size() != layout.meshes.size())
        throw std::invalid_argument("Software scene does not match its buffer layout");
    if (detail::software_clipmap_enabled()) {
        block_ = detail::clipmap_block(layout, scene);
        return;
    }

    using Target = detail::Target;
    std::vector<detail::Compute::Binding> fields;
    auto bind = [&](const HardwareBuffer &buffer, size_t field, uint32_t start = 0) {
        fields.push_back({buffer.storeReadDescriptor(), Target::Arguments, detail::checked_dimension(field), start});
    };
    bind(scene, offsetof(SceneHeader, nodes));
    bind(scene, offsetof(SceneHeader, indices), layout.index_offset);
    bind(scene, offsetof(SceneHeader, instances), layout.instance_offset);
    for (size_t i = 0; i < meshes.size(); ++i) {
        const auto &mesh = layout.meshes[i];
        if (!mesh.bytes) continue;
        // Only SDF stores its complete grid at a single address.
        if ((mesh.triangle_offset == 0) != (detail::software_sdf_resolution() != 0))
            throw std::invalid_argument("Software mesh does not match OC_SOFTWARE_BACKEND");
        const auto &buffer = meshes[i];
        if (!buffer || buffer.getElementCount() * buffer.getElementSize() < mesh.bytes)
            throw std::invalid_argument("Missing or undersized software mesh buffer");
        const auto record = sizeof(SceneHeader) + i * sizeof(MeshHeader);
        bind(buffer, record + offsetof(MeshHeader, nodes));
        if (mesh.triangle_offset)
            bind(buffer, record + offsetof(MeshHeader, triangles), mesh.triangle_offset);
    }
    // Only the address table is materialized per call. All transformed
    // instances can share the same uploaded mesh data.
    const auto bytes = detail::checked_dimension(sizeof(SceneHeader) + meshes.size() * sizeof(MeshHeader));
    block_ = detail::resource_block(uint64_t{}, [fields = std::move(fields), bytes](
        detail::Parameters &params, Target target, uint32_t offset, Usage) {
        if (!params.software_trace) throw std::invalid_argument("Hardware tracing requires a native TLAS");
        const auto header = params.allocate(1, bytes);
        params.pointers.push_back({target, offset, header});
        params.pointers.push_back({Target::Arguments, header + uint32_t(offsetof(SceneHeader, meshes)),
                                   header + uint32_t(sizeof(SceneHeader))});
        for (auto field : fields) {
            field.offset += header;
            params.bindings.push_back(std::move(field));
        }
    });
}

}// namespace ocarina
