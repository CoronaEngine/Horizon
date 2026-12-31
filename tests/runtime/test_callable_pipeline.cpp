#include "tests/runtime/trace_scene_oracle.h"

using namespace ocarina;
using test::require;

int main() {
    HardwareExecutor gpu;
    const auto caps = ComputePipeline<>::capabilities();
    if (!caps.rayPipelineLibrary || !caps.rayTracingPipeline || !trace_capabilities(caps).ray_query) return 77;
    test::Scene scene;
    test::NativeAS mesh, tlas;
    gpu << mesh.build(HardwareBuffer(scene.vertices, test::storage), HardwareBuffer(scene.triangles, test::storage),
                      test::triangle_range(scene.vertices.size(), scene.triangles.size()));
    const auto items = test::instances(mesh, scene.transforms);
    gpu << tlas.build(items, true);
    Accel accel{tlas};
    const uint3 dim = make_uint3(16u, 11u, 2u);
    const auto rays = test::make_test_rays(dim);
    HardwareBuffer input(rays, test::storage), output(uint(rays.size()), sizeof(float), test::storage);
    std::vector<uint32_t> first_main, first_material;
    for (int pass = 0; pass < 3; ++pass) {
        const bool alternate = pass == 1;
        Kernel kernel = [&](Var<Accel> world, BufferVar<Ray> in, BufferVar<float> out) {
            Function::current()->set_ray_callable(alternate ? "float4 ocEvaluate(float4 v) { return v*v+7.f; }"
                                                           : "float4 ocEvaluate(float4 v) { return v*2.f; }");
            Uint i = dispatch_id();
            Float hit = cast<float>(world.trace_occlusion(in.read(i)));
            Float4 shaded = invoke_ray_callable(make_float4(hit + 1.f));
            out.write(i, shaded.x);
        };
        auto program = compile_kernel(kernel, caps, "callable-material");
        require(program.execution_mode() == ShaderExecutionMode::RayTracingPipeline, "expected ray generation");
        const auto &shader = program.variant().rays;
        require(!shader.callable.empty() && !shader.raygen.empty(), "missing shader");
        if (pass == 0) {
            first_main = shader.raygen;
            first_material = shader.callable;
        }
        require(first_main == shader.raygen, "raygen changed with material");
        require((first_material != shader.callable) == alternate, "material cache alias");
        RayTracePipeline<> pipeline(shader);
        const auto args = program.encode(dim, accel, input, output);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu.commit().wait();
        vector<float> values(rays.size());
        require(output.copyToData(values), "readback failed");
        for (size_t i = 0; i < rays.size(); ++i) {
            float x = test::trace_reference(scene, rays[i]).is_miss() ? 1.f : 2.f;
            require(values[i] == (alternate ? x * x + 7.f : x * 2.f), "unexpected callable result");
        }
        std::cout << "pass=" << pass << " rays=" << rays.size() << " checked" << std::endl;
    }
}
