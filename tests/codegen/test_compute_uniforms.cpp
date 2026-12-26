#include "ast/function.h"
#include "generator/slang/ast_to_slang_source.h"
#include "dsl/dsl.h"

#include <cstdlib>
#include <iostream>

using namespace ocarina;

namespace {

void check(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "compute uniforms: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

[[nodiscard]] bool contains(const string &source, const char *needle) {
    return source.find(needle) != string::npos;
}

}// namespace

// The DSL classifies variables the same way for every entry kind: a Var declared
// outside the kernel is a uniform, kernel parameters are inputs, and a returned
// value (raster) or SV semantic is an output. A compute kernel has no return, so
// it only exercises uniforms and inputs.
int main() {
    Float4 tint;
    check(tint.var_class() == VarClass::UNIFORM,
          "a Var declared outside the kernel must be marked UNIFORM");

    Kernel kernel = [&](BufferVar<uint32_t> output) {
        const Uint index = dispatch_idx().x;
        output.write(index, cast<uint32_t>(tint.x));
    };
    check(kernel.function()->is_kernel(), "the lambda must build a kernel");
    check(kernel.function()->has_raster_interface() == false,
          "a compute kernel must not expose a raster interface");
    check(kernel.function()->input_vars().size() == 1u, "kernel parameter was not marked INPUT");
    check(kernel.function()->input_vars().front().var_class() == VarClass::INPUT,
          "kernel parameter has the wrong VarClass");
    check(kernel.function()->uniform_vars().size() == 1u, "the uniform was not registered");
    check(kernel.function()->uniform_vars().front().var_class() == VarClass::UNIFORM,
          "the uniform has the wrong VarClass");
    check(kernel.function()->output_var() == nullptr, "a compute kernel must have no output var");

    const ShaderCompilationContext context{{}, ShaderExecutionMode::Compute, "compute-uniform-test"};
    const auto emitted = AstToSlangSource::generate(*kernel.function(), context, false, false);
    std::cout << emitted.source << std::endl;

    check(contains(emitted.source, "struct OcarinaUniforms"), "missing uniform struct");
    check(contains(emitted.source, "float4 uniform"), "missing generated uniform member");
    check(contains(emitted.source, "[[vk::binding(0, 3)]] ConstantBuffer<OcarinaUniforms>"),
          "Horizon reserves set 3 binding 0 for the uniform block");
    check(!contains(emitted.source, "vk::binding(0, 2)"), "uniforms overlap the storage image table");
    check(contains(emitted.source, "ConstantBuffer<OcarinaUniforms> oc_uniforms"),
          "missing uniform constant buffer");
    check(contains(emitted.source, "= oc_uniforms."), "missing uniform alias load");
    check(!contains(emitted.source, "vk::push_constant]] ConstantBuffer<OcarinaUniforms>"),
          "compute must not put uniforms in push constants");
    check(contains(emitted.source, "[shader(\"compute\")]"), "missing compute entry point");

    return EXIT_SUCCESS;
}
