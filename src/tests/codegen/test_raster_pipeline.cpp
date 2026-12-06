#include "ast/function.h"
#include "backends/vulkan_compute/ast_to_slang_source.h"
#include "dsl/dsl.h"

#include <cstdlib>
#include <iostream>

using namespace ocarina;

namespace {

void check(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "raster pipeline DSL: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

[[nodiscard]] bool contains(const string &source, const char *needle) {
    return source.find(needle) != string::npos;
}

}// namespace

int main() {
    Float4 vertex_uniform;
    Float4 fragment_uniform;

    Kernel vertex = [&](Float3 position) -> Float4 {
        Float4 clip = make_float4(position.x, position.y, position.z, 1.f);
        return clip * vertex_uniform;
    };
    Kernel fragment = [&](Float4 varying) -> Float4 {
        Float4 output = varying * fragment_uniform;
        return output;
    };

    const ShaderCompilationContext context{{}, ShaderExecutionMode::Compute, "raster-pipeline-test"};
    const auto emitted = AstToSlangSource::generate_raster_pipeline(
        *vertex.function(), *fragment.function(), context, false, false);

    std::cout << "===== vertex =====\n" << emitted.vertex.source;
    std::cout << "===== fragment =====\n" << emitted.fragment.source;

    for (const auto *stage : {&emitted.vertex, &emitted.fragment}) {
        check(contains(stage->source, "struct OcarinaUniforms"), "missing shared uniform struct");
        check(contains(stage->source, "float4 uniform0;"), "missing vertex uniform in UBO");
        check(contains(stage->source, "float4 uniform1;"), "missing fragment uniform in UBO");
        check(contains(stage->source, "ConstantBuffer<OcarinaUniforms> oc_uniforms"),
              "missing shared uniform binding");
    }

    check(contains(emitted.vertex.source, "[shader(\"vertex\")]"), "missing vertex entry point");
    check(contains(emitted.vertex.source, "float3 input : POSITION0;"), "missing vertex position input");
    check(contains(emitted.vertex.source, "float4 position : SV_Position;"), "missing clip-position output");
    check(contains(emitted.vertex.source, "float4 varying : TEXCOORD0;"), "missing vertex varying");
    check(contains(emitted.vertex.source, "oc_uniforms.uniform0"),
          "vertex shader does not read its own uniform");
    check(!contains(emitted.vertex.source, "oc_uniforms.uniform1"),
          "vertex shader reads the fragment uniform");

    check(contains(emitted.fragment.source, "[shader(\"fragment\")]"), "missing fragment entry point");
    check(contains(emitted.fragment.source, "float4 input : TEXCOORD0;"), "missing fragment varying input");
    check(contains(emitted.fragment.source, "float4 output : SV_Target0;"), "missing fragment target");
    check(contains(emitted.fragment.source, "oc_uniforms.uniform1"),
          "fragment shader does not read its own uniform");
    check(!contains(emitted.fragment.source, "oc_uniforms.uniform0"),
          "fragment shader reads the vertex uniform");

    return EXIT_SUCCESS;
}
