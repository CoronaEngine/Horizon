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

// Link the material charts across smooth interior seams. Use matching
// positions rather than vertex IDs: UV splits can duplicate both endpoints.
// One ten-bit code per opposite edge: zero is a boundary, one a distant
// neighbor, and the other codes hold a signed offset into the chart table.
void link_charts(std::span<ClipTriangle> faces, std::span<uint32_t> order, uint32_t first) {
    if (faces.size() < 2) return;
    const auto count = checked_dimension(faces.size());
    const size_t slots = std::bit_ceil(faces.size() * 4u);
    std::vector<uint32_t> heads(slots, UINT32_MAX);
    auto hash = [](const float *p) {
        auto bits = [](float x) { return x == 0.f ? 0u : std::bit_cast<uint32_t>(x); };
        return (bits(p[0]) * 0x9e3779b1u ^ bits(p[1]) * 0x85ebca77u ^ bits(p[2]) * 0xc2b2ae3du);
    };
    auto equal = [](const float *a, const float *b) {
        return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
    };
    auto vertex = [](const ClipTriangle &t, unsigned i) { return i == 0 ? t.a : i == 1 ? t.b : t.c; };
    auto point = [](const float *p) { return make_float3(p[0], p[1], p[2]); };
    // Retain full links during the build. Some importers enumerate
    // neighboring faces thousands of slots apart.
    std::vector<std::array<uint32_t, 3>> adjacent(count);
    bool distant = false;
    auto set = [&](uint32_t id, unsigned opposite, uint32_t other) {
        adjacent[id][opposite] = other + 1u;
        distant |= std::abs(int64_t(other) - id) > 510;
    };
    for (uint32_t id = 0; id < count; ++id) {
        const auto &face = faces[id];
        const uint32_t keys[]{hash(face.a), hash(face.b), hash(face.c)};
        for (unsigned e = 0; e < 3; ++e) {
            const auto *u = vertex(face, (e + 1) % 3), *v = vertex(face, (e + 2) % 3);
            auto h = keys[(e + 1) % 3] + keys[(e + 2) % 3];
            h = (h ^ (h >> 16u)) * 0x7feb352du;
            size_t pos = (h ^ (h >> 15u)) & (slots - 1);
            const uint32_t entry = id * 3u + e;
            // Keep one representative per undirected edge. A duplicate
            // mesh cannot create an unbounded linked list of equal keys.
            for (;; pos = (pos + 1u) & (slots - 1)) {
                const auto link = heads[pos];
                if (link == UINT32_MAX) {
                    heads[pos] = entry;
                    break;
                }
                const uint32_t other = link / 3u;
                const auto side = link % 3u;
                const auto &prior = faces[other];
                const auto *a = vertex(prior, (side + 1) % 3), *b = vertex(prior, (side + 2) % 3);
                if (equal(a, u) && equal(b, v)) {
                    heads[pos] = entry;
                    break;
                }
                if (!equal(a, v) || !equal(b, u)) continue;
                const auto n = cross(point(v) - point(u), point(vertex(face, e)) - point(u));
                const auto m = cross(point(u) - point(v), point(vertex(prior, side)) - point(v));
                if (dot(n, m) > .707107f * std::sqrt(dot(n, n)) * std::sqrt(dot(m, m)) &&
                    !adjacent[other][side]) {
                    set(id, e, other);
                    set(other, side, id);
                }
                heads[pos] = entry;
                break;
            }
        }
    }
    if (!distant) {
        for (uint32_t i = 0; i < count; ++i) {
            for (uint32_t e = 0; e < 3u; ++e) {
                const uint32_t link = adjacent[i][e];
                if (link) faces[i].adjacency |= (link + 512u - i) << (10u * e);
            }
        }
        return;
    }

    // A breadth-first order usually fits the signed ten-bit offsets,
    // even on dense tessellation. Reuse the hash slots as a remap.
    auto *rank = heads.data();
    std::fill_n(rank, count, UINT32_MAX);
    uint32_t end = 0, cursor = 0;
    auto queue = [&](uint32_t id) {
        if (rank[id] != UINT32_MAX) return;
        rank[id] = end;
        order[end++] = id;
    };
    for (uint32_t root = 0; root < count; ++root) {
        queue(root);
        while (cursor < end) {
            for (auto link : adjacent[order[cursor++]])
                if (link) queue(link - 1u);
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        auto &face = faces[order[i]];
        face.adjacency = 0u;
        for (uint32_t e = 0; e < 3u; ++e) {
            const auto id = adjacent[order[i]][e];
            if (!id) continue;
            const auto code = int64_t(rank[id - 1u]) - i + 513;
            const uint32_t encoded = code >= 2 && code <= 1023 ? uint32_t(code) : 1u;
            face.adjacency |= encoded << (e * 10u);
        }
        order[i] += first + 1u;
    }
}

// Prefer a bin the size of a fine 128-cell clipmap brick. Coarsen for
// large/sparse worlds to bound both empty space and duplicate references.
// A short outlier list prevents a giant floor from coarsening an entire room.
ClipGrid choose_grid(std::span<const ClipTriangle> triangles, std::vector<uint8_t> &giant) {
    // A fixed half-metre bin is pathological for small, densely modelled
    // assets. Start near the width of two finest cells, then apply the
    // same reference and dimensional limits as for large worlds.
    float initial = .5f;
    if (triangles.size() >= 1024u) {
        float span = 0.f;
        for (int axis = 0; axis < 3; ++axis) {
            float lo = triangles.front().a[axis], hi = lo;
            for (const auto &tri : triangles) {
                lo = std::min(lo, tri.min_coord(axis));
                hi = std::max(hi, tri.max_coord(axis));
            }
            span = std::max(span, hi - lo);
        }
        initial = std::clamp(span / 80.f, 1.e-6f, .5f);
    }
    for (float cell = initial; std::isfinite(cell); cell *= 2.f) {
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

// Interior links are independent across instances. On large imports
// produce them alongside the spatial index, which reads only positions.
// The final memcpy is the first consumer of the adjacency words.
void pack_clip_grid(SoftwareSceneData &result, std::span<ClipTriangle> triangles,
                    std::span<const size_t> instance_offsets) {
    // Unchanged spans retain zero. A reordered span stores each old
    // index plus one. Instance ranges and source primitive IDs survive.
    std::vector<uint32_t> order(triangles.size());
    std::atomic_size_t next{1u};
    auto link = [&] {
        for (;;) {
            const auto i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= instance_offsets.size()) break;
            const auto first = instance_offsets[i - 1];
            const auto count = instance_offsets[i] - first;
            link_charts(triangles.subspan(first, count), std::span{order}.subspan(first, count), uint32_t(first));
        }
    };
    std::array<std::future<void>, 3> tasks;
    const auto workers = std::min({tasks.size(), triangles.size() / 32768u, instance_offsets.size() - 1});
    for (size_t i = 0; i < workers; ++i)
        tasks[i] = std::async(std::launch::async | std::launch::deferred, link);
    if (!workers) link();

    std::vector<uint8_t> giant(triangles.size());
    auto grid = choose_grid(triangles, giant);
    const auto cells = grid.size();
    // Reuse exactly the same bin limits for counting and filling.
    static_assert(ClipGrid::max_side <= UINT16_MAX);
    struct Box { uint16_t first[3], last[3]; };
    std::vector<Box> boxes(grid.triangles);
    auto bins = [&](uint32_t i, auto &&emit) {
        const auto &first = boxes[i].first;
        const auto &last = boxes[i].last;
        for (uint32_t z = first[2]; z <= last[2]; ++z)
            for (uint32_t y = first[1]; y <= last[1]; ++y)
                for (uint32_t x = first[0]; x <= last[0]; ++x)
                    emit(grid.index(x, y, z));
    };

    std::vector<uint32_t> offsets(cells + 1);
    for (uint32_t i = 0; i < grid.triangles; ++i) {
        if (giant[i]) continue;
        const auto &tri = triangles[i];
        for (int k = 0; k < 3; ++k) {
            boxes[i].first[k] = uint16_t(grid.bin(tri.min_coord(k), k, false));
            boxes[i].last[k] = uint16_t(grid.bin(tri.max_coord(k), k, true));
        }
        bins(i, [&](uint32_t index) { ++offsets[index + 1]; });
    }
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
    for (size_t i = 0; i < workers; ++i) tasks[i].get();
    uint32_t large = grid.references;
    for (uint32_t i = 0; i < grid.triangles; ++i) {
        const auto id = order[i] ? order[i] - 1u : i;
        auto put = [&](uint32_t slot) { std::memcpy(dst + size_t(slot) * sizeof(i), &i, sizeof(i)); };
        if (giant[id]) put(large++);
        else bins(id, [&](uint32_t index) { put(offsets[index]++); });
        std::memcpy(result.bytes.data() + result.index_offset + i * sizeof(ClipTriangle),
                    &triangles[id], sizeof(ClipTriangle));
    }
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
    std::vector<size_t> instance_offsets;
    instance_offsets.reserve(instances.size() + 1u);
    instance_offsets.push_back(0u);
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
        instance_offsets.push_back(triangles.size());
    }
    if (triangles.empty()) return result;

    pack_clip_grid(result, triangles, instance_offsets);
    return result;
}

}// namespace detail
