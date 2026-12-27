#include "software_scene.h"
#include "software_clipmap.h"
#include "software_dynamic.h"
#include "software_clip_world.h"
#include "generator/slang/software_trace_config.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <future>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ocarina {
namespace {

// Shared with slang_software_sdf.slang. The address table has one pointer
// per mesh. Flat bounds retain the original instance slots after filtering.
struct SceneHeader {
    uint64_t instances, meshes;
    uint32_t count, padding;
};
struct InstanceRecord {
    float lo[3];
    uint32_t instance;
    float hi[3];
    uint32_t mesh_index;
    float world_to_object[12];
};
static_assert(sizeof(SceneHeader) == 24 && sizeof(InstanceRecord) == 80);
constexpr size_t aligned16(size_t size) { return (size + 15u) & ~size_t(15u); }

}// namespace

#include "software_sdf.inl"
#include "software_clip_world.inl"

SoftwareMeshData build_software_mesh(std::span<const float3> vertices, std::span<const Triangle> triangles) {
    if (detail::software_clipmap_enabled()) return detail::build_clip_mesh(vertices, triangles);
    return build_sdf_mesh(vertices, triangles, detail::software_sdf_resolution());
}

SoftwareSceneData build_software_scene(std::span<const SoftwareMeshData> meshes,
                                       std::span<const SoftwareInstance> instances) {
    if (detail::software_clipmap_enabled()) return detail::build_clip_scene(meshes, instances);
    SoftwareSceneData result;
    if (instances.empty()) return result;
    const auto instance_count = detail::checked_dimension(instances.size());
    for (const auto &mesh : meshes)
        result.meshes.push_back({mesh.triangle_offset, detail::checked_dimension(mesh.bytes.size())});
    std::vector<InstanceRecord> records;
    records.reserve(instance_count);
    for (size_t i = 0; i < instances.size(); ++i) {
        const auto &source = instances[i];
        if (source.mesh >= meshes.size()) throw std::out_of_range("Instance references a missing software mesh");
        const auto &mesh = meshes[source.mesh];
        if (mesh.bytes.empty()) continue;
        const auto inv = inverse(source.transform);
        auto &record = records.emplace_back();
        record.instance = static_cast<uint32_t>(i);
        record.mesh_index = source.mesh;
        for (uint r = 0; r < 3; ++r)
            for (uint c = 0; c < 4; ++c) record.world_to_object[r * 4u + c] = inv[c][r];
        auto lo = make_float3(std::numeric_limits<float>::max());
        auto hi = -lo;
        for (uint corner = 0; corner < 8; ++corner) {
            const auto p = source.transform * make_float4(corner & 1 ? mesh.maximum.x : mesh.minimum.x,
                                                          corner & 2 ? mesh.maximum.y : mesh.minimum.y,
                                                          corner & 4 ? mesh.maximum.z : mesh.minimum.z, 1.f);
            detail::check_clip_vertex(p.xyz());
            lo = min(lo, p.xyz());
            hi = max(hi, p.xyz());
        }
        for (int k = 0; k < 3; ++k) {
            record.lo[k] = lo[k];
            record.hi[k] = hi[k];
        }
    }
    if (records.empty()) return result;
    result.bytes.resize(detail::checked_dimension(records.size() * sizeof(InstanceRecord)));
    std::memcpy(result.bytes.data(), records.data(), result.bytes.size());
    return result;
}

Accel::Accel(const SoftwareSceneData &layout, const HardwareBuffer &scene, std::span<const HardwareBuffer> meshes)
    : Accel() {
    if (layout.bytes.empty()) return;
    if (!scene || scene.getElementCount() * scene.getElementSize() < layout.bytes.size() ||
        meshes.size() != layout.meshes.size())
        throw std::invalid_argument("Software scene does not match its buffer layout");
    if (detail::software_clipmap_enabled()) {
        block_ = detail::grid_scene_block(detail::clipmap_block(layout, scene));
        return;
    }

    using Target = detail::Target;
    std::vector<detail::Compute::Binding> fields;
    auto bind = [&](const HardwareBuffer &buffer, size_t field, uint32_t start = 0) {
        fields.push_back({buffer.storeReadDescriptor(), Target::Arguments, detail::checked_dimension(field), start});
    };
    if (layout.index_offset || layout.instance_offset || layout.bytes.size() % sizeof(InstanceRecord))
        throw std::invalid_argument("Invalid mesh SDF instance table");
    const auto count = detail::checked_dimension(layout.bytes.size() / sizeof(InstanceRecord));
    bind(scene, offsetof(SceneHeader, instances));
    for (size_t i = 0; i < meshes.size(); ++i) {
        const auto &mesh = layout.meshes[i];
        if (!mesh.bytes) continue;
        if (mesh.triangle_offset != 0)
            throw std::invalid_argument("Software mesh does not match OC_SOFTWARE_BACKEND");
        const auto &buffer = meshes[i];
        if (!buffer || buffer.getElementCount() * buffer.getElementSize() < mesh.bytes)
            throw std::invalid_argument("Missing or undersized software mesh buffer");
        bind(buffer, sizeof(SceneHeader) + i * sizeof(uint64_t));
    }
    // Only the address table is materialized per call. All transformed
    // instances can share the same uploaded mesh data.
    const auto bytes = detail::checked_dimension(sizeof(SceneHeader) + meshes.size() * sizeof(uint64_t));
    block_ = detail::resource_block(uint64_t{}, [fields = std::move(fields), bytes, count](
        detail::Parameters &params, Target target, uint32_t offset, Usage) {
        if (!params.software_trace) throw std::invalid_argument("Hardware tracing requires a native TLAS");
        const auto header = params.allocate(1, bytes);
        std::memcpy(params.arguments.data() + header + offsetof(SceneHeader, count), &count, sizeof(count));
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
