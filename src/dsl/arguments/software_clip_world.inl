// Included by software_scene.cpp inside namespace ocarina.
namespace detail {
namespace {

// Host-only mesh cache. Keeping degenerate triangles here preserves the
// primitive index when instances are transformed into world space.
struct ClipLocalTriangle {
    float p[3][3];
};

struct ClipTriangle {
    float a[3];
    uint32_t instance;
    float b[3];
    uint32_t primitive;
    float c[3];
    uint32_t padding;
};
static_assert(sizeof(ClipLocalTriangle) == 36 && sizeof(ClipTriangle) == 48);

void check_clip_vertex(float3 p) {
    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
        throw std::invalid_argument("Non-finite clipmap vertex");
}

}// namespace

static SoftwareMeshData build_clip_mesh(std::span<const float3> vertices, std::span<const Triangle> triangles) {
    SoftwareMeshData result;
    if (triangles.empty()) return result;
    result.bytes.resize(checked_dimension(triangles.size() * sizeof(ClipLocalTriangle)));
    auto lo = make_float3(std::numeric_limits<float>::max());
    auto hi = -lo;
    auto *dst = result.bytes.data();
    for (auto [i, j, k] : triangles) {
        ClipLocalTriangle local;
        uint32_t corner = 0;
        for (auto index : {i, j, k}) {
            if (index >= vertices.size()) throw std::out_of_range("Triangle index exceeds vertex view");
            const auto p = vertices[index];
            check_clip_vertex(p);
            lo = min(lo, p);
            hi = max(hi, p);
            local.p[corner][0] = p.x;
            local.p[corner][1] = p.y;
            local.p[corner][2] = p.z;
            ++corner;
        }
        std::memcpy(dst, &local, sizeof(local));
        dst += sizeof(local);
    }
    result.minimum = lo;
    result.maximum = hi;
    return result;
}

static SoftwareSceneData build_clip_scene(std::span<const SoftwareMeshData> meshes,
                                          std::span<const SoftwareInstance> instances) {
    SoftwareSceneData result;
    if (instances.empty()) return result;
    for (const auto &mesh : meshes) {
        if (mesh.triangle_offset || mesh.bytes.size() % sizeof(ClipLocalTriangle))
            throw std::invalid_argument("Expected clipmap mesh data");
        result.meshes.push_back({0, checked_dimension(mesh.bytes.size())});
    }
    const auto instance_count = checked_dimension(instances.size());
    size_t capacity = 0;
    for (const auto &item : instances) {
        if (item.mesh >= meshes.size()) throw std::out_of_range("Instance references a missing software mesh");
        capacity += meshes[item.mesh].bytes.size() / sizeof(ClipLocalTriangle);
        checked_dimension(capacity * (2 * sizeof(ClipNode) + sizeof(ClipTriangle)));
    }
    std::vector<ClipTriangle> triangles;
    std::vector<tinybvh::bvhvec4> bounds;
    triangles.reserve(capacity);
    bounds.reserve(2 * capacity);
    for (uint32_t id = 0; id < instance_count; ++id) {
        const auto &item = instances[id];
        const auto &data = meshes[item.mesh].bytes;
        const auto transform = [&](const float *p) {
            const auto world = item.transform * make_float4(p[0], p[1], p[2], 1.f);
            check_clip_vertex(world.xyz());
            return make_float3(world.x, world.y, world.z);
        };
        for (uint32_t prim = 0; prim < data.size() / sizeof(ClipLocalTriangle); ++prim) {
            ClipLocalTriangle local;
            std::memcpy(&local, data.data() + prim * sizeof(local), sizeof(local));
            const auto a = transform(local.p[0]), b = transform(local.p[1]), c = transform(local.p[2]);
            const auto normal = cross(b - a, c - a);
            const float area2 = dot(normal, normal);
            if (!std::isfinite(area2)) throw std::invalid_argument("Invalid clipmap triangle area");
            if (area2 <= std::numeric_limits<float>::min()) continue;
            const auto lo = min(a, min(b, c)), hi = max(a, max(b, c));
            bounds.emplace_back(lo.x, lo.y, lo.z, 0.f);
            bounds.emplace_back(hi.x, hi.y, hi.z, 0.f);
            triangles.push_back({{a.x, a.y, a.z}, id, {b.x, b.y, b.z}, prim, {c.x, c.y, c.z}, 0});
        }
    }
    if (triangles.empty()) return result;

    // This tree is consulted only when a new brick enters a level. One
    // primitive per leaf permits stackless traversal on both CPU and GPU.
    tinybvh::BVH tree;
    tree.settings.keepSplitting = true;
    tree.BuildAABB(bounds.data(), checked_dimension(triangles.size()));
    const size_t node_count = 2 * triangles.size() - 1;
    result.index_offset = checked_dimension(node_count * sizeof(ClipNode));
    result.bytes.resize(checked_dimension(result.index_offset + triangles.size() * sizeof(ClipTriangle)));
    uint32_t next = 0, primitive = 0;
    const auto emit = [&](auto &self, uint32_t index) -> void {
        const auto &src = tree.bvhNode[index];
        const auto out = next++;
        const auto &lo = src.aabbMin, &hi = src.aabbMax;
        ClipNode node{{lo.x, lo.y, lo.z}, 0, {hi.x, hi.y, hi.z}, UINT32_MAX};
        if (src.isLeaf()) {
            if (src.triCount != 1) throw std::logic_error("Expected a single primitive per clipmap leaf");
            node.triangle = primitive++;
            const auto &triangle = triangles[tree.primIdx[src.leftFirst]];
            std::memcpy(result.bytes.data() + result.index_offset + node.triangle * sizeof(triangle),
                        &triangle, sizeof(triangle));
        } else {
            self(self, src.leftFirst);
            self(self, src.leftFirst + 1);
        }
        node.escape = next;
        std::memcpy(result.bytes.data() + out * sizeof(node), &node, sizeof(node));
    };
    emit(emit, 0);
    return result;
}

}// namespace detail
