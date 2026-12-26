#include "tests/backend_test.h"
#include "tests/codegen/slang_diagnostic_source.h"

#include <cstdlib>
#include <iostream>

using namespace ocarina;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "shared array: " << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

}// namespace

int main() {
    test::SlangDiagnosticSource diagnostic{"shared-array"};
    static constexpr uint width = 32u, height = 8u, lanes = 128u;
    HardwareBuffer values(width * height, sizeof(float4), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer identities(width * height, sizeof(uint4), HardwareBuffer::Usage::StorageBuffer);
    Kernel kernel = [](BufferVar<float4> out_values, BufferVar<uint4> out_identities) {
        SharedArray<float4, lanes> shared_values;
        SharedArray<uint4, lanes> shared_identities;
        Uint lane = thread_idx().y * 16u + thread_idx().x;
        Uint index = dispatch_id();
        Float value = cast<float>(index);
        shared_values.write(lane, make_float4(value, value + 0.5f, -value, 1.f));
        shared_identities.write(lane, make_uint4(index, lane, block_idx().x, 7u));
        synchronize_block();
        Uint next = (lane + 1u) % lanes;
        out_values.write(index, shared_values.read(next));
        out_identities.write(index, shared_identities.read(next));
    };
    kernel.function()->set_block_dim(16u, 8u);
    require(kernel.function()->shared_vars().size() == 2u, "shared allocations missing from AST");
    for (const auto &var : kernel.function()->shared_vars()) {
        require(var.tag() == Variable::Tag::SHARED, "allocation has per-thread storage class");
    }
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "shared-array-neighbor-exchange");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    const auto source = diagnostic.compute_main();
    const auto main = source.find("void main");
    require(main != string::npos, "generated entry point missing");
    for (const auto &var : kernel.function()->shared_vars()) {
        const string declaration = string("groupshared ") +
                                   (var.type()->element() == Type::of<float4>() ? "float4[128u] " : "uint4[128u] ") +
                                   var.final_name() + ";";
        require(source.find(declaration) < main, "shared allocation is not an uninitialized module-scope declaration");
        for (const auto &local : kernel.function()->body()->local_vars()) {
            require(local.uid() != var.uid(), "shared allocation also appears in per-thread locals");
        }
    }
    vector<float4> actual_values(width * height);
    vector<uint4> actual_identities(width * height);
    HardwareExecutor stream;
    for (const auto args = shader.encode(make_uint2(width, height), values, identities); const auto &part : args.parts) {
        stream << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                           args.arguments, args.address_offset, args.pointers);
    }
    stream.commit().wait();
    if (!values.copyToData(actual_values)) throw std::runtime_error("Failed to read values");
    if (!identities.copyToData(actual_identities)) throw std::runtime_error("Failed to read identities");
    for (uint y = 0u; y < height; ++y) {
        for (uint x = 0u; x < width; ++x) {
            uint lane = y * 16u + x % 16u;
            uint next = (lane + 1u) % lanes;
            uint group = x / 16u;
            uint expected_index = (next / 16u) * width + group * 16u + next % 16u;
            auto expected_values = make_float4(float(expected_index), float(expected_index) + 0.5f,
                                               -float(expected_index), 1.f);
            auto expected_identities = make_uint4(expected_index, next, group, 7u);
            require(all(actual_values[y * width + x] == expected_values), "float4 neighbor exchange mismatch");
            require(all(actual_identities[y * width + x] == expected_identities), "uint4 neighbor exchange mismatch");
        }
    }
    Kernel small_kernel = [] { [[maybe_unused]] SharedArray<float4, 4u> data; };
    Kernel large_kernel = [] { [[maybe_unused]] SharedArray<float4, 8u> data; };
    require(small_kernel.function()->hash() != large_kernel.function()->hash(), "shared extent missing from function hash");
    std::cout << "shared float4/uint4 declarations and two-workgroup neighbor exchange passed" << std::endl;
}
