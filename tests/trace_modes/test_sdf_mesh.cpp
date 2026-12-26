#include "dsl/arguments/software_scene.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace ocarina;

namespace {

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

// Decode the upload buffer as a consumer, independently of the baker's structs.
uint32_t word(const SoftwareMeshData &mesh, size_t offset) {
    require(offset + 4 <= mesh.bytes.size(), "SDF buffer address out of range");
    uint32_t value;
    std::memcpy(&value, mesh.bytes.data() + offset, sizeof(value));
    return value;
}

template<typename Exception>
void expect_error(const auto &vertices, Triangle triangle) {
    try {
        (void)build_software_mesh(vertices, std::array{triangle});
    } catch (const Exception &) {
        return;
    }
    throw std::runtime_error("invalid SDF input accepted");
}

}// namespace

int main() try {
    // A translated, open sheet straddles the two 32-bit words of each brick.
    // Prepending a degenerate triangle tests preservation of source IDs.
    std::array vertices{make_float3(2.f, -1.f, 3.f), make_float3(3.f, -1.f, 3.f),
                        make_float3(2.f, 0.f, 3.f), make_float3(3.f, 0.f, 3.f)};
    const std::array triangles{Triangle{0, 0, 0}, Triangle{0, 1, 2}, Triangle{1, 3, 2}};
    const auto mesh = build_software_mesh(vertices, triangles);
    auto header = [&](size_t index) { return word(mesh, 4 * index); };
    require(mesh.triangle_offset == 0 && header(10) == 3, "expected SDF mesh");
    require(header(4) == 68 && header(5) == 68 && header(6) == 4, "unexpected padded dimensions");
    constexpr float cell = 1.f / 64.f;
    require(std::bit_cast<float>(header(3)) == cell, "incorrect cell size");
    for (uint32_t axis = 0; axis < 3; ++axis) {
        require(std::bit_cast<float>(header(axis)) == mesh.minimum[axis], "grid and TLAS origins disagree");
        require(mesh.minimum[axis] == vertices[0][axis] - 2 * cell &&
                    mesh.maximum[axis] == vertices[3][axis] + 2 * cell, "incorrect padded bounds");
    }
    const size_t field = header(7), bricks = header(8), surfaces = header(9);
    require(field >= 64 && bricks >= field + 68 * 68 * 4 && surfaces >= bricks + 17 * 17 * 12 &&
                surfaces + size_t(header(11)) * 8 <= mesh.bytes.size(), "invalid SDF buffer sections");
    uint32_t next = 0;
    for (int brick = 0; brick < 17 * 17; ++brick) {
        const size_t at = bricks + brick * 12;
        require(word(mesh, at + 8) == next, "incorrect brick payload base");
        for (int bit = 0; bit < 64; ++bit) {
            int x = brick % 17 * 4 + bit % 4, y = brick / 17 * 4 + bit / 4 % 4, z = bit / 16;
            bool occupied = (word(mesh, at + (bit / 32) * 4) >> (bit % 32)) & 1u;
            bool expected = x >= 1 && x <= 66 && y >= 1 && y <= 66 && (z == 1 || z == 2);
            require(occupied == expected, "incorrect surface mask");
            if (!occupied) continue;
            const size_t payload = surfaces + 8 * next++;
            uint32_t id = word(mesh, payload), bary = word(mesh, payload + 4);
            require(id == 1 || id == 2, "wrong source triangle");
            auto [i, j, k] = triangles[id];
            float a = float(bary & 65535u) / 65535.f, b = float(bary >> 16) / 65535.f;
            require(a + b <= 1.000001f, "invalid barycentric weights");
            float3 hit = vertices[i] * a + vertices[j] * b + vertices[k] * (1.f - a - b);
            auto uv = [](int p) { return std::clamp((p - 1.5f) * cell, 0.f, 1.f); };
            require(std::abs(hit.x - (2.f + uv(x))) < 3e-5f && std::abs(hit.y - (-1.f + uv(y))) < 3e-5f,
                    "surface payload does not reconstruct closest point");
            if (x >= 2 && x <= 65 && y >= 2 && y <= 65) {
                auto d = std::bit_cast<int8_t>(mesh.bytes[field + x + 68 * (y + 68 * z)]);
                require(d == (z == 1 ? -8 : 8), "signed half-cell distance mismatch");
            }
        }
    }
    require(next == header(11), "incorrect surface count");

    auto single = build_software_mesh(vertices, std::array{triangles[1]});
    auto far_field = std::bit_cast<int8_t>(single.bytes.at(word(single, 7 * 4) + 60 + 68 * (60 + 68 * 2)));
    require(far_field == 127, "far-field distance should saturate");
    require(build_software_mesh(vertices, {}).bytes.empty(), "empty mesh allocated storage");
    expect_error<std::out_of_range>(vertices, {0, 1, 4});
    vertices[0].x = std::numeric_limits<float>::infinity();
    expect_error<std::invalid_argument>(vertices, triangles[1]);
    return 0;
} catch (const std::exception &e) {
    std::cerr << "SDF mesh test failed: " << e.what() << '\n';
    return 1;
}
