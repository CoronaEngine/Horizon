//
// Ocarina rasterization example.
//
// Builds a vertex/fragment raster pipeline in the Ocarina C++ DSL, renders a
// rotating cube through the Ocarina RHI (src/rhi) and presents it to the window.
//
// The Ocarina RHI is compute-first, so the raster backend lives next to it
// (rhi/raster_pipeline.h, rhi/swapchain.h and the Vulkan implementations): a
// raster pipeline owns a graphics pipeline and a render pass, and a swapchain
// owns the presentation images. The frame goes straight from the render target
// into the window, with no CPU readback.
//
// OCARINA_RASTER_SNAPSHOT=<file.png> falls back to an offscreen target so the
// frame can be saved without a visible window.
//

#include "Horizon.h"
#include "core/image/image.h"
#include "dsl/dsl.h"
#include "rhi/context.h"
#include "rhi/raster_pipeline.h"
#include "rhi/swapchain.h"

#include <GLFW/glfw3.h>
#if defined(_WIN32)
#define GLFW_EXPOSE_NATIVE_WIN32
#endif
#include <GLFW/glfw3native.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr int kWidth = 800;
constexpr int kHeight = 600;
constexpr uint32_t kIndexCount = 36u;

// Vertex record consumed by the generated vertex stage, in declaration order:
// float3 position, then float2 uv. The stride must match RasterPipelineDesc.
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

std::array<Vertex, 24> cube_vertices() {
    std::array<Vertex, 24> vertices{};
    size_t cursor = 0u;
    for (size_t face = 0u; face < kCubeFaces.size(); ++face) {
        const float tint = static_cast<float>(face) * 0.18f;
        const std::array<float, 4> corner_v{0.f, 0.f, 1.f, 1.f};
        for (size_t corner = 0u; corner < 4u; ++corner) {
            const auto &position = kCubeCorners[kCubeFaces[face][corner]];
            vertices[cursor++] = Vertex{{position[0], position[1], position[2]},
                                        {tint, corner_v[corner]}};
        }
    }
    return vertices;
}

std::array<uint32_t, 36> cube_indices() {
    std::array<uint32_t, 36> indices{};
    size_t cursor = 0u;
    for (size_t face = 0u; face < kCubeFaces.size(); ++face) {
        const auto base = static_cast<uint32_t>(face * 4u);
        for (const uint32_t offset : {0u, 1u, 2u, 0u, 2u, 3u}) {
            indices[cursor++] = base + offset;
        }
    }
    return indices;
}

// Rotate about y then x so the cube visibly tumbles. Scaling here keeps the
// rotated corners inside the clip volume: the vertex stage maps the unit range
// straight onto clip space because this example carries no per-frame uniforms.
std::array<Vertex, 24> rotate_cube(const std::array<Vertex, 24> &source, float seconds) {
    constexpr float scale = 0.4f;
    const float yaw = seconds * 0.9f;
    const float pitch = seconds * 0.55f;
    const float cy = std::cos(yaw), sy = std::sin(yaw);
    const float cx = std::cos(pitch), sx = std::sin(pitch);
    std::array<Vertex, 24> rotated = source;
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

    // Offscreen fallback (snapshots): a frame image fed from the readback target.
    const void *native_window = glfwGetWin32Window(window);
    HardwareDisplayer display(const_cast<void *>(native_window));
    HardwareImage frame_image{kWidth, kHeight, HardwareImage::Format::RGBA8_SRGB};
    HardwareExecutor executor;
    std::vector<uint8_t> pixels(static_cast<size_t>(kWidth) * kHeight * 4u);

    try {
        Device device = RHIContext::instance().create_device();
        Stream stream = device.create_stream();

        // Both stages are plain Kernels. position() writes SV_Position and the
        // returned value is the varying handed to the fragment stage.
        Kernel vertex = [&](Float3 pos, Float2 uv) -> Float2 {
            // The CPU already rotated and scaled the cube. Vulkan clip space
            // keeps 0 <= z <= w, so remap the unit depth range instead of
            // passing it on.
            position() = make_float4(pos.x, pos.y, pos.z * 0.5f + 0.5f, 1.f);
            return uv;
        };
        // External shader libraries: the fragment stage calls into GLSL, HLSL
        // and Slang sources without the DSL redeclaring them, and reads an HLSL
        // static global. Only the names used here are emitted.
        const std::filesystem::path shader_dir =
            std::filesystem::path(__FILE__).parent_path() / "shaders";
        ExternalShader tint_library{(shader_dir / "face_tint.glsl").string()};
        ExternalShader lighting_library{(shader_dir / "lighting.hlsl").string()};
        ExternalShader pattern_library{(shader_dir / "pattern.slang").string()};
        auto face_tint = tint_library.function<Float3(Float2)>("faceTint");
        auto shade_albedo = lighting_library.function<Float3(Float3, Float3)>("shadeAlbedo");
        auto checker_fade = pattern_library.function<Float(Float2)>("checkerFade");
        auto ambient = lighting_library.variable<Float3>("gAmbient");

        Kernel fragment = [&](Float2 uv) {
            Float3 albedo = face_tint(uv) * checker_fade(uv);
            Float3 normal = make_float3(uv.x * 2.f - 1.f, uv.y * 2.f - 1.f, 1.f);
            target() = make_float4(shade_albedo(albedo, normal) + ambient.get(), 1.f);
        };

        RasterPipelineDesc desc;
        desc.vertex_stride = sizeof(Vertex);
        desc.vertex_attributes = {
            {0u, static_cast<uint32_t>(offsetof(Vertex, position)), VertexFormat::FLOAT3},
            {1u, static_cast<uint32_t>(offsetof(Vertex, uv)), VertexFormat::FLOAT2},
        };
        ocarina::RasterPipeline pipeline =
            ocarina::create_raster_pipeline(device, vertex, fragment, desc, "ocarina_rasterization");

        Texture2D depth = device.create_render_target(make_uint2(kWidth, kHeight), PixelStorage::D32F,
                                                      TextureUsageFlags::DepthStencil, "raster_depth");

        // OCARINA_RASTER_SNAPSHOT=<file.png> renders to an offscreen target and
        // saves it. OCARINA_RASTER_MODE=swapchain|readback|draw overrides the
        // frame path; OCARINA_RASTER_BENCHMARK=<frames> prints the average frame
        // time over that many frames and exits.
        const char *snapshot_env = std::getenv("OCARINA_RASTER_SNAPSHOT");
        const std::string snapshot_path = snapshot_env != nullptr ? snapshot_env : std::string{};
        const char *mode_env = std::getenv("OCARINA_RASTER_MODE");
        std::string frame_mode = mode_env != nullptr ? mode_env : "swapchain";
        if (frame_mode == "full") frame_mode = "swapchain";
        const bool use_swapchain = frame_mode == "swapchain";
        const bool readback_enabled = frame_mode != "draw";
        const char *benchmark_env = std::getenv("OCARINA_RASTER_BENCHMARK");
        const uint32_t benchmark_frames =
            benchmark_env != nullptr ? static_cast<uint32_t>(std::strtoul(benchmark_env, nullptr, 10)) : 0u;

        Swapchain swapchain;
        Texture2D color;
        if (use_swapchain) {
            SwapchainDesc swapchain_desc;
            swapchain_desc.size = make_uint2(kWidth, kHeight);
            swapchain_desc.window_handle = reinterpret_cast<uint64_t>(native_window);
            swapchain = device.create_swapchain(swapchain_desc);
        } else {
            color = device.create_render_target(make_uint2(kWidth, kHeight), PixelStorage::BYTE4,
                                                TextureUsageFlags::RenderTarget, "raster_color");
        }

        const auto source_vertices = cube_vertices();
        const auto indices = cube_indices();
        Buffer<Vertex> vertex_buffer = device.create_buffer<Vertex>(source_vertices.size(), "cube_vertices");
        Buffer<uint32_t> index_buffer = device.create_buffer<uint32_t>(indices.size(), "cube_indices");
        stream << vertex_buffer.upload(source_vertices.data())
               << index_buffer.upload(indices.data())
               << commit();

        const auto benchmark_start = std::chrono::steady_clock::now();
        uint32_t benchmark_count = 0u;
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
            const auto vertices = rotate_cube(source_vertices, animation_time);

            if (use_swapchain) swapchain.acquire();
            const Texture2D &target = use_swapchain ? swapchain.image() : color;
            stream << vertex_buffer.upload(vertices.data())
                   << pipeline.draw(target, depth, vertex_buffer.handle(), index_buffer.handle(), kIndexCount)
                   << commit();

            if (use_swapchain) {
                // The draw must complete before the image is handed to the
                // presentation engine; no CPU readback is involved.
                stream.wait();
                if (!snapshot_path.empty()) swapchain.readback(pixels.data());
                swapchain.present();
            } else {
                stream.wait();
                if (readback_enabled) {
                    stream << color.download_sync(pixels.data()) << commit();
                    executor << frame_image.copyFrom(pixels.data()) << display(frame_image);
                    executor.commit();
                }
            }

            if (benchmark_frames != 0u && ++benchmark_count >= benchmark_frames) {
                const double total_ms = std::chrono::duration<double, std::milli>(
                                            std::chrono::steady_clock::now() - benchmark_start)
                                            .count();
                std::cout << std::format("benchmark mode={} frames={} total={:.1f} ms avg={:.3f} ms fps={:.1f}\n",
                                         frame_mode, benchmark_count, total_ms,
                                         total_ms / benchmark_count,
                                         1000.0 * benchmark_count / total_ms);
                break;
            }
            if (!snapshot_path.empty() && ++frames >= 5u) {
                if (!readback_enabled) {
                    // draw-only mode never fills the host buffer
                    break;
                }
                Image::save_image(snapshot_path, PixelStorage::BYTE4,
                                  make_uint2(kWidth, kHeight), pixels.data());
                std::cout << "Wrote " << snapshot_path << '\n';
                break;
            }
        }
        stream << commit();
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
