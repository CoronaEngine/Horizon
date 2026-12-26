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

// Bounds and population for a spatial bucket. Compute areas in double so
// very wide ground planes don't overflow when weighted by the leaf count.
struct ClipBucket {
    ClipNode box{};
    uint32_t count{};

    void add(const ClipNode &other, uint32_t weight = 1) {
        if (!weight) return;
        if (!count) box = other;
        else {
            for (int axis = 0; axis < 3; ++axis) {
                box.lo[axis] = std::min(box.lo[axis], other.lo[axis]);
                box.hi[axis] = std::max(box.hi[axis], other.hi[axis]);
            }
        }
        count += weight;
    }

    double cost() const {
        const double x = double(box.hi[0]) - box.lo[0];
        const double y = double(box.hi[1]) - box.lo[1];
        const double z = double(box.hi[2]) - box.lo[2];
        return count * (x * y + y * z + z * x);
    }
};

// Minimize the surface-area cost over eight bins on each axis. Also try
// grouping by size so a large floor and small details with the same center
// need not share a subtree. No leaf is duplicated or clipped to bin edges.
size_t split_clip_leaves(std::span<ClipNode> leaves) {
    constexpr int bins = 8;
    auto key = [](const ClipNode &b, int axis) {
        if (axis < 3) return double(b.lo[axis]) + b.hi[axis];
        return std::max({double(b.hi[0]) - b.lo[0], double(b.hi[1]) - b.lo[1],
                         double(b.hi[2]) - b.lo[2]});
    };
    auto bin = [](double x, double low, double scale) {
        return std::clamp(int((x - low) * scale), 0, bins - 1);
    };
    double best = std::numeric_limits<double>::max(), origin = 0, scale = 0;
    int best_axis = -1, cut = 0;
    size_t imbalance = leaves.size();
    for (int axis = 0; axis < 4; ++axis) {
        double lo = key(leaves.front(), axis), hi = lo;
        for (const auto &leaf : leaves) {
            const double v = key(leaf, axis);
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        if (hi == lo) continue;
        const double factor = bins / (hi - lo);
        ClipBucket buckets[bins]{}, suffix[bins]{};
        for (const auto &leaf : leaves)
            buckets[bin(key(leaf, axis), lo, factor)].add(leaf);
        suffix[bins - 1] = buckets[bins - 1];
        for (int i = bins - 2; i > 0; --i) {
            suffix[i] = suffix[i + 1];
            suffix[i].add(buckets[i].box, buckets[i].count);
        }
        ClipBucket left;
        for (int i = 1; i < bins; ++i) {
            left.add(buckets[i - 1].box, buckets[i - 1].count);
            if (!left.count || !suffix[i].count) continue;
            const double cost = left.cost() + suffix[i].cost();
            const auto larger = std::max(left.count, suffix[i].count);
            if (cost < best || (cost == best && larger < imbalance)) {
                best = cost;
                imbalance = larger;
                best_axis = axis;
                origin = lo;
                scale = factor;
                cut = i;
            }
        }
    }
    if (best_axis < 0) return leaves.size() / 2;
    // A fixed scan and tie order keep builds repeatable across equal keys.
    size_t split = 0;
    for (auto &leaf : leaves)
        if (bin(key(leaf, best_axis), origin, scale) < cut)
            std::swap(leaf, leaves[split++]);
    return split;
}

}// namespace

// A flat preorder address space shared by distance updates and scene queries.
// Each leaf carries its caller's payload. The size of a full binary subtree
// with n leaves is 2*n-1, so its escape and child indices need no fixup pass.
static std::vector<ClipNode> build_clip_index(std::vector<ClipNode> leaves) {
    if (leaves.empty()) return {};
    const size_t count = 2 * leaves.size() - 1;
    checked_dimension(count * sizeof(ClipNode));
    for (const auto &leaf : leaves) {
        if (leaf.triangle == UINT32_MAX) throw std::invalid_argument("Missing clipmap leaf payload");
        for (int i = 0; i < 3; ++i)
            if (!std::isfinite(leaf.lo[i]) || !std::isfinite(leaf.hi[i]) || leaf.lo[i] > leaf.hi[i])
                throw std::invalid_argument("Invalid clipmap leaf bounds");
    }
    std::vector<ClipNode> nodes(count);
    const auto emit = [&](auto &self, std::span<ClipNode> range, uint32_t root, uint32_t depth) -> void {
        auto &node = nodes[root];
        if (range.size() == 1) {
            node = range.front();
            node.escape = root + 1;
            return;
        }
        // After 32 spatial splits, halve even adversarial distributions.
        // The 32-bit buffer limit then leaves fewer than 27 further levels.
        const size_t split = range.size() == 2 || depth >= 32 ? range.size() / 2 : split_clip_leaves(range);
        const auto right = root + uint32_t(2 * split);
        self(self, range.first(split), root + 1, depth + 1);
        self(self, range.subspan(split), right, depth + 1);
        for (int axis = 0; axis < 3; ++axis) {
            node.lo[axis] = std::min(nodes[root + 1].lo[axis], nodes[right].lo[axis]);
            node.hi[axis] = std::max(nodes[root + 1].hi[axis], nodes[right].hi[axis]);
        }
        node.escape = nodes[right].escape;
        node.triangle = UINT32_MAX;
    };
    emit(emit, leaves, 0, 0);
    return nodes;
}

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
    std::vector<ClipNode> leaves;
    triangles.reserve(capacity);
    leaves.reserve(capacity);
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
            leaves.push_back({{lo.x, lo.y, lo.z}, 0, {hi.x, hi.y, hi.z}, uint32_t(triangles.size())});
            triangles.push_back({{a.x, a.y, a.z}, id, {b.x, b.y, b.z}, prim, {c.x, c.y, c.z}, 0});
        }
    }
    if (triangles.empty()) return result;

    const auto nodes = build_clip_index(std::move(leaves));
    result.index_offset = checked_dimension(nodes.size() * sizeof(ClipNode));
    result.bytes.resize(checked_dimension(result.index_offset + triangles.size() * sizeof(ClipTriangle)));
    std::memcpy(result.bytes.data(), nodes.data(), result.index_offset);
    std::memcpy(result.bytes.data() + result.index_offset, triangles.data(), triangles.size() * sizeof(ClipTriangle));
    return result;
}

}// namespace detail
