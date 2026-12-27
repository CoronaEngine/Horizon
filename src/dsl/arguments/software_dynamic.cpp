#include "software_dynamic.h"
#include "software_clipmap.h"
#include "dsl/compiler/shader_files.h"
#include "generator/slang/clip_update.h"
#include "generator/slang/software_trace_config.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <mutex>

namespace ocarina::detail {
namespace {

// The private argument layout is shared with slang_dynamic_grid.slang.
struct SceneTable {
    uint64_t background, coarse;
    uint32_t count, slot_offset, slot_count, pad;
};
struct Instance {
    uint64_t grid;
    uint32_t instance, byte_offset;
    float rows[12];
};
static_assert(sizeof(SceneTable) == 32 && sizeof(Instance) == 64);

struct GridPush {
    uint64_t vertices, indices, grid;
    uint32_t vertex_count, triangle_count, vertex_stride, index_stride;
    uint32_t side, triangles, pass, first;
};
static_assert(sizeof(GridPush) == 56);

std::shared_ptr<Compute> grid_builder() {
    // Cache the code across devices, but release Vulkan objects with the last
    // live grid instead of keeping a pipeline alive past device shutdown.
    static const auto code = compile_grid_kernel(ShaderFiles::instance().runtime_directory() / "slang",
                                                "slang_build_grid.slang", ShaderFiles::instance().cache_directory());
    static std::mutex mutex;
    static std::weak_ptr<Compute> cached;
    std::lock_guard lock(mutex);
    auto result = cached.lock();
    if (!result) {
        result = std::make_shared<Compute>(Compute::RuntimeShader{code, "main", sizeof(GridPush)});
        cached = result;
    }
    return result;
}

}// namespace

DynamicGrid build_dynamic_grid(std::vector<HardwareExecutor::Command> &commands,
    const HardwareBuffer &vertices, const HardwareBuffer &indices, uint32_t vertex_count,
    uint32_t triangle_count, uint32_t vertex_stride, uint32_t position_offset, uint32_t triangle_stride) {
    const DynamicGridSource source{vertices, indices, vertex_count, triangle_count, vertex_stride,
                                   position_offset, triangle_stride};
    return build_dynamic_grids(commands, std::span{&source, 1}).front();
}

std::vector<DynamicGrid> build_dynamic_grids(std::vector<HardwareExecutor::Command> &commands,
                                             std::span<const DynamicGridSource> sources) {
    std::vector<DynamicGrid> results(sources.size());
    if (sources.empty()) return results;
    auto validate = [](const HardwareBuffer &buffer, uint32_t count, uint32_t stride, uint32_t start) {
        if (!buffer || !count || stride < 12 || start > stride - 12 || (stride | start) % 4 ||
            uint64_t(stride) * (count - 1) + start + 12 >
                uint64_t(buffer.getElementCount()) * buffer.getElementSize())
            throw std::invalid_argument("Invalid dynamic triangle buffer layout");
        checked_dimension(size_t(stride) * count);
    };
    // Each dispatch row builds one immutable, object-space field. Bucket by
    // face count so an accessory does not dispatch the same work as a body.
    struct Allocation {
        uint32_t bytes{};
        HardwareBuffer storage;
    };
    struct Layout {
        uint32_t side, triangles, bytes, faces;
        Allocation *allocation{};
    };
    std::map<const void *, Allocation> owners;
    std::vector<Layout> layouts(sources.size());
    std::map<unsigned, std::vector<size_t>> buckets;
    for (size_t i = 0; i < sources.size(); ++i) {
        const auto &src = sources[i];
        if (!src.triangle_count) continue;
        uint32_t n = 0;
        const auto include = [&](const DynamicGridSource &part) {
            validate(part.vertices, part.vertex_count, part.vertex_stride, part.position_offset);
            validate(part.indices, part.triangle_count, part.triangle_stride, 0);
            if (part.triangle_count > 0x1000000u - n)
                throw std::length_error("Local SDF exceeds the surface index range");
            n += part.triangle_count;
        };
        include(src);
        for (const auto &part : src.parts) include(part);
        // The GPU fits an isotropic cuboid to the current pose. Reserve
        // less than the bounding cube, adjusting the voxel size on the GPU
        // for box-shaped poses without a readback or a second allocation.
        const uint32_t side = n <= 128 ? 24 : n <= 1024 ? 32 : n <= 4096 ? 48 : 80;
        const uint32_t volume = side * side * side;
        const uint32_t capacity = volume / (side >= 64 ? 4u : 2u);
        const uint32_t triangles = (16 + volume / 64 + capacity + 3) & ~3u;
        // Surface gradients (12 words) double as the build snapshot. An
        // extra word per face bounds the queue for parallel wide splats.
        const auto bytes = checked_dimension(((size_t(triangles) + size_t(n) * 13 + 3) & ~size_t(3)) * 4);
        auto &layout = layouts[i];
        layout = {side, triangles, bytes, n};
        if (src.owner) {
            // Every range is 16-byte aligned. Keep exceptional large parts
            // independent to bound storage retained by a paused accessory.
            auto &pack = owners[src.owner];
            if (uint64_t(pack.bytes) + bytes <= 16u * 1024u * 1024u) {
                layout.allocation = &pack;
                results[i].byte_offset = pack.bytes;
                pack.bytes += bytes;
            }
        }
        buckets[std::bit_width((n - 1u) / 128u)].push_back(i);
    }
    if (buckets.empty()) return results;
    const auto builder = grid_builder();
    constexpr size_t batch_size = 256;
    for (const auto &[bucket, indices] : buckets) {
        for (size_t first = 0; first < indices.size(); first += batch_size) {
            const auto count = std::min(batch_size, indices.size() - first);
            std::vector<GridPush> jobs, snapshots;
            std::vector<Compute::Binding> bindings, inputs;
            jobs.reserve(count);
            snapshots.reserve(count);
            bindings.reserve(count);
            inputs.reserve(3 * count);
            const bool batch_clear = count >= 4;
            uint32_t width = 0, source_width = 0, splats = 0, header_words = 0;
            for (size_t j = first; j < first + count; ++j) {
                const auto i = indices[j];
                const auto &src = sources[i];
                const auto [side, triangles, bytes, n, pack] = layouts[i];
                auto &grid = results[i];
                grid.face_count = n;
                auto &storage = pack ? pack->storage : grid.data;
                if (!storage) storage = HardwareBuffer::deviceLocal(pack ? pack->bytes : bytes, 1,
                                                                     HardwareBuffer::Usage::StorageBuffer);
                if (pack) grid.data = storage;
                grid.builder = builder;
                const auto directory = 16u + side * side * side / 64u;
                if (!batch_clear) commands.emplace_back(grid.data.fill(0, grid.byte_offset, directory * 4u));
                const auto record = uint32_t(jobs.size() * sizeof(GridPush));
                bindings.push_back({grid.data.storeReadWriteDescriptor(), Target::Arguments,
                                    record + uint32_t(offsetof(GridPush, grid)), grid.byte_offset});
                jobs.push_back({0, 0, 0, src.vertex_count, n, src.vertex_stride / 4,
                                src.triangle_stride / 4, side, triangles});
                // Each part snapshots its own buffers to a disjoint range
                // and reduces into a single set of pose bounds.
                auto start = triangles;
                const auto snapshot = [&](const DynamicGridSource &part) {
                    const auto at = checked_dimension(snapshots.size() * sizeof(GridPush));
                    inputs.push_back({storage.storeReadWriteDescriptor(), Target::Arguments,
                                      at + uint32_t(offsetof(GridPush, grid)), grid.byte_offset});
                    inputs.push_back({part.vertices.storeReadDescriptor(), Target::Arguments,
                                      at + uint32_t(offsetof(GridPush, vertices)), part.position_offset});
                    inputs.push_back({part.indices.storeReadDescriptor(), Target::Arguments,
                                      at + uint32_t(offsetof(GridPush, indices))});
                    snapshots.push_back({0, 0, 0, part.vertex_count, part.triangle_count, part.vertex_stride / 4,
                                         part.triangle_stride / 4, side, start});
                    start += 12u * part.triangle_count;
                    source_width = std::max(source_width, (part.triangle_count + 127u) / 128u);
                };
                snapshot(src);
                for (const auto &part : src.parts) snapshot(part);
                width = std::max(width, (n + 127u) / 128u);
                splats = std::max(splats, std::min(n, 128u));
                header_words = std::max(header_words, directory);
            }
            GridPush push{};
            if (batch_clear) {
                // One header clear per bucket instead of hundreds of tiny
                // transfer commands interleaved with compute dispatches.
                push.pass = 6;
                const auto groups = std::min(32u, (header_words + 127u) / 128u);
                commands.emplace_back(builder->dispatch(ktm::uvec3(groups, uint32_t(count), 1u),
                    std::as_bytes(std::span{&push, 1}), std::span{bindings}.first(count), {},
                    std::as_bytes(std::span{jobs}), offsetof(GridPush, vertices)));
            }
            // Snapshot, reserve sparse pages, seed small and wide surfaces.
            for (auto pass : {0u, 3u, 1u, 2u}) {
                push.pass = pass;
                const auto groups = push.pass == 0 ? source_width : push.pass == 2 ? splats : width;
                const auto &resources = push.pass == 0 ? inputs : bindings;
                const auto &rows = push.pass == 0 ? snapshots : jobs;
                if (rows.size() > 65535u) throw std::length_error("Too many parts in local field batch");
                for (uint32_t base = 0; base < groups; base += 65535u) {
                    push.first = base * 128u;
                    const ktm::uvec3 dispatch(std::min(65535u, groups - base), uint32_t(rows.size()), 1u);
                    commands.emplace_back(builder->dispatch(dispatch, std::as_bytes(std::span{&push, 1}),
                        resources, {}, std::as_bytes(std::span{rows}), offsetof(GridPush, vertices)));
                }
            }
        }
    }
    return results;
}

struct GridBinding {
    MemoryBlock background;
    std::vector<Instance> records;
    std::vector<HardwareExecutor::Descriptor> buffers;
    HardwareBuffer coarse;
    std::vector<uint32_t> slots;
    std::shared_ptr<Compute> builder;
    std::vector<FieldRange> ranges;
    std::vector<uint32_t> range_offsets;

    void operator()(Parameters &params, Target target, uint32_t offset, Usage usage) const {
        if (!params.software_trace) throw std::invalid_argument("Hardware tracing requires a native TLAS");
        const auto bytes = checked_dimension(sizeof(SceneTable) + sizeof(Instance) * records.size());
        const auto parts = checked_dimension(bytes + sizeof(uint32_t) * slots.size());
        const auto table = params.allocate(1, checked_dimension(parts + sizeof(FieldRange) * ranges.size()));
        const SceneTable header{0, 0, checked_dimension(records.size()), bytes, checked_dimension(slots.size())};
        std::memcpy(params.arguments.data() + table, &header, sizeof(header));
        if (!slots.empty())
            std::memcpy(params.arguments.data() + table + bytes, slots.data(), sizeof(uint32_t) * slots.size());
        if (!ranges.empty())
            std::memcpy(params.arguments.data() + table + parts, ranges.data(), sizeof(FieldRange) * ranges.size());
        params.pointers.push_back({target, offset, table});
        if (coarse)
            params.bindings.push_back({coarse.storeReadDescriptor(), Target::Arguments,
                                       table + uint32_t(offsetof(SceneTable, coarse))});
        if (!records.empty()) {
            const uint32_t first = table + sizeof(SceneTable);
            std::memcpy(params.arguments.data() + first, records.data(), records.size() * sizeof(Instance));
            for (uint32_t i = 0; i < records.size(); ++i) {
                const auto at = first + i * uint32_t(sizeof(Instance));
                params.bindings.push_back({buffers[i], Target::Arguments, at, records[i].byte_offset});
                // Traversal sees the relative range-table offset in place
                // of the host's storage-buffer binding offset.
                const uint32_t ranges_at = range_offsets[i] == UINT32_MAX ? 0u :
                    parts + range_offsets[i] * uint32_t(sizeof(FieldRange));
                std::memcpy(params.arguments.data() + at + offsetof(Instance, byte_offset), &ranges_at, sizeof(uint32_t));
            }
        }
        if (background.resource)
            background.resource->bind(params, Target::Arguments, table, usage);
    }

    Accel publish() && {
        Accel result;
        result.block_ = resource_block(uint64_t{}, std::move(*this));
        return result;
    }
};

MemoryBlock grid_scene_block(MemoryBlock background) {
    // Load the overlay kernel with the static scene. Otherwise moving the
    // first rigid object can incur a full Slang compile on the render thread.
    // The weak pipeline cache must still expire when this scene is retired.
    GridBinding table{std::move(background)};
    table.builder = grid_builder();
    table.builder->prepare();
    return resource_block(uint64_t{}, std::move(table));
}

const MemoryBlock &grid_background(const Accel &scene) {
    const auto &block = scene.memory_block();
    const auto *grid = block.resource ? block.resource->bind.target<GridBinding>() : nullptr;
    return grid ? grid->background : block;
}

Accel detach_static_instances(const Accel &background, std::span<const uint32_t> removed,
                              std::vector<HardwareExecutor::Command> &commands) {
    if (removed.empty()) return background;
    return GridBinding{detach_clip_instances(grid_background(background), removed, commands)}.publish();
}

Accel combine_dynamic(const Accel &background, std::span<const DynamicInstance> instances,
                      std::vector<HardwareExecutor::Command> &commands) {
    return combine_dynamic(background, instances, commands, {});
}

Accel combine_dynamic(const Accel &background, std::span<const DynamicInstance> instances,
                      std::vector<HardwareExecutor::Command> &commands, std::span<const uint32_t> background_slots) {
    if (instances.empty() && background_slots.empty()) return background;
    if (!software_clipmap_enabled()) throw std::invalid_argument("Dynamic grids require the clipmap backend");
    GridBinding table{grid_background(background)};
    table.slots.assign(background_slots.begin(), background_slots.end());
    table.records.reserve(instances.size());
    table.buffers.reserve(instances.size());
    std::vector<Instance> forward;
    if (instances.size() > 8) forward.reserve(instances.size());
    for (const auto &item : instances) {
        if (!item.grid.data || item.instance == UINT32_MAX)
            throw std::invalid_argument("Invalid dynamic grid instance");
        const auto inv = inverse(item.transform);
        Instance record{0, item.instance, item.grid.byte_offset};
        bool valid = true;
        for (unsigned r = 0; r < 3; ++r)
            for (unsigned c = 0; c < 4; ++c) {
                record.rows[4*r + c] = inv[c][r];
                valid &= std::isfinite(record.rows[4*r + c]);
            }
        if (!valid) continue;
        if (!item.ranges.empty()) {
            uint32_t end = 0;
            for (const auto &part : item.ranges) {
                if (part.instance == UINT32_MAX || part.end <= end)
                    throw std::invalid_argument("Invalid local SDF submesh range");
                end = part.end;
            }
            if (end != item.grid.face_count)
                throw std::invalid_argument("Incomplete local SDF submesh table");
        }
        table.range_offsets.push_back(item.ranges.empty() ? UINT32_MAX : checked_dimension(table.ranges.size()));
        table.ranges.insert(table.ranges.end(), item.ranges.begin(), item.ranges.end());
        table.records.emplace_back(record);
        table.buffers.emplace_back(item.grid.data.storeReadDescriptor());
        if (instances.size() > 8) {
            for (unsigned r = 0; r < 3; ++r)
                for (unsigned c = 0; c < 4; ++c) record.rows[4*r + c] = item.transform[c][r];
            forward.push_back(record);
        }
    }
    if (forward.size() > 8) {
        // One 32-bit instance mask per slab endpoint. Only the dynamic
        // instances participate, independently of the static world size.
        GridPush push{};
        push.pass = 5;
        push.triangle_count = checked_dimension(forward.size());
        const uint32_t groups = (push.triangle_count + 31u) / 32u;
        table.coarse = HardwareBuffer::deviceLocal(groups, 208u * 4u, HardwareBuffer::Usage::StorageBuffer);
        std::vector<Compute::Binding> bindings{{table.coarse.storeWriteDescriptor(), Target::Push,
                                               offsetof(GridPush, grid)}};
        for (uint32_t i = 0; i < forward.size(); ++i)
            bindings.push_back({table.buffers[i], Target::Arguments, checked_dimension(i * sizeof(Instance)),
                                forward[i].byte_offset});
        const auto builder = grid_builder();
        for (uint32_t base = 0; base < groups; base += 65535u) {
            push.first = base * 32u;
            commands.emplace_back(builder->dispatch(ktm::uvec3(std::min(groups - base, 65535u), 1u, 1u),
                std::as_bytes(std::span{&push, 1}), bindings, {}, std::as_bytes(std::span{forward}),
                offsetof(GridPush, vertices)));
        }
    }
    return std::move(table).publish();
}

}// namespace ocarina::detail
