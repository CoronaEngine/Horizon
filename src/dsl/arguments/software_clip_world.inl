// Included by software_scene.cpp inside namespace ocarina.
namespace detail {
namespace {

// Host-only mesh cache. Keeping degenerate triangles here preserves the
// primitive index when instances are transformed into world space.
struct ClipLocalTriangle {
    float p[3][3];
};

static_assert(sizeof(ClipLocalTriangle) == 36);

void check_clip_vertex(float3 p) {
    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
        throw std::invalid_argument("Non-finite clipmap vertex");
}

// Prefer a bin the size of a fine 128-cell clipmap brick. Coarsen for
// large/sparse worlds to bound both empty space and duplicate references.
// A short outlier list prevents a giant floor from coarsening an entire room.
ClipGrid choose_grid(std::span<const ClipTriangle> triangles, std::vector<uint8_t> &giant) {
    for (float cell = .5f; std::isfinite(cell); cell *= 2.f) {
        ClipGrid grid{};
        grid.cell = cell;
        grid.inv_cell = 1.f / cell;
        grid.triangles = checked_dimension(triangles.size());
        uint64_t upper_bound = 0;
        for (uint32_t i = 0; i < grid.triangles; ++i) {
            const auto &tri = triangles[i];
            double bins = 1.;
            for (int k = 0; k < 3; ++k)
                bins *= std::ceil((double(tri.max_coord(k)) - tri.min_coord(k)) * grid.inv_cell) + 2.;
            // Every outlier is checked at every seed sample. Spend up to
            // 8 KiB of indices for an ordinary wall before taking that path.
            giant[i] = bins > 2048.;
            if (giant[i]) {
                ++grid.giants;
                continue;
            }
            upper_bound += uint32_t(bins);
            for (int k = 0; k < 3; ++k) {
                const float lo = tri.min_coord(k), hi = tri.max_coord(k);
                grid.lo[k] = i == grid.giants ? lo : std::min(lo, grid.lo[k]);
                grid.hi[k] = i == grid.giants ? hi : std::max(hi, grid.hi[k]);
            }
        }
        if (grid.giants > 32 || upper_bound > uint64_t(grid.triangles) * 64) continue;
        bool fits = true;
        for (int k = 0; k < 3; ++k) {
            if (grid.triangles == grid.giants) grid.lo[k] = grid.hi[k] = triangles.front().a[k];
            const double extent = (double(grid.hi[k]) - grid.lo[k]) * grid.inv_cell;
            if (extent >= ClipGrid::max_side) {
                fits = false;
                break;
            }
            grid.dims[k] = uint32_t(extent) + 1;
        }
        if (fits && grid.size() <= ClipGrid::max_cells) return grid;
    }
    throw std::length_error("Clipmap world exceeds grid range");
}

void pack_clip_grid(SoftwareSceneData &result, std::span<const ClipTriangle> triangles) {
    std::vector<uint8_t> giant(triangles.size());
    auto grid = choose_grid(triangles, giant);
    const auto cells = grid.size();
    auto bins = [&](uint32_t i, auto &&emit) {
        const auto &tri = triangles[i];
        uint32_t first[3], last[3];
        for (int k = 0; k < 3; ++k) {
            first[k] = grid.bin(tri.min_coord(k), k, false);
            last[k] = grid.bin(tri.max_coord(k), k, true);
        }
        for (auto z = first[2]; z <= last[2]; ++z)
            for (auto y = first[1]; y <= last[1]; ++y)
                for (auto x = first[0]; x <= last[0]; ++x)
                    emit(grid.index(x, y, z));
    };

    std::vector<uint32_t> offsets(cells + 1);
    for (uint32_t i = 0; i < grid.triangles; ++i)
        if (!giant[i]) bins(i, [&](uint32_t index) { ++offsets[index + 1]; });
    for (uint32_t i = 0; i < cells; ++i)
        offsets[i + 1] = checked_dimension(size_t(offsets[i]) + offsets[i + 1]);
    grid.references = offsets.back();
    const size_t words = offsets.size() + size_t(grid.references) + grid.giants;
    result.index_offset = checked_dimension(aligned16(sizeof(grid) + words * sizeof(uint32_t)));
    result.bytes.resize(checked_dimension(result.index_offset + triangles.size_bytes()));
    auto *dst = result.bytes.data();
    std::memcpy(dst, &grid, sizeof(grid));
    std::memcpy(dst + sizeof(grid), offsets.data(), offsets.size() * sizeof(uint32_t));
    dst += sizeof(grid) + offsets.size() * sizeof(uint32_t);
    uint32_t large = grid.references;
    for (uint32_t i = 0; i < grid.triangles; ++i) {
        auto put = [&](uint32_t slot) { std::memcpy(dst + size_t(slot) * sizeof(i), &i, sizeof(i)); };
        if (giant[i]) put(large++);
        else bins(i, [&](uint32_t index) { put(offsets[index]++); });
    }
    std::memcpy(result.bytes.data() + result.index_offset, triangles.data(), triangles.size_bytes());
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
        checked_dimension(capacity * sizeof(ClipTriangle));
    }
    std::vector<ClipTriangle> triangles;
    triangles.reserve(capacity);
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
            triangles.push_back({{a.x, a.y, a.z}, id, {b.x, b.y, b.z}, prim, {c.x, c.y, c.z}, 0});
        }
    }
    if (triangles.empty()) return result;

    pack_clip_grid(result, triangles);
    return result;
}

}// namespace detail
