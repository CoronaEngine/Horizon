#include "tests/backend_test.h"
#include "trace_mode_images.h"
#include <Horizon.h>
#include "tests/runtime/trace_scene_oracle.h"
#include "large_trace_scene.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <future>
#include <iostream>
#include <latch>
#include <optional>
#include <string_view>

using namespace ocarina;
using ocarina::test::require;

namespace {

using Clock = std::chrono::steady_clock;

double elapsed_ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

ShaderExecutionMode expected_mode(TraceMode mode, TraceCapabilities caps) {
    if (mode == TraceMode::Auto && caps.software) return ShaderExecutionMode::ComputeSoftwareTrace;
    if (mode == TraceMode::RayTracingPipeline || (mode == TraceMode::Auto && !caps.ray_query))
        return ShaderExecutionMode::RayTracingPipeline;
    return ShaderExecutionMode::ComputeRayQuery;
}

void check_mode(const auto &shader, TraceMode requested, ShaderExecutionMode expected) {
    require(shader.requested_options().trace_mode == requested, "requested trace mode changed");
    require(shader.execution_mode() == expected, "unexpected execution mode");
}

void plain_compute() {
    Kernel kernel = [](BufferVar<uint> out) {
        Uint i = dispatch_id();
        out.write(i, i + 91u);
    };
    HardwareExecutor gpu;
    array<uint, 37u> values{};
    for (auto request : {TraceMode::Auto, TraceMode::RayQuery, TraceMode::RayTracingPipeline}) {
        auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "plain-compute", {request});
        check_mode(shader, request, ShaderExecutionMode::Compute);
        HardwareBuffer out(vector<uint>(values.size(), 0xcdcdcdcdu), test::storage);
        ComputePipeline<> pipeline(shader.variant().compute);
        const auto args = shader.encode(37u, out);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu.commit().wait();
        require(out.copyToData(values), "failed to read out");
        for (uint i = 0; i < values.size(); ++i) require(values[i] == i + 91u, "plain compute dispatch failed");
    }
}

int transformed_scene(std::string_view which) {
    const auto caps = trace_capabilities(::ComputePipeline<>::capabilities());
    const bool both = which == "concurrent" || which == "performance";
    if (((which == "query" || both) && !caps.ray_query) ||
        ((which == "pipeline" || both) && !caps.ray_tracing_pipeline) ||
        (!caps.ray_query && !caps.ray_tracing_pipeline && !caps.software)) return 77;
    test::Scene scene;
    const uint3 dim = make_uint3(16u, 11u, 2u);
    const auto rays = test::make_test_rays(dim);
    HardwareBuffer input;
    HardwareBuffer produced(static_cast<uint>(rays.size()), sizeof(Ray), test::storage);
    HardwareBuffer hits(static_cast<uint>(rays.size()), sizeof(TriangleHit), test::storage);
    HardwareBuffer distances(static_cast<uint>(rays.size()), sizeof(float), test::storage);
    HardwareBuffer metadata(static_cast<uint>(2u * rays.size()), sizeof(uint4), test::storage);
    HardwareBuffer consumed(static_cast<uint>(2u * rays.size()), sizeof(uint4), test::storage);
    HardwareExecutor gpu;
    gpu << input.createDeviceLocal(test::storage, rays.data(), rays.size(), sizeof(Ray));
    test::NativeAS mesh, tlas;
    Accel accel;
    SoftwareMeshData software_mesh;
    HardwareBuffer software_buffer;
    auto build = [&](bool update) {
        if (caps.software) {
            if (!update) {
                software_mesh = build_software_mesh(scene.vertices, scene.triangles);
                software_buffer = HardwareBuffer(software_mesh.bytes, test::storage);
            }
            const auto layout = test::software_scene(software_mesh, scene.transforms);
            accel = Accel{layout, HardwareBuffer(layout.bytes, test::storage), {&software_buffer, 1}};
        } else {
            if (!update)
                gpu << mesh.build(HardwareBuffer(scene.vertices, test::storage), HardwareBuffer(scene.triangles, test::storage),
                                  test::triangle_range(scene.vertices.size(), scene.triangles.size()));
            const auto items = test::instances(mesh, scene.transforms);
            if (update) gpu << tlas.update(items, tlas);
            else gpu << tlas.build(items, true);
            accel = Accel{tlas};
        }
    };
    build(false);

    Kernel kernel = [&](Var<Accel> scene_arg, BufferVar<Ray> in, BufferVar<TriangleHit> out, BufferVar<uint4> meta,
                        BufferVar<float> hit_distances) {
        Uint i = dispatch_id();
        Var<Ray> ray = in.read(i);
        meta.write(2u * i, make_uint4(dispatch_idx(), i));
        outline([&] {
            if (which == "performance") {
                out.write(i, scene_arg.trace_closest(ray));
            } else {
                Float distance = -1.f;
                out.write(i, scene_arg.trace_closest(ray, distance));
                hit_distances.write(i, distance);
            }
            meta.write(2u * i + 1u, make_uint4(dispatch_dim(), cast<uint>(scene_arg.trace_occlusion(ray))));
        }, "trace-local-traversal");
    };
    kernel.function()->configure(make_uint3(1u), make_uint3(4u, 3u, 2u));
    Kernel produce = [](BufferVar<Ray> in, BufferVar<Ray> out) { out.write(dispatch_id(), in.read(dispatch_id())); };
    Kernel consume = [](BufferVar<uint4> in, BufferVar<uint4> out) { out.write(dispatch_id(), in.read(dispatch_id())); };
    auto producer = compile_kernel(produce, ComputePipeline<>::capabilities(), "trace-input");
    auto consumer = compile_kernel(consume, ComputePipeline<>::capabilities(), "trace-output");

    vector<TriangleHit> read_hits(rays.size());
    vector<float> read_distances(rays.size());
    vector<uint4> read_meta(2u * rays.size());
    ComputePipeline<> produce_pipeline(producer.variant().compute), consume_pipeline(consumer.variant().compute);
    const auto produce_args = producer.encode(uint(rays.size()), input, produced);
    const auto consume_args = consumer.encode(uint(read_meta.size()), metadata, consumed);
    HardwareBuffer hit_sentinel(vector<unsigned char>(rays.size() * sizeof(TriangleHit), 0xcd), test::storage);
    HardwareBuffer meta_sentinel(vector<uint4>(read_meta.size(), make_uint4(0xcdcdcdcdu)), test::storage);
    auto run = [&](const auto &shader, TraceMode mode, const auto &pipeline) {
        check_mode(shader, mode, expected_mode(mode, caps));
        auto record_trace = [&](const auto &active) {
            const auto args = shader.encode(dim, accel, produced, hits, metadata, distances);
            for (const auto &part : args.parts)
                gpu << active.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                       args.arguments, args.address_offset, args.pointers);
        };
        auto render = [&] {
            gpu << hit_sentinel.copyTo(hits) << meta_sentinel.copyTo(metadata) << meta_sentinel.copyTo(consumed);
            for (const auto &part : produce_args.parts)
                gpu << produce_pipeline.dispatch(part.groups, part.push, produce_args.bindings, produce_args.uniform,
                                                 produce_args.arguments, produce_args.address_offset, produce_args.pointers);
            record_trace(pipeline);
            for (const auto &part : consume_args.parts)
                gpu << consume_pipeline.dispatch(part.groups, part.push, consume_args.bindings, consume_args.uniform,
                                                 consume_args.arguments, consume_args.address_offset, consume_args.pointers);
            gpu.commit().wait();
            require(hits.copyToData(read_hits), "failed to read hits");
            require(consumed.copyToData(read_meta), "failed to read consumed");
            if (which != "performance") require(distances.copyToData(read_distances), "failed to read distances");
        };
        auto verify = [&] {
            render();
            test::validate_scene(scene, dim, rays, read_hits, read_meta);
            if (which != "performance") for (uint i = 0u; i < rays.size(); ++i) {
                float expected_distance;
                (void)test::trace_reference(scene, rays[i], &expected_distance);
                require(std::abs(read_distances[i] - expected_distance) <= 3e-4f,
                        "closest hit distance differs from transformed host triangles");
            }
        };
        verify();
        if (which == "pipeline") {
            // The command owns the pipeline and its SBT even if the public
            // pipeline goes out of scope before submission or before wait().
            for (bool submit_first : {false, true}) {
                gpu << hit_sentinel.copyTo(hits) << meta_sentinel.copyTo(metadata);
                {
                    RayTracePipeline<> temporary(shader.variant().rays);
                    record_trace(temporary);
                    if (submit_first) gpu.commit();
                }
                if (!submit_first) gpu.commit();
                gpu.wait();
                require(hits.copyToData(read_hits), "failed to read transient pipeline hits");
                require(metadata.copyToData(read_meta), "failed to read transient pipeline metadata");
                test::validate_scene(scene, dim, rays, read_hits, read_meta);
            }
        }
        if (which == "query" || which == "pipeline" || which == "software") {
            scene.transforms[1][3].x -= 1.4f;
            scene.transforms[1][3].z += .6f;
            scene.transforms[2][0].x = -.6f;
            build(true);
            verify();
            accel = {};
            tlas = {};
            render();
            for (uint i = 0; i < rays.size(); ++i)
                require(test::has_miss_payload(read_hits[i]) && read_meta[2u * i + 1u].w == 0u &&
                        read_distances[i] == 0.f,
                        "reused invocation returned an incorrect miss payload or occlusion after clear");
            build(false);
            verify();
        }
        if (which != "performance" && shader.execution_mode() == ShaderExecutionMode::RayTracingPipeline) {
            gpu << meta_sentinel.copyTo(metadata);
            for (uint axis = 0; axis < 3; ++axis) {
                auto zero = dim;
                zero[axis] = 0;
                const auto args = shader.encode(zero, accel, produced, hits, metadata, distances);
                for (const auto &part : args.parts)
                    gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                             args.arguments, args.address_offset, args.pointers);
            }
            gpu.commit().wait();
            require(metadata.copyToData(read_meta), "failed to read metadata");
            for (const auto &value : read_meta)
                require(all(value == make_uint4(0xcdcdcdcdu)), "zero-sized native dispatch wrote an output");
        }
        if (which == "performance") {
            constexpr uint repeats = 16u;
            auto start = Clock::now();
            for (uint i = 0; i < repeats; ++i) record_trace(pipeline);
            gpu.commit().wait();
            require(hits.copyToData(read_hits), "failed to read hits");
            require(metadata.copyToData(read_meta), "failed to read metadata");
            double end_to_end = elapsed_ms(start);
            test::validate_scene(scene, dim, rays, read_hits, read_meta);
            std::cout << "mode=" << (mode == TraceMode::RayQuery ? "query" : "pipeline")
                      << " rays_per_dispatch=" << rays.size() << " repeats=" << repeats
                      << " batch_submit_to_readback_ms=" << end_to_end << std::endl;
        }
    };
    auto compile = [&](TraceMode mode) {
        const char *name = mode == TraceMode::Auto ? "trace-local-auto" :
                           mode == TraceMode::RayQuery ? "trace-local-query" : "trace-local-pipeline";
        auto start = Clock::now();
        auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), name, {mode});
        if (which == "performance") std::cout << name << " create_ms=" << elapsed_ms(start) << std::endl;
        return shader;
    };
    if (both) {
        std::latch ready(2);
        auto compile_together = [&](TraceMode mode) {
            if (which == "concurrent") ready.arrive_and_wait();
            return compile(mode);
        };
        const auto policy = which == "concurrent" ? std::launch::async : std::launch::deferred;
        auto query = std::async(policy, compile_together, TraceMode::RayQuery);
        auto pipeline = std::async(policy, compile_together, TraceMode::RayTracingPipeline);
        auto q = query.get();
        auto p = pipeline.get();
        ComputePipeline<> query_pipeline(q.variant().compute);
        RayTracePipeline<> trace_pipeline(p.variant().rays);
        run(q, TraceMode::RayQuery, query_pipeline);
        run(p, TraceMode::RayTracingPipeline, trace_pipeline);
        if (which == "concurrent") run(q, TraceMode::RayQuery, query_pipeline);
    } else {
        const auto mode = which == "query" ? TraceMode::RayQuery :
                          which == "pipeline" ? TraceMode::RayTracingPipeline : TraceMode::Auto;
        auto future = std::async(std::launch::async, compile, mode);
        auto program = future.get();
        const auto &variant = program.variant();
        if (program.execution_mode() == ShaderExecutionMode::RayTracingPipeline)
            run(program, mode, RayTracePipeline<>(variant.rays));
        else
            run(program, mode, ComputePipeline<>(variant.compute));
    }
    return 0;
}

std::optional<uint3> oversized_dispatch(bool axis) {
    const auto caps = ::ComputePipeline<>::capabilities();
    uint64_t remaining = uint64_t(caps.maxRayDispatchInvocationCount) + 1u;
    array<uint, 3> dims{1u, 1u, 1u};
    for (uint i = 0; i < 3u; ++i) {
        const auto max_axis = uint64_t(caps.maxRayDimensions[i]);
        if (axis) {
            // Isolate the axis check. Some devices cannot exceed an axis without first
            // exceeding the total count, or cannot express an illegal axis with uint32 coordinates.
            if (max_axis >= UINT32_MAX || max_axis >= caps.maxRayDispatchInvocationCount) continue;
            dims[i] = uint(max_axis + 1u);
            return make_uint3(dims[0], dims[1], dims[2]);
        }
        dims[i] = uint(std::min({remaining, max_axis, uint64_t(UINT32_MAX)}));
        require(dims[i] > 0u, "unexpected zero ray dispatch dimension limit");
        remaining = (remaining + dims[i] - 1u) / dims[i];
    }
    if (axis || remaining > 1u) return {};
    return make_uint3(dims[0], dims[1], dims[2]);
}

int reject(std::string_view reason) {
    const auto caps = trace_capabilities(::ComputePipeline<>::capabilities());
    TraceMode request = TraceMode::RayTracingPipeline;
    if (reason == "unavailable-query") {
        if (caps.ray_query) return 77;
        request = TraceMode::RayQuery;
    }
    if (reason == "unavailable-pipeline" && caps.ray_tracing_pipeline) return 77;
    const bool limit = reason == "limit-axis" || reason == "limit-product";
    if (limit && !caps.ray_tracing_pipeline) return 77;
    auto restriction = [&] {
        if (reason == "workgroup") { synchronize_block(); }
        if (reason == "warp") return Uint(warp_lane_id());
        if (reason == "unknown") include("trace-mode-unknown.slang");
        return Uint(0u);
    };
    Kernel kernel = [&](Var<Accel> as, BufferVar<uint> out) {
        Float3 origin = make_float3(0.f);
        auto ray = make_ray(origin, make_float3(0.f, 0.f, 1.f));
        out.write(0u, cast<uint>(as.trace_occlusion(ray)) + outline(restriction, "trace-local-restriction"));
    };
    std::cout << "attempting rejection " << reason << std::endl;
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "trace-local-rejection", {request});
    if (limit) {
        Accel as;
        HardwareBuffer out(1u, sizeof(uint), test::storage);
        HardwareExecutor gpu;
        const auto dim = oversized_dispatch(reason == "limit-axis");
        if (!dim) {
            std::cout << "no independent violating dispatch is representable on this device" << std::endl;
            return 77;
        }
        RayTracePipeline<> pipeline(shader.variant().rays);
        const auto args = shader.encode(*dim, as, out);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu.commit().wait();
    }
    return 0;
}
}// namespace

int main(int argc, char **argv) {
    require(argc >= 2, "expected a trace-mode case");
    const auto which = std::string_view(argv[1]);
    if (argc > 2) ShaderFiles::instance().set_cache_directory(argv[2]);
    const auto caps = trace_capabilities(::ComputePipeline<>::capabilities());
    const auto hw = ::ComputePipeline<>::capabilities();
    const auto *force = std::getenv("OC_SOFTWARE_TRACE");
    const bool native = hw.accelerationStructure && !(force && std::string_view(force) == "1");
    require(caps.ray_query == (native && hw.rayQuery) &&
            caps.ray_tracing_pipeline == (native && hw.rayTracingPipeline),
            "EDSL trace modes disagree with public hardware capabilities");
    require(caps.software == (!caps.ray_query && !caps.ray_tracing_pipeline &&
                              hw.bufferDeviceAddress && hw.shaderInt64),
            "EDSL trace fallback disagrees with public hardware capabilities");
    std::cout << "trace capabilities ray_query=" << caps.ray_query << " ray_tracing_pipeline="
              << caps.ray_tracing_pipeline << " software=" << caps.software << std::endl;
    if (which == "large" || which == "large-shuffled")
        return test::large_trace_scene(which == "large-shuffled");
    if (which == "software") {
        require(!caps.ray_query && !caps.ray_tracing_pipeline,
                "software mode must disable hardware tracing");
        require(test::has_tracing(caps), "software tracing must satisfy the public tracing capability");
        return transformed_scene(which);
    }
    if (which == "query-images") return test::trace_mode_images(TraceMode::RayQuery);
    if (which == "pipeline-images") return test::trace_mode_images(TraceMode::RayTracingPipeline);
    if (which == "compute") { plain_compute(); return 0; }
    if (which.starts_with("reject-")) {
        try {
            return reject(which.substr(7));
        } catch (const std::exception &e) {
            std::cerr << e.what() << std::endl;
            return 1;
        }
    }
    require(which == "query" || which == "pipeline" || which == "auto" ||
            which == "concurrent" || which == "performance", "unknown trace-mode case");
    return transformed_scene(which);
}
