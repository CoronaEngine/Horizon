#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <vector>

namespace ocarina::detail {

// The CPU checks conservative page residency and the GPU computes voxel
// distances from the same preorder tree. A rejected subtree skips to escape.
struct ClipNode {
    float lo[3];
    uint32_t escape;
    float hi[3];
    uint32_t triangle;
};

struct ClipJob {
    int32_t brick[3]; // absolute world brick, including negative coordinates
    uint32_t page;
};
static_assert(sizeof(ClipNode) == 32 && sizeof(ClipJob) == 16);

// One instance per level and scene version. The world-space origin advances
// by whole bricks. Retained bricks keep both their physical slot and page.
class ClipResidency {
    using Coord = std::array<int32_t, 3>;
    Coord origin_{};
    std::vector<uint32_t> pages_, free_;
    uint32_t count_{};

    static bool near_surface(std::span<const std::byte> nodes, const ClipJob &job, float cell) {
        float lo[3], hi[3];
        for (int i = 0; i < 3; ++i) {
            const float start = float(job.brick[i]) * 4.f;
            lo[i] = (start - 1.f) * cell;
            hi[i] = (start + 5.f) * cell;
        }
        const auto count = nodes.size() / sizeof(ClipNode);
        for (size_t i = 0; i < count;) {
            ClipNode node;
            std::memcpy(&node, nodes.data() + i * sizeof(node), sizeof(node));
            if (node.lo[0] > hi[0] || node.hi[0] < lo[0] ||
                node.lo[1] > hi[1] || node.hi[1] < lo[1] ||
                node.lo[2] > hi[2] || node.hi[2] < lo[2]) {
                i = node.escape;
            } else if (node.triangle != UINT32_MAX) {
                return true;
            } else {
                ++i;
            }
        }
        return false;
    }

public:
    [[nodiscard]] uint32_t page_count() const noexcept { return count_; }

    [[nodiscard]] std::vector<ClipJob> move(std::span<const std::byte> nodes, uint32_t cells,
                                             float cell_size, Coord origin) {
        if (cells < 4 || cells > 256 || cells % 4 || !std::isfinite(cell_size) || cell_size <= 0.f ||
            nodes.size() % sizeof(ClipNode))
            throw std::invalid_argument("Invalid clipmap level");
        const int32_t n = int32_t(cells / 4);
        const uint32_t total = uint32_t(n * n * n);
        if (!pages_.empty() && pages_.size() != total)
            throw std::invalid_argument("Cannot change the size of a resident clipmap");
        if (!pages_.empty() && origin == origin_) return {};

        // Slabs are expressed in coordinates relative to the new origin.
        // Clamp before narrowing so a teleport across the origin is safe.
        Coord delta{};
        uint32_t retained = 1;
        for (int i = 0; i < 3; ++i) {
            // The update shader forms signed world cell coordinates.
            if (origin[i] < INT32_MIN / 4 || origin[i] > INT32_MAX / 4 - (n - 1))
                throw std::out_of_range("Clipmap exceeds the world brick coordinate range");
            delta[i] = pages_.empty() ? n : int32_t(std::clamp<int64_t>(int64_t(origin[i]) - origin_[i], -n, n));
            retained *= uint32_t(n - std::abs(delta[i]));
        }
        std::vector<ClipJob> jobs;
        jobs.reserve(total - retained);
        free_.reserve(total);
        if (pages_.empty()) pages_.resize(total, UINT32_MAX);
        auto wrap = [n](int32_t p) { return (p % n + n) % n; };
        Coord lo{}, hi{n, n, n};
        for (int axis = 0; axis < 3; ++axis) {
            if (!delta[axis]) continue;
            auto first = lo, last = hi;
            if (delta[axis] > 0) first[axis] = n - delta[axis];
            else last[axis] = -delta[axis];
            for (int z = first[2]; z < last[2]; ++z) {
                for (int y = first[1]; y < last[1]; ++y) {
                    for (int x = first[0]; x < last[0]; ++x) {
                        const int32_t bx = origin[0] + x, by = origin[1] + y, bz = origin[2] + z;
                        const auto slot = uint32_t(wrap(bx) + n * (wrap(by) + n * wrap(bz)));
                        if (pages_[slot] != UINT32_MAX) free_.push_back(pages_[slot]);
                        jobs.push_back({{bx, by, bz}, slot});
                    }
                }
            }
            // Exclude this slab from later axes, including edges and corners.
            if (delta[axis] > 0) hi[axis] = first[axis];
            else lo[axis] = last[axis];
            if (lo[axis] == hi[axis]) break;
        }
        // Recycle all evicted pages before assigning new ones. The temporary
        // slot stored in each job now becomes the GPU-visible surface page.
        for (auto &job : jobs) {
            auto &page = pages_[job.page];
            page = UINT32_MAX;
            if (near_surface(nodes, job, cell_size)) {
                if (free_.empty()) page = count_++;
                else {
                    page = free_.back();
                    free_.pop_back();
                }
            }
            job.page = page;
        }
        origin_ = origin;
        return jobs;
    }
};

}// namespace ocarina::detail
