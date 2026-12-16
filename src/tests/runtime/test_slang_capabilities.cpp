#include "tests/backend_test.h"
#include "core/util/logging.h"
#include "dsl/compiler/compute.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include <iterator>
#include <string_view>

using namespace ocarina;

namespace {
void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "Slang capabilities: " << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

void check_compute_module(const KernelVariant &variant) {
    const auto &module = variant.compute;
    require(module.spirv.size() > 5 && module.spirv.front() == 0x07230203u,
            "Slang returned an invalid compute SPIR-V module");
    require(!module.entryPoint.empty(), "Slang returned an empty compute entry point");
}
}

int main(int argc, char **argv) {
    const auto selected = argc == 3 && std::string_view(argv[1]) == "--case"
                              ? std::string_view(argv[2]) : std::string_view{};
    const bool warp32 = selected == "warp32";
    const bool ray_query = selected == "ray-query";
    require(argc == 1 || selected == "compute" || warp32 || ray_query,
            "usage: test-slang-capabilities [--case compute|warp32|ray-query]");

    // A fresh cache forces Slang to diagnose every kernel on every test run.
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto cache = fs::absolute(ocarina::format(".cache-slang-capabilities-{}", stamp));
    const auto diagnostics_path = cache / "diagnostics.log";
    horizon::core::LoggingOptions logging;
    // Keep fatal compiler diagnostics visible in CTest as well as the file
    // inspected below, including failures before the final file read.
    logging.console = true;
    logging.file_path = diagnostics_path;
    horizon::core::initialize_logging(logging);
    ShaderFiles::instance().set_cache_directory(cache);
    const auto caps = ComputePipeline<>::capabilities();
    if (warp32 && skip_without_feature(supports_warp32(caps), "DSL warp32")) return 77;
    if (ray_query && skip_without_feature(trace_capabilities(caps).ray_query, "ray queries")) return 77;

    if (argc == 1 || selected == "compute") {
        // Texture intrinsics carry Slang's standard-library SPIR-V requirements.
        Kernel texture = [](Texture2DVar input, BufferVar<float4> output) {
            output.write(0u, input.sample(4u, make_float2(0.5f)).as_vec4());
        };
        check_compute_module(compile_kernel(texture, caps, "slang-capabilities-texture").variant());
    }

    if (argc == 1 || warp32) {
        Kernel ballot = [](BufferVar<uint4> output) {
            output.write(0u, warp_active_bit_mask(Bool(true)));
        };
        check_compute_module(compile_kernel(ballot, caps, "slang-capabilities-ballot").variant());
    }

    // Run this case on devices with ray-query support.
    if (ray_query) {
        Kernel trace = [](Var<Accel> accel, BufferVar<TriangleHit> output) {
            Float3 origin = make_float3(0.f);
            Float3 direction = make_float3(0.f, 0.f, 1.f);
            auto ray = make_ray(origin, direction);
            output.write(0u, accel.trace_closest(ray));
        };
        const auto trace_shader = compile_kernel(trace, caps, "slang-capabilities-ray-query", {TraceMode::RayQuery});
        check_compute_module(trace_shader.variant());
        require(trace_shader.execution_mode() == ShaderExecutionMode::ComputeRayQuery,
                "trace shader did not use the ray query path");
    }

    log_flush();
    std::ifstream diagnostics{diagnostics_path};
    const std::string output{std::istreambuf_iterator<char>{diagnostics}, {}};
    size_t compiles = 0;
    for (size_t offset = 0; (offset = output.find("shader SPIR-V cache miss:", offset)) != std::string::npos;
         ++offset) ++compiles;
    require(compiles == (argc == 1 ? 2u : 1u), "kernels did not compile through a fresh Slang session");
    if (output.find("41012") != std::string::npos ||
        output.find("profile implicitly upgraded") != std::string::npos) {
        std::cerr << output;
        require(false, "target profile was implicitly upgraded");
    }
    std::cout << "Slang target capability checks passed" << std::endl;
}
