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
    const auto nodes = std::span(scene.bytes).first(scene.index_offset);
    check_moves(nodes, 8);
    check_moves(nodes, 10); // ring wrap cannot assume a power of two
    return 0;
} catch (const std::exception &e) {
    std::cerr << "Clipmap world test failed: " << e.what() << '\n';
    return 1;
}
