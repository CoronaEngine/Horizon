// The interactive example and the readback benchmark draw the same two cubes.
#include "CubeScene.h"

#include OCARINA_SHADER(shaders/face_tint.glsl)
#include OCARINA_SHADER(shaders/lighting.hlsl)
#include OCARINA_SHADER(shaders/pattern.slang)

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace raster_example {
namespace {

constexpr uint32_t kIndexCount = 36u;
constexpr uint32_t kCubeVertexCount = 24u;

// Vertex record consumed by the generated vertex stage, in declaration order:
// float3 position, then float2 uv. The stride follows the vertex kernel inputs.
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
// straight onto clip space.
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

CubeScene::CubeScene(void *native_window) : host(native_window) {
    using namespace ocarina;
    auto &gpu = host.gpu;

    // A sampled texture: the fragment kernel captures it like the compute
    // examples do, so there is no binding call for it.
    constexpr uint32_t texture_size = 64u;
    std::vector<uint32_t> texels(size_t(texture_size) * texture_size);
    for (uint32_t y = 0; y < texture_size; ++y) {
        for (uint32_t x = 0; x < texture_size; ++x) {
            texels[size_t(y) * texture_size + x] =
                (((x / 8u) + (y / 8u)) & 1u) ? 0xffffffffu : 0xff404040u;
        }
    }
    const HardwareImage albedo(HardwareImage::CreateInfo{
        .width = texture_size, .height = texture_size, .format = HardwareImage::Format::RGBA8_UNORM,
        .linearFiltering = true, .mirroredRepeat = true});
    const Texture2D albedo_texture{albedo};
    const float4 palette_entry = make_float4(1.f, 0.96f, 0.88f, 1.f);
    const float4 palette_entries[2] = {palette_entry, palette_entry};
    HardwareBuffer palette;
    gpu << albedo.copyFrom(texels.data())
        << palette.createDeviceLocal(HardwareBuffer::Usage::StorageBuffer, palette_entries, 2u, sizeof(float4));
    const Buffer<float4> tint_palette{palette};

    // Both stages are plain Kernels. position() writes SV_Position and the
    // returned value is the varying handed to the fragment stage.
    Kernel vertex = [this](Float3 pos, Float2 uv) -> Float2 {
        // The CPU rotated and scaled the cube; the projection (including the
        // clip-space depth remap) comes from the uniform block.
        position() = view_projection * make_float4(pos, 1.f);
        return uv;
    };
    Kernel fragment = [this, albedo_texture, tint_palette](Float2 uv) {
        Float3 albedo = shader_library::face_tint_glsl::faceTint(uv) *
                        shader_library::pattern_slang::checkerFade(uv);
        Float3 normal = make_float3(uv.x * 2.f - 1.f, uv.y * 2.f - 1.f, 1.f);

        // Control statements are ordinary C++ blocks: the macro only declares
        // an RAII guard, so the DSL body runs in the caller's stack (no lambda
        // per statement). uv.x carries the face index (face * 0.18f): recover
        // it for the per-face tweaks below.
        Uint face = cast<uint>(uv.x * (1.f / 0.18f) + 0.5f);

        // $switch / $case / $default: a roughness per cube face.
        Float roughness = 0.35f;
        $switch(face) {
            $case(0u) {
                roughness = 0.28f;
                $break;
            }
            $case(1u) {
                roughness = 0.30f;
                $break;
            }
            $case(2u) {
                roughness = 0.32f;
                $break;
            }
            $case(3u) {
                roughness = 0.34f;
                $break;
            }
            $case(4u) {
                roughness = 0.36f;
                $break;
            }
            $default {
                roughness = 0.38f;
                $break;
            }
        }

        // $for (init; cond; step): the native for header, with the loop
        // variable declared in the init. Average the two palette entries (the
        // buffer stores the same tint twice).
        Float3 palette_tint = make_float3(0.f);
        $for (Uint i = 0u; i < 2u; ++i) {
            palette_tint += tint_palette.read(i, false).xyz();
        }
        palette_tint *= 0.5f;

        // $while: fold the face index into a small exposure ramp.
        Float exposure = 1.f;
        Uint steps = face;
        $while(steps > 0u) {
            exposure *= 1.015f;
            steps -= 1u;
        }

        // $loop with $if / $break: three-step rim gain.
        Float rim = 1.f;
        Uint rim_steps = 0u;
        $loop {
            rim *= 0.995f;
            rim_steps += 1u;
            $if(rim_steps == 3u) {
                $break;
            }
        }

        // $if / $else $if / $else: three contrast bands across every face.
        Float contrast = 0.85f;
        $if(uv.y > 0.66f) {
            contrast = 1.f;
        }
        $else $if(uv.y > 0.33f) {
            contrast = 0.93f;
        }
        $else {
            contrast = 0.85f;
        }

        // sample() records the texture as a captured resource; the draw
        // packs its descriptor with the uniforms automatically.
        Float3 texel = albedo_texture.sample(4, uv).as_vec4().xyz() * palette_tint;

        // Host-condition $if (branch pruning): the condition is a plain
        // C++ bool, not a DSL Var. The generator emits the two bodies as
        // separate Slang branch modules and the runtime links the selected
        // one into the shader variant per condition combination. Toggling
        // `host_contrast_accent` between frames switches the look (warm
        // punchy bands vs. cool smooth bands) with no shader recompilation.
        Float3 accent = make_float3(1.f);
        $if(host_contrast_accent) {
            contrast *= 1.12f;
            accent = make_float3(1.10f, 0.98f, 0.82f) * (0.9f + 0.1f * texel.x);
        }
        $else {
            contrast *= 0.82f;
            accent = make_float3(0.82f, 0.95f, 1.12f) * (0.95f + 0.05f * texel.y);
        }

        // Both calls use the Material type declared by the HLSL library.
        auto material = shader_library::lighting_hlsl::buildMaterial(albedo, roughness);
        Float3 shaded = shader_library::lighting_hlsl::shadeMaterial(material, normal) +
                        shader_library::lighting_hlsl::gAmbient();
        target() = make_float4(shaded * (0.45f + 0.55f * texel * contrast) * accent * exposure * rim, 1.f);
    };

    program = compile_raster(vertex, fragment, ComputePipeline<>::capabilities(), "ocarina_rasterization");

    const auto indices = cube_indices();
    // Two cubes share one vertex and one index buffer. The second draw
    // addresses the second copy with first_index/vertex_offset instead of
    // needing its own buffers.
    // Both copies keep local indices; the second draw shifts them with
    // vertex_offset instead of baking the offset into the index buffer.
    std::vector<uint32_t> both_indices(indices.begin(), indices.end());
    both_indices.insert(both_indices.end(), indices.begin(), indices.end());
    vertex_buffer = HardwareBuffer::deviceLocal(kCubeVertexCount * 2u, sizeof(Vertex),
                                                HardwareBuffer::Usage::VertexBuffer);
    gpu << index_buffer.createDeviceLocal(HardwareBuffer::Usage::IndexBuffer, both_indices.data(),
                                           both_indices.size(), sizeof(uint32_t));
    gpu.commit().wait();
}

void CubeScene::draw(float seconds) {
    using namespace ocarina;
    auto &gpu = host.gpu;

    static const auto source_vertices = cube_vertices();
    const auto rotated = rotate_cube(source_vertices, seconds);
    std::vector<Vertex> vertices(rotated.begin(), rotated.end());
    vertices.insert(vertices.end(), rotated.begin(), rotated.end());

    // The host branch selects a cached shader variant every two seconds.
    host_contrast_accent = (static_cast<uint32_t>(seconds) / 2u) % 2u == 0u;

    // x' = x, y' = y, z' = 0.5 z + 0.5, w' = 1: the remap the vertex shader
    // used to apply inline, now a matrix uniform.
    const ocarina::float4x4 projection_matrix{
        make_float4(1.f, 0.f, 0.f, 0.f),
        make_float4(0.f, 1.f, 0.f, 0.f),
        make_float4(0.f, 0.f, 0.5f, 0.f),
        make_float4(0.f, 0.f, 0.5f, 1.f)};
    // Each draw receives its own snapshot of the projection matrix.
    const ocarina::float4x4 translated{
        make_float4(1.f, 0.f, 0.f, 0.f),
        make_float4(0.f, 1.f, 0.f, 0.f),
        make_float4(0.f, 0.f, 0.5f, 0.f),
        make_float4(0.45f, 0.f, 0.5f, 1.f)};

    auto &pipeline = pipelines[host_contrast_accent];
    if (!pipeline) {
        pipeline.emplace(program.variant(), ::RasterPipeline<>::State{.blend = ::RasterPipeline<>::Blend::Opaque});
    }
    gpu << HardwareBuffer(vertices, HardwareBuffer::Usage::StorageBuffer).copyTo(vertex_buffer);
    ::RasterPipeline<>::DrawInfo info{host.color, host.depth, vertex_buffer, index_buffer, kIndexCount};
    program.set(view_projection, projection_matrix);
    const auto first = program.parameters();
    gpu << pipeline->drawIndexed(info, first.push, first.bindings, first.uniform);
    info.clear = false;
    info.firstIndex = kIndexCount;
    info.vertexOffset = static_cast<int32_t>(kCubeVertexCount);
    program.set(view_projection, translated);
    const auto second = program.parameters();
    gpu << pipeline->drawIndexed(info, second.push, second.bindings, second.uniform);
}

} // namespace raster_example
