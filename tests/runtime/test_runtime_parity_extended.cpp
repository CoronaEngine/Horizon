#include "tests/backend_test.h"
#include "tests/runtime/trace_scene_oracle.h"
#include "dsl/dsl.h"
#include "math/geometry.h"
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string_view>

using namespace ocarina;

namespace {
using namespace ocarina::test;

void test_ray_scene_and_clear(bool software) {
    Scene scene;
    const auto dim = make_uint3(16u, 11u, 2u);
    const auto rays = software ? make_clipmap_rays(scene, dim) : make_test_rays(dim);
    HardwareBuffer ray_buffer(rays, storage);
    HardwareBuffer hit_buffer(static_cast<uint>(rays.size()), sizeof(TriangleHit), storage);
    HardwareBuffer metadata_buffer(static_cast<uint>(rays.size() * 2u), sizeof(uint4), storage);
    HardwareExecutor gpu;
    NativeAS mesh, tlas;
    Accel accel;
    if (software) {
        const auto geometry = build_software_mesh(scene.vertices, scene.triangles);
        const auto layout = software_scene(geometry, scene.transforms);
        accel = Accel{layout, HardwareBuffer(layout.bytes, storage),
                      std::array{HardwareBuffer(geometry.bytes, storage)}};
    } else {
        gpu << mesh.build(HardwareBuffer(scene.vertices, storage), HardwareBuffer(scene.triangles, storage),
                          triangle_range(scene.vertices.size(), scene.triangles.size()));
        gpu << tlas.build(instances(mesh, scene.transforms), true);
        accel = Accel{tlas};
    }

    Kernel kernel = [](Var<Accel> accel, BufferVar<Ray> input, BufferVar<TriangleHit> hits, BufferVar<uint4> metadata) {
        Uint i = dispatch_id();
        Var<Ray> ray = input.read(i);
        hits.write(i, accel.trace_closest(ray));
        metadata.write(2u * i, make_uint4(dispatch_idx(), i));
        metadata.write(2u * i + 1u, make_uint4(dispatch_dim(), cast<uint>(accel.trace_occlusion(ray))));
    };
    // ray tracing raygen ignores the configured compute grid. Ray queries must
    // still cover every requested pixel, including partial groups in 3D.
    kernel.function()->configure(make_uint3(1u), make_uint3(4u, 3u, 2u));
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "runtime-parity-transformed-ray-scene");
    vector<TriangleHit> hits(rays.size());
    vector<uint4> metadata(rays.size() * 2u);
    HardwareBuffer hit_sentinel(vector<unsigned char>(hits.size() * sizeof(TriangleHit), 0xcd), storage);
    HardwareBuffer metadata_sentinel(vector<uint4>(metadata.size(), make_uint4(0xcdcdcdcdu)), storage);
    auto run = [&](const auto &pipeline) {
        for (uint pass = 0; pass < 4; ++pass) {
            if (pass == 1) {
                move_test_instances(scene, software);
                if (software) {
                    const auto geometry = build_software_mesh(scene.vertices, scene.triangles);
                    const auto layout = software_scene(geometry, scene.transforms);
                    accel = Accel{layout, HardwareBuffer(layout.bytes, storage),
                                  std::array{HardwareBuffer(geometry.bytes, storage)}};
                } else {
                    gpu << tlas.update(instances(mesh, scene.transforms), tlas);
                    accel = Accel{tlas};
                }
            }
            gpu << hit_sentinel.copyTo(hit_buffer) << metadata_sentinel.copyTo(metadata_buffer);
            {
                const auto args = shader.encode(dim, accel, ray_buffer, hit_buffer, metadata_buffer);
                for (const auto &part : args.parts)
                    gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                             args.arguments, args.address_offset, args.pointers);
            }
            if (pass == 2) {
                // Drop host references before submission. The queued dispatch must
                // keep the refitted scene alive, and the next pass must see no scene.
                accel = {};
                tlas = {};
                mesh = {};
            }
            gpu.commit().wait();
            require(hit_buffer.copyToData(hits), "failed to read hit_buffer");
            require(metadata_buffer.copyToData(metadata), "failed to read metadata_buffer");
            if (pass < 3) {
                validate_scene(scene, dim, rays, hits, metadata);
            } else {
                for (size_t i = 0; i < rays.size(); ++i)
                    require(has_miss_payload(hits[i]) && metadata[2 * i + 1].w == 0, "empty scene returned a hit");
            }
        }
    };
    const auto &variant = shader.variant();
    if (shader.execution_mode() == ShaderExecutionMode::RayTracingPipeline) run(RayTracePipeline<>(variant.rays));
    else run(ComputePipeline<>(variant.compute));
}

void test_accept_all_triangle_queries(bool software) {
    // Six overlapping depth layers force nearest selection rather than merely
    // accepting the first encountered triangle. Two BLASes are non-opaque;
    // current public tracing commits every non-opaque triangle unconditionally.
    Scene scene;
    scene.vertices = {make_float3(-1.f, -1.f, 0.f), make_float3(1.f, -1.f, 0.f), make_float3(0.f, 1.f, 0.f),
                      make_float3(-1.f, -1.f, 1.f), make_float3(1.f, -1.f, 1.f), make_float3(0.f, 1.f, 1.f)};
    for (uint i = 0u; i < scene.transforms.size(); ++i) {
        scene.transforms[i] = make_float4x4(1.f);
        scene.transforms[i][3].z = 6.f - 2.f * float(i);
    }
    vector<Ray> rays;
    auto append = [&](float3 origin, float3 direction, float minimum, float maximum) {
        // Sample the centers of the surface voxels on all six depth layers.
        if (software) origin += make_float3(.0625f, .0625f, 0.f);
        Ray ray = make_ray(origin, direction, maximum);
        ray.org_min.w = minimum;
        rays.push_back(ray);
    };
    for (float minimum : {.001f, 2.25f, 3.25f, 4.25f, 5.25f, 6.25f, 7.25f})
        append(make_float3(0.f), make_float3(0.f, 0.f, 1.f), minimum, 20.f);
    for (float minimum : {.001f, 3.25f, 4.25f, 5.25f, 6.25f, 7.25f, 8.25f})
        append(make_float3(0.f, 0.f, 10.f), make_float3(0.f, 0.f, -1.f), minimum, 20.f);
    append(make_float3(0.f), make_float3(0.f, 0.f, 1.f), .001f, 1.99f);
    append(make_float3(0.f), make_float3(0.f, 0.f, 1.f), .001f, 2.01f);
    append(make_float3(0.f), make_float3(0.f, 0.f, 1.f), 2.25f, 2.99f);
    append(make_float3(0.f), make_float3(0.f, 0.f, 1.f), 2.25f, 3.01f);
    append(make_float3(4.f, 0.f, 0.f), make_float3(0.f, 0.f, 1.f), .001f, 20.f);
    append(make_float3(0.f), make_float3(0.f, 0.f, 2.f), .001f, .99f);
    append(make_float3(0.f), make_float3(0.f, 0.f, 2.f), .001f, 1.01f);

    HardwareBuffer inputs(rays, storage);
    HardwareBuffer output(static_cast<uint>(rays.size()), sizeof(TriangleHit), storage);
    HardwareBuffer visibility(vector<uint>(rays.size(), 0xcdcdcdcdu), storage);
    HardwareExecutor gpu;
    Accel accel;
    if (software) {
        const auto geometry = build_software_mesh(scene.vertices, scene.triangles);
        const auto layout = software_scene(geometry, scene.transforms);
        accel = Accel{layout, HardwareBuffer(layout.bytes, storage),
                      std::array{HardwareBuffer(geometry.bytes, storage)}};
    } else {
        HardwareBuffer vertices(scene.vertices, storage), triangles(scene.triangles, storage);
        NativeAS mesh, tlas;
        std::vector<NativeTrace::Instance> items;
        for (uint i = 0; i < scene.transforms.size(); ++i) {
            auto range = triangle_range(scene.vertices.size(), scene.triangles.size());
            range.opaque = i == 0;
            range.noDuplicateAnyHit = i == 2;
            gpu << mesh.build(vertices, triangles, range);
            items.push_back({mesh, bridge::as_ktm(scene.transforms[i]), i});
        }
        gpu << tlas.build(items);
        accel = Accel{tlas};
    }
    Kernel query = [&accel](BufferVar<Ray> input, BufferVar<TriangleHit> hits, BufferVar<uint> visible) {
        Uint i = dispatch_id();
        Var<Ray> ray = input.read(i);
        hits.write(i, accel.trace_closest(ray));
        visible.write(i, cast<uint>(accel.trace_occlusion(ray)));
    };
    auto shader = compile_kernel(query, ComputePipeline<>::capabilities(), "runtime-parity-accept-all-triangle-queries");
    vector<TriangleHit> hits(rays.size());
    vector<uint> visible(rays.size());
    gpu << output.fill(0xcd);
    auto run = [&](const auto &pipeline) {
        const auto args = shader.encode(uint(rays.size()), inputs, output, visibility);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
    };
    const auto &variant = shader.variant();
    if (shader.execution_mode() == ShaderExecutionMode::RayTracingPipeline) run(RayTracePipeline<>(variant.rays));
    else run(ComputePipeline<>(variant.compute));
    gpu.commit().wait();
    require(output.copyToData(hits), "failed to read output");
    require(visibility.copyToData(visible), "failed to read visibility");
    array<bool, 6> seen{};
    uint miss_count = 0u;
    for (uint i = 0u; i < rays.size(); ++i) {
        const auto expected = trace_reference(scene, rays[i]);
        const auto actual = hits[i];
        require(visible[i] == uint(!expected.is_miss()),
                "accept-all occlusion differs for opaque/non-opaque layered triangles or ray bounds");
        require(actual.is_miss() == expected.is_miss(), "accept-all closest query changed hit/miss");
        if (expected.is_miss()) { ++miss_count; continue; }
        require(actual.inst_id == expected.inst_id && actual.prim_id == expected.prim_id &&
                    std::abs(actual.bary.x - expected.bary.x) < 1e-5f &&
                    std::abs(actual.bary.y - expected.bary.y) < 1e-5f,
                "accept-all query changed nearest layered instance/primitive/barycentrics");
        seen[expected.inst_id * 2u + expected.prim_id] = true;
    }
    for (bool value : seen) require(value, "accept-all fixture must select all six depth layers");
    require(miss_count >= 4u, "accept-all fixture needs bounded and geometric misses");
}

void test_async_compile_and_submission() {
    constexpr uint count = 37u;
    HardwareBuffer intermediate(count, sizeof(uint), storage);
    HardwareBuffer output(count, sizeof(uint), storage);
    Kernel first_kernel = [](BufferVar<uint> out, Uint seed) { out.write(dispatch_id(), seed + dispatch_id() * 17u); };
    Kernel second_kernel = [](BufferVar<uint> in, BufferVar<uint> out, Uint mask) {
        Uint i = dispatch_id();
        out.write(i, in.read(i) ^ mask);
    };
    const auto caps = ::ComputePipeline<>::capabilities();
    auto first_future = async_compile_kernel(ocarina::move(first_kernel), caps, "runtime-parity-async-first");
    auto second_future = async_compile_kernel(ocarina::move(second_kernel), caps, "runtime-parity-async-second");
    const auto &first = first_future.get();
    const auto &second = second_future.get();
    ::ComputePipeline<> write(first.variant().compute), consume(second.variant().compute);
    array<uint, count> values{};
    for (uint round = 0u; round < 3u; ++round) {
        HardwareExecutor producer, consumer;
        const auto a = first.encode(count, intermediate, 301u + round);
        for (const auto &part : a.parts)
            producer << write.dispatch(part.groups, part.push, a.bindings, a.uniform,
                                       a.arguments, a.address_offset, a.pointers);
        producer.commit();
        consumer.wait(&producer);
        const auto b = second.encode(count, intermediate, output, 0x9a5100ffu + round);
        for (const auto &part : b.parts)
            consumer << consume.dispatch(part.groups, part.push, b.bindings, b.uniform,
                                         b.arguments, b.address_offset, b.pointers);
        consumer.commit().wait();
        require(output.copyToData(values), "failed to read output");
        for (uint i = 0u; i < count; ++i)
            require(values[i] == ((301u + round + i * 17u) ^ (0x9a5100ffu + round)),
                    "asynchronously compiled shaders or executor dependency lost submitted work");
    }
}
}

int main(int argc, char **argv) {
    const auto selected = argc == 3 && std::string_view(argv[1]) == "--case"
                              ? std::string_view(argv[2]) : std::string_view{};
    require(argc == 1 || selected == "compute" || selected == "ray-tracing",
            "usage: test-runtime-parity-extended [--case compute|ray-tracing]");
    if (selected != "compute") {
        const auto caps = trace_capabilities(::ComputePipeline<>::capabilities());
        if (skip_without_feature(has_tracing(caps), "ray tracing")) {
            if (selected == "ray-tracing") return 77;
        } else {
            test_ray_scene_and_clear(caps.software);
            test_accept_all_triangle_queries(caps.software);
        }
    }
    if (selected != "ray-tracing") test_async_compile_and_submission();
    std::cout << "extended runtime parity checks passed" << std::endl;
}
