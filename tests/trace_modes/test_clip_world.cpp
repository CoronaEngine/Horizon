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

void check_tree(const SoftwareSceneData &scene) {
    constexpr size_t triangles = copies * occupied.size(), nodes = 2 * triangles - 1;
    require(scene.index_offset == 32 * nodes && scene.bytes.size() == 32 * nodes + 48 * triangles,
            "unexpected clipmap tree layout");
    auto word = [&](size_t offset) {
        uint32_t value;
        std::memcpy(&value, scene.bytes.data() + offset, sizeof(value));
        return value;
    };
    std::set<std::pair<uint32_t, uint32_t>> ids;
    // Independently decode the update shader's layout. An inner node's
    // escape must land immediately after its two complete child subtrees.
    const auto walk = [&](auto &self, size_t i) -> size_t {
        require(i < nodes, "node index out of bounds");
        const auto next = word(32 * i + 12), triangle = word(32 * i + 28);
        if (triangle == UINT32_MAX) {
            require(next == self(self, self(self, i + 1)), "broken subtree escape");
        } else {
            require(next == i + 1 && triangle < triangles, "invalid leaf");
            const size_t base = scene.index_offset + 48 * triangle;
            const auto inst = word(base + 12), prim = word(base + 28);
            require(inst < occupied.size() && prim >= 1 && prim <= copies && ids.emplace(inst, prim).second,
                    "lost original instance or primitive ID");
            const auto &p = occupied[inst];
            require(std::bit_cast<float>(word(base)) == float(4 * p[0] + 2) &&
                        std::bit_cast<float>(word(base + 16)) == float(4 * p[0] + 2) - .5f &&
                        std::bit_cast<float>(word(base + 36)) == float(4 * p[1] + 2) + .5f,
                    "wrong world-space triangle");
        }
        return next;
    };
    require(walk(walk, 0) == nodes && ids.size() == triangles, "coincident triangles dropped");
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
    std::vector<detail::ClipNode> nodes(2 * count - 1);
    require(scene.index_offset == nodes.size() * sizeof(detail::ClipNode) &&
                scene.bytes.size() == scene.index_offset + count * 48,
            "degenerate triangle or collapsed instance survived");
    std::memcpy(nodes.data(), scene.bytes.data(), scene.index_offset);

    std::set<uint32_t> seen;
    const auto verify = [&](auto &self, size_t i, unsigned depth) -> void {
        require(i < nodes.size() && depth < 60, "invalid or unbounded subdivision");
        const auto &node = nodes[i];
        require(node.escape > i && node.escape <= nodes.size(), "invalid escape");
        if (node.triangle == UINT32_MAX) {
            const size_t left = i + 1;
            self(self, left, depth + 1);
            const size_t right = nodes[left].escape;
            self(self, right, depth + 1);
            require(node.escape == nodes[right].escape, "escape does not span both children");
            for (int k = 0; k < 3; ++k)
                require(node.lo[k] == std::min(nodes[left].lo[k], nodes[right].lo[k]) &&
                            node.hi[k] == std::max(nodes[left].hi[k], nodes[right].hi[k]),
                        "parent bounds differ from child union");
            return;
        }
        require(node.escape == i + 1 && node.triangle < count, "invalid leaf");
        const auto *data = scene.bytes.data() + scene.index_offset + 48 * node.triangle;
        uint32_t instance, primitive;
        std::memcpy(&instance, data + 12, 4);
        std::memcpy(&primitive, data + 28, 4);
        require(instance == 1 && primitive != 1 && primitive < indices.size() && seen.insert(primitive).second,
                "original source identity lost");
        const auto [a, b, c] = indices[primitive];
        for (int k = 0; k < 3; ++k) {
            const auto coordinates = {vertices[a][k], vertices[b][k], vertices[c][k]};
            require(node.lo[k] == std::min(coordinates) && node.hi[k] == std::max(coordinates),
                    "leaf bounds do not enclose the original primitive");
        }
    };
    verify(verify, 0, 0);
    require(nodes[0].escape == nodes.size() && seen.size() == count, "incomplete spatial index");

    // Replay the shader's escape walk. A point in the empty gap between
    // scattered clusters must prune the dense groups without walking them.
    size_t visited = 0, overlap = 0;
    constexpr float probe[3]{20.f, 0.f, 0.f};
    for (size_t i = 0; i < nodes.size();) {
        const auto &node = nodes[i];
        ++visited;
        bool inside = true;
        for (int k = 0; k < 3; ++k)
            inside &= node.lo[k] <= probe[k] && node.hi[k] >= probe[k];
        if (inside && node.triangle != UINT32_MAX) ++overlap;
        i = inside ? i + 1 : node.escape;
    }
    require(overlap == 1 && visited < nodes.size() / 4, "spatial pruning failed in an empty gap");
}

void check_moves(std::span<const std::byte> nodes, int n) {
    detail::ClipResidency level;
    std::map<Coord, uint32_t> resident;
    size_t peak = 0;
    for (Coord origin : {Coord{-2, -4, -4}, Coord{-2, -4, -4}, Coord{-1, -4, -4},
                         Coord{-3, -6, -1}, Coord{-7, -7, -8}, Coord{70, -90, 50},
                         Coord{-5, -5, -5}, Coord{-2, -4, -4}}) {
        std::map<Coord, uint32_t> incoming;
        for (const auto &job : level.move(nodes, n * 4, 1.f, origin)) {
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
    }
    expect_error<std::invalid_argument>([&] { (void)level.move(nodes, 33, 1.f, {}); });
    expect_error<std::invalid_argument>([&] { (void)level.move(nodes, n * 4, 0.f, {}); });
    expect_error<std::out_of_range>([&] { (void)level.move(nodes, n * 4, 1.f, {INT32_MAX, 0, 0}); });
}

}// namespace

int main() try {
    const auto scene = build_world();
    check_tree(scene);
    check_spatial_index();
    const auto nodes = std::span(scene.bytes).first(scene.index_offset);
    check_moves(nodes, 8);
    check_moves(nodes, 10); // ring wrap cannot assume a power of two
    return 0;
} catch (const std::exception &e) {
    std::cerr << "Clipmap world test failed: " << e.what() << '\n';
    return 1;
}
