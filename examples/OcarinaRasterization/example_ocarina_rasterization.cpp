//
// Ocarina rasterization code-generation example.
//
// This example only builds the DSL/AST and emits Slang source.  It does not
// create a raster pipeline or render anything.
//

#include "backends/vulkan_compute/ast_to_slang_source.h"
#include "dsl/dsl.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

int main(int argc, char **argv) {
    using namespace ocarina;

    // A Var declared outside the kernel is a uniform in the generated shader.
    // Its shader-visible name is generated automatically (uniform0, uniform1...).
    Float4 tint;

    // Non-void Kernel => raster entry point:
    //   parameter -> TEXCOORD input
    //   return value -> SV_Target output
    Kernel fragment = [&](Float4 input) -> Float4 {
        Float4 output = input * tint;
        return output;
    };

    const ShaderCompilationContext context{{}, ShaderExecutionMode::Compute,
                                           "ocarina-rasterization-example"};
    const auto emitted = AstToSlangSource::generate(*fragment.function(), context, false, false);
    if (emitted.source.empty()) {
        std::cerr << "Ocarina rasterization example: code generation returned no source\n";
        return 1;
    }

    std::cout << emitted.source << '\n';

    const std::filesystem::path output =
        argc > 1 ? std::filesystem::path{argv[1]} : std::filesystem::path{"ocarina_rasterization.slang"};
    std::ofstream file{output};
    if (!file) {
        std::cerr << "Ocarina rasterization example: cannot write " << output << '\n';
        return 1;
    }
    file << emitted.source;
    std::cout << "Wrote rasterization Slang to " << std::filesystem::absolute(output) << '\n';
    return 0;
}
