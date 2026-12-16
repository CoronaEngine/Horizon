#include "tests/backend_test.h"
#include "dsl/dsl.h"
#include "dsl/compiler/compute.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string_view>

using namespace ocarina;

namespace {
constexpr uint sentinel = 0xcdcdcdcdu;
constexpr uint record_count = 5u;

void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "compute dispatch parity: " << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

bool valid_dim(uint3 dim) { return dim.x && dim.y && dim.z; }
uint volume(uint3 dim) { return dim.x * dim.y * dim.z; }
uint3 ceil_grid(uint3 dim, uint3 block) {
    return make_uint3(dim.x / block.x + uint(dim.x % block.x != 0u),
                     dim.y / block.y + uint(dim.y % block.y != 0u),
                     dim.z / block.z + uint(dim.z % block.z != 0u));
}
void expect_sentinel(uint4 value) {
    for (uint channel = 0u; channel < 4u; ++channel)
        require(value[channel] == sentinel, "unlaunched coordinate or buffer guard was overwritten");
}

void test_reconfigured_kernel() {
    Kernel kernel = [](BufferVar<uint> out) { out.write(dispatch_id(), dispatch_id()); };
    const auto caps = ComputePipeline<>::capabilities();
    kernel.function()->configure(make_uint3(2u, 1u, 1u), make_uint3(64u, 1u, 1u));
    const auto first = compile_kernel(kernel, caps, "two-groups");
    kernel.function()->configure(make_uint3(1u), make_uint3(128u, 1u, 1u));
    const auto second = compile_kernel(kernel, caps, "one-group");
    const HardwareBuffer output(128u, sizeof(uint), HardwareBuffer::Usage::StorageBuffer);
    const auto a = first.encode(128u, output);
    const auto b = second.encode(128u, output);
    require(a.parts.size() == 1u && a.parts[0].groups[0] == 2u &&
            b.parts.size() == 1u && b.parts[0].groups[0] == 1u,
            "a compiled program lost its original grid after reconfiguring the kernel");
}

void test_layout_cases(const char *backend, const char *name,
                       uint3 grid, uint3 block, const vector<uint3> &dimensions) {
    // Callables must see the caller's dispatch/group coordinates too.
    Callable coordinates = [] {
        return make_uint4(block_idx().x, thread_idx().y, thread_id(), dispatch_id());
    };
    Kernel kernel = [&coordinates](BufferVar<uint4> out, Uint stamp) {
        Uint i = dispatch_id();
        out.write(i * record_count, make_uint4(dispatch_idx(), i));
        out.write(i * record_count + 1u, make_uint4(dispatch_dim(), stamp));
        out.write(i * record_count + 2u, make_uint4(block_idx(), thread_id()));
        out.write(i * record_count + 3u, make_uint4(thread_idx(), dispatch_id(dispatch_idx())));
        out.write(i * record_count + 4u, coordinates());
    };
    kernel.function()->configure(grid, block);
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), string("compute-dispatch-") + name);
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    const auto actual_configured_block = kernel.function()->block_dim();
    const auto actual_configured_grid = kernel.function()->grid_dim();
    // Auto choices are observable backend policy, not a shared block-shape
    // contract. Validate exact block/thread IDs only for an explicit block.
    const bool exact_topology = valid_dim(block);
    HardwareExecutor gpu;
    uint stamp = 101u;
    for (uint3 dim : dimensions) {
        ++stamp;
        const uint count = volume(dim);
        const uint payload = std::max(1u, count * record_count);
        vector<uint4> host(payload + 2u, make_uint4(sentinel));
        HardwareBuffer output(host, HardwareBuffer::Usage::StorageBuffer);
        for (const auto args = shader.encode(dim, Buffer<uint4>{output, 1u, payload}, stamp); const auto &part : args.parts) {
            gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                            args.arguments, args.address_offset, args.pointers);
        }
        gpu.commit().wait();
        if (!output.copyToData(host)) throw std::runtime_error("Failed to read output");
        expect_sentinel(host.front());
        expect_sentinel(host.back());
        uint3 expected_grid{};
        if (exact_topology) expected_grid = valid_dim(grid) ? grid : ceil_grid(dim, block);
        uint3 max_group{}, max_local{};
        uint visited = 0u, max_thread = 0u;
        for (uint i = 0u; i < count; ++i) {
            const auto index = make_uint3(i % dim.x, (i / dim.x) % dim.y, i / (dim.x * dim.y));
            const uint base = 1u + i * record_count;
            const bool launched = !exact_topology ||
                (index.x < expected_grid.x * block.x && index.y < expected_grid.y * block.y &&
                 index.z < expected_grid.z * block.z);
            if (!launched) {
                for (uint record = 0u; record < record_count; ++record) expect_sentinel(host[base + record]);
                continue;
            }
            ++visited;
            const auto position = host[base];
            const auto shape = host[base + 1u];
            const auto group = host[base + 2u];
            const auto local = host[base + 3u];
            const auto callable = host[base + 4u];
            require(position.x == index.x && position.y == index.y && position.z == index.z && position.w == i,
                    "global dispatch coordinate or linear index differs");
            require(shape.x == dim.x && shape.y == dim.y && shape.z == dim.z && shape.w == stamp,
                    "dispatch dimensions or per-invocation argument snapshot differs");
            require(local.w == i, "dispatch_id(dispatch_idx()) does not round-trip");
            require(callable.x == group.x && callable.y == local.y && callable.z == group.w && callable.w == i,
                    "callable cannot observe the caller's builtin coordinates");
            if (exact_topology) {
                const auto g = make_uint3(index.x / block.x, index.y / block.y, index.z / block.z);
                const auto lane = make_uint3(index.x % block.x, index.y % block.y, index.z % block.z);
                const uint expected_thread = ((g.z * expected_grid.y + g.y) * expected_grid.x + g.x) * volume(block) +
                    (lane.z * block.y + lane.y) * block.x + lane.x;
                require(group.x == g.x && group.y == g.y && group.z == g.z && group.w == expected_thread,
                        "configured block or block-linear thread ID differs");
                require(local.x == lane.x && local.y == lane.y && local.z == lane.z,
                        "configured local thread coordinate differs");
            }
            for (uint axis = 0u; axis < 3u; ++axis) {
                max_group[axis] = std::max(max_group[axis], group[axis]);
                max_local[axis] = std::max(max_local[axis], local[axis]);
            }
            max_thread = std::max(max_thread, group.w);
        }
        if (count == 0u) expect_sentinel(host[1]);
        // These are observed active-lane maxima, not a claim about inactive
        // lanes in the backend's automatically chosen workgroup dimensions.
        std::cout << "COMPUTE_TOPOLOGY backend=" << backend << " case=" << name
                  << " dispatch=" << dim.x << ',' << dim.y << ',' << dim.z
                  << " function_block=" << actual_configured_block.x << ',' << actual_configured_block.y << ',' << actual_configured_block.z
                  << " function_grid=" << actual_configured_grid.x << ',' << actual_configured_grid.y << ',' << actual_configured_grid.z
                  << " active_group_max=" << max_group.x << ',' << max_group.y << ',' << max_group.z
                  << " active_local_max=" << max_local.x << ',' << max_local.y << ',' << max_local.z
                  << " max_thread_id=" << max_thread << " visited=" << visited << '\n';
    }
}

void test_full_group_barriers() {
    static constexpr uint bx = 4u, by = 3u, bz = 2u, group_size = bx * by * bz;
    const auto block = make_uint3(bx, by, bz);
    const auto grid = make_uint3(3u, 2u, 2u);
    const auto dim = make_uint3(12u, 6u, 4u);
    const uint count = volume(dim);
    HardwareBuffer scratch(count, sizeof(uint), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer output(count, sizeof(uint4), HardwareBuffer::Usage::StorageBuffer);
    Kernel kernel = [](BufferVar<uint> scratch, BufferVar<uint4> out) {
        Uint3 group = block_idx();
        Uint3 local = thread_idx();
        Uint group_id = group.x + 3u * (group.y + 2u * group.z);
        Uint lane = local.x + bx * (local.y + by * local.z);
        Uint base = group_id * group_size;
        scratch.write(base + lane, 1000u + group_id * 100u + lane);
        synchronize_block();
        Uint next = scratch.read(base + (lane + 1u) % group_size);
        // Finish every neighbour read before any lane overwrites round one.
        synchronize_block();
        scratch.write(base + lane, next + 10u);
        synchronize_block();
        out.write(dispatch_id(), make_uint4(next, scratch.read(base + (lane + 1u) % group_size), group_id, lane));
    };
    kernel.function()->configure(grid, block);
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 "compute-dispatch-full-3d-group-barriers");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    vector<uint4> host(count);
    HardwareExecutor gpu;
    // Every launched lane is inside dispatch_dim and reaches all three
    // barriers. Partial workgroups and divergent barrier control flow are
    // deliberately excluded to isolate global-memory visibility.
    for (const auto args = shader.encode(dim, scratch, output); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!output.copyToData(host)) throw std::runtime_error("Failed to read output");
    for (uint z = 0u; z < dim.z; ++z)
        for (uint y = 0u; y < dim.y; ++y)
            for (uint x = 0u; x < dim.x; ++x) {
                const uint group = x / bx + grid.x * (y / by + grid.y * (z / bz));
                const uint lane = x % bx + bx * (y % by + by * (z % bz));
                const auto value = host[(z * dim.y + y) * dim.x + x];
                require(value.x == 1000u + group * 100u + (lane + 1u) % group_size &&
                            value.y == 1010u + group * 100u + (lane + 2u) % group_size &&
                            value.z == group && value.w == lane,
                        "block barrier lost cross-lane global-memory visibility or group isolation");
            }
}

void test_warp_active_count(const char *backend, uint block_size) {
    const uint count = block_size * 2u + 13u;
    Kernel kernel = [](BufferVar<uint4> out) {
        Uint i = dispatch_id();
        Uint active = warp_active_count_bits(Bool(true));
        Uint empty = warp_active_count_bits(Bool(false));
        Uint selected = warp_active_count_bits(i % 3u == 1u);
        out.write(i, make_uint4(active, empty, selected, thread_idx().x));
    };
    kernel.function()->set_block_dim(block_size);
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 string("compute-dispatch-warp-count-") + std::to_string(block_size));
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    vector<uint4> host(count + 2u, make_uint4(sentinel));
    HardwareExecutor gpu;
    HardwareBuffer output(host, HardwareBuffer::Usage::StorageBuffer);
    for (const auto args = shader.encode(count, Buffer<uint4>{output, 1u, count}); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!output.copyToData(host)) throw std::runtime_error("Failed to read output");
    expect_sentinel(host.front());
    expect_sentinel(host.back());
    // For this 1D launch, verify contiguous subgroup partitions using the
    // observed full subgroup's active count. Public lane/size queries are
    // checked separately, including divergent lanes.
    const uint observed_width = host[1u].x;
    require(observed_width != 0u && observed_width <= block_size && block_size % observed_width == 0u,
            "warp active count reported an invalid full subgroup size");
    for (uint i = 0u; i < count; ++i) {
        const uint lane = i % block_size;
        const uint first = (i / block_size) * block_size + (lane / observed_width) * observed_width;
        const uint end = std::min(first + observed_width, count);
        uint selected = 0u;
        for (uint j = first; j < end; ++j) selected += uint(j % 3u == 1u);
        const auto value = host[1u + i];
        require(value.x == end - first && value.y == 0u && value.z == selected && value.w == lane,
                "warp_active_count_bits differs for full or partially active subgroups");
    }
    std::cout << "COMPUTE_WARP_COUNT backend=" << backend << " block=" << block_size
              << " observed_full_subgroup_active_lanes=" << observed_width << " tail=13\n";
}

void probe_zero_dispatch(const char *backend) {
    Kernel kernel = [](BufferVar<uint> out) { out.write(0u, 123u); };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "compute-dispatch-automatic-zero-probe");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    HardwareExecutor gpu;
    uint result = sentinel;
    HardwareBuffer output(1u, sizeof(uint), HardwareBuffer::Usage::StorageBuffer, &result);
    // Empty automatic dispatches must be harmless, including on DSL.
    std::cout << "COMPUTE_ZERO_DISPATCH backend=" << backend << " phase=attempt" << std::endl;
    for (const auto args = shader.encode(0u, output); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!output.copyToData(&result, sizeof(result))) throw std::runtime_error("Failed to read output");
    require(result == sentinel, "automatic zero dispatch wrote outside its empty domain");
    // An empty dispatch must not poison the pipeline-binding cache used by
    // the next nonempty invocation in the same command buffer.
    for (const auto args = shader.encode(make_uint3(1u, 0u, 1u), output); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    for (const auto args = shader.encode(1u, output); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!output.copyToData(&result, sizeof(result))) throw std::runtime_error("Failed to read output");
    require(result == 123u, "zero dispatch broke the following pipeline binding");
    std::cout << "COMPUTE_ZERO_DISPATCH backend=" << backend
              << " result=no-op sentinel_unchanged=1" << std::endl;
}

void test_invoke_reuse() {
    constexpr uint capacity = 16u;
    constexpr uint saved_stamp = 7123u;
    HardwareBuffer output(capacity + 2u, sizeof(uint4), HardwareBuffer::Usage::StorageBuffer);
    Kernel kernel = [](BufferVar<uint4> out, Uint stamp) {
        Uint i = dispatch_id();
        out.write(i, make_uint4(dispatch_dim().x, dispatch_dim().y, i, stamp));
    };
    kernel.function()->set_block_dim(8u);
    auto code = compile_kernel(kernel, ::ComputePipeline<>::capabilities(), "compute-reused-invocation");
    ::ComputePipeline<> pipeline(code.variant().compute);
    uint stamp = saved_stamp;
    const uint sizes[]{8u, 16u, 3u};
    constexpr std::array<uint, 4> order{0u, 1u, 2u, 0u};
    const Buffer<uint4> view{output, 1u, capacity};
    std::vector<HardwareExecutor::Command> commands;
    for (uint size : sizes) {
        const auto args = code.encode(size, view, stamp);
        require(args.parts.size() == 1u, "a short invocation should use one dispatch");
        const auto &part = args.parts.front();
        commands.push_back(pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                             args.arguments, args.address_offset, args.pointers));
    }
    stamp = 999u;
    std::array<vector<uint4>, order.size()> actual;
    std::array<HardwareBuffer, order.size()> staging;
    HardwareExecutor gpu;
    for (uint pass = 0u; pass < order.size(); ++pass) {
        actual[pass].resize(capacity + 2u, make_uint4(sentinel));
        staging[pass] = HardwareBuffer(actual[pass], HardwareBuffer::Usage::StorageBuffer);
        // Replay the saved commands after each temporary argument block has
        // expired. An intervening copy freezes each dispatch's guarded output.
        gpu << staging[pass].copyTo(output);
        gpu << commands[order[pass]] << output.copyTo(staging[pass]);
    }
    gpu.commit().wait();
    for (uint pass = 0; pass < order.size(); ++pass)
        require(staging[pass].copyToData(actual[pass]), "missing dispatch snapshot");
    for (uint pass = 0u; pass < order.size(); ++pass) {
        expect_sentinel(actual[pass].front());
        expect_sentinel(actual[pass].back());
        for (uint i = 0u; i < capacity; ++i) {
            if (i < sizes[order[pass]])
                require(all(actual[pass][i + 1u] == make_uint4(sizes[order[pass]], 1u, i, saved_stamp)),
                        "reused invocation lost command dimensions or its parameter snapshot");
            else
                expect_sentinel(actual[pass][i + 1u]);
        }
    }
}

void test_warp_queries() {
    static constexpr uint block = 64u, count = 141u, records = 4u;
    Kernel kernel = [](BufferVar<uint4> out) {
        Uint i = dispatch_id();
        Bool selected = i % 3u == 1u;
        out.write(i * records, make_uint4(warp_lane_id(), warp_size(), warp_first_active_lane(),
                                          cast<uint>(warp_is_first_active_lane())));
        out.write(i * records + 1u, make_uint4(warp_prefix_count_bits(selected), warp_active_count_bits(selected),
                                               warp_prefix_count_bits(Bool(true)), warp_active_count_bits(Bool(true))));
        out.write(i * records + 2u, warp_active_bit_mask(selected));
        $if(i % 2u == 1u) {
            out.write(i * records + 3u, make_uint4(warp_first_active_lane(), cast<uint>(warp_is_first_active_lane()),
                                                  warp_active_count_bits(Bool(true)), warp_prefix_count_bits(Bool(true))));
        };
    };
    kernel.function()->set_block_dim(block);
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "compute-warp-queries-divergence");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    vector<uint4> actual(count * records, make_uint4(sentinel));
    HardwareExecutor gpu;
    HardwareBuffer output(actual, HardwareBuffer::Usage::StorageBuffer);
    for (const auto args = shader.encode(count, output); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!output.copyToData(actual)) throw std::runtime_error("Failed to read output");
    for (uint i = 0; i < count; ++i) {
        const uint width = actual[i * records].y;
        require(width == 32u, "public warp width must match DSL's 32 lanes");
        const uint first = (i / block) * block + ((i % block) / width) * width;
        const uint last = std::min(first + width, count);
        const uint lane = i - first;
        require(all(actual[i * records] == make_uint4(lane, width, 0u, uint(lane == 0u))), "warp query semantics differ");
        uint selected_count = 0u, prefix = 0u, odd_count = 0u, odd_prefix = 0u, odd_first = UINT32_MAX;
        uint4 ballot = make_uint4(0u);
        for (uint j = first; j < last; ++j) {
            if (j % 3u == 1u) {
                ++selected_count;
                prefix += uint(j < i);
                ballot[(j - first) / 32u] |= 1u << ((j - first) % 32u);
            }
            if (j % 2u == 1u) {
                ++odd_count;
                odd_prefix += uint(j < i);
                odd_first = std::min(odd_first, j - first);
            }
        }
        require(all(actual[i * records + 1u] == make_uint4(prefix, selected_count, lane, last - first)), "warp prefix/count mismatch");
        require(all(actual[i * records + 2u] == ballot), "warp ballot mismatch");
        if (i % 2u == 1u)
            require(all(actual[i * records + 3u] == make_uint4(odd_first, uint(lane == odd_first), odd_count, odd_prefix)),
                    "divergent active-lane query mismatch");
        else expect_sentinel(actual[i * records + 3u]);
    }
}

void test_warp32(const char *backend) {
    test_warp_active_count(backend, 32u);
    test_warp_active_count(backend, 64u);
    test_warp_queries();
}
}

int main(int argc, char **argv) {
    const bool zero_probe = argc == 2 && std::string_view(argv[1]) == "--zero-dispatch";
    const bool named_case = argc == 3 && std::string_view(argv[1]) == "--case";
    const std::string_view test_case = named_case ? argv[2] : "";
    require(argc == 1 || zero_probe || test_case == "compute" || test_case == "warp32",
            "usage: test-compute-dispatch-parity [--zero-dispatch | --case compute|warp32]");
    const char *backend = test_backend_name();
    if (zero_probe) {
        probe_zero_dispatch(backend);
        return EXIT_SUCCESS;
    }
    if (test_case == "warp32") {
        const auto caps = ComputePipeline<>::capabilities();
        if (skip_without_feature(supports_warp32(caps), "warp32 compute ballot")) return 77;
        test_warp32(backend);
        std::cout << "compute dispatch warp32 checks passed" << std::endl;
        return EXIT_SUCCESS;
    }
    test_layout_cases(backend, "automatic", make_uint3(0u), make_uint3(0u),
                      {make_uint3(1u, 1u, 1u), make_uint3(63u, 1u, 1u), make_uint3(65u, 1u, 1u),
                       make_uint3(13u, 7u, 1u), make_uint3(9u, 5u, 3u)});
    test_layout_cases(backend, "large-yz-domain", make_uint3(0u), make_uint3(0u),
                      {make_uint3(2u, 65537u, 1u), make_uint3(1u, 1u, 65537u)});
    test_layout_cases(backend, "explicit-1d-tail", make_uint3(0u), make_uint3(8u, 1u, 1u),
                      {make_uint3(7u, 1u, 1u), make_uint3(8u, 1u, 1u), make_uint3(9u, 1u, 1u),
                       make_uint3(64u, 1u, 1u), make_uint3(65u, 1u, 1u)});
    test_layout_cases(backend, "explicit-3d-tail", make_uint3(0u), make_uint3(4u, 3u, 2u),
                      {make_uint3(9u, 7u, 5u)});
    test_layout_cases(backend, "explicit-grid-insufficient", make_uint3(1u), make_uint3(4u, 3u, 2u),
                      {make_uint3(9u, 7u, 5u)});
    test_layout_cases(backend, "explicit-grid-excess", make_uint3(4u), make_uint3(4u, 3u, 2u),
                      {make_uint3(9u, 7u, 5u)});
    test_layout_cases(backend, "partial-zero-grid-fallback", make_uint3(3u, 0u, 2u), make_uint3(4u, 3u, 2u),
                      {make_uint3(9u, 7u, 5u)});
    // An explicit grid may launch groups with an empty logical domain.
    // The generated bounds guard must return before every user write.
    test_layout_cases(backend, "zero-domain-explicit-grid", make_uint3(1u), make_uint3(4u, 3u, 2u),
                      {make_uint3(0u, 7u, 5u), make_uint3(5u, 0u, 3u), make_uint3(5u, 3u, 0u), make_uint3(0u)});
    test_reconfigured_kernel();
    test_full_group_barriers();
    if (!named_case) test_warp32(backend);
    test_invoke_reuse();
    probe_zero_dispatch(backend);
    std::cout << "compute dispatch parity checks passed" << std::endl;
}
