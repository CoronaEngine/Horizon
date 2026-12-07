//
// Ocarina rasterization code-generation example.
//
// This example builds a vertex/fragment raster pipeline in the DSL and emits
// both Slang stages. It does not create a pipeline or render anything.
//

#include "backends/vulkan_compute/ast_to_slang_source.h"
#include "dsl/dsl.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

bool write_source(const std::filesystem::path &path, const ocarina::string &source) {
    std::ofstream file{path};
    if (!file) {
        std::cerr << "Ocarina rasterization example: cannot write " << path << '\n';
        return false;
    }
    file << source;
    std::cout << "Wrote " << std::filesystem::absolute(path) << '\n';
    return true;
}

}// namespace

int main(int argc, char **argv) {
    using namespace ocarina;

    // These are declared outside the kernels, so they become uniforms.
    // The names are generated automatically (uniform0, uniform1, ...).
    Float4 vertex_tint;
    Float4 fragment_tint;

    // Both stages are plain Kernels: the body only describes the computation.
    // Which stage it becomes is decided by generate_raster_pipeline() below.
    //
    // Vertex stage: position() writes SV_Position; the return value is the
    // non-SV varying passed to the fragment stage.
    Kernel vertex = [&](Float3 pos) -> Float2 {
        position() = make_float4(pos.x, pos.y, pos.z, 1.f) * vertex_tint;
        return make_float2(pos.x, pos.y);
    };

    // Fragment stage: target() writes SV_Target0, target(1) writes SV_Target1.
    Kernel fragment = [&](Float2 uv) {
        Float4 color = make_float4(uv.x, uv.y, 1.f, 1.f) * fragment_tint;
        target() = color;
        target(1) = make_float4(1.f - color.x, 1.f - color.y, 1.f - color.z, 1.f);
    };

    const ShaderCompilationContext context{{}, ShaderExecutionMode::Compute,
                                           "ocarina-rasterization-example"};
    const auto emitted = AstToSlangSource::generate_raster_pipeline(
        *vertex.function(), *fragment.function(), context, false, false);
    if (emitted.vertex.source.empty() || emitted.fragment.source.empty()) {
        std::cerr << "Ocarina rasterization example: code generation returned no source\n";
        return 1;
    }

    std::cout << "===== Vertex Shader =====\n" << emitted.vertex.source << '\n';
    std::cout << "===== Fragment Shader =====\n" << emitted.fragment.source << '\n';

    const std::filesystem::path base =
        argc > 1 ? std::filesystem::path{argv[1]} : std::filesystem::path{"ocarina_rasterization"};
    const std::filesystem::path vertex_path = base.string() + ".vert.slang";
    const std::filesystem::path fragment_path = base.string() + ".frag.slang";
    if (!write_source(vertex_path, emitted.vertex.source)
        || !write_source(fragment_path, emitted.fragment.source)) {
        return 1;
    }
    return 0;
}
