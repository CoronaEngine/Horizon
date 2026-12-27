#include "dsl/arguments/software_clip_world.h"
#include "dsl/arguments/software_scene.h"

#include <bit>
#include <iostream>
#include <limits>
#include <map>
#include <set>

using namespace ocarina;

namespace {
using Coord = std::array<int32_t, 3>;
constexpr uint32_t copies = 17;
constexpr std::array<Coord, 3> occupied{{{-2, 0, 0}, {6, 0, 0}, {2, 2, 0}}};

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

template<typename Exception>
void expect_error(auto operation) {
    try {
        operation();
    } catch (const Exception &) {
        return;
    }
    throw std::runtime_error("invalid clipmap input accepted");
}

SoftwareSceneData build_world() {
    std::array vertices{make_float3(0.f), make_float3(.5f, 0.f, 0.f), make_float3(0.f, .5f, 0.f)};
    std::vector<Triangle> indices(copies + 1, Triangle{0, 1, 2});
    indices.front() = {0, 0, 0};
    const std::array meshes{build_software_mesh(vertices, indices)};
    std::vector<SoftwareInstance> items;
    for (const auto &p : occupied) {
        auto m = make_float4x4(1.f);
        m[0].x = -1.f;
        for (int i = 0; i < 3; ++i) m[3][i] = float(p[i] * 4 + 2);
        items.push_back({0, m});
    }
    auto scene = build_software_scene(meshes, items);
    require(build_software_scene(meshes, {}).bytes.empty(), "empty scene allocated storage");
    const std::array degenerate{build_software_mesh(vertices, std::array{indices.front()})};
    require(build_software_scene(degenerate, items).bytes.empty(), "degenerate geometry was kept");
    items[0].mesh = 1;
    expect_error<std::out_of_range>([&] { (void)build_software_scene(meshes, items); });
    items[0].mesh = 0;
    items[0].transform[3].x = std::numeric_limits<float>::infinity();
    expect_error<std::invalid_argument>([&] { (void)build_software_scene(meshes, items); });
    expect_error<std::out_of_range>([&] { (void)build_software_mesh(vertices, std::array{Triangle{0, 1, 3}}); });
    vertices[0].y = std::numeric_limits<float>::infinity();
    expect_error<std::invalid_argument>([&] { (void)build_software_mesh(vertices, indices); });
    return scene;
}

void check_grid(const SoftwareSceneData &scene) {
    constexpr size_t triangles = copies * occupied.size();
    require(scene.index_offset % 16 == 0 && scene.bytes.size() == scene.index_offset + 48 * triangles,
            "unexpected world triangle layout");
    auto word = [&](size_t offset) {
        uint32_t value;
        std::memcpy(&value, scene.bytes.data() + offset, sizeof(value));
        return value;
    };

    // Decode the voxel layout independently. Every bin is sorted by packed
    // index and every packed triangle occurs in at least one bin.
    const uint32_t cells = word(32) * word(36) * word(40);
    const uint32_t references = word(52);
    require(word(44) == 0 && word(48) == triangles && cells && word(64) == 0 &&
                word(64 + 4 * cells) == references, "invalid static grid header");
    const size_t start = 64 + 4 * (cells + 1);
    require(start + 4 * references <= scene.index_offset, "truncated grid");
    std::set<uint32_t> seen;
    for (uint32_t bin = 0; bin < cells; ++bin) {
        const auto begin = word(64 + 4 * bin), end = word(68 + 4 * bin);
        require(begin <= end && end <= references, "invalid grid offsets");
        for (uint32_t i = begin; i < end; ++i) {
            const auto index = word(start + 4 * i);
            require(index < triangles && (i == begin || index > word(start + 4 * (i - 1))),
                    "invalid triangle reference");
            seen.insert(index);
        }
    }
    require(seen.size() == triangles, "missing grid references");
    std::set<std::pair<uint32_t, uint32_t>> ids;
    for (auto index : seen) {
        const size_t base = scene.index_offset + 48 * index;
        const auto inst = word(base + 12), prim = word(base + 28);
        require(inst < occupied.size() && prim >= 1 && prim <= copies && ids.emplace(inst, prim).second,
                "lost original instance or primitive ID");
        const auto &p = occupied[inst];
        require(std::bit_cast<float>(word(base)) == float(4 * p[0] + 2) &&
                    std::bit_cast<float>(word(base + 16)) == float(4 * p[0] + 2) - .5f &&
                    std::bit_cast<float>(word(base + 36)) == float(4 * p[1] + 2) + .5f,
                "wrong world-space triangle");
    }
    auto corrupt = scene.bytes;
    const uint32_t invalid = UINT32_MAX;
    std::memcpy(corrupt.data() + start, &invalid, sizeof(invalid));
    expect_error<std::invalid_argument>([&] { (void)detail::ClipWorld(corrupt, scene.index_offset); });
    expect_error<std::invalid_argument>([&] { (void)detail::ClipWorld(scene.bytes, 16); });
    corrupt = scene.bytes;
    const uint32_t before_first = 512u; // relative link -1
    std::memcpy(corrupt.data() + scene.index_offset + offsetof(detail::ClipTriangle, adjacency),
                &before_first, sizeof(before_first));
    expect_error<std::invalid_argument>([&] { (void)detail::ClipWorld(corrupt, scene.index_offset); });
}

void check_chart_order() {
    // The importer can put both sides of the same diagonal more than
    // 510 faces apart, and duplicate the positions at a UV seam.
    constexpr uint32_t count = 640u;
    std::vector<float3> points;
    std::vector<Triangle> faces(2u * count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto v = i * 6u;
        const auto a = make_float3(float(i % 32u), float(i / 32u), 0.f);
        const auto b = a + make_float3(.5f, 0.f, 0.f), c = a + make_float3(0.f, .5f, 0.f);
        points.insert(points.end(), {a, b, c, a + make_float3(.5f, .5f, 0.f), c, b});
        faces[i] = {v, v + 1u, v + 2u};
        faces[i + count] = {v + 3u, v + 4u, v + 5u};
    }
    const std::array meshes{build_software_mesh(points, faces)};
    const SoftwareInstance item{0, make_float4x4(1.f)};
    const auto scene = build_software_scene(meshes, std::array{item, item});
    const detail::ClipWorld world(scene.bytes, scene.index_offset);
    std::vector<detail::ClipTriangle> packed(world.grid().triangles);
    require(packed.size() == 4u * count && world.ranges().size() == 2u, "invalid repacked instance spans");
    std::memcpy(packed.data(), scene.bytes.data() + scene.index_offset, packed.size() * sizeof(packed[0]));
    std::set<std::pair<uint32_t, uint32_t>> seen;
    for (uint32_t i = 0; i < packed.size(); ++i) {
        const auto &face = packed[i];
        const auto link = face.adjacency & 1023u;
        require(face.instance == i / (2u * count) && face.primitive < 2u * count &&
                    seen.emplace(face.instance, face.primitive).second, "lost original chart identity");
        require(link > 1u && face.adjacency == link, "lost the distant diagonal or linked a boundary");
        const auto &other = packed.at(i + link - 513u);
        require(other.instance == face.instance && other.primitive == (face.primitive + count) % (2u * count),
                "chart crossed an instance or mapped to the wrong primitive");
    }
}

void check_backdrop(const detail::ClipWorld &world) {
    for (const uint32_t cells : {32u, 40u, 128u, 192u}) {
        const auto field = world.backdrop(cells);
        require(field.cell > 0.f && std::isfinite(field.cell), "invalid world field spacing");
        for (int k = 0; k < 3; ++k) {
            const auto lo = float(field.origin[k] * 4) * field.cell;
            require(lo + 2.f * field.cell <= world.minimum()[k] &&
                        lo + float(cells - 2) * field.cell >= world.maximum()[k],
                    "world extent missing after snapping or guard cell clipping");
        }
    }
    expect_error<std::invalid_argument>([&] { (void)world.backdrop(0); });
    expect_error<std::invalid_argument>([&] { (void)world.backdrop(127); });
}

void check_spatial_index() {
    // Scatter input order across distant groups. A very large ground plane
    // overlaps all groups, and a collapsed instance contributes no triangles.
    std::vector<float3> vertices;
    std::vector<Triangle> indices;
    auto append = [&](float x, float y, float z, float radius) {
        const auto start = static_cast<uint32_t>(vertices.size());
        vertices.push_back(make_float3(x - radius, y, z - radius));
        vertices.push_back(make_float3(x + radius, y, z - radius));
        vertices.push_back(make_float3(x, y, z + radius));
        indices.emplace_back(start, start + 1, start + 2);
    };
    append(0, 0, 0, 65536.f);
    append(0, 0, 0, 0.f);
    for (int i = 0; i < 129; ++i) {
        append(i % 2 ? -60.f : 60.f, float(i % 11), float(i % 7), .5f);
        append(0, 0, 0, .25f);
    }
    const std::array meshes{build_software_mesh(vertices, indices)};
    auto collapsed = make_float4x4(1.f);
    collapsed[0].x = 0;
    const std::array instances{SoftwareInstance{0, collapsed}, SoftwareInstance{0, make_float4x4(1.f)}};
    const auto scene = build_software_scene(meshes, instances);
    require(scene.bytes == build_software_scene(meshes, instances).bytes, "non-deterministic spatial index");
    const auto count = indices.size() - 1;
    detail::ClipWorld world(scene.bytes, scene.index_offset);
    check_backdrop(world);
    const auto &grid = world.grid();
    require(grid.triangles == count && grid.giants == 1 && grid.references >= count - 1 &&
                grid.size() <= detail::ClipGrid::max_cells, "invalid giant split or collapsed instance survived");
    require(world.minimum()[0] == -65536.f && world.maximum()[0] == 65536.f &&
                grid.lo[0] > -61.f && grid.hi[0] < 61.f, "giant face changed regular bin extents");
    std::set<uint32_t> seen;
    world.for_each(world.minimum().data(), world.maximum().data(), [&](uint32_t id, const detail::ClipTriangle &tri) {
        require(id < count && tri.instance == 1 && tri.primitive != 1 && tri.primitive < indices.size() &&
                    seen.insert(tri.primitive).second, "source IDs lost or duplicated");
        const auto [a, b, c] = indices[tri.primitive];
        for (int k = 0; k < 3; ++k)
            require(tri.a[k] == vertices[a][k] && tri.b[k] == vertices[b][k] && tri.c[k] == vertices[c][k],
                    "triangle vertices differ from source");
        return false;
    });
    require(seen.size() == count, "missing coincident or giant triangle");

    // Check both the empty gap and a point completely outside the regular
    // bins. Only the giant face spans these regions.
    for (float x : {20.f, 30000.f}) {
        uint32_t visits = 0;
        const float probe[3]{x, 0.f, 0.f};
        world.for_each(probe, probe, [&](uint32_t, const detail::ClipTriangle &tri) {
            ++visits;
            require(tri.primitive == 0, "unrelated triangle in gap");
            return false;
        });
        require(visits == 1, "giant lost outside regular bins");
    }

    // Check full rebuild against exact overlap, including x=0 and x=63
    // on a row, a non-dyadic voxel size and the outlier-only level.
    for (bool giants : {false, true}) {
        for (float cell : {.5f, .123f}) {
            constexpr int n = 64;
            const Coord origin{-32, -5, -32};
            const auto rows = world.occupied_rows(origin, n, cell, giants);
            require(rows.size() == n * n, "full-window mask unexpectedly rejected");
            for (int z = 0; z < n; ++z)
                for (int y = 0; y < n; ++y)
                    for (int x = 0; x < n; ++x) {
                        const Coord offset{x, y, z};
                        float lo[3], hi[3];
                        for (int k = 0; k < 3; ++k) {
                            const auto start = float(origin[k] + offset[k]) * 4.f;
                            lo[k] = (start - 1.f) * cell;
                            hi[k] = (start + 5.f) * cell;
                        }
                        const bool hit = world.for_each(lo, hi, [](auto, const auto &) { return true; }, giants);
                        const bool marked = (rows[z * n + y] & (uint64_t{1} << x)) != 0;
                        require(marked == hit, "full-window occupancy differs from grid query");
                    }
        }
    }

    // Compare arbitrary and cell-aligned query boxes against a direct scan.
    for (int i = -64; i <= 64; ++i) {
        float lo[3]{float(i), -.1f, 0.f}, hi[3]{float(i) + 3.f, 4.f, 3.f};
        std::set<uint32_t> expected, actual;
        for (uint32_t j = 0; j < indices.size(); ++j) {
            if (j == 1) continue;
            const auto [a, b, c] = indices[j];
            bool inside = true;
            for (int k = 0; k < 3; ++k) {
                const auto coords = {vertices[a][k], vertices[b][k], vertices[c][k]};
                inside &= std::min(coords) <= hi[k] && std::max(coords) >= lo[k];
            }
            if (inside) expected.insert(j);
        }
        world.for_each(lo, hi, [&](uint32_t, const detail::ClipTriangle &tri) {
            require(actual.insert(tri.primitive).second, "duplicate bin candidate");
            return false;
        });
        require(actual == expected, "static bin query differs from brute force");
    }
}

void check_moves(const detail::ClipWorld &world, int n) {
    detail::ClipResidency level;
    std::map<Coord, uint32_t> resident;
    size_t peak = 0;
    for (Coord origin : {Coord{-2, -4, -4}, Coord{-2, -4, -4}, Coord{-1, -4, -4},
                         Coord{-3, -6, -1}, Coord{-7, -7, -8}, Coord{70, -90, 50},
                         Coord{-5, -5, -5}, Coord{-2, -4, -4}}) {
        std::map<Coord, uint32_t> incoming;
        std::vector<detail::ClipSlab> slabs;
        const auto jobs = level.move(world, n * 4, 1.f, origin, &slabs);
        size_t next = 0;
        for (const auto &slab : slabs) {
            require(slab.first == next, "noncontiguous slab");
            for (uint32_t z = 0; z < slab.size[2]; ++z)
                for (uint32_t y = 0; y < slab.size[1]; ++y)
                    for (uint32_t x = 0; x < slab.size[0]; ++x) {
                        const auto &job = jobs.at(next++);
                        require(job.brick[0] == slab.lower[0] + int(x) && job.brick[1] == slab.lower[1] + int(y) &&
                                    job.brick[2] == slab.lower[2] + int(z), "slab and jobs disagree");
                    }
        }
        require(next == jobs.size(), "incomplete slab coverage");
        for (const auto &job : jobs) {
            const Coord p{job.brick[0], job.brick[1], job.brick[2]};
            require(!resident.contains(p) && incoming.emplace(p, job.page).second,
                    "duplicate update or overwritten retained brick");
        }
        std::map<Coord, uint32_t> expected;
        std::set<uint32_t> pages;
        for (int z = 0; z < n; ++z) {
            for (int y = 0; y < n; ++y) {
                for (int x = 0; x < n; ++x) {
                    const Coord p{origin[0] + x, origin[1] + y, origin[2] + z};
                    const auto page = resident.contains(p) ? resident.at(p) : incoming.at(p);
                    incoming.erase(p);
                    const bool surface = std::find(occupied.begin(), occupied.end(), p) != occupied.end();
                    require(surface == (page != UINT32_MAX), "incorrect sparse occupancy");
                    if (surface) require(page < level.page_count() && pages.insert(page).second, "aliased page");
                    expected.emplace(p, page);
                }
            }
        }
        peak = std::max(peak, pages.size());
        require(incoming.empty() && level.page_count() == peak, "invalid slab extent or failed page recycling");
        resident.swap(expected);
        // A detached face changes a bounded region of the existing ring.
        // Negative origins and non-power-of-two windows must keep page IDs.
        const auto patch = level.refresh(n * 4, 1.f, {0.f, 0.f, 0.f}, {1.f, 1.f, 1.f}, slabs);
        std::set<Coord> affected;
        for (const auto &[coord, page] : resident)
            if (std::all_of(coord.begin(), coord.end(), [](int k) { return k >= -3 && k < 3; }))
                affected.insert(coord);
        require(slabs.size() == size_t(!affected.empty()), "incorrect clipped refresh region");
        for (const auto &job : patch) {
            const Coord p{job.brick[0], job.brick[1], job.brick[2]};
            require(affected.erase(p) == 1 && resident.at(p) == job.page, "refresh changed a resident slot");
        }
        require(affected.empty() && level.move(world, n * 4, 1.f, origin).empty(),
                "refresh lost the seed halo or invalidated camera residency");
    }
    expect_error<std::invalid_argument>([&] { (void)level.move(world, 33, 1.f, {}); });
    expect_error<std::invalid_argument>([&] { (void)level.move(world, n * 4, 0.f, {}); });
    expect_error<std::out_of_range>([&] { (void)level.move(world, n * 4, 1.f, {INT32_MAX, 0, 0}); });
}

}// namespace

int main() try {
    const auto scene = build_world();
    check_grid(scene);
    check_chart_order();
    check_spatial_index();
    const detail::ClipWorld world(scene.bytes, scene.index_offset);
    check_backdrop(world);
    check_moves(world, 8);
    check_moves(world, 10); // ring wrap cannot assume a power of two
    return 0;
} catch (const std::exception &e) {
    std::cerr << "Clipmap world test failed: " << e.what() << '\n';
    return 1;
}
