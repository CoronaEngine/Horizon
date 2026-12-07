//
// Ocarina rasterization example.
//
// Builds a vertex/fragment raster pipeline in the Ocarina C++ DSL, emits both
// Slang stages, compiles them at run time and renders a rotating cube through
// the Horizon raster pipeline. Presentation uses the same RHI plumbing as the
// Baseline Ocarina example: HardwareDisplayer, HardwareImage and
// HardwareExecutor.
//
// The generated vertex stage pulls its inputs through the indirect-draw root
// push constants (draw packet, geometry table, vertex addresses), which is the
// ABI RasterPipelineVulkan requires: it issues vkCmdDrawIndirect without vertex
// input bindings.
//

#include "Horizon.h"
#include "backends/vulkan_compute/ast_to_slang_source.h"
#include "core/image/image.h"
#include "dsl/dsl.h"

#include <GLFW/glfw3.h>
#if defined(_WIN32)
#define GLFW_EXPOSE_NATIVE_WIN32
#endif
#include <GLFW/glfw3native.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr int kWidth = 800;
constexpr int kHeight = 600;

// Vertex record consumed by the generated vertex stage, in declaration order:
// float3 position, then float2 uv. The stride must stay a multiple of four.
struct Vertex {
    float position[3];
    float uv[2];
};

constexpr std::array<std::array<float, 3>, 8> kCubeCorners{{
    {{-1.f, -1.f, -1.f}}, {{1.f, -1.f, -1.f}}, {{1.f, 1.f, -1.f}}, {{-1.f, 1.f, -1.f}},
    {{-1.f, -1.f, 1.f}},  {{1.f, -1.f, 1.f}},  {{1.f, 1.f, 1.f}},  {{-1.f, 1.f, 1.f}},
}};

// Four corners per face; uv.x carries the face index so the fragment stage can
// tint every face differently.
constexpr std::array<std::array<int, 4>, 6> kCubeFaces{{
    {{0, 3, 2, 1}}, // -z
    {{4, 5, 6, 7}}, // +z
    {{0, 1, 5, 4}}, // -y
    {{3, 7, 6, 2}}, // +y
    {{0, 4, 7, 3}}, // -x
    {{5, 1, 2, 6}}, // +x
}};

std::vector<Vertex> cube_vertices() {
    std::vector<Vertex> vertices;
    vertices.reserve(kCubeFaces.size() * 4u);
    for (size_t face = 0u; face < kCubeFaces.size(); ++face) {
        const float tint = static_cast<float>(face) * 0.18f;
        const std::array<float, 4> corner_v{0.f, 0.f, 1.f, 1.f};
        for (size_t corner = 0u; corner < 4u; ++corner) {
            const auto &position = kCubeCorners[kCubeFaces[face][corner]];
            vertices.push_back(Vertex{{position[0], position[1], position[2]},
                                      {tint, corner_v[corner]}});
        }
    }
    return vertices;
}

std::vector<uint32_t> cube_indices() {
    std::vector<uint32_t> indices;
    indices.reserve(kCubeFaces.size() * 6u);
    for (size_t face = 0u; face < kCubeFaces.size(); ++face) {
        const auto base = static_cast<uint32_t>(face * 4u);
        for (const uint32_t offset : {0u, 1u, 2u, 0u, 2u, 3u}) {
            indices.push_back(base + offset);
        }
    }
    return indices;
}

// Rotate about y then x so the cube visibly tumbles. Scaling here keeps the
// rotated corners inside the clip volume: the vertex stage maps the unit range
// straight onto clip space because this example carries no per-frame uniforms.
std::vector<Vertex> rotate_cube(const std::vector<Vertex> &source, float seconds) {
    constexpr float scale = 0.4f;
    const float yaw = seconds * 0.9f;
    const float pitch = seconds * 0.55f;
    const float cy = std::cos(yaw), sy = std::sin(yaw);
    const float cx = std::cos(pitch), sx = std::sin(pitch);
    std::vector<Vertex> rotated = source;
    for (Vertex &vertex : rotated) {
        const float x = vertex.position[0];
        const float y = vertex.position[1];
        const float z = vertex.position[2];
        const float yawed_x = cy * x + sy * z;
        const float yawed_z = -sy * x + cy * z;
        vertex.position[0] = scale * yawed_x;
        vertex.position[1] = scale * (cx * y - sx * yawed_z);
        vertex.position[2] = scale * (sx * y + cx * yawed_z);
    }
    return rotated;
}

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

} // namespace

int main(int argc, char **argv) {
    using namespace ocarina;

    if (!glfwInit()) {
        std::cerr << "Ocarina rasterization example: GLFW initialization failed\n";
        return 1;
    }
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_SCALE_FRAMEBUFFER, GLFW_FALSE);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
    GLFWwindow *window = glfwCreateWindow(kWidth, kHeight, "ocarina_rasterization", nullptr, nullptr);
    if (window == nullptr) {
        std::cerr << "Ocarina rasterization example: cannot create a window\n";
        glfwTerminate();
        return 1;
    }

    // Baseline Ocarina plumbing: one displayer, one offscreen target, one executor.
    HardwareDisplayer display(glfwGetWin32Window(window));
    HardwareImage color{kWidth, kHeight, HardwareImage::Format::RGBA8_SRGB};
    HardwareImage depth{kWidth, kHeight, HardwareImage::Format::D32_FLOAT, HardwareImage::Usage::DepthImage};
    HardwareExecutor executor;

    // Both stages are plain Kernels. The vertex stage pulls pos/uv from the
    // indirect-draw root; position() writes SV_Position and the returned value
    // is the varying handed to the fragment stage.
    Kernel vertex = [&](Float3 pos, Float2 uv) -> Float2 {
        // The CPU already rotated and scaled the cube. Vulkan clip space keeps
        // 0 <= z <= w, so remap the unit depth range instead of passing it on.
        position() = make_float4(pos.x, pos.y, pos.z * 0.5f + 0.5f, 1.f);
        return uv;
    };
    Kernel fragment = [&](Float2 uv) {
        target() = make_float4(uv.x, uv.y, 1.f - uv.x, 1.f);
    };

    const ShaderCompilationContext context{{}, ShaderExecutionMode::Compute,
                                           "ocarina-rasterization-example"};
    const auto emitted = AstToSlangSource::generate_raster_pipeline(
        *vertex.function(), *fragment.function(), context, false, false,
        AstToSlangSource::RasterVertexInput::Pulled);
    if (emitted.vertex.source.empty() || emitted.fragment.source.empty()) {
        std::cerr << "Ocarina rasterization example: code generation returned no source\n";
        return 1;
    }

    std::cout << "===== Vertex Shader =====\n" << emitted.vertex.source << '\n';
    std::cout << "===== Fragment Shader =====\n" << emitted.fragment.source << '\n';

    const std::filesystem::path base =
        argc > 1 ? std::filesystem::path{argv[1]} : std::filesystem::path{"ocarina_rasterization"};
    if (!write_source(base.string() + ".vert.slang", emitted.vertex.source)
        || !write_source(base.string() + ".frag.slang", emitted.fragment.source)) {
        return 1;
    }

    try {
        // Compile the generated Slang at run time, then hand the modules to the
        // precompiled-module constructor of the Horizon raster pipeline. Only
        // the SPIR-V target is needed; the default option also compiles HLSL.
        EmbeddedShader::CompilerOption option;
        option.compileSpirV = true;
        option.compileGLSL = false;
        option.compileHLSL = false;
        option.compileDXIL = false;
        option.compileDXBC = false;
        EmbeddedShader::ShaderCodeCompiler vertex_compiler{emitted.vertex.source,
                                                           EmbeddedShader::ShaderStage::VertexShader, option};
        EmbeddedShader::ShaderCodeCompiler fragment_compiler{emitted.fragment.source,
                                                             EmbeddedShader::ShaderStage::FragmentShader, option};
        auto vertex_module = vertex_compiler.getShaderCode(EmbeddedShader::ShaderLanguage::SpirV);
        auto fragment_module = fragment_compiler.getShaderCode(EmbeddedShader::ShaderLanguage::SpirV);
        RasterPipeline<> pipeline{EmbeddedShader::VertexEntry{vertex_module},
                                  EmbeddedShader::FragmentEntry{fragment_module}};
        // Precompiled stages do not describe their attachments, so bind the
        // colour target that receives stage output location 0.
        pipeline.setRenderTarget(0u, color);

        const auto source_vertices = cube_vertices();
        const auto indices = cube_indices();
        std::vector<Vertex> vertices = source_vertices;

        HardwareBuffer vertex_buffer{static_cast<uint32_t>(vertices.size()), uint32_t(sizeof(Vertex)),
                                     HardwareBuffer::Usage::VertexBuffer, vertices.data()};
        HardwareBuffer index_buffer{static_cast<uint32_t>(indices.size()), uint32_t(sizeof(uint32_t)),
                                    HardwareBuffer::Usage::IndexBuffer, indices.data()};
        const RasterPipeline<>::IndirectPacket packet{.vertexCount = static_cast<uint32_t>(indices.size()),
                                                      .instanceCount = 1u};
        HardwareBuffer packets{1u, uint32_t(sizeof(packet)), HardwareBuffer::Usage::RasterIndirect, &packet};

        // OCARINA_RASTER_SNAPSHOT=<file.png> renders a few frames, saves the
        // colour target and exits, which makes the example verifiable without
        // an interactive desktop.
        const char *snapshot_env = std::getenv("OCARINA_RASTER_SNAPSHOT");
        const std::string snapshot_path = snapshot_env != nullptr ? snapshot_env : std::string{};
        uint32_t frames = 0u;

        double previous = glfwGetTime();
        while (!glfwWindowShouldClose(window)) {
            glfwPollEvents();

            const double now = glfwGetTime();
            const double elapsed = now - previous;
            previous = now;
            const auto title = std::format("ocarina_rasterization | {:.1f} FPS | {:.2f} ms",
                                           1.0 / elapsed, elapsed * 1000.0);
            glfwSetWindowTitle(window, title.c_str());

            // Snapshots use a fixed pose so two runs are comparable.
            const float animation_time = snapshot_path.empty() ? static_cast<float>(now) : 1.f;
            vertices = rotate_cube(source_vertices, animation_time);

            // The GPU reads the vertex buffer through device addresses, so the
            // CPU waits for the previous frame before rewriting it.
            executor.wait();
            vertex_buffer.copyFromData(vertices.data(), vertices.size() * sizeof(Vertex));
            vertex_buffer.flushMapped();

            executor << pipeline(vertex_buffer, index_buffer, packets, 1u, HardwareBuffer{}, depth)
                     << display(color);
            executor.commit();

            if (!snapshot_path.empty() && ++frames >= 5u) {
                std::vector<uint8_t> pixels(static_cast<size_t>(kWidth) * kHeight * 4u);
                HardwareBuffer readback{static_cast<uint32_t>(kWidth * kHeight), 4u,
                                        HardwareBuffer::Usage::StorageBuffer};
                executor << color.copyTo(readback);
                executor.commit();
                executor.wait();
                if (!readback.copyToData(pixels.data(), pixels.size())) {
                    throw std::runtime_error("snapshot readback failed");
                }
                ocarina::Image::save_image(snapshot_path, ocarina::PixelStorage::BYTE4,
                                           ocarina::make_uint2(kWidth, kHeight), pixels.data());
                std::cout << "Wrote " << snapshot_path << '\n';
                break;
            }
        }

        pipeline = RasterPipeline<>{};
    } catch (const std::exception &error) {
        std::cerr << "Ocarina rasterization example: " << error.what() << '\n';
        glfwDestroyWindow(window);
        glfwTerminate();
        return 1;
    }

    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}
