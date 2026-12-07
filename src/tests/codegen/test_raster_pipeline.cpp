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

    // Both stages are the same Kernel type; the pipeline generator picks the
    // stage for each position.
    Kernel vertex = [&](Float3 pos) -> Float2 {
        position() = make_float4(pos.x, pos.y, pos.z, 1.f) * vertex_uniform;
        return make_float2(pos.x, pos.y);
    };
    Kernel fragment = [&](Float2 uv) {
        Float4 color = make_float4(uv.x, uv.y, 1.f, 1.f) * fragment_uniform;
        target() = color;
        target(1) = make_float4(1.f - color.x, 1.f - color.y, 1.f - color.z, 1.f);
    };

    // Neither body records a stage: both are the same Kernel type and the
    // pipeline generator decides which side each one plays. Only the AST shape
    // is validated here.
    check(vertex.function()->has_position_output(), "the vertex body must write position()");
    check(!fragment.function()->has_position_output(), "the fragment body must not write position()");
    check(vertex.function()->has_raster_interface() && fragment.function()->has_raster_interface(),
          "both pipeline stages must expose a raster interface");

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
    check(contains(emitted.vertex.source, "float2 varying : TEXCOORD0;"), "missing vertex varying");
    check(contains(emitted.vertex.source, "oc_output.position"), "missing position() assignment");
    check(contains(emitted.vertex.source, "oc_output.varying"), "missing varying return assignment");
    check(contains(emitted.vertex.source, "oc_uniforms.uniform0"),
          "vertex shader does not read its own uniform");
    check(!contains(emitted.vertex.source, "oc_uniforms.uniform1"),
          "vertex shader reads the fragment uniform");

    check(contains(emitted.fragment.source, "[shader(\"fragment\")]"), "missing fragment entry point");
    check(contains(emitted.fragment.source, "float2 input : TEXCOORD0;"), "missing fragment varying input");
    check(contains(emitted.fragment.source, "float4 target0 : SV_Target0;"), "missing target0");
    check(contains(emitted.fragment.source, "float4 target1 : SV_Target1;"), "missing target1 (MRT)");
    check(contains(emitted.fragment.source, "oc_output.target0"), "missing target(0) assignment");
    check(contains(emitted.fragment.source, "oc_output.target1"), "missing target(1) assignment");
    check(contains(emitted.fragment.source, "oc_uniforms.uniform1"),
          "fragment shader does not read its own uniform");
    check(!contains(emitted.fragment.source, "oc_uniforms.uniform0"),
          "fragment shader reads the vertex uniform");

    // The same pair emitted with the indirect-draw ABI the Horizon raster
    // pipeline requires: no vertex attributes, vertices pulled through the root.
    const auto pulled = AstToSlangSource::generate_raster_pipeline(
        *vertex.function(), *fragment.function(), context, false, false,
        AstToSlangSource::RasterVertexInput::Pulled);
    check(contains(pulled.vertex.source, "[[vk::push_constant]] ConstantBuffer<OcarinaRasterRoot> oc_raster;"),
          "pulled vertex stage is missing the indirect-draw root");
    check(contains(pulled.vertex.source, "uint oc_vertex_index : SV_VertexID"),
          "pulled vertex stage is missing SV_VertexID");
    check(contains(pulled.vertex.source, "uint oc_draw_index : SV_DrawIndex"),
          "pulled vertex stage is missing SV_DrawIndex");
    check(contains(pulled.vertex.source, "oc_raster.packets[oc_packet_index]"),
          "pulled vertex stage does not read the draw packet");
    check(contains(pulled.vertex.source, "oc_geometry.indices[oc_element"),
          "pulled vertex stage does not fetch the index buffer");
    check(contains(pulled.vertex.source, "oc_vertex_attribute<float3>"),
          "pulled vertex stage does not fetch attributes");
    check(!contains(pulled.vertex.source, "POSITION0"),
          "pulled vertex stage must not declare vertex attributes");
    check(contains(pulled.fragment.source, "float2 input : TEXCOORD0;"),
          "pulled fragment stage must keep the varying input");

    return EXIT_SUCCESS;
}
