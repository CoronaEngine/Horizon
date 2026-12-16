#include <Horizon.h>
#include "dsl/compiler/compute.h"
#include <iostream>

int main() {
    using namespace ocarina;
    Kernel kernel = [](BufferVar<uint> output, Uint value) {
        output.write(0u, value + 1u);
    };
    auto code = compile_kernel(kernel, ComputePipeline<>::capabilities(), "package-consumer");
    ComputePipeline<> pipeline{code.variant().compute};

    using Usage = HardwareBuffer::Usage;
    auto out = HardwareBuffer::deviceLocal(1u, sizeof(uint), Usage::StorageBuffer);
    HardwareBuffer readback(1u, sizeof(uint), Usage::StorageBuffer);
    HardwareExecutor gpu;
    const auto args = code.encode(1u, out, 41u);
    for (const auto &part : args.parts) {
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    }
    // The Helicon stage reads the very same device allocation, on the same
    // executor, before any host readback or synchronization.
    HardwareBuffer checked(1u, sizeof(uint), Usage::StorageBuffer);
    EmbeddedShader::ArrayProxy<uint32_t> input(out), output(checked);
    EmbeddedShader::CompilerOption options;
    options.compileGLSL = false;
    options.compileHLSL = false;
    ComputePipeline verify([&] { output[0] = input[0] + input[0]; }, ktm::uvec3(1), options);
    gpu << verify(1u) << out.copyTo(readback);
    gpu.commit().wait();
    uint result{}, next{};
    if (!checked.copyToData(&next, sizeof(next)) || next != 84u) return 1;
    if (!readback.copyToData(&result, sizeof(result))) return 1;
    std::cout << "horizon-edsl-package " << result << '\n';
    return result == 42u ? 0 : 1;
}
