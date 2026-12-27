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

// Static world layout shared with slang_global_sdf.slang. The header is
// followed by offsets[cell_count+1], references[references], giants[giants]
// (all uint32_t) and padding to 16 bytes, then the original world triangles.
// Large faces are deliberately kept out of the regular grid's extent.
struct ClipGrid {
    float lo[3], cell;
    float hi[3], inv_cell;
    uint32_t dims[3], giants;
    uint32_t triangles, references, pad[2];

    static constexpr uint32_t max_cells = 1u << 20;
    static constexpr uint32_t max_side = 1024;

    uint32_t size() const { return dims[0] * dims[1] * dims[2]; }
    uint32_t index(uint32_t x, uint32_t y, uint32_t z) const {
        return x + dims[0] * (y + dims[1] * z);
    }

    // Bin both sides of a shared face. A DDA ray lying on an exact cell
    // boundary can enter either adjacent bin after floating-point rounding.
    uint32_t bin(float p, int axis, bool high) const {
        const float q = (p - lo[axis]) * inv_cell + (high ? .00025f : -.00025f);
        return uint32_t(std::clamp(q, 0.f, float(dims[axis] - 1)));
    }
};

struct ClipTriangle {
    float a[3];
    uint32_t instance;
    float b[3];
    uint32_t primitive;
    float c[3];
    uint32_t padding;
    float min_coord(int k) const { return std::min({a[k], b[k], c[k]}); }
    float max_coord(int k) const { return std::max({a[k], b[k], c[k]}); }
};

struct ClipJob {
    int32_t brick[3]; // absolute world brick, including negative coordinates
    uint32_t page;
};
struct ClipSlab {
    std::array<int32_t, 3> lower;
    std::array<uint32_t, 3> size;
    uint32_t first;
};
// A single world-aligned field can cover the full static extent, including
// outliers. Keep two guard cells on each side after snapping its centre
// to the nearest brick. Power-of-two spacing preserves the sample lattice.
struct ClipBackdrop {
    std::array<int32_t, 3> origin;
    float cell;
};
// build_clip_scene emits consecutive triangles for each instance. Keep the
// spans in the CPU index so detaching an instance never walks the whole mesh.
struct ClipRange {
    uint32_t instance, first, count;
    std::array<float, 3> lo, hi;
};
static_assert(sizeof(ClipGrid) == 64 && sizeof(ClipTriangle) == 48 && sizeof(ClipJob) == 16);

// Validate the serialized layout once, then keep typed host storage for
// page assignment and candidate queries as the view scrolls.
class ClipWorld {
    ClipGrid grid_{};
    std::vector<uint32_t> table_;
    std::vector<ClipTriangle> triangles_;
    std::vector<ClipRange> ranges_;
    std::array<float, 3> minimum_{}, maximum_{};

public:
    ClipWorld(std::span<const std::byte> bytes, uint32_t index_offset) {
        if (index_offset < sizeof(grid_) || index_offset > bytes.size())
            throw std::invalid_argument("Invalid clipmap world offset");
        std::memcpy(&grid_, bytes.data(), sizeof(grid_));
        if (!(grid_.cell > 0.f) || !std::isfinite(grid_.cell) || grid_.inv_cell != 1.f / grid_.cell ||
            !std::isfinite(grid_.inv_cell) || !grid_.triangles || grid_.giants > grid_.triangles)
            throw std::invalid_argument("Invalid clipmap world grid");
        for (int i = 0; i < 3; ++i) {
            if (!grid_.dims[i] || grid_.dims[i] > ClipGrid::max_side ||
                !std::isfinite(grid_.lo[i]) || !std::isfinite(grid_.hi[i]) || grid_.hi[i] < grid_.lo[i])
                throw std::invalid_argument("Invalid clipmap grid dimension");
        }
        const auto cells = grid_.size();
        const uint64_t words = uint64_t(cells) + 1 + grid_.references + grid_.giants;
        if (cells > ClipGrid::max_cells || ((sizeof(grid_) + words * 4 + 15) & ~uint64_t(15)) != index_offset ||
            bytes.size() - index_offset != uint64_t(grid_.triangles) * sizeof(ClipTriangle))
            throw std::invalid_argument("Invalid clipmap world size");
        table_.resize(size_t(words));
        std::memcpy(table_.data(), bytes.data() + sizeof(grid_), table_.size() * sizeof(uint32_t));
        if (table_[0] != 0 || table_[cells] != grid_.references ||
            !std::is_sorted(table_.begin(), table_.begin() + cells + 1))
            throw std::invalid_argument("Invalid clipmap cell offsets");
        for (size_t i = cells + 1; i < table_.size(); ++i)
            if (table_[i] >= grid_.triangles) throw std::invalid_argument("Invalid clipmap triangle reference");

        triangles_.resize(grid_.triangles);
        std::memcpy(triangles_.data(), bytes.data() + index_offset, bytes.size() - index_offset);
        for (int k = 0; k < 3; ++k) {
            minimum_[k] = grid_.lo[k];
            maximum_[k] = grid_.hi[k];
        }
        for (const auto &tri : triangles_) {
            if (ranges_.empty() || ranges_.back().instance != tri.instance) {
                const auto start = static_cast<uint32_t>(&tri - triangles_.data());
                ranges_.push_back({tri.instance, start, 0, {tri.a[0], tri.a[1], tri.a[2]},
                                                          {tri.a[0], tri.a[1], tri.a[2]}});
            }
            auto &range = ranges_.back();
            ++range.count;
            for (int k = 0; k < 3; ++k) {
                if (!std::isfinite(tri.a[k]) || !std::isfinite(tri.b[k]) || !std::isfinite(tri.c[k]))
                    throw std::invalid_argument("Non-finite clipmap triangle");
                minimum_[k] = std::min(minimum_[k], tri.min_coord(k));
                maximum_[k] = std::max(maximum_[k], tri.max_coord(k));
                range.lo[k] = std::min(range.lo[k], tri.min_coord(k));
                range.hi[k] = std::max(range.hi[k], tri.max_coord(k));
            }
        }
    }

    const ClipGrid &grid() const { return grid_; }
    const auto &minimum() const { return minimum_; }
    const auto &maximum() const { return maximum_; }
    const auto &ranges() const { return ranges_; }

    [[nodiscard]] ClipBackdrop backdrop(uint32_t cells) const {
        if (cells < 32 || cells > 192 || cells % 8)
            throw std::invalid_argument("Invalid world field resolution");
        double scale = 1. / 16.;
        for (int k = 0; k < 3; ++k) {
            const double lo = minimum_[k], hi = maximum_[k];
            scale = std::max({scale, (hi - lo) / (cells - 8),
                              std::max(std::abs(lo), std::abs(hi)) / (1 << 21)});
        }
        ClipBackdrop result{};
        result.cell = float(std::exp2(std::ceil(std::log2(scale))));
        for (int k = 0; k < 3; ++k) {
            const double center = (double(minimum_[k]) + maximum_[k]) * .5;
            result.origin[k] = int32_t(std::round(center / (4. * result.cell))) - int32_t(cells / 8);
        }
        return result;
    }

    // Report each candidate once at the first bin shared by its box and
    // the query box. Returning true from the callback stops the search.
    template<typename F>
    bool for_each(const float *lo, const float *hi, F &&visit) const {
        const auto *ids = table_.data() + grid_.size() + 1;
        auto overlaps = [&](const ClipTriangle &tri) {
            for (int k = 0; k < 3; ++k)
                if (tri.min_coord(k) > hi[k] || tri.max_coord(k) < lo[k]) return false;
            return true;
        };
        for (uint32_t i = 0; i < grid_.giants; ++i) {
            const auto id = ids[grid_.references + i];
            if (overlaps(triangles_[id]) && visit(id, triangles_[id])) return true;
        }
        if (!grid_.references) return false;
        uint32_t first[3], last[3];
        for (int k = 0; k < 3; ++k) {
            if (hi[k] < grid_.lo[k] || lo[k] > grid_.hi[k]) return false;
            first[k] = grid_.bin(lo[k], k, false);
            last[k] = grid_.bin(hi[k], k, true);
        }
        for (auto z = first[2]; z <= last[2]; ++z) {
            for (auto y = first[1]; y <= last[1]; ++y) {
                for (auto x = first[0]; x <= last[0]; ++x) {
                    const auto cell = grid_.index(x, y, z);
                    for (auto j = table_[cell]; j < table_[cell + 1]; ++j) {
                        const auto id = ids[j];
                        const auto &tri = triangles_[id];
                        if (!overlaps(tri)) continue;
                        if ((x != first[0] && x != grid_.bin(tri.min_coord(0), 0, false)) ||
                            (y != first[1] && y != grid_.bin(tri.min_coord(1), 1, false)) ||
                            (z != first[2] && z != grid_.bin(tri.min_coord(2), 2, false))) continue;
                        if (visit(id, tri)) return true;
                    }
                }
            }
        }
        return false;
    }
};

// One instance per level and scene version. The world-space origin advances
// by whole bricks. Retained bricks keep both their physical slot and page.
class ClipResidency {
    using Coord = std::array<int32_t, 3>;
    Coord origin_{};
    std::vector<uint32_t> pages_, free_;
    uint32_t count_{};

    static bool near_surface(const ClipWorld &world, const ClipJob &job, float cell) {
        float lo[3], hi[3];
        for (int i = 0; i < 3; ++i) {
            const float start = float(job.brick[i]) * 4.f;
            lo[i] = (start - 1.f) * cell;
            hi[i] = (start + 5.f) * cell;
        }
        return world.for_each(lo, hi, [](uint32_t, const ClipTriangle &) { return true; });
    }

public:
    [[nodiscard]] uint32_t page_count() const noexcept { return count_; }
    [[nodiscard]] Coord origin() const noexcept { return origin_; }

    // Detaching geometry can only shrink occupancy. The existing page map
    // is conservative and can be reused, including previously empty bricks.
    // A seed may lie 1.5 cells from a face and influence eight more cells.
    [[nodiscard]] std::vector<ClipJob> refresh(uint32_t cells, float cell_size,
                                              const std::array<float, 3> &lo,
                                              const std::array<float, 3> &hi,
                                              std::vector<ClipSlab> &slabs) const {
        slabs.clear();
        if (pages_.empty()) return {};
        const auto n = int32_t(cells / 4);
        if (n <= 0 || n > 64 || cells % 4 || pages_.size() != size_t(n * n * n) || !(cell_size > 0.f))
            throw std::invalid_argument("Invalid clipmap refresh");
        ClipSlab slab{};
        for (int k = 0; k < 3; ++k) {
            const auto first = float(origin_[k]), end = float(origin_[k] + n);
            const auto begin = std::floor((lo[k] / cell_size - 10.f) * .25f);
            const auto limit = std::ceil((hi[k] / cell_size + 10.f) * .25f);
            if (begin >= end || limit <= first) return {};
            slab.lower[k] = int32_t(std::max(first, begin));
            slab.size[k] = uint32_t(int32_t(std::min(end, limit)) - slab.lower[k]);
        }
        slabs.push_back(slab);
        const auto wrap = [n](int32_t i) { return (i % n + n) % n; };
        std::vector<ClipJob> jobs;
        jobs.reserve(slab.size[0] * slab.size[1] * slab.size[2]);
        for (uint32_t z = 0; z < slab.size[2]; ++z)
            for (uint32_t y = 0; y < slab.size[1]; ++y)
                for (uint32_t x = 0; x < slab.size[0]; ++x) {
                    const auto bx = slab.lower[0] + int32_t(x), by = slab.lower[1] + int32_t(y),
                               bz = slab.lower[2] + int32_t(z);
                    const auto slot = wrap(bx) + n * (wrap(by) + n * wrap(bz));
                    jobs.push_back({{bx, by, bz}, pages_[slot]});
                }
        return jobs;
    }

    [[nodiscard]] std::vector<ClipJob> move(const ClipWorld &world, uint32_t cells, float cell_size,
                                             Coord origin, std::vector<ClipSlab> *slabs = nullptr) {
        if (slabs) slabs->clear();
        if (cells < 4 || cells > 256 || cells % 4 || !std::isfinite(cell_size) || cell_size <= 0.f)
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
            if (slabs) {
                ClipSlab slab{};
                for (int k = 0; k < 3; ++k) {
                    slab.lower[k] = origin[k] + first[k];
                    slab.size[k] = uint32_t(last[k] - first[k]);
                }
                slab.first = uint32_t(jobs.size());
                slabs->push_back(slab);
            }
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
            if (near_surface(world, job, cell_size)) {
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
