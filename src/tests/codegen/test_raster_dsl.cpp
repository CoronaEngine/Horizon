#include "ast/function.h"
#include "backends/vulkan_compute/ast_to_slang_source.h"
#include "dsl/dsl.h"

#include <cstdlib>
#include <iostream>

using namespace ocarina;

namespace {

void check(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "raster DSL: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

[[nodiscard]] bool contains(const string &source, const char *needle) {
    return source.find(needle) != string::npos;
}

}// namespace

int main() {
    OC_UNIFORM(Float4, exposure);
    Kernel shader = [&](Float4 input) -> Float4 {
        Float4 output = input * exposure + make_float4(1.f);
        return output;
    };

    const ShaderCompilationContext context{{}, ShaderExecutionMode::Compute, "raster-dsl-test"};
    const auto emitted = AstToSlangSource::generate(*shader.function(), context, false, false);
    std::cout << emitted.source << std::endl;

    check(shader.function()->is_raster(), "non-void Kernel must be a raster kernel");
    check(shader.function()->input_vars().size() == 1u, "input parameter was not marked INPUT");
    check(shader.function()->input_vars().front().var_class() == VarClass::INPUT,
          "input parameter has the wrong VarClass");
    check(shader.function()->uniform_vars().size() == 1u, "uniform was not registered");
    check(shader.function()->uniform_vars().front().var_class() == VarClass::UNIFORM,
          "uniform has the wrong VarClass");
    check(shader.function()->output_var() != nullptr, "return value was not marked OUTPUT");
    check(shader.function()->output_var()->var_class() == VarClass::OUTPUT,
          "output has the wrong VarClass");

    check(contains(emitted.source, "struct OcarinaUniforms"), "missing uniform struct");
    check(contains(emitted.source, "float4 exposure;"), "missing uniform member");
    check(contains(emitted.source, "ConstantBuffer<OcarinaUniforms> oc_uniforms"),
          "missing uniform constant buffer");
    check(contains(emitted.source, "struct OcarinaFragmentInput"), "missing fragment input struct");
    check(contains(emitted.source, "float4 input : TEXCOORD0;"), "missing fragment input semantic");
    check(contains(emitted.source, "struct OcarinaFragmentOutput"), "missing fragment output struct");
    check(contains(emitted.source, ": SV_Target0;"), "missing fragment output semantic");
    check(contains(emitted.source, "[shader(\"fragment\")]"), "missing fragment entry point");
    check(contains(emitted.source, "float4 input = oc_input.input;"), "missing input alias");
    check(contains(emitted.source, "float4 exposure = oc_uniforms.exposure;"), "missing uniform alias");
    check(contains(emitted.source, "oc_output."), "missing output aggregate");
    check(contains(emitted.source, "return oc_output;"), "missing raster return");
    check(!contains(emitted.source, "[shader(\"compute\")]"), "raster source contains compute entry");
    check(!contains(emitted.source, "OCPushConstants"), "raster source contains compute push constants");

    return EXIT_SUCCESS;
}
