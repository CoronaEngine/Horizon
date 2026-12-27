#include "software_clipmap.h"
#include "software_dynamic.h"
#include "software_clip_world.h"
#include "dsl/compiler/shader_files.h"
#include "generator/slang/clip_update.h"
#include "generator/slang/software_trace_config.h"
#include <future>
#include <list>
#include <mutex>

namespace ocarina::detail {
namespace {

constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;
// A narrow-band voxel holds a surface token, signed distance and encoded
// gradient. The seed used by propagation is recovered from the same record.
// Up to 18 ambiguous cells per 4^3 brick, each with eight half-width
// children. Store them in the parent allocation for page relocation and
// copy-on-write. The seed kernel receives this capacity in ClipPush.
constexpr uint32_t supplemental_records = 18u * 8u;
constexpr uint32_t page_stride = (64 + supplemental_records) * 4 * sizeof(uint32_t);
constexpr uint32_t level_count = 3, backdrop_field = 1, sparse_field = 2;
// Four float4s per affine distance record, baked by slang_clip_update.
constexpr uint32_t patch_stride = 64;

// Keep the sampled field and the logical-to-physical mapping together.
// The encoder snapshots this table for each dispatch, just like the TLAS.
struct LevelHeader {
    float lower[3], cell;
    uint32_t cells, texture, exterior, fixed;
    uint32_t ring[3], detail_mask;
    uint64_t pages, surfaces;
};
static_assert(sizeof(LevelHeader) == 64 && offsetof(LevelHeader, texture) == 20 &&
              offsetof(LevelHeader, pages) == 48);

struct Level {
    LevelHeader header{};
    ClipResidency resident;
    // A fork can use the original conservative empty-space bounds even
    // when some of its signed samples have been removed.
    std::shared_ptr<HardwareImage> field;
    std::shared_ptr<HardwareBuffer> pages, surfaces;
    uint32_t capacity{};

    void allocate_directory(std::vector<HardwareExecutor::Command> &commands, bool retain) {
        const auto side = header.cells / 4u;
        auto buffer = HardwareBuffer::deviceLocal(5u * side * side * side, sizeof(uint32_t), storage);
        if (retain && pages) commands.emplace_back(pages->copyTo(buffer));
        pages = std::make_shared<HardwareBuffer>(std::move(buffer));
    }

    void allocate_surfaces(std::vector<HardwareExecutor::Command> &commands, bool retain) {
        auto buffer = HardwareBuffer::deviceLocal(capacity, page_stride, storage);
        if (retain && surfaces) commands.emplace_back(surfaces->copyTo(buffer));
        surfaces = std::make_shared<HardwareBuffer>(std::move(buffer));
    }
};

Compute::RuntimeShader update_shader(bool propagate) {
    const auto directory = ShaderFiles::instance().runtime_directory() / "slang";
    const auto cache = ShaderFiles::instance().cache_directory();
    static const auto seed = compile_grid_kernel(directory, "slang_clip_update.slang", cache);
    static const auto edt = compile_grid_kernel(directory, "slang_clip_propagate.slang", cache);
    return {propagate ? edt : seed, "main", sizeof(ClipPush)};
}

struct Clipmap {
    std::mutex mutex;
    const uint32_t cells = software_sdf_resolution();
    std::shared_ptr<const ClipWorld> grid;
    uint32_t triangles_offset;
    HardwareBuffer source, world;
    // Shared by all views of the same static scene and populated on demand.
    Level backdrop;
    HardwareBuffer patches, excluded;
    std::vector<uint32_t> disabled;
    std::shared_ptr<Compute> seed = std::make_shared<Compute>(update_shader(false));
    std::shared_ptr<Compute> propagate = std::make_shared<Compute>(update_shader(true));
    struct Window {
        uintptr_t view;
        std::array<Level, level_count> levels{};
    };
    // A scene can outlive a pipeline. Bound the number of retained windows,
    // while keeping the immutable world buffers and kernels shared.
    std::list<Window> windows;

    [[nodiscard]] ClipBackdrop fit_scene() const {
        // A compact scene fits fully in the finest volume. Pin the volume
        // in world space and share it across cameras instead of scrolling
        // three mostly empty levels. Leave two guard cells after snapping.
        double scale = 1.e-7;
        for (int k = 0; k < 3; ++k) {
            const double lo = grid->minimum()[k], hi = grid->maximum()[k];
            scale = std::max({scale, (hi - lo) / (cells - 8u),
                              std::max(std::abs(lo), std::abs(hi)) / (1 << 21)});
        }
        ClipBackdrop fit{};
        if (scale * cells > 16.) return fit;
        fit.cell = float(scale);
        for (int k = 0; k < 3; ++k) {
            const double center = (double(grid->minimum()[k]) + grid->maximum()[k]) * .5;
            fit.origin[k] = int32_t(std::round(center / (4. * fit.cell))) - int32_t(cells / 8u);
        }
        return fit;
    }

    Window &select_window(uintptr_t view) {
        for (auto it = windows.begin(); it != windows.end(); ++it) {
            if (it->view != view) continue;
            windows.splice(windows.begin(), windows, it);
            return windows.front();
        }
        constexpr size_t max_windows = 4;
        if (windows.size() == max_windows) windows.pop_back();
        auto &window = windows.emplace_front();
        window.view = view;
        return window;
    }

    Clipmap(const SoftwareSceneData &layout, const HardwareBuffer &scene)
        : grid(std::make_shared<ClipWorld>(layout.bytes, layout.index_offset)), triangles_offset(layout.index_offset) {
        // A caller can enqueue a device-local scene upload and its first trace
        // in the same batch. Lazy initialization during encode happens before
        // that batch runs, so stage from the immutable CPU layout in this case.
        source = scene.getMappedData() ? scene :
                 HardwareBuffer::upload(checked_dimension(layout.bytes.size()), layout.bytes.data());
        seed->prepare();
        propagate->prepare();
    }

    void bake_patches(std::vector<HardwareExecutor::Command> &commands) {
        const auto count = grid->grid().triangles;
        patches = HardwareBuffer::deviceLocal(count, patch_stride, storage);
        const Compute::Binding bindings[] = {
            {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, triangles), triangles_offset},
            {patches.storeWriteDescriptor(), Target::Push, offsetof(ClipPush, surfaces)}};
        ClipPush push{};
        push.axis = 3;
        push.cells = count;
        for (uint32_t offset = 0; offset < count; offset += 64u * 65535u) {
            push.first = offset;
            const auto groups = std::min(65535u, (count - offset + 63u) / 64u);
            commands.emplace_back(seed->dispatch(ktm::uvec3(groups, 1u, 1u),
                                                  std::as_bytes(std::span{&push, 1}), bindings));
        }
    }

    uint32_t split_seeds(std::span<const ClipJob> jobs, float cell, std::vector<uint32_t> &pages) const {
        // A heavily tessellated object can contribute hundreds of thousands
        // of references to one brick. Distribute that scan over independent
        // groups. Never change the distance encoding or winner order.
        constexpr uint32_t batch_limit = 8192u, threshold = 4096u, chunk = 512u;
        uint32_t partitions = 0;
        const auto &bins = grid->grid();
        if (bins.references <= threshold || bins.triangles >= (1u << 20)) return 0;
        for (size_t i = 0; i < jobs.size() && partitions < batch_limit; ++i) {
            const auto &job = jobs[i];
            if (job.page == UINT32_MAX) continue;
            const auto count = grid->seed_references(job, cell);
            if (count <= threshold) continue;
            const auto groups = std::min({512u, batch_limit - partitions, 1u + (count - 1u) / chunk});
            if (groups < 2) continue;
            // 48^3 pages fit in 17 bits. The extra index is local
            // to this job buffer and never enters the scene directory.
            pages[i] |= (partitions + 1u) << 17u;
            for (uint32_t j = 0; j < groups; ++j) {
                for (int axis = 0; axis < 3; ++axis) pages.push_back(uint32_t(job.brick[axis]));
                pages.push_back((groups << 16u) | j);
            }
            partitions += groups;
        }
        return partitions;
    }

    struct SeedTasks {
        std::vector<uint32_t> words;
        uint32_t count{}, partitions{};
    };

    SeedTasks pack_tasks(std::span<const ClipJob> jobs, float cell, bool split) const {
        if (jobs.empty()) return {};
        SeedTasks tasks;
        tasks.count = checked_dimension(jobs.size());
        // Append the exclusion bits to keep the push constants within
        // 128 bytes. Any extra partition records follow the bit mask.
        auto &words = tasks.words;
        words.reserve(jobs.size() + disabled.size());
        for (const auto &job : jobs) words.push_back(job.page);
        words.insert(words.end(), disabled.begin(), disabled.end());
        if (split) tasks.partitions = split_seeds(jobs, cell, words);
        return tasks;
    }

    void enqueue(const Level &level, const SeedTasks &batch, const std::vector<ClipSlab> &slabs,
                 HardwareBuffer &scratch, std::vector<HardwareExecutor::Command> &commands,
                 const std::array<int32_t, 3> *previous, bool invalidate = false) {
        const auto cell = level.header.cell;
        const auto &pages = batch.words;
        const auto partitions = batch.partitions;
        HardwareBuffer tasks;
        commands.emplace_back(tasks.createDeviceLocal(storage, pages.data(), checked_dimension(pages.size()), sizeof(uint32_t)));
        ClipPush push{};
        push.cells = cells;
        push.cell_size = cell;
        push.removed_first = batch.count;
        push.removed_count = uint32_t(disabled.size());
        push.invalidate = uint32_t(invalidate) | (&level == &backdrop ? 2u : 0u) |
                          (level.header.detail_mask ? 4u : 0u) | (supplemental_records << 3u);
        if (partitions) {
            // Reuse the slab scratch. Partial scores follow its largest
            // distance volume and expire before the next level is seeded.
            uint32_t volume = 0;
            for (const auto &slab : slabs) {
                const auto &n = slab.size;
                volume = std::max(volume, (4 * n[0] + 16) * (4 * n[1] + 16) * (4 * n[2] + 16));
            }
            const auto size = volume + 256u * partitions;
            if (!scratch || scratch.getElementCount() < size)
                scratch = HardwareBuffer::deviceLocal(size, sizeof(uint32_t), storage);
            // Only propagation needs a texture index. The seed passes
            // use the same word for the scratch offset, in uints.
            push.texture = volume;
            auto scan = push;
            scan.axis = 7;
            const Compute::Binding bindings[] = {
                {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, grid)},
                {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, triangles), triangles_offset},
                {tasks.storeReadDescriptor(), Target::Push, offsetof(ClipPush, jobs)},
                {scratch.storeWriteDescriptor(), Target::Push, offsetof(ClipPush, scratch)}};
            commands.emplace_back(seed->dispatch(ktm::uvec3(partitions, 1u, 1u),
                                                 std::as_bytes(std::span{&scan, 1}), bindings));
        }
        if (previous) {
            // Only slots in the old/new intersection still have valid seeds.
            // Never reuse another incoming slab's unwritten or recycled page.
            const auto origin = level.resident.origin();
            for (int k = 0; k < 3; ++k) {
                push.retained_lo[k] = std::max((*previous)[k], origin[k]);
                push.retained_hi[k] = std::min((*previous)[k], origin[k]) + int32_t(cells / 4);
            }
        }
        if (invalidate) {
            // Removing a surface can only increase unsigned distances.
            // Keep the old lower bounds. Only re-seed the affected bricks.
            const Compute::Binding seeds[] = {
                {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, grid)},
                {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, triangles), triangles_offset},
                {tasks.storeReadDescriptor(), Target::Push, offsetof(ClipPush, jobs)},
                {level.pages->storeReadWriteDescriptor(), Target::Push, offsetof(ClipPush, pages)},
                {level.surfaces->storeReadWriteDescriptor(), Target::Push, offsetof(ClipPush, surfaces)}};
            for (const auto &slab : slabs) {
                push.first = slab.first;
                for (int k = 0; k < 3; ++k) {
                    push.lower[k] = slab.lower[k];
                    push.bricks[k] = slab.size[k];
                }
                commands.emplace_back(seed->dispatch(ktm::uvec3(slab.size[0], slab.size[1], slab.size[2]),
                                                       std::as_bytes(std::span{&push, 1}), seeds));
            }
            return;
        }
        // Each disjoint incoming slab needs eight seed samples of
        // context on both sides, even outside the active window.
        // Scratch lives only until this batch retires and can be
        // reused across levels. Retained texels are never rewritten.
        for (const auto &slab : slabs) {
            push.axis = 0;
            push.first = slab.first;
            std::array<uint32_t, 3> extent{};
            for (int axis = 0; axis < 3; ++axis) {
                push.lower[axis] = slab.lower[axis];
                push.bricks[axis] = slab.size[axis];
                extent[axis] = 4 * slab.size[axis] + 16;
            }
            const auto size = extent[0] * extent[1] * extent[2];
            if (!scratch || scratch.getElementCount() < size)
                scratch = HardwareBuffer::deviceLocal(size, sizeof(uint32_t), storage);
            const Compute::Binding seeds[] = {
                {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, grid)},
                {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, triangles), triangles_offset},
                {tasks.storeReadDescriptor(), Target::Push, offsetof(ClipPush, jobs)},
                {level.pages->storeReadWriteDescriptor(), Target::Push, offsetof(ClipPush, pages)},
                {level.surfaces->storeReadWriteDescriptor(), Target::Push, offsetof(ClipPush, surfaces)},
                {scratch.storeReadWriteDescriptor(), Target::Push, offsetof(ClipPush, scratch)}};
            const auto data = std::as_bytes(std::span{&push, 1});
            commands.emplace_back(seed->dispatch(ktm::uvec3(extent[0] / 4, extent[1] / 4, extent[2] / 4),
                                                data, seeds));
            const Compute::Binding lines[] = {
                {scratch.storeReadWriteDescriptor(), Target::Push, offsetof(ClipPush, scratch)},
                {level.field->storeWriteDescriptor(), Target::Push, offsetof(ClipPush, texture), 0, true}};
            for (uint32_t axis = 0; axis < 3; ++axis) {
                push.axis = axis;
                // X then Y then Z. Shrink each completed dimension
                // by the halo that is no longer needed.
                const auto width = axis == 0 ? extent[1] : extent[0] - 16;
                const auto height = axis == 2 ? extent[1] - 16 : extent[2];
                commands.emplace_back(propagate->dispatch(ktm::uvec3(width, height, 1u), data, lines));
            }
        }
        const Compute::Binding directory[] = {
            {level.pages->storeReadWriteDescriptor(), Target::Push, offsetof(ClipPush, pages)}};
        for (uint32_t axis = 4u; axis < 7u; ++axis) {
            push.axis = axis;
            commands.emplace_back(seed->dispatch(ktm::uvec3(cells / 4u, cells / 4u, 1u),
                                                 std::as_bytes(std::span{&push, 1}), directory));
        }
    }

    // Fork a static snapshot when an object starts moving. Readers of the
    // old scene retain the original fields. A compact mask replaces copies
    // of the triangle grid and the affine surface table.
    Clipmap(const Clipmap &old, std::span<const uint32_t> removed,
            std::vector<HardwareExecutor::Command> &commands)
        : cells(old.cells), grid(old.grid), triangles_offset(old.triangles_offset),
          source(old.source), world(old.world), backdrop(old.backdrop), patches(old.patches),
          excluded(old.excluded), disabled(old.disabled), seed(old.seed), propagate(old.propagate),
          windows(old.windows) {
        std::array<float, 3> lo = grid->maximum(), hi = grid->minimum();
        bool changed = false;
        for (const auto &range : grid->ranges()) {
            if (!std::binary_search(removed.begin(), removed.end(), range.instance)) continue;
            if (disabled.empty()) disabled.resize((grid->grid().triangles + 31u) / 32u);
            for (uint32_t i = range.first; i < range.first + range.count; ++i)
                disabled[i >> 5u] |= 1u << (i & 31u);
            for (int k = 0; k < 3; ++k) {
                lo[k] = std::min(lo[k], range.lo[k]);
                hi[k] = std::max(hi[k], range.hi[k]);
            }
            changed = true;
        }
        if (changed) {
            excluded = {};
            commands.emplace_back(excluded.createDeviceLocal(storage, disabled.data(),
                                                              checked_dimension(disabled.size()), sizeof(uint32_t)));
        }
        HardwareBuffer scratch;
        // Multiple cameras can share the same physical pool. Refresh it
        // once, leaving the old scene and all its camera bindings intact.
        std::vector<std::pair<const HardwareBuffer *, Level *>> refreshed;
        auto fork = [&](Level &level) {
            if (!level.field || !changed) return;
            std::vector<ClipSlab> slabs;
            const auto jobs = level.resident.refresh(cells, level.header.cell, lo, hi, slabs, 2.f);
            if (jobs.empty()) return;
            for (auto [previous, copy] : refreshed) {
                if (previous != level.pages.get()) continue;
                level.pages = copy->pages;
                level.surfaces = copy->surfaces;
                return;
            }
            refreshed.emplace_back(level.pages.get(), &level);
            level.allocate_surfaces(commands, true);
            level.allocate_directory(commands, true);
            enqueue(level, pack_tasks(jobs, level.header.cell, false), slabs, scratch, commands, nullptr, true);
        };
        for (auto &window : windows)
            for (auto &level : window.levels) fork(level);
        if (grid->contains_outlier(removed)) fork(backdrop);
    }

    ClipUpdate move(float3 eye, uintptr_t view = 0) {
        ClipUpdate result;
        auto &commands = result.commands;
        HardwareBuffer scratch;
        const uint32_t n = cells / 4;
        const uint32_t volume = cells * cells * cells;
        // Beyond this range float32 cannot preserve a half-cell offset.
        // Retain the last valid window (or use the origin on first bind).
        // The scene-wide field still covers geometry outside that window.
        const float limit = float((1 << 21) - n);
        for (int axis = 0; axis < 3; ++axis) {
            const float center = std::floor(eye[axis] * float(cells) / 64.f + .5f);
            if (!std::isfinite(center) || std::abs(center) >= limit) return {};
        }
        if (!world) {
            // The public upload can be host-visible. Keep the spatial index
            // local to the GPU for the many reads in the distance kernel.
            world = HardwareBuffer::deviceLocal(checked_dimension(source.getElementCount()),
                                                checked_dimension(source.getElementSize()), storage);
            commands.emplace_back(source.copyTo(world));
            source = {};
        }
        if (!patches) bake_patches(commands);
        result.surface_bytes += uint64_t(grid->grid().triangles) * patch_stride + disabled.size() * sizeof(uint32_t);
        const auto pinned = fit_scene();
        auto &levels = select_window(pinned.cell > 0.f ? 0u : view).levels;
        struct Pending {
            ClipBackdrop target;
            std::array<int32_t, 3> previous;
            std::vector<ClipSlab> slabs;
            std::future<SeedTasks> tasks;
        };
        std::array<Pending, level_count + 1> pending;
        auto schedule = [this](Level &level, Pending &plan) {
            const bool outliers = &level == &backdrop;
            const auto cell = plan.target.cell;
            const auto jobs = level.resident.move(*grid, cells, cell, plan.target.origin, &plan.slabs, outliers);
            return pack_tasks(jobs, cell, !outliers);
        };
        auto prepare = [&](uint32_t i, ClipBackdrop target, bool overlap) {
            const auto origin = target.origin;
            auto &level = i == level_count ? backdrop : levels[i];
            // Quantized origins often coincide for stereo views, distant
            // levels and the scene-anchored detail volume. Reuse the GPU
            // pages until either camera scrolls. Residency is per view.
            if (i < level_count && (!level.field || origin != level.resident.origin())) {
                for (const auto &window : windows) {
                    const auto &other = window.levels[i];
                    if (other.field && other.resident.origin() == origin) {
                        level = other;
                        break;
                    }
                }
            }
            auto &plan = pending[i];
            plan.target = target;
            plan.previous = level.resident.origin();
            // Only large, disjoint windows merit a worker. Each level owns
            // its residency and slab list. The shared world is immutable.
            bool full = !level.field;
            for (int k = 0; k < 3; ++k)
                full |= std::abs(int64_t(origin[k]) - plan.previous[k]) >= n;
            if (overlap && full && n >= 24u) {
                plan.tasks = std::async(std::launch::async | std::launch::deferred,
                                        [schedule, &plan, &level] { return schedule(level, plan); });
            }
        };
        auto update = [&](uint32_t i) {
            auto &level = i == level_count ? backdrop : levels[i];
            auto &plan = pending[i];
            const auto &[origin, cell] = plan.target;
            const auto &previous = plan.previous;
            const auto &slabs = plan.slabs;
            const bool initialized = bool(level.field);
            // All GPU allocations and dispatches remain on the caller.
            const auto batch = plan.tasks.valid() ? plan.tasks.get() : schedule(level, plan);
            if (batch.count) {
                auto &header = level.header;
                header.cells = cells;
                // Store three extra bits per octahedral component when
                // the chart index leaves them available. The full-size
                // format still addresses the entire original table.
                header.detail_mask = grid->grid().triangles <= 0x1fffffu ? 7u : 0u;
                header.cell = cell;
                for (int axis = 0; axis < 3; ++axis) {
                    header.lower[axis] = float(origin[axis] * 4) * cell;
                    header.ring[axis] = 4u * uint32_t((origin[axis] % int(n) + int(n)) % int(n));
                }
                const bool retain = batch.count != volume / 64u;
                if (!level.field || level.field.use_count() > 1) {
                    auto old = std::move(level.field);
                    level.field = std::make_shared<HardwareImage>(HardwareImage::CreateInfo{
                        .width = cells, .height = cells, .format = HardwareImage::Format::R8_UNORM,
                        .usage = HardwareImage::Usage::SampledStorageImage, .linearFiltering = true, .depth = cells});
                    if (old && retain) commands.emplace_back(old->copyTo(*level.field));
                }
                if (!level.pages || level.pages.use_count() > 1)
                    level.allocate_directory(commands, retain);
                const uint32_t needed = std::max(1u, level.resident.page_count());
                const bool grow = level.capacity < needed;
                if (grow) {
                    // Leave room for changes in occupancy. Page numbers of
                    // retained bricks must survive a pool growth unchanged.
                    level.capacity = std::min(volume / 64, needed + needed / 4 + 8u);
                }
                if (grow || level.surfaces.use_count() > 1)
                    level.allocate_surfaces(commands, retain);
                enqueue(level, batch, slabs, scratch, commands, initialized ? &previous : nullptr);
            }
            result.field_bytes += volume;
            result.page_bytes += 5u * (volume / 64u) * sizeof(uint32_t);
            result.surface_bytes += level.capacity * page_stride;
            return batch.count;
        };
        if (pinned.cell > 0.f) {
            const auto detail = grid->detail_field(cells, pinned.cell * (cells - 8u), true);
            const uint32_t base = detail.cell > 0.f ? 1u : 0u;
            levels.front().header.fixed = base + 1u;
            if (base) prepare(0u, detail, true);
            prepare(base, pinned, false);
            result.bricks[base] = update(base);
            if (base) result.bricks[0] = update(0u);
            return result;
        }
        const auto detail = grid->detail_field(cells, 16.f);
        for (uint32_t i = 0; i < level_count; ++i) {
            if (!i && detail.cell > 0.f) {
                prepare(0u, detail, true);
                continue;
            }
            const float width = (detail.cell > 0.f && i == 1u) ? 16.f : float(16u << i);
            const float cell = width / float(cells);
            std::array<int32_t, 3> origin;
            for (int axis = 0; axis < 3; ++axis) {
                float focus = grid->focus(axis, eye[axis], cell * cells, 4.f * cell);
                if (std::abs(focus) >= 4.f * cell * limit) focus = eye[axis];
                const float center = std::floor(focus / (4.f * cell) + .5f);
                origin[axis] = int32_t(center) - int32_t(n / 2);
            }
            prepare(i, {origin, cell}, i + 1u < level_count);
        }
        for (auto i = level_count; i > 0; --i) result.bricks[i - 1] = update(i - 1);
        auto &outer = levels.back().header;
        outer.exterior = 0;
        const auto &bins = grid->grid();
        for (int k = 0; k < 3; ++k) {
            const auto lo = outer.lower[k] + 2.f * outer.cell;
            const auto hi = outer.lower[k] + float(cells - 2) * outer.cell;
            if (grid->minimum()[k] < lo || grid->maximum()[k] > hi)
                outer.exterior = backdrop_field;
        }
        if (outer.exterior) {
            // If the entire ordinary grid is already inside the coarse
            // level, only outlying sheets can need exterior samples.
            bool covered = true;
            for (int k = 0; k < 3; ++k) {
                const auto lo = outer.lower[k] + 2.f * outer.cell;
                const auto hi = outer.lower[k] + float(cells - 2) * outer.cell;
                covered &= bins.lo[k] >= lo && bins.hi[k] <= hi;
            }
            if (covered && bins.giants != 0) {
                const auto fit = grid->backdrop(cells);
                prepare(level_count, fit, false);
                update(level_count);
            } else {
                outer.exterior = sparse_field;
            }
        }
        return result;
    }
};

// Standalone Accel users have no camera parameter. Initialize a stationary
// field on first use. A view can supply its eye before that first dispatch,
// avoiding a second full update and preserving the public argument ABI.
struct ClipBinding {
    std::shared_ptr<Clipmap> state;

    void operator()(Parameters &params, Target target, uint32_t offset, Usage) const {
        if (!params.software_trace) throw std::invalid_argument("Hardware tracing requires a native TLAS");
        std::lock_guard lock(state->mutex);
        if (state->windows.empty()) {
            auto initial = state->move(make_float3(0.f));
            HardwareExecutor gpu;
            for (auto &command : initial.commands) gpu << std::move(command);
            gpu.commit().wait();
        }
        // Four fixed level slots followed by the common surface table,
        // sparse exterior data and conservative scene bounds.
        constexpr uint32_t levels_size = (level_count + 1u) * sizeof(LevelHeader);
        const auto &levels = state->windows.front().levels;
        const auto mode = levels.back().header.exterior;
        const auto address = params.allocate(1, levels_size + 64u);
        params.pointers.push_back({target, offset, address});
        const auto common = address + levels_size;
        std::memset(params.arguments.data() + common, 0, 64u);
        params.bindings.push_back({state->patches.storeReadDescriptor(), Target::Arguments, common});
        if (mode == sparse_field) {
            params.bindings.push_back({state->world.storeReadDescriptor(), Target::Arguments, common + 8u});
            if (state->excluded)
                params.bindings.push_back({state->excluded.storeReadDescriptor(), Target::Arguments, common + 16u});
        }
        std::memcpy(params.arguments.data() + common + 32u, state->grid->minimum().data(), 3u * sizeof(float));
        std::memcpy(params.arguments.data() + common + 48u, state->grid->maximum().data(), 3u * sizeof(float));
        const uint32_t count = levels.front().header.fixed ? levels.front().header.fixed : level_count + uint32_t(mode == backdrop_field);
        for (uint32_t i = 0; i < count; ++i) {
            const auto &level = i == level_count ? state->backdrop : levels[i];
            const uint32_t base = address + i * uint32_t(sizeof(LevelHeader));
            std::memcpy(params.arguments.data() + base, &level.header, sizeof(LevelHeader));
            params.bindings.push_back({level.field->storeSampledDescriptor(), Target::Arguments,
                                      base + uint32_t(offsetof(LevelHeader, texture)), 0, true});
            params.bindings.push_back({level.pages->storeReadDescriptor(), Target::Arguments,
                                      base + uint32_t(offsetof(LevelHeader, pages))});
            params.bindings.push_back({level.surfaces->storeReadDescriptor(), Target::Arguments,
                                      base + uint32_t(offsetof(LevelHeader, surfaces))});
        }
    }
};

}// namespace

MemoryBlock clipmap_block(const SoftwareSceneData &layout, const HardwareBuffer &scene) {
    return resource_block(uint64_t{}, ClipBinding{std::make_shared<Clipmap>(layout, scene)});
}

MemoryBlock detach_clip_instances(const MemoryBlock &block, std::span<const uint32_t> removed,
                                  std::vector<HardwareExecutor::Command> &commands) {
    const auto *binding = block.resource ? block.resource->bind.target<ClipBinding>() : nullptr;
    if (!binding || removed.empty()) return block;
    if (!std::is_sorted(removed.begin(), removed.end()))
        throw std::invalid_argument("Expected sorted clipmap instance indices");
    std::lock_guard lock(binding->state->mutex);
    auto next = std::make_shared<Clipmap>(*binding->state, removed, commands);
    return resource_block(uint64_t{}, ClipBinding{std::move(next)});
}

ClipUpdate update_clipmap(const Accel &accel, float3 eye) {
    return update_clipmap_view(accel, eye, 0);
}

ClipUpdate update_clipmap_view(const Accel &accel, float3 eye, uintptr_t view) {
    const auto *slot = grid_background(accel).resource;
    const auto *binding = slot ? slot->bind.target<ClipBinding>() : nullptr;
    if (!binding) return {};
    std::lock_guard lock(binding->state->mutex);
    return binding->state->move(eye, view);
}

}// namespace ocarina::detail
