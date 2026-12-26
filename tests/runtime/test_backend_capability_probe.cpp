#include "tests/backend_test.h"
#include "dsl/dsl.h"
#include "math/transform.h"
#include "tests/runtime/trace_fixture.h"

#include <cmath>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <string_view>
#include <thread>

using namespace ocarina;

namespace {
void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "CAPABILITY_PROBE result=FAIL reason=" << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

// Local mode-comparison cases pass a forced request to every trace kernel.
ShaderCompileOptions compile_options;
using test::NativeAS, test::storage;
void check_mode(const auto &shader) {
    if (compile_options.trace_mode == TraceMode::Auto) return;
    const auto expected = compile_options.trace_mode == TraceMode::RayQuery ?
        ShaderExecutionMode::ComputeRayQuery : ShaderExecutionMode::RayTracingPipeline;
    require(shader.requested_options().trace_mode == compile_options.trace_mode, "probe lost requested mode");
    require(shader.execution_mode() == expected, "probe used unexpected execution mode");
}

void check_ray(HardwareExecutor &gpu, const Accel &accel,
               float x, float t_max, bool expected_hit, const char *phase) {
    Kernel kernel = [&accel](BufferVar<TriangleHit> hits, BufferVar<uint> visibility,
                            Float origin_x, Float maximum) {
        auto ray = make_ray(make_float3(origin_x, 0.f, 0.f), make_float3(0.f, 0.f, 1.f), maximum);
        hits.write(0u, accel.trace_closest(ray));
        visibility.write(0u, cast<uint>(accel.trace_occlusion(ray)));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-capability-ray", compile_options);
    check_mode(shader);
    TriangleHit hit{};
    uint visible = 0xcdcdcdcdu;
    // Poison both outputs so that a skipped write never looks like a miss.
    std::array<unsigned char, sizeof(TriangleHit)> sentinel;
    sentinel.fill(0xcd);
    HardwareBuffer hits(1u, sizeof(TriangleHit), storage, sentinel.data());
    HardwareBuffer visibility(1u, sizeof(uint), storage, &visible);
    auto run = [&](const auto &pipeline) {
        const auto args = shader.encode(1u, hits, visibility, x, t_max);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
    };
    const auto &variant = shader.variant();
    if (shader.execution_mode() == ShaderExecutionMode::RayTracingPipeline) run(RayTracePipeline<>(variant.rays));
    else run(ComputePipeline<>(variant.compute));
    gpu.commit().wait();
    require(hits.copyToData(&hit, sizeof(hit)), "failed to read hits");
    require(visibility.copyToData(&visible, sizeof(visible)), "failed to read visibility");
    std::cout << "CAPABILITY_RAY phase=" << phase << " origin_x=" << x << " tmax=" << t_max
              << " inst=" << hit.inst_id << " prim=" << hit.prim_id
              << " bary=" << hit.bary.x << ',' << hit.bary.y
              << " occluded=" << visible << std::endl;
    require(visible == uint(expected_hit), "trace_occlusion disagrees with the analytic triangle oracle");
    require(hit.is_miss() != expected_hit, "trace_closest disagrees with the analytic triangle oracle");
    if (expected_hit) {
        require(hit.inst_id == 0u && hit.prim_id == 0u, "hit instance or primitive index differs");
        // The native ray projects to (0,0). The surface record projects
        // from the center of the fine cell containing that point instead.
        const float xy = shader.execution_mode() == ShaderExecutionMode::ComputeSoftwareTrace ? .0625f : 0.f;
        const float v = .5f * (1.f + xy);
        const float u = .5f * (1.f + xy - v);
        require(std::isfinite(hit.bary.x) && std::isfinite(hit.bary.y) &&
                    std::abs(hit.bary.x - (1.f - u - v)) <= 1e-5f && std::abs(hit.bary.y - u) <= 1e-5f,
                "hit barycentrics differ from the analytic triangle oracle");
    }
}

array<float3, 3> triangle_at(float z) {
    return {make_float3(-1.f, -1.f, z), make_float3(1.f, -1.f, z), make_float3(0.f, 1.f, z)};
}

const std::array<Triangle, 1> triangle{{{0, 1, 2}}};

void probe_empty_accel(bool software) {
    HardwareExecutor gpu;
    Accel accel;
    check_ray(gpu, accel, 0.f, 3.f, false, "empty-trace");
    NativeAS mesh, tlas;
    const auto points = triangle_at(2.f);
    const std::array transforms{make_float4x4(1.f)};
    if (software) {
        const auto geometry = build_software_mesh(points, triangle);
        const auto layout = test::software_scene(geometry, transforms);
        accel = Accel{layout, HardwareBuffer(layout.bytes, storage),
                      std::array{HardwareBuffer(geometry.bytes, storage)}};
    } else {
        gpu << mesh.build(HardwareBuffer(points, storage), HardwareBuffer(triangle, storage), test::triangle_range(3, 1));
        gpu << tlas.build(test::instances(mesh, transforms));
        accel = Accel{tlas};
    }
    HardwareBuffer output(vector<uint4>(2, make_uint4(0xcdcdcdcdu)), storage);
    Kernel kernel = [&accel](Var<Accel> explicit_accel, BufferVar<uint4> out) {
        Float origin_x = 0.f;
        auto ray = make_ray(make_float3(origin_x, 0.f, 0.f), make_float3(0.f, 0.f, 1.f), 3.f);
        auto captured_hit = accel.trace_closest(ray);
        auto explicit_hit = explicit_accel.trace_closest(ray);
        out.write(0u, make_uint4(captured_hit.inst_id, cast<uint>(accel.trace_occlusion(ray)), 0u, 73u));
        out.write(1u, make_uint4(explicit_hit.inst_id, cast<uint>(explicit_accel.trace_occlusion(ray)), 0u, 79u));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "capability-cleared-accel-invocation", compile_options);
    check_mode(shader);
    auto run = [&](const auto &pipeline) {
        for (bool release : {true, false}) {
            {
                const auto args = shader.encode(1u, accel, output);
                for (const auto &part : args.parts)
                    gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                             args.arguments, args.address_offset, args.pointers);
            }
            if (release) {
                accel = {};
                tlas = {};
                mesh = {};
            }
            array<uint4, 2> result{};
            gpu.commit().wait();
            require(output.copyToData(result), "failed to read output");
            if (release) {
                require(result[0].x == 0u && result[0].y == 1u && result[0].w == 73u &&
                            result[1].x == 0u && result[1].y == 1u && result[1].w == 79u,
                        "releasing the host scene invalidated recorded commands");
            } else {
                require(result[0].x == 0u && result[0].y == 1u && result[1].x == ~0u && result[1].y == 0u,
                        "immutable capture or newly bound empty scene yielded the wrong result");
            }
        }
    };
    const auto &variant = shader.variant();
    if (shader.execution_mode() == ShaderExecutionMode::RayTracingPipeline) run(RayTracePipeline<>(variant.rays));
    else run(ComputePipeline<>(variant.compute));
}

void probe_fast_build(bool software) {
    HardwareExecutor gpu;
    const auto points = triangle_at(2.f);
    std::array transforms{make_float4x4(1.f)};
    NativeAS mesh, tlas;
    Accel accel;
    if (software) {
        const auto geometry = build_software_mesh(points, triangle);
        const auto layout = test::software_scene(geometry, transforms);
        accel = Accel{layout, HardwareBuffer(layout.bytes, storage),
                      std::array{HardwareBuffer(geometry.bytes, storage)}};
    } else if (!ComputePipeline<>::capabilities().accelerationStructureCompaction) {
        auto range = test::triangle_range(points.size(), triangle.size());
        range.preferFastBuild = true;
        gpu << mesh.build(HardwareBuffer(points, storage), HardwareBuffer(triangle, storage), range)
            << tlas.build(test::instances(mesh, transforms), false, true);
        accel = Accel{tlas};
    } else {
        // Extra geometry beyond t_max gives drivers room to compact both structures.
        std::vector<float3> vertices;
        std::vector<Triangle> triangles;
        for (uint i = 0; i < 128; ++i) {
            for (auto v : triangle_at(2.f + 2.f * i)) vertices.push_back(v);
            triangles.emplace_back(3 * i, 3 * i + 1, 3 * i + 2);
        }
        auto range = test::triangle_range(vertices.size(), triangles.size());
        range.preferFastBuild = true;
        range.opaque = false;
        range.allowCompaction = true;
        const auto build = mesh.build(HardwareBuffer(vertices, storage), HardwareBuffer(triangles, storage), range);
        gpu << build;
        bool rejected = false;
        try { (void)mesh.compact(); }
        catch (const std::logic_error &) { rejected = true; }
        require(rejected, "compaction accepted a queued build");
        gpu.commit().wait();

        uint64_t blas_saved = UINT64_MAX, tlas_saved = UINT64_MAX;
        gpu << mesh.compact(&blas_saved);
        rejected = false;
        try { gpu << build; }
        catch (const std::logic_error &) { rejected = true; }
        require(rejected, "replayed a build after querying its compacted size");
        auto items = test::instances(mesh, transforms);
        for (uint i = 1; i < 128; ++i)
            items.push_back({mesh, bridge::as_ktm(transform::translation<H>(10.f * i, 0.f, 0.f))});
        rejected = false;
        try { (void)tlas.build(items, true, true, true); }
        catch (const std::invalid_argument &) { rejected = true; }
        require(rejected, "compaction accepted an update-enabled TLAS");
        gpu << tlas.build(items, false, true, true);
        gpu.commit().wait();
        const Accel original{tlas};
        gpu << tlas.compact(&tlas_saved);
        require(blas_saved != UINT64_MAX && tlas_saved != UINT64_MAX, "missing compaction result");
        std::cout << "CAPABILITY_COMPACTION blas_saved=" << blas_saved << " tlas_saved=" << tlas_saved << std::endl;
        accel = Accel{tlas};
        check_ray(gpu, accel, 0.f, 3.f, true, "compacted-fast-build");
        check_ray(gpu, original, 0.f, 3.f, true, "original-after-compaction");
    }
    check_ray(gpu, accel, 0.f, 3.f, true, "fast-build");
    transforms[0] = transform::translation<H>(4.f, 0.f, 0.f);
    if (software) {
        const auto geometry = build_software_mesh(points, triangle);
        const auto layout = test::software_scene(geometry, transforms);
        accel = Accel{layout, HardwareBuffer(layout.bytes, storage),
                      std::array{HardwareBuffer(geometry.bytes, storage)}};
    } else {
        gpu << tlas.build(test::instances(mesh, transforms), false, true);
        accel = Accel{tlas};
    }
    check_ray(gpu, accel, 0.f, 3.f, false, "fast-build-old-position");
    check_ray(gpu, accel, 4.f, 3.f, true, "fast-build-new-position");
}

void probe_mesh_rebuild(bool software) {
    HardwareExecutor gpu;
    auto vertices = HardwareBuffer::deviceLocal(3u, sizeof(float3), storage);
    const HardwareBuffer indices(triangle, storage);
    NativeAS mesh, tlas;
    Accel accel;
    const std::array transforms{make_float4x4(1.f)};
    for (float z : {2.f, 4.f}) {
        auto points = triangle_at(z);
        gpu << HardwareBuffer(points, storage).copyTo(vertices);
        if (software) {
            // Use the actual device contents, including the previous upload.
            points = {};
            HardwareBuffer downloaded(sizeof(points), storage);
            gpu << vertices.copyTo(downloaded);
            gpu.commit().wait();
            require(downloaded.copyToData(points), "failed to read downloaded");
            const auto geometry = build_software_mesh(points, triangle);
            const auto layout = test::software_scene(geometry, transforms);
            accel = Accel{layout, HardwareBuffer(layout.bytes, storage),
                          std::array{HardwareBuffer(geometry.bytes, storage)}};
        } else {
            auto range = test::triangle_range(3, 1);
            range.opaque = false;
            range.noDuplicateAnyHit = true;
            gpu << mesh.build(vertices, indices, range);
            auto items = test::instances(mesh, transforms);
            items.front().disableFaceCulling = true;
            gpu << tlas.build(items, true);
            accel = Accel{tlas};
        }
        check_ray(gpu, accel, 0.f, 3.f, z < 3.f, z < 3.f ? "before-mesh-rebuild" : "mesh-rebuild-near");
    }
    check_ray(gpu, accel, 0.f, 5.f, true, "mesh-rebuild-far");
}

void probe_same_batch_accel(bool software) {
    HardwareExecutor gpu;
    HardwareBuffer output(vector<uint4>(5, make_uint4(0xcdcdcdcdu)), storage);
    const auto points = triangle_at(2.f);
    std::array transforms{make_float4x4(1.f)};
    Accel accel;
    NativeAS mesh, tlas;
    if (software) {
        const std::array meshes{build_software_mesh(points, triangle)};
        const std::array instances{SoftwareInstance{0, transforms[0]}};
        const auto scene = build_software_scene(meshes, instances);
        std::array<HardwareBuffer, 1> buffers;
        HardwareBuffer scene_buffer;
        gpu << buffers[0].createDeviceLocal(storage, meshes[0].bytes.data(), meshes[0].bytes.size(), 1);
        gpu << scene_buffer.createDeviceLocal(storage, scene.bytes.data(), scene.bytes.size(), 1);
        accel = Accel{scene, scene_buffer, buffers};
    } else {
        HardwareBuffer vertices, indices;
        gpu << vertices.createDeviceLocal(storage, points.data(), points.size(), sizeof(float3))
            << indices.createDeviceLocal(storage, triangle.data(), triangle.size(), sizeof(Triangle));
        gpu << mesh.build(vertices, indices, test::triangle_range(3, 1));
        gpu << tlas.build(test::instances(mesh, transforms), true);
        accel = Accel{tlas};
    }
    Kernel captured = [&accel](BufferVar<uint4> out, Uint slot, Uint token, Float x) {
        auto ray = make_ray(make_float3(x, 0.f, 0.f), make_float3(0.f, 0.f, 1.f), 3.f);
        auto hit = accel.trace_closest(ray);
        out.write(slot, make_uint4(token, cast<uint>(accel.trace_occlusion(ray)), hit.inst_id, hit.prim_id));
    };
    Kernel explicit_arg = [](Var<Accel> scene, BufferVar<uint4> out, Uint slot, Uint token, Float x) {
        auto ray = make_ray(make_float3(x, 0.f, 0.f), make_float3(0.f, 0.f, 1.f), 3.f);
        auto hit = scene.trace_closest(ray);
        out.write(slot, make_uint4(token, cast<uint>(scene.trace_occlusion(ray)), hit.inst_id, hit.prim_id));
    };
    auto captured_shader = compile_kernel(captured, ComputePipeline<>::capabilities(), "capability-late-captured-accel", compile_options);
    check_mode(captured_shader);
    auto explicit_shader = compile_kernel(explicit_arg, ComputePipeline<>::capabilities(), "capability-late-explicit-accel", compile_options);
    check_mode(explicit_shader);
    require(captured_shader.execution_mode() == explicit_shader.execution_mode(), "inconsistent trace modes");
    auto run = [&](const auto &captured_pipeline, const auto &explicit_pipeline) {
        const auto original = explicit_shader.encode(1u, accel, output, 4u, 37u, 0.f);
        auto dispatch_explicit = [&](const auto &args) {
            for (const auto &part : args.parts)
                gpu << explicit_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                                  args.arguments, args.address_offset, args.pointers);
        };
        uint token = 17u;
        float x = 0.f;
        for (uint slot : {0u, 2u}) {
            if (slot == 2u) {
                // The old captured scene misses x=4, the updated explicit scene hits.
                token = 37u;
                x = 4.f;
                transforms[0] = transform::translation<H>(x, 0.f, 0.f);
                if (software) {
                    const auto geometry = build_software_mesh(points, triangle);
                    const auto layout = test::software_scene(geometry, transforms);
                    accel = Accel{layout, HardwareBuffer(layout.bytes, storage),
                                  std::array{HardwareBuffer(geometry.bytes, storage)}};
                } else {
                    gpu << tlas.update(test::instances(mesh, transforms), tlas);
                    accel = Accel{tlas};
                }
            }
            const auto captured_args = captured_shader.encode(1u, output, slot, token, x);
            for (const auto &part : captured_args.parts)
                gpu << captured_pipeline.dispatch(part.groups, part.push, captured_args.bindings, captured_args.uniform,
                                                  captured_args.arguments, captured_args.address_offset, captured_args.pointers);
            dispatch_explicit(explicit_shader.encode(1u, accel, output, slot + 1u, token, x));
        }
        // Binding the old arguments after refitting must still hit the original location.
        dispatch_explicit(original);
    };
    const auto &captured_variant = captured_shader.variant();
    const auto &explicit_variant = explicit_shader.variant();
    if (captured_shader.execution_mode() == ShaderExecutionMode::RayTracingPipeline)
        run(RayTracePipeline<>(captured_variant.rays), RayTracePipeline<>(explicit_variant.rays));
    else
        run(ComputePipeline<>(captured_variant.compute), ComputePipeline<>(explicit_variant.compute));
    array<uint4, 5> result{};
    gpu.commit().wait();
    require(output.copyToData(result), "failed to read output");
    for (uint i = 0; i < result.size(); ++i) {
        const bool hit = i != 2;
        require(result[i].x == (i < 2 ? 17u : 37u) && result[i].y == uint(hit) &&
                    result[i].z == (hit ? 0u : ~0u) && result[i].w == (hit ? 0u : ~0u),
                "same-batch upload/build/trace/refit lost a scene or ordinary argument snapshot");
    }
}

void probe_multistream_ray_params(bool software) {
    constexpr uint count = 16384u, rounds = 8u, queries = 32u;
    HardwareExecutor first_stream, second_stream;
    const auto points = triangle_at(2.f);
    const std::array transforms{make_float4x4(1.f)};
    Accel accel;
    if (software) {
        const auto geometry = build_software_mesh(points, triangle);
        const auto layout = test::software_scene(geometry, transforms);
        accel = Accel{layout, HardwareBuffer(layout.bytes, storage),
                      std::array{HardwareBuffer(geometry.bytes, storage)}};
    } else {
        NativeAS mesh, tlas;
        first_stream << mesh.build(HardwareBuffer(points, storage), HardwareBuffer(triangle, storage), test::triangle_range(3, 1));
        first_stream << tlas.build(test::instances(mesh, transforms));
        first_stream.commit();
        second_stream.wait(&first_stream);
        accel = Accel{tlas};
    }
    const vector<uint4> initial(count * rounds, make_uint4(0xcdcdcdcdu));
    HardwareBuffer first_output(initial, storage), second_output(initial, storage);
    Kernel kernel = [&accel, queries](BufferVar<uint4> out, Uint token) {
        Uint i = dispatch_id();
        Uint hit_count = 0u;
        $for (Uint step = 0u; step < queries; step += 1u) {
            Float x = cast<float>((step + i + token) & 1u) * 4.f;
            auto ray = make_ray(make_float3(x, 0.f, 0.f), make_float3(0.f, 0.f, 1.f), 3.f);
            TriangleHitVar hit = accel.trace_closest(ray);
            hit_count += cast<uint>(!hit->is_miss());
        }
        out.write(i, make_uint4(token, i, hit_count, token ^ i));
    };
    {
        auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "capability-multistream-ray-params", compile_options);
        check_mode(shader);
        auto run = [&](const auto &pipeline) {
            for (uint round = 0; round < rounds; ++round) {
                const auto first_args = shader.encode(count, Buffer<uint4>{first_output, round * count, count}, 101u + round);
                for (const auto &part : first_args.parts)
                    first_stream << pipeline.dispatch(part.groups, part.push, first_args.bindings, first_args.uniform,
                                                      first_args.arguments, first_args.address_offset, first_args.pointers);
                const auto second_args = shader.encode(count, Buffer<uint4>{second_output, round * count, count}, 1001u + round);
                for (const auto &part : second_args.parts)
                    second_stream << pipeline.dispatch(part.groups, part.push, second_args.bindings, second_args.uniform,
                                                       second_args.arguments, second_args.address_offset, second_args.pointers);
                first_stream.commit();
                second_stream.commit();
            }
        };
        const auto &variant = shader.variant();
        if (shader.execution_mode() == ShaderExecutionMode::RayTracingPipeline) run(RayTracePipeline<>(variant.rays));
        else run(ComputePipeline<>(variant.compute));
    } // Submitted work retains its pipeline even after the program is gone.
    vector<uint4> first(count * rounds), second(count * rounds);
    first_stream.wait();
    second_stream.wait();
    require(first_output.copyToData(first) && second_output.copyToData(second), "failed to read multistream results");
    for (uint round = 0; round < rounds; ++round) {
        for (uint i = 0; i < count; ++i) {
            const auto a = first[round * count + i], b = second[round * count + i];
            const uint ta = 101u + round, tb = 1001u + round;
            require(a.x == ta && a.y == i && a.z == queries / 2u && a.w == (ta ^ i) &&
                        b.x == tb && b.y == i && b.z == queries / 2u && b.w == (tb ^ i),
                    "same ray shader cross-stream launch parameters or output views raced");
        }
    }

    // Sharing one pipeline across two submitting host threads must not
    // patch shared AS-argument bytes. The scene and all public resources remain
    // alive until both threads join and both streams finish. Only atomic writes
    // overlap between streams, so this test introduces no GPU data race.
    constexpr uint shared_count = 257u, shared_rounds = 16u, frozen_stamp = 3u;
    HardwareBuffer counts;
    Kernel shared_kernel = [&accel](Var<Accel> explicit_accel, BufferVar<uint> counts, Uint stamp) {
        Uint i = dispatch_id();
        Float x = cast<float>(i & 1u) * 4.f;
        auto ray = make_ray(make_float3(x, 0.f, 0.f), make_float3(0.f, 0.f, 1.f), 3.f);
        TriangleHitVar explicit_hit = explicit_accel.trace_closest(ray);
        TriangleHitVar captured_hit = accel.trace_closest(ray);
        Uint increment = stamp + cast<uint>(!explicit_hit->is_miss()) + cast<uint>(!captured_hit->is_miss());
        counts.atomic(i).fetch_add(increment);
    };
    auto code = compile_kernel(shared_kernel, ::ComputePipeline<>::capabilities(), "capability-shared-ray-invocation", compile_options);
    const vector<uint> zeros(shared_count);
    first_stream << counts.createDeviceLocal(storage, zeros.data(), shared_count, sizeof(uint));
    first_stream.commit().wait();
    uint stamp = frozen_stamp;
    const auto a = code.encode(shared_count, accel, counts, stamp);
    const auto b = code.encode(shared_count - 16u, accel, counts, stamp);
    stamp = 99u;
    auto run = [&](const auto &pipeline) {
        std::atomic<uint> ready{0u};
        std::atomic<bool> start{false};
        auto submit = [&](HardwareExecutor &gpu, const DispatchArguments &args) {
            ready.fetch_add(1u, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            for (uint round = 0; round < shared_rounds; ++round) {
                for (const auto &part : args.parts)
                    gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                             args.arguments, args.address_offset, args.pointers);
                gpu.commit();
            }
        };
        std::thread first_submit([&] { submit(first_stream, a); });
        std::thread second_submit([&] { submit(second_stream, b); });
        while (ready.load(std::memory_order_acquire) != 2u) std::this_thread::yield();
        start.store(true, std::memory_order_release);
        first_submit.join();
        second_submit.join();
    };
    const auto &variant = code.variant();
    if (code.execution_mode() == ShaderExecutionMode::RayTracingPipeline) run(::RayTracePipeline<>(variant.rays));
    else run(::ComputePipeline<>(variant.compute));
    second_stream.wait();
    vector<uint> observed(shared_count, 0xcdcdcdcdu);
    HardwareBuffer readback(shared_count, sizeof(uint), storage);
    first_stream << counts.copyTo(readback);
    first_stream.commit().wait();
    require(readback.copyToData(observed), "failed to read readback");
    for (uint i = 0u; i < shared_count; ++i) {
        const uint visits = shared_rounds * (i < shared_count - 16u ? 2u : 1u);
        const uint increment = frozen_stamp + (i % 2u == 0u ? 2u : 0u);
        require(observed[i] == visits * increment,
                "shared ray invocation raced AS patches or lost its POD/dimension snapshot");
    }
}
}

int main(int argc, char **argv) {
    require((argc == 3 || argc == 4) && std::string_view(argv[1]) == "--case",
            "usage: test-backend-capability-probe --case empty-accel|fast-build|mesh-rebuild|same-batch-accel|multistream-ray-params");
    const std::string_view name(argv[2]);
    require(name == "empty-accel" || name == "fast-build" || name == "mesh-rebuild" ||
                name == "same-batch-accel" || name == "multistream-ray-params", "unknown case");
    if (argc == 4) {
        const auto mode = std::string_view(argv[3]);
        require(mode == "query" || mode == "pipeline", "expected query or pipeline");
        compile_options.trace_mode = mode == "query" ? TraceMode::RayQuery : TraceMode::RayTracingPipeline;
    }
    const char *backend = test_backend_name();
    std::cout << "CAPABILITY_PROBE backend=" << backend << " case=" << name << " phase=attempt" << std::endl;
    const auto caps = trace_capabilities(::ComputePipeline<>::capabilities());
    if ((compile_options.trace_mode == TraceMode::RayQuery && !caps.ray_query) ||
        (compile_options.trace_mode == TraceMode::RayTracingPipeline && !caps.ray_tracing_pipeline)) return 77;
    if (skip_without_feature(test::has_tracing(caps), "ray tracing")) return 77;
    if (name == "empty-accel") probe_empty_accel(caps.software);
    else if (name == "fast-build") probe_fast_build(caps.software);
    else if (name == "mesh-rebuild") probe_mesh_rebuild(caps.software);
    else if (name == "same-batch-accel") probe_same_batch_accel(caps.software);
    else probe_multistream_ray_params(caps.software);
    std::cout << "CAPABILITY_PROBE backend=" << backend << " case=" << name << " result=PASS" << std::endl;
    return EXIT_SUCCESS;
}
