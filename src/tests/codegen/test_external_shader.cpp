//
// External shader libraries: a kernel calls functions and reads a variable that
// live in separate GLSL/HLSL/Slang files. The stage must include each library
// exactly once and emit the calls/names verbatim.
//

#include "ast/function.h"
#include "backends/vulkan_compute/ast_to_slang_source.h"
#include "dsl/dsl.h"

// Generated at build time by ocarina_shader_library from
// codegen/shaders/test_library.hlsl.
#include OCARINA_HLSL(shaders/test_library.hlsl)

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using namespace ocarina;

// Probe: a Var and an external-shader Var created during static initialisation.
namespace {
const char *kProbeSource = "static const float3 gProbe = float3(1.0f, 2.0f, 3.0f);";
ocarina::ExternalShader g_probe_library{"ocarina_embedded/probe.hlsl", kProbeSource};
}

namespace {

void check(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "external shader: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

[[nodiscard]] bool contains(const string &source, const string &needle) {
    return source.find(needle) != string::npos;
}

[[nodiscard]] size_t count(const string &source, const string &needle) {
    size_t occurrences = 0u;
    for (auto pos = source.find(needle); pos != string::npos; pos = source.find(needle, pos + needle.size())) {
        ++occurrences;
    }
    return occurrences;
}

void write_file(const std::filesystem::path &path, const std::string &text) {
    std::ofstream file{path};
    check(static_cast<bool>(file), "cannot create the temporary shader file");
    file << text;
}

}// namespace

int main() {
    // A Var created outside a kernel body (like a uniform) still emits as the
    // external symbol's name once a kernel imports it.
    ocarina::Float3 probe_value = g_probe_library.variable_of<ocarina::Float3>("gProbe");
    std::cerr << "probe uniform created\n";
    // Temporary libraries next to each other so the test is self-contained.
    const auto directory = std::filesystem::temp_directory_path() / "ocarina_external_shader_test";
    std::filesystem::create_directories(directory);
    const auto hlsl_path = (directory / "lighting.hlsl").generic_string();
    const auto glsl_path = (directory / "tint.glsl").generic_string();
    write_file(hlsl_path, R"(
static const float3 gGain = float3(0.5f, 0.75f, 1.0f);
float3 shadeAlbedo(float3 albedo, float3 normal) {
    return albedo * saturate(dot(normal, float3(0.0f, 0.0f, 1.0f)));
}
)");
    write_file(glsl_path, R"(
#version 450
vec3 tint(float2 uv) { return vec3(uv.x, uv.y, 1.0); }
)");

    ExternalShader lighting{hlsl_path};
    ExternalShader tinting{glsl_path};
    check(lighting.include_name() == hlsl_path, "the include path must be the resolved absolute file");
    check(tinting.include_name() == glsl_path, "the GLSL library path was not resolved");

    Kernel kernel = [&](Float2 uv) -> Float4 {
        // The same library is used twice: the stage must include it once.
        Float3 albedo = tinting.call<Float3>("tint", uv) * tinting.call<Float3>("tint", uv);
        Float3 lit = lighting.call<Float3>("shadeAlbedo", albedo, make_float3(0.f, 0.f, 1.f)) *
                     lighting.variable_of<Float3>("gGain");
        return make_float4(lit, 1.f);
    };

    const ShaderCompilationContext context{{}, ShaderExecutionMode::Compute, "external-shader-test"};
    // Native shader sources cannot be validated by the AST checks, so the
    // backend only accepts them on devices with a known warp32 contract.
    const auto emitted = AstToSlangSource::generate(*kernel.function(), context, false, true);
    check(!emitted.source.empty(), "code generation returned no source");

    const string hlsl_include = "#include \"" + hlsl_path + "\"";
    const string glsl_include = "#include \"" + glsl_path + "\"";
    check(contains(emitted.source, hlsl_include), "the HLSL library is missing from the stage");
    check(contains(emitted.source, glsl_include), "the GLSL library is missing from the stage");
    check(count(emitted.source, hlsl_include) == 1u, "the HLSL library was included more than once");
    check(count(emitted.source, glsl_include) == 1u, "the GLSL library was included more than once");

    check(contains(emitted.source, "shadeAlbedo("), "the external function call is missing");
    check(contains(emitted.source, "tint("), "the GLSL function call is missing");
    check(contains(emitted.source, "gGain"), "the external variable reference is missing");
    check(!contains(emitted.source, "float3 gGain"), "the external variable must not be declared by the stage");

    // Library validation happens when the library is created and reports through
    // OC_ERROR, which terminates the process, so it is not exercised here.

    // The generated header exposes the reflected functions and globals with
    // types, so this call is checked by the C++ compiler.
    Kernel probe_kernel = [&](Float2 uv) -> Float4 {
        return make_float4(probe_value, 1.f);
    };
    const auto probe_emitted = AstToSlangSource::generate(*probe_kernel.function(), context, false, true);
    check(contains(probe_emitted.source, "gProbe"), "the external Var outside a kernel must emit its name");
    std::cerr << "probe emits name\n";

    Kernel generated_kernel = [&](Float2 uv) -> Float4 {
        Float3 value = shader_library::test_library_hlsl::scaleTint(uv, 2.f) +
                       shader_library::test_library_hlsl::gTestTint;
        return make_float4(value, 1.f);
    };
    const auto generated = AstToSlangSource::generate(*generated_kernel.function(), context, false, true);
    check(contains(generated.source, "test_library_hlsl.hpp") == false, "generated header must not leak into the stage");
    check(contains(generated.source, "scaleTint("), "the generated-header function call is missing");
    check(contains(generated.source, "gTestTint"), "the generated-header variable reference is missing");
    check(contains(generated.source, "test_library.hlsl"), "the generated header did not include the library");
    check(!contains(generated.source, "float3 gTestTint"), "the generated-header variable must not be declared");

    // The struct is also a DSL type: the generated factory builds the
    // shader-side value and functions take it by value.
    Kernel material_kernel = [&](Float2 uv) -> Float4 {
        // A shader function may return the struct and another take it.
        auto built = shader_library::test_library_hlsl::buildMaterial(Float3(0.5f), 0.25f);
        shader_library::test_library_hlsl::Material material{Float3(0.5f), 0.25f};
        Float3 value = shader_library::test_library_hlsl::shadeMaterial(material, uv) +
                       shader_library::test_library_hlsl::shadeMaterial(built, uv) +
                       shader_library::test_library_hlsl::gTestTint;
        return make_float4(value, 1.f);
    };
    const auto material_emitted =
        AstToSlangSource::generate(*material_kernel.function(), context, false, true);
    check(contains(material_emitted.source, "shadeMaterial("), "the struct parameter call is missing");
    check(contains(material_emitted.source, "Material("), "the struct construction is missing");
    check(contains(material_emitted.source, "buildMaterial("), "the struct-returning call is missing");
    check(!contains(material_emitted.source, "struct Material {"), "the stage must not redeclare the shader struct");
    // A struct declared by the shader arrives as a plain C++ aggregate.
    using Material = shader_library::test_library_hlsl_shader::Material;
    Material material{float3(0.25f, 0.5f, 0.75f), 0.5f};
    check(material.roughness == 0.5f, "the reflected struct must keep its scalar field");
    check(material.albedo.x == 0.25f, "the reflected struct must keep its vector field");
    check(material.albedo.z == 0.75f, "the reflected struct must keep its vector field");

    std::filesystem::remove_all(directory);
    std::cout << emitted.source << std::endl;
    return EXIT_SUCCESS;
}
