#include <Horizon.h>
#include "dsl/api/shader.h"
#include OCARINA_SHADER(shaders/stage.slang)
#include "dsl/compiler/compute.h"
#include OCARINA_SHADER(shaders/scale.slang)
#include <iostream>

int main() {
    using namespace ocarina;
    Kernel kernel = [](BufferVar<uint> output, Uint value) {
        output.write(0u, value + 1u);
    };
    Kernel verify = [](BufferVar<uint> input, BufferVar<uint> output) {
        output.write(0u, shader_library::package_math::scaleValue(input.read(0u)));
    };
    const auto caps = ComputePipeline<>::capabilities();
    auto producer = compile_kernel(kernel, caps, "package-producer");
    auto consumer = compile_kernel(verify, caps, "package-consumer");
    ComputePipeline<> write{producer.variant().compute}, check{consumer.variant().compute};
    const auto &words = shader_library::package_stage;
    ComputePipeline<> probe{{.spirv = {words.begin(), words.end()}, .entryPoint = "packageProbe"}};

    using Usage = HardwareBuffer::Usage;
    auto out = HardwareBuffer::deviceLocal(1u, sizeof(uint), Usage::StorageBuffer);
    HardwareBuffer readback(1u, sizeof(uint), Usage::StorageBuffer);
    HardwareBuffer checked(1u, sizeof(uint), Usage::StorageBuffer);
    HardwareExecutor gpu;
    const auto dispatch = [&](auto &pipeline, const auto &args) {
        for (const auto &part : args.parts) {
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        }
    };
    // Submit the standalone stage alongside the two EDSL kernels.
    gpu << probe.dispatch(ktm::uvec3(1), {});
    dispatch(write, producer.encode(1u, out, 41u));
    dispatch(check, consumer.encode(1u, out, checked));
    gpu << out.copyTo(readback);
    gpu.commit().wait();
    uint result{}, next{};
    if (!checked.copyToData(&next, sizeof(next)) || next != 84u) return 1;
    if (!readback.copyToData(&result, sizeof(result))) return 1;
    std::cout << "horizon-edsl-package " << result << '\n';
    return result == 42u ? 0 : 1;
}
