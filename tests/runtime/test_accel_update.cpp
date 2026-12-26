#include "tests/backend_test.h"

#include "core/stl.h"
#include "dsl/dsl.h"
#include "math/transform.h"
#include "tests/runtime/trace_fixture.h"
#include <cmath>
#include <iostream>

using namespace ocarina;

namespace {

void expect(bool cond, const char *message) {
    if (!cond) {
        std::cerr << "[test-accel-update] " << message << std::endl;
        std::exit(1);
    }
}

void expect_near(float actual, float expected, float eps, const char *message) {
    expect(std::abs(actual - expected) <= eps, message);
}

auto get_cube(float x = 1.f, float y = 1.f, float z = 1.f) {
    x *= 0.5f;
    y *= 0.5f;
    z *= 0.5f;
    auto vertices = vector<float3>{
        float3(-x, -y, z),
        float3(x, -y, z),
        float3(-x, y, z),
        float3(x, y, z),
        float3(-x, y, -z),
        float3(x, y, -z),
        float3(-x, -y, -z),
        float3(x, -y, -z),
        float3(-x, y, z),
        float3(x, y, z),
        float3(-x, y, -z),
        float3(x, y, -z),
        float3(-x, -y, z),
        float3(x, -y, z),
        float3(-x, -y, -z),
        float3(x, -y, -z),
        float3(x, -y, z),
        float3(x, y, z),
        float3(x, y, -z),
        float3(x, -y, -z),
        float3(-x, -y, z),
        float3(-x, y, z),
        float3(-x, y, -z),
        float3(-x, -y, -z),
    };
    auto triangles = vector<Triangle>{
        Triangle(0, 1, 3),
        Triangle(0, 3, 2),
        Triangle(6, 5, 7),
        Triangle(4, 5, 6),
        Triangle(10, 9, 11),
        Triangle(8, 9, 10),
        Triangle(13, 14, 15),
        Triangle(13, 12, 14),
        Triangle(18, 17, 19),
        Triangle(17, 16, 19),
        Triangle(21, 22, 23),
        Triangle(20, 21, 23),
    };
    return ocarina::make_pair(vertices, triangles);
}

void expect_hit(const TriangleHit &hit, uint inst_id, uint prim_id, float2 bary, const char *prefix) {
    expect(!hit.is_miss(), prefix);
    expect(hit.inst_id == inst_id, "trace result has unexpected instance id");
    expect(hit.prim_id == prim_id, "trace result has unexpected primitive id");
    expect_near(hit.bary.x, bary.x, 1e-4f, "trace result has unexpected bary.x");
    expect_near(hit.bary.y, bary.y, 1e-4f, "trace result has unexpected bary.y");
}

void expect_miss(const TriangleHit &hit, const char *message) {
    expect(hit.is_miss(), message);
}

// The two test faces have local vertices at +/- .5. Translations are
// multiples of the cell width at each level of the default clipmap.
float2 face_weights(uint prim, float x, float y, float cell) {
    x = (std::floor(x / cell) + .5f) * cell;
    y = (std::floor(y / cell) + .5f) * cell;
    return prim == 0 ? make_float2(.5f - x, x - y) : make_float2(.5f - y, .5f + x);
}

void test_transforms(bool software, bool allow_update) {
    auto [vertices, triangles] = get_cube();
    HardwareExecutor gpu;
    test::NativeAS mesh, tlas;
    SoftwareMeshData cpu_mesh;
    HardwareBuffer mesh_buffer;
    std::vector<float4x4> transforms{make_float4x4(1.f)};
    Accel scene;
    if (software) {
        cpu_mesh = build_software_mesh(vertices, triangles);
        mesh_buffer = HardwareBuffer(cpu_mesh.bytes, test::storage);
        const auto layout = test::software_scene(cpu_mesh, transforms);
        scene = Accel{layout, HardwareBuffer(layout.bytes, test::storage), {&mesh_buffer, 1}};
    } else {
        gpu << mesh.build(HardwareBuffer(vertices, test::storage), HardwareBuffer(triangles, test::storage),
                          test::triangle_range(vertices.size(), triangles.size()));
        gpu << tlas.build(test::instances(mesh, transforms), allow_update);
        scene = Accel{tlas};
    }

    Kernel kernel = [](Var<Accel> accel, Float x, BufferVar<TriangleHit> out) {
        auto ray = make_ray(make_float3(x + .2f, -.1f, 5.f), make_float3(0.f, 0.f, -1.f));
        out.write(0u, accel.trace_closest(ray));
    };
    auto program = compile_kernel(kernel, ComputePipeline<>::capabilities(), "transform-update");
    HardwareBuffer output(1, sizeof(TriangleHit), test::storage);
    auto run = [&](const auto &pipeline) {
        auto record = [&](HardwareExecutor &executor, float x) {
            const auto args = program.encode(1u, scene, x, output);
            for (const auto &part : args.parts)
                executor << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                              args.arguments, args.address_offset, args.pointers);
        };
        auto read_hit = [&] {
            TriangleHit actual{};
            expect(output.copyToData(&actual, sizeof(actual)), "failed to read output");
            return actual;
        };
        auto trace = [&](float x) {
            record(gpu, x);
            gpu.commit().wait();
            return read_hit();
        };
        const auto near_face = software ? face_weights(0, .2f, -.1f, .125f) : make_float2(.3f);
        const auto middle_face = software ? face_weights(0, .2f, -.1f, .25f) : make_float2(.3f);
        expect_hit(trace(0.f), 0u, 0u, near_face, "initial cube transform");
        HardwareExecutor delayed;
        if (!software && allow_update) record(delayed, 0.f);

        auto change_transform = [&](size_t index, float x) {
            transforms[index] = transform::translation<H>(x, 0.f, 0.f);
            if (software) {
                const auto layout = test::software_scene(cpu_mesh, transforms);
                scene = Accel{layout, HardwareBuffer(layout.bytes, test::storage), {&mesh_buffer, 1}};
            } else {
                const auto items = test::instances(mesh, transforms);
                if (allow_update) gpu << tlas.update(items, tlas);
                else gpu << tlas.build(items);
                scene = Accel{tlas};
            }
        };
        change_transform(0, 10.f);
        expect_miss(trace(0.f), "previous position remained visible");
        expect_hit(trace(10.f), 0u, 0u, middle_face, "moved cube transform");
        change_transform(0, 0.f);
        expect_miss(trace(10.f), "stale translated cube");
        expect_hit(trace(0.f), 0u, 0u, near_face, "restored cube transform");

        if (!software && allow_update) {
            // Queue two distinct updates before submission, then replay the
            // first build while another executor still holds the initial TLAS.
            transforms[0] = transform::translation<H>(4.f, 0.f, 0.f);
            auto replay = tlas.update(test::instances(mesh, transforms), tlas);
            auto first = Accel{tlas};
            gpu << replay;
            change_transform(0, 8.f);
            expect_hit(trace(8.f), 0u, 0u, make_float2(.3f), "second queued update");
            scene = first;
            expect_hit(trace(4.f), 0u, 0u, make_float2(.3f), "first queued update lost its input");
            change_transform(0, 12.f);
            expect_hit(trace(12.f), 0u, 0u, make_float2(.3f), "update with retained bindings");
            gpu << replay;
            scene = first;
            expect_hit(trace(4.f), 0u, 0u, make_float2(.3f), "replayed update lost its input");
            delayed.commit().wait();
            expect_hit(read_hit(), 0u, 0u, make_float2(.3f), "recorded trace lost its original TLAS");
            change_transform(0, 0.f);
            expect_hit(trace(0.f), 0u, 0u, make_float2(.3f), "restored after queued updates");
        }

        // The new instance shares the original BLAS. A refit is invalid if
        // the instance count changed or the original build disallowed updates.
        if (!software && !allow_update) {
            bool rejected = false;
            try { (void)tlas.update(test::instances(mesh, transforms), tlas); }
            catch (const std::invalid_argument &) { rejected = true; }
            expect(rejected, "refit accepted a TLAS built without update support");
        }
        transforms.push_back(transform::translation<H>(3.f, 0.f, 0.f));
        if (software) {
            const auto layout = test::software_scene(cpu_mesh, transforms);
            scene = Accel{layout, HardwareBuffer(layout.bytes, test::storage), {&mesh_buffer, 1}};
        } else {
            const auto items = test::instances(mesh, transforms);
            bool rejected = false;
            try { (void)tlas.update(items, tlas); }
            catch (const std::invalid_argument &) { rejected = true; }
            expect(rejected, "refit accepted a changed instance count");
            gpu << tlas.build(items, allow_update);
            scene = Accel{tlas};
        }
        expect_hit(trace(3.f), 1u, 0u, near_face, "shared geometry instance");
        change_transform(1, 4.f);
        expect_hit(trace(0.f), 0u, 0u, near_face, "original instance changed");
        expect_miss(trace(3.f), "stale shared instance");
        expect_hit(trace(4.f), 1u, 0u, near_face, "shared BLAS instance ID or transform");
    };
    const auto &variant = program.variant();
    if (program.execution_mode() == ShaderExecutionMode::RayTracingPipeline) run(RayTracePipeline<>(variant.rays));
    else run(ComputePipeline<>(variant.compute));
}

void test_padded_indices_and_instance_growth(bool software) {
    array<float3, 5> vertices{make_float3(100.f), make_float3(-0.5f, -0.5f, 0.5f),
                            make_float3(0.5f, -0.5f, 0.5f), make_float3(-0.5f, 0.5f, 0.5f),
                            make_float3(0.5f, 0.5f, 0.5f)};
    array<uint4, 3> padded{make_uint4(0u), make_uint4(0u, 1u, 3u, 999u), make_uint4(0u, 3u, 2u, 999u)};
    const std::array transforms{make_float4x4(1.f), transform::translation<H>(10.f, 0.f, 0.f),
                                transform::translation<H>(20.f, 0.f, 0.f)};
    HardwareExecutor gpu;
    Accel scene;
    if (software) {
        std::vector<Triangle> packed;
        for (auto t : std::span{padded}.subspan(1)) packed.emplace_back(t.x, t.y, t.z);
        const auto geometry = build_software_mesh(std::span{vertices}.subspan(1), packed);
        const auto layout = test::software_scene(geometry, transforms);
        scene = Accel{layout, HardwareBuffer(layout.bytes, test::storage),
                      std::array{HardwareBuffer(geometry.bytes, test::storage)}};
    } else {
        HardwareBuffer vb(vertices, test::storage), ib;
        gpu << ib.createDeviceLocal(test::storage, padded.data(), padded.size(), sizeof(uint4));
        auto range = test::triangle_range(4, 2);
        range.vertexOffset = sizeof(float3);
        range.indexOffset = sizeof(uint4);
        range.triangleStride = sizeof(uint4);
        test::NativeAS first, second, tlas;
        gpu << first.build(vb, ib, range);
        range.triangleStride = 8;
        bool rejected = false;
        try { (void)second.build(vb, ib, range); }
        catch (const std::invalid_argument &) { rejected = true; }
        expect(rejected, "accepted overlapping index triples");
        range.triangleStride = 24;
        rejected = false;
        try { (void)second.build(vb, ib, range); }
        catch (const std::out_of_range &) { rejected = true; }
        expect(rejected, "accepted a triangle beyond the index buffer");

        const std::array<uint16_t, 7> shorts{0, 1, 3, 999, 0, 3, 2};
        // A copy source can feed the packing path without direct build-input usage.
        const HardwareBuffer source(shorts, HardwareBuffer::Usage::UniformBuffer);
        range.indexBytes = sizeof(uint16_t);
        range.indexOffset = 0;
        range.triangleStride = 0;
        rejected = false;
        try { (void)second.build(vb, source, range); }
        catch (const std::invalid_argument &) { rejected = true; }
        expect(rejected, "accepted a direct index stream without build-input usage");
        range.triangleStride = 4 * sizeof(uint16_t);
        gpu << second.build(vb, source, range);
        auto items = test::instances(first, transforms);
        gpu << tlas.build(std::span{items}.first(1), true);
        items[1].geometry = second;
        items[2].id = 0; // An explicit zero must override the default instance ordinal.
        gpu << tlas.build(items, true);
        scene = Accel{tlas};
    }
    Kernel kernel = [&scene](BufferVar<TriangleHit> out) {
        Float x = cast<float>(dispatch_id()) * 10.f;
        // Only the second triangle exercises the gap between index triples.
        auto ray = make_ray(make_float3(x - .1f, .2f, 5.f), make_float3(0.f, 0.f, -1.f));
        out.write(dispatch_id(), scene.trace_closest(ray));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "padded-mesh");
    HardwareBuffer output(3, sizeof(TriangleHit), test::storage);
    auto run = [&](const auto &pipeline) {
        const auto args = shader.encode(3u, output);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
    };
    const auto &variant = shader.variant();
    if (shader.execution_mode() == ShaderExecutionMode::RayTracingPipeline) run(RayTracePipeline<>(variant.rays));
    else run(ComputePipeline<>(variant.compute));
    array<TriangleHit, 3> hits{};
    gpu.commit().wait();
    expect(output.copyToData(hits), "failed to read output");
    for (uint i = 0; i < hits.size(); ++i) {
        // The instances at x=0, 10, 20 occupy three different cascades.
        const auto weights = software ? face_weights(1, -.1f, .2f, .125f * float(1u << i)) : make_float2(.3f, .4f);
        expect_hit(hits[i], !software && i == 2 ? 0u : i, 1u, weights, "padded vertex/index range or instance ID");
    }
}

}// namespace

int main() {
    ShaderFiles::instance().set_cache_directory(".cache-accel-update");
    const auto caps = trace_capabilities(::ComputePipeline<>::capabilities());
    if (skip_without_feature(test::has_tracing(caps), "ray tracing")) return 77;
    if (!caps.software) test_transforms(false, false);
    test_transforms(caps.software, true);
    test_padded_indices_and_instance_growth(caps.software);
    return 0;
}
