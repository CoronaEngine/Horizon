#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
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
    uint32_t adjacency;
    float min_coord(int k) const { return std::min(a[k], std::min(b[k], c[k])); }
    float max_coord(int k) const { return std::max(a[k], std::max(b[k], c[k])); }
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
    std::array<std::vector<uint32_t>, 3> density_;
    std::array<float, 3> detail_center_{};
    float detail_width_{};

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

        // Project occupied bins, not primitive counts. A tessellated detail
        // should not move the entire window away from surrounding surfaces.
        for (int k = 0; k < 3; ++k) density_[k].resize(grid_.dims[k]);
        for (uint32_t i = 0; i < cells; ++i) {
            if (table_[i] == table_[i + 1]) continue;
            const auto yz = i / grid_.dims[0];
            ++density_[0][i % grid_.dims[0]];
            ++density_[1][yz % grid_.dims[1]];
            ++density_[2][yz / grid_.dims[1]];
        }
        triangles_.resize(grid_.triangles);
        std::memcpy(triangles_.data(), bytes.data() + index_offset, bytes.size() - index_offset);
        for (int k = 0; k < 3; ++k) {
            minimum_[k] = grid_.lo[k];
            maximum_[k] = grid_.hi[k];
        }
        // Robust support of densely tessellated geometry. Limit the
        // histogram to the regular world bins so that a giant background
        // plane cannot collapse the distribution into a single bucket.
        constexpr uint32_t bins = 1024u;
        std::array<std::array<uint32_t, bins>, 3> counts{};
        std::array<float, 3> scales{};
        for (int k = 0; k < 3; ++k)
            scales[k] = float(bins) / std::max(grid_.hi[k] - grid_.lo[k], 1.e-12f);
        for (uint32_t start = 0; start < grid_.triangles; ++start) {
            const auto &tri = triangles_[start];
            // A chart redirect is followed directly by the GPU. Keep it
            // inside the same instance, including after a detachment.
            for (unsigned shift = 0; shift < 30; shift += 10) {
                const auto link = (tri.adjacency >> shift) & 1023u;
                if (link <= 1u) continue;
                const auto other = start + link - 513u;
                if (other >= grid_.triangles || other == start || triangles_[other].instance != tri.instance)
                    throw std::invalid_argument("Invalid clipmap chart neighbor");
            }
            if (ranges_.empty() || ranges_.back().instance != tri.instance) {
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
                float mid = (tri.a[k] + tri.b[k] + tri.c[k]) / 3.f;
                uint32_t bin = uint32_t(std::clamp((mid - grid_.lo[k]) * scales[k], 0.f, float(bins-1u)));
                ++counts[k][bin];
            }
        }
        if (triangles_.size() >= 1024u) {
            for (int k = 0; k < 3; ++k) {
                uint32_t lo = 0, hi = bins - 1u;
                // Robust span of the central 84% of surface centroids.
                const uint32_t tail = uint32_t(triangles_.size() * 2u / 25u);
                uint32_t sum = 0;
                while (sum + counts[k][lo] <= tail) sum += counts[k][lo++];
                sum = 0;
                while (sum + counts[k][hi] <= tail) sum += counts[k][hi--];
                detail_center_[k] = grid_.lo[k] + (.5f * float(lo + hi + 1u)) / scales[k];
                detail_width_ = std::max(detail_width_, float(hi - lo + 1u) / scales[k]);
            }
        }
    }

    [[nodiscard]] ClipBackdrop detail_field(uint32_t cells, float parent_width, bool extra_level = false) const {
        // Pad both sides of the robust span before snapping to the brick grid.
        // Adding another pinned field costs more than repurposing one
        // of the scrolling levels. Require at least twice the linear resolution for an extra level.
        const double width = 1.10 * detail_width_;
        if (width < 1.e-5 || width > (extra_level ? .5 : .88) * parent_width) return {};
        ClipBackdrop focus{};
        focus.cell = float(width / double(cells - 8u));
        for (int k = 0; k < 3; ++k) {
            double center = double(detail_center_[k]) / (4. * focus.cell);
            if (!std::isfinite(center) || std::abs(center) >= (1 << 20)) return {};
            focus.origin[k] = int32_t(std::round(center)) - int32_t(cells / 8);
        }
        return focus;
    }

    // Anchor an axis that fits entirely and, on the other axes, use up
    // to a quarter window of slack to bring nearby populated bins inside.
    [[nodiscard]] float focus(int k, float eye, float width, float guard) const {
        const float lo = grid_.lo[k], hi = grid_.hi[k];
        if (hi - lo <= width - 2.f * guard)
            return lo + (hi - lo) * .5f;
        // Most of a scene may fit despite a few isolated components.
        // Preserve the fine field around this support until the eye
        // approaches its edge, then resume scrolling with the eye.
        const float slack = .5f * width - guard;
        const float anchor = std::clamp(detail_center_[k], eye - slack, eye + slack);
        const float offset = std::abs(eye - detail_center_[k]);
        const float blend = detail_width_ > 0.f && detail_width_ <= 2.f * slack ?
                                std::clamp(2.f - 2.f * offset / width, 0.f, 1.f) : 0.f;
        if (blend == 1.f) return anchor;
        const auto &hist = density_[k];
        const auto first = grid_.bin(eye - .75f * width, k, false);
        const auto last = grid_.bin(eye + .75f * width, k, true);
        uint32_t weight = 0;
        double sum = 0.;
        for (uint32_t i = first; i <= last; ++i) {
            weight += hist[i];
            sum += (i + .5) * hist[i];
        }
        const auto center = weight ? float(double(lo) + grid_.cell * sum / weight) : eye;
        const auto local = std::clamp(center, eye - .25f * width, eye + .25f * width);
        return std::lerp(local, anchor, blend);
    }

    const ClipGrid &grid() const { return grid_; }
    const auto &minimum() const { return minimum_; }
    const auto &maximum() const { return maximum_; }
    const auto &ranges() const { return ranges_; }

    // Scheduling estimate only. The GPU computes the definitive range for
    // every partition, so boundary rounding can only change the work split.
    [[nodiscard]] uint32_t seed_references(const ClipJob &job, float cell) const {
        uint32_t first[3], last[3];
        for (int k = 0; k < 3; ++k) {
            const float base = 4.f * float(job.brick[k]);
            const float lo = (base - 1.f) * cell, hi = (base + 5.f) * cell;
            if (hi < grid_.lo[k] || lo > grid_.hi[k]) return 0;
            first[k] = grid_.bin(lo, k, false);
            last[k] = grid_.bin(hi, k, true);
        }
        uint32_t total = 0;
        for (auto z = first[2]; z <= last[2]; ++z)
            for (auto y = first[1]; y <= last[1]; ++y) {
                const auto row = grid_.index(0, y, z);
                total += table_[row + last[0] + 1] - table_[row + first[0]];
            }
        return total;
    }

    // A full window often has more bricks than primitives. Rasterize the
    // boxes into 64-bit X runs instead of repeating the spatial query per
    // brick. An empty vector selects the regular incremental path.
    [[nodiscard]] std::vector<uint64_t> occupied_rows(const std::array<int32_t, 3> &origin, int n,
                                                      float cell, bool outliers_only) const {
        const auto count = outliers_only ? grid_.giants : grid_.triangles;
        if (n <= 0 || n > 64 || !std::isnormal(.25f / cell)) return {};
        const uint32_t volume = n * n * n;
        if (count > 2u * volume) return {};
        const float scale = .25f / cell;
        const auto extent = std::max({std::abs(origin[0]), std::abs(origin[1]), std::abs(origin[2])});
        const float pad = (float(extent) + n + 2.f) * 8.f * std::numeric_limits<float>::epsilon();
        std::vector<uint64_t> rows(n * n);
        uint32_t work = 0;
        for (uint32_t t = 0; t < count; ++t) {
            const auto &tri = triangles_[outliers_only ? table_[table_.size() - count + t] : t];
            int lower[3], upper[3];
            for (int axis = 0; axis < 3; ++axis) {
                // Four cells per brick, plus the same one-cell halo as
                // near_surface. Round outwards even at a grid boundary.
                const float start = tri.min_coord(axis) * scale - origin[axis] - pad;
                const float end = tri.max_coord(axis) * scale - origin[axis] + pad;
                lower[axis] = int(std::clamp(start - .25f, 0.f, float(n)));
                upper[axis] = int(std::clamp(end + 1.25f, 0.f, float(n)));
            }
            if (lower[0] >= upper[0] || lower[1] >= upper[1] || lower[2] >= upper[2]) continue;
            work += (upper[2] - lower[2]) * (upper[1] - lower[1]);
            if (work > 8u * volume) return {}; // many overlapping large boxes
            const uint64_t span = (UINT64_MAX << lower[0]) & (UINT64_MAX >> (64 - upper[0]));
            for (int z = lower[2]; z < upper[2]; ++z)
                for (int y = lower[1]; y < upper[1]; ++y)
                    rows[z * n + y] |= span;
        }
        return rows;
    }

    [[nodiscard]] bool contains_outlier(std::span<const uint32_t> removed) const {
        const auto first = table_.size() - grid_.giants;
        for (size_t i = first; i < table_.size(); ++i)
            if (std::binary_search(removed.begin(), removed.end(), triangles_[table_[i]].instance)) return true;
        return false;
    }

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
    template<bool conservative = false, typename F>
    bool for_each(const float *lo, const float *hi, F &&visit, bool outliers_only = false) const {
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
        if (outliers_only || !grid_.references) return false;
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
                    // Reserving an extra page is safe: the compute kernel
                    // evaluates the exact band. Do not walk a dense bin on
                    // the CPU for every sub-cell overlapping its bounds.
                    if constexpr (conservative)
                        if (table_[cell + 1] - table_[cell] > 64u) return true;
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

    static bool near_surface(const ClipWorld &world, const ClipJob &job, float cell, bool outliers_only) {
        float lo[3], hi[3];
        for (int i = 0; i < 3; ++i) {
            const float start = float(job.brick[i]) * 4.f;
            lo[i] = (start - 1.f) * cell;
            hi[i] = (start + 5.f) * cell;
        }
        return world.for_each<true>(lo, hi, [](uint32_t, const ClipTriangle &) { return true; }, outliers_only);
    }

public:
    [[nodiscard]] uint32_t page_count() const noexcept { return count_; }
    [[nodiscard]] Coord origin() const noexcept { return origin_; }

    // Detaching geometry can only shrink occupancy. The existing page map
    // is conservative and can be reused, including previously empty bricks.
    // A seed may lie 1.5 cells from a face and influence eight more cells.
    // If retaining conservative unsigned distances, just refresh the band.
    [[nodiscard]] std::vector<ClipJob> refresh(uint32_t cells, float cell_size,
                                              const std::array<float, 3> &lo,
                                              const std::array<float, 3> &hi,
                                              std::vector<ClipSlab> &slabs, float margin = 10.f) const {
        slabs.clear();
        if (pages_.empty()) return {};
        const auto n = int32_t(cells / 4);
        if (n <= 0 || n > 64 || cells % 4 || pages_.size() != size_t(n * n * n) || !(cell_size > 0.f))
            throw std::invalid_argument("Invalid clipmap refresh");
        ClipSlab slab{};
        for (int k = 0; k < 3; ++k) {
            const auto first = float(origin_[k]), end = float(origin_[k] + n);
            const auto begin = std::floor((lo[k] / cell_size - margin) * .25f);
            const auto limit = std::ceil((hi[k] / cell_size + margin) * .25f);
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
                                             Coord origin, std::vector<ClipSlab> *slabs = nullptr,
                                             bool outliers_only = false) {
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
        const auto rows = retained ? std::vector<uint64_t>{} : world.occupied_rows(origin, n, cell_size, outliers_only);
        const auto occupied = [&](const ClipJob &job) {
            if (rows.empty()) return near_surface(world, job, cell_size, outliers_only);
            const auto row = (job.brick[2] - origin[2]) * n + (job.brick[1] - origin[1]);
            return (rows[row] & (uint64_t{1} << (job.brick[0] - origin[0]))) != 0;
        };
        // Recycle all evicted pages before assigning new ones. The temporary
        // slot stored in each job now becomes the GPU-visible surface page.
        for (auto &job : jobs) {
            auto &page = pages_[job.page];
            page = UINT32_MAX;
            if (occupied(job)) {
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
