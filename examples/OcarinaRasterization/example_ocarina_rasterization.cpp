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

    // Vertex stage: POSITION0 -> SV_Position (plus one TEXCOORD varying).
    Kernel vertex = [&](Float3 position) -> Float4 {
        Float4 clip = make_float4(position.x, position.y, position.z, 1.f);
        return clip * vertex_tint;
    };

    // Fragment stage: TEXCOORD0 -> SV_Target0.
    Kernel fragment = [&](Float4 varying) -> Float4 {
        Float4 output = varying * fragment_tint;
        return output;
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
