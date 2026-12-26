#include "ast/function.h"
#include "generator/slang/ast_to_slang_source.h"
#include "dsl/compiler/raster.h"
#include "dsl/compiler/shader_files.h"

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

void check_float_controls(const ShaderModuleCode &module, bool native_fma, bool half_fma) {
    constexpr uint op_fma_khr = 4427u, op_execution_mode = 16u;
    constexpr uint preserve_signed_zero_inf_nan = 4461u, rounding_mode_rte = 4462u;
    bool native = false, rte32 = false, preserve32 = false;
    const auto &words = module.spirv;
    for (size_t i = 5u; i < words.size();) {
        const uint count = words[i] >> 16u, op = words[i] & 0xffffu;
        check(count && count <= words.size() - i, "malformed raster SPIR-V");
        native |= op == op_fma_khr;
        if (op == op_execution_mode && count == 4u && words[i + 3u] == 32u) {
            rte32 |= words[i + 2u] == rounding_mode_rte;
            preserve32 |= words[i + 2u] == preserve_signed_zero_inf_nan;
        }
        i += count;
    }
    check(native == native_fma, "raster FP32 FMA mode was ignored");
    check(rte32 == half_fma && preserve32 == half_fma, "wrong stage-local Half FMA controls");
}

void test_raster_float_controls() {
    // Compile only. The test exercises optional features even on a host without them.
    const auto &files = ShaderFiles::instance();
    SlangShaderCompiler compiler({.builtin_directory = files.runtime_directory() / "slang",
                                  .cache_directory = files.cache_directory(),
                                  .supports_native_float32_fma = true,
                                  .preserve_float32 = true, .preserve_float16 = true,
                                  .rte_widths = 7u, .independent_float32_rounding = true});
    Kernel vertex = [](Float3 pos) -> Float2 {
        position() = make_float4(pos, 1.f);
        return make_float2(fma(pos.x, pos.y, pos.z), pos.y);
    };
    Kernel fragment = [](Float2 uv) {
        Half result = fma(cast<half>(uv.x), cast<half>(uv.y), Half(-1.f));
        target() = make_float4(cast<float>(result), uv.y, 0.f, 1.f);
    };
    const auto &vs = *vertex.function();
    const auto &fs = *fragment.function();
    ShaderCompilationContext context{{}, ShaderExecutionMode::Compute, "raster-fma"};
    // Reuse the same kernels and cache directory to catch stale policy keys.
    for (bool native : {true, false}) {
        context.options.float32_fma_mode = native ? Float32FmaMode::Auto : Float32FmaMode::Software;
        auto program = compiler.compile_raster_program(vs, fs, context);
        check_float_controls(program.modules.at(0), native, false);
        check_float_controls(program.modules.at(1), false, true);
        for (bool is_vertex : {true, false}) {
            auto stage = compiler.compile_pruned_raster_stage(vs, fs, is_vertex, context);
            check_float_controls(stage->link({}).modules.at(0), is_vertex && native, !is_vertex);
        }
    }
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

    auto reject_invalid = [](const auto &vs, const auto &fs, TargetCapabilities caps = {}) {
        try {
            (void)compile_raster(vs, fs, caps);
            check(false, "invalid raster kernel accepted");
        } catch (const std::invalid_argument &) {
        }
    };
    reject_invalid(decltype(vertex){}, fragment);
    reject_invalid(vertex, decltype(fragment){});
    reject_invalid(vertex, fragment, {.maxColorAttachments = 1u});
    Kernel sparse = [](Float2 uv) {
        target(0) = make_float4(uv, 0.f, 1.f);
        target(2) = make_float4(uv, 1.f, 1.f);
    };
    reject_invalid(vertex, sparse);

    // Compile offline against a larger target limit than typical GPUs expose.
    // Both host variants keep the same attachment layout.
    bool flip = false;
    Kernel many = [&](Float2 uv) {
        for (uint32_t i = 0; i < 11u; ++i)
            target(i) = make_float4(uv, float(i), 1.f);
        $if (flip) { target(11u) = make_float4(uv, 1.f, 1.f); }
        $else { target(11u) = make_float4(uv, 0.f, 1.f); };
    };
    const auto multi = compile_raster(vertex, many, {.maxColorAttachments = 12u}, "mrt-layout");
    for (bool value : {false, true}) {
        flip = value;
        check(multi.variant().colorTargetCount == 12u, "pruned raster variant lost its color targets");
    }

    // Neither body records a stage: both are the same Kernel type and the
    // pipeline generator decides which side each one plays. Only the AST shape
    // is validated here.
    check(vertex.function()->has_position_output(), "the vertex body must write position()");
    check(!fragment.function()->has_position_output(), "the fragment body must not write position()");
    check(vertex.function()->has_raster_interface() && fragment.function()->has_raster_interface(),
          "both pipeline stages must expose a raster interface");

    // The vertex ABI is derived from the kernel's input list, so a pipeline does
    // not need a hand-written stride or attribute table.
    const auto layout = vertex_input_layout(*vertex.function());
    check(layout.vertexStride == 12u, "the derived vertex stride must match the inputs");
    check(layout.vertexAttributes.size() == 1u, "every vertex input becomes one attribute");
    check(layout.vertexAttributes[0].location == 0u, "attribute locations follow the input order");
    check(layout.vertexAttributes[0].offset == 0u, "attributes are tightly packed");
    check(layout.vertexAttributes[0].format == ::RasterPipeline<>::VertexFormat::Float3,
          "the attribute format follows the input type");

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

    // Neither descriptor has a nonzero logical Type::size(). Their ABI records
    // are 24 bytes each and the next record begins on a 16-byte boundary.
    ByteBuffer bytes;
    BindlessArray table;
    Kernel resources = [&](Float2 uv) {
        (void)bytes.expression();
        (void)table.expression();
        target() = make_float4(uv.x, uv.y, 0.f, 1.f);
    };
    const auto captures = pipeline_uniform_layout(*vertex.function(), *resources.function());
    check(captures.resource_size == 64u, "two captured raster descriptors require 64 bytes");
    uint32_t expected_offset = 0u;
    for (const auto &field : captures.fields) {
        if (!field.resource) continue;
        check(field.offset == expected_offset, "captured raster descriptors overlap");
        expected_offset += 32u;
    }
    check(expected_offset == 64u, "missing byte buffer or bindless descriptor");
    BindlessArray another_table;
    Kernel capture_vertex = [&](Float4 pos) -> Float4 {
        (void)table.expression();
        position() = pos;
        return pos;
    };
    Kernel capture_fragment = [&](Float4 varying) {
        (void)another_table.expression();
        target() = varying;
    };
    const auto &vs = *capture_vertex.function();
    const auto &fs = *capture_fragment.function();
    const auto &a = vs.captured_resources().front().expression()->variable();
    const auto &b = fs.captured_resources().front().expression()->variable();
    check(a.final_name() == b.final_name(), "the test must exercise colliding local resource names");
    const auto both = pipeline_uniform_layout(vs, fs);
    check(both.fields.size() == 2u && both.fields[0].name != both.fields[1].name,
          "stage-local names must not merge independent resources");
    const auto paired = AstToSlangSource::generate_raster_pipeline(vs, fs, context, false, false);
    const auto vs_load = string{"oc_resources."} + both.fields[0].name;
    const auto fs_load = string{"oc_resources."} + both.fields[1].name;
    check(contains(paired.vertex.source, vs_load.c_str()) && !contains(paired.vertex.source, fs_load.c_str()),
          "vertex stage must read its own captured resource");
    check(contains(paired.fragment.source, fs_load.c_str()) && !contains(paired.fragment.source, vs_load.c_str()),
          "fragment stage must read its own captured resource");
    test_raster_float_controls();
    return EXIT_SUCCESS;
}
