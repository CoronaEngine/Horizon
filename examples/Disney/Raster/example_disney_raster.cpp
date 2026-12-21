#include "DisneyRaster.h"

#include OCARINA_SLANG(Disney/Slang/shaders/disney.slang)

#include <ktm/ktm.h>
#include "math/ktm_bridge.h"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <utility>
#include <cstring>
#include <vector>

namespace {

using ocarina_example::RasterMode;

struct Material {
    ktm::fvec3 base_color;
    float metallic = 0.f;
    float roughness = 0.5f;
    float specular = 0.5f;
    float specular_tint = 0.f;
    float subsurface = 0.f;
    float anisotropic = 0.f;
    float sheen = 0.f;
    float sheen_tint = 0.5f;
    float clearcoat = 0.f;
    float clearcoat_gloss = 1.f;
};

Material material_at(int column, int row, bool indirect_draws) {
    // Materials vary by row; the parameter that the column sweeps is `t`.
    const float t = static_cast<float>(column) / 10.f;
    // The indirect examples use the same sweeps as the ray traced scene.
    const float roughness = indirect_draws ? t : 0.15f + 0.75f * t;
    const float sheen = indirect_draws ? 0.f : 0.5f;
    switch (row) {
        case 0: return {{1.00f, 1.00f, 1.00f}, 0.f, 0.5f, 0.5f, 0.f, t};
        case 1: return {{1.00f, 0.86f, 0.12f}, t, 0.5f, 0.5f, 0.f, 0.f};
        case 2: return {{0.92f, 0.12f, 0.12f}, 0.f, 0.5f, t, 0.f, 0.f};
        case 3: return {{0.92f, 0.12f, 0.12f}, 0.f, 0.5f, 0.5f, t, 0.f};
        case 4: return {{0.42f, 0.32f, 0.92f}, 0.f, roughness, 0.5f, 0.f, 0.f};
        case 5: return {{0.92f, 0.18f, 0.78f}, 0.f, 0.5f, 0.5f, 0.f, 0.f, t};
        case 6: return {{0.62f, 0.18f, 0.14f}, 0.f, 0.5f, 0.5f, 0.f, 0.f, 0.f, t};
        case 7: return {{0.62f, 0.18f, 0.14f}, 0.f, 0.5f, 0.5f, 0.f, 0.f, 0.f, sheen, t};
        case 8: return {{0.10f, 0.34f, 0.40f}, 0.f, 0.5f, 0.5f, 0.f, 0.f, 0.f, sheen, 0.f, t};
        default: return {{0.10f, 0.34f, 0.40f}, 0.f, 0.5f, 0.5f, 0.f, 0.f, 0.f, sheen, 0.f, 1.f, t};
    }
}
}// namespace

DisneyRaster::DisneyRaster(void *native_window, RasterMode mode)
    : host_(native_window), mode_(mode) {
    constexpr float radius = 0.42f, spacing = 1.12f;
    const bool indirect_draws = mode_ != RasterMode::Raster;

    // Indirect draws transform a single unit sphere on the GPU. The original
    // direct path stores one world-space vertex range per material.
    std::vector<ocarina::float4> vertices;
    std::vector<uint32_t> indices;
    std::vector<ocarina::float4> materials;
    vertices.reserve((indirect_draws ? 1u : instance_count) * vertices_per_instance);
    indices.reserve(indices_per_instance);
    materials.reserve(static_cast<size_t>(instance_count) * 4u);
    material_clearcoat_.reserve(instance_count);

    const float yaw = ktm::pi<float>, pitch = 0.42f * ktm::pi<float>;
    for (int column = 0; column < columns; ++column) {
        const float x = (static_cast<float>(column) - (columns - 1) * 0.5f) * spacing;
        for (int row = 0; row < rows; ++row) {
            const float y = ((rows - 1) * 0.5f - static_cast<float>(row)) * spacing;
            const Material material = material_at(column, row, indirect_draws);
            if (!indirect_draws) material_clearcoat_.push_back(material.clearcoat > 0.f ? 1u : 0u);
            materials.push_back(ocarina::make_float4(material.base_color.r, material.base_color.g,
                                                     material.base_color.b, material.metallic));
            materials.push_back(ocarina::make_float4(material.roughness, material.specular,
                                                     material.specular_tint, material.subsurface));
            materials.push_back(ocarina::make_float4(material.anisotropic, material.sheen,
                                                     material.sheen_tint, material.clearcoat));
            materials.push_back(ocarina::make_float4(x, y, radius, material.clearcoat_gloss));

            if (indirect_draws && !vertices.empty()) continue;
            for (int stack = 0; stack <= stacks; ++stack) {
                const float phi = static_cast<float>(stack) / stacks * ktm::pi<float>;
                for (int slice = 0; slice <= slices; ++slice) {
                    const float theta = static_cast<float>(slice) / slices * ktm::two_pi<float>;
                    const ktm::fvec3 local(std::sin(phi) * std::cos(theta), std::cos(phi),
                                          std::sin(phi) * std::sin(theta));
                    const ktm::fvec3 point = indirect_draws ? local : ktm::fvec3(x, y, 0.f) + radius * local;
                    vertices.push_back(ocarina::make_float4(point.x, point.y, point.z, 1.f));
                }
            }
        }
    }
    for (int stack = 0; stack < stacks; ++stack) {
        for (int slice = 0; slice < slices; ++slice) {
            const uint32_t top = static_cast<uint32_t>(stack * (slices + 1) + slice);
            const uint32_t bottom = top + static_cast<uint32_t>(slices + 1);
            indices.insert(indices.end(), {top, bottom, top + 1, top + 1, bottom, bottom + 1});
        }
    }

    const ktm::fvec3 eye = 13.5f * ktm::fvec3(std::sin(pitch) * std::sin(yaw), std::cos(pitch),
                                            std::sin(pitch) * std::cos(yaw));
    const ktm::fmat4x4 view = ktm::look_at_lh(eye, ktm::fvec3(0.f), ktm::fvec3(0.f, 1.f, 0.f));
    const ktm::fmat4x4 projection = raster_example::perspective_lh(
        45.f, static_cast<float>(raster_example::width) / static_cast<float>(raster_example::height), 0.1f, 100.f);
    const ktm::fmat4x4 view_projection = projection * view;
    view_projection_value_ = ocarina::float4x4{
        ocarina::make_float4(view_projection[0].x, view_projection[0].y, view_projection[0].z, view_projection[0].w),
        ocarina::make_float4(view_projection[1].x, view_projection[1].y, view_projection[1].z, view_projection[1].w),
        ocarina::make_float4(view_projection[2].x, view_projection[2].y, view_projection[2].z, view_projection[2].w),
        ocarina::make_float4(view_projection[3].x, view_projection[3].y, view_projection[3].z, view_projection[3].w)};
    cam_pos_value_ = ocarina::make_float4(eye.x, eye.y, eye.z, 1.f);
    const ktm::fvec3 light = ktm::normalize(ktm::fvec3(-0.35f, 0.55f, -0.75f));
    light_dir_value_ = ocarina::make_float4(light.x, light.y, light.z, 0.f);

    // Pack the six faces of each DDS mip into a 2D atlas, exactly like the
    // compute and ray traced Disney examples.
    const auto assets = std::filesystem::path(__FILE__).parent_path().parent_path() / "assets" / "env";
    struct EnvironmentLoad { const char *name; unsigned face_size, levels; HardwareImage *atlas; };
    for (auto [filename, face_size, levels, atlas] : {
             EnvironmentLoad{"bolonga_lod.dds", 256u, 9u, &radiance_atlas_},
             EnvironmentLoad{"bolonga_irr.dds", 128u, 1u, &irradiance_atlas_}}) {
        std::ifstream file(assets / filename, std::ios::binary);
        file.seekg(148);// Skip the DX10 DDS header to the first RGBA16F face.
        const unsigned side = face_size;
        const unsigned atlas_width = 6 * side, atlas_height = 2 * side;
        std::vector<uint64_t> texels(size_t(atlas_width) * atlas_height);
        for (unsigned face = 0; face < 6; ++face) {
            for (unsigned mip = 0; mip < levels; ++mip) {
                const unsigned mip_side = side >> mip;
                const unsigned top = 2 * (side - mip_side);
                const size_t row_bytes = size_t(mip_side) * sizeof(uint64_t);
                for (unsigned y = 0; y < mip_side; ++y) {
                    auto *row = texels.data() + size_t(top + y) * atlas_width + face * mip_side;
                    file.read(reinterpret_cast<char *>(row), row_bytes);
                }
            }
        }
        *atlas = HardwareImage(HardwareImage::CreateInfo{
            .width = atlas_width, .height = atlas_height, .format = HardwareImage::Format::RGBA16_FLOAT,
            .linearFiltering = true, .mirroredRepeat = true});
        host_.gpu << atlas->copyFrom(texels.data());
    }

    if (indirect_draws) {
        using Packet = ::RasterPipeline<>::IndexedIndirectPacket;
        const std::vector<Packet> commands(instance_count, Packet{.indexCount = indices_per_instance});
        host_.gpu << command_buffer_.createDeviceLocal(HardwareBuffer::Usage::RasterIndirect, commands.data(),
                                                      commands.size(), sizeof(Packet));
    }
    host_.gpu << vertex_buffer_.createDeviceLocal(HardwareBuffer::Usage::VertexBuffer, vertices.data(),
                                                  vertices.size(), sizeof(ocarina::float4))
              << index_buffer_.createDeviceLocal(HardwareBuffer::Usage::IndexBuffer, indices.data(),
                                                 indices.size(), sizeof(uint32_t))
              << material_buffer_.createDeviceLocal(HardwareBuffer::Usage::StorageBuffer, materials.data(),
                                                    materials.size(), sizeof(ocarina::float4));
    host_.gpu.commit().wait();
    const ocarina::Buffer<ocarina::float4> material_data{material_buffer_};
    const ocarina::Texture2D radiance{radiance_atlas_}, irradiance{irradiance_atlas_};

    const auto shade = [&](const ocarina::Float3 &world, const ocarina::Uint &material_index) {
        const auto schlick = [](auto u) {
            const ocarina::Float m = ocarina::clamp(1.f - u, 0.f, 1.f);
            return m * m * m * m * m;
        };
        const auto mix = [](auto a, auto b, auto t) { return a + (b - a) * t; };
        const auto gtr1 = [&](ocarina::Float n_dot_h, ocarina::Float a) {
            const ocarina::Float a2 = a * a;
            const ocarina::Float t = 1.f + (a2 - 1.f) * n_dot_h * n_dot_h;
            return (a2 - 1.f) / (3.14159265f * ocarina::log(a2) * t);
        };
        const auto gtr2 = [&](ocarina::Float n_dot_h, ocarina::Float h_dot_x, ocarina::Float h_dot_y,
                              ocarina::Float ax, ocarina::Float ay) {
            const ocarina::Float c = h_dot_x / ax;
            const ocarina::Float s = h_dot_y / ay;
            const ocarina::Float d = c * c + s * s + n_dot_h * n_dot_h;
            return 1.f / (3.14159265f * ax * ay * d * d);
        };
        const auto smith = [&](ocarina::Float n_dot_v, ocarina::Float v_dot_x, ocarina::Float v_dot_y,
                               ocarina::Float ax, ocarina::Float ay) {
            const ocarina::Float a = v_dot_x * ax;
            const ocarina::Float b = v_dot_y * ay;
            return 1.f / (n_dot_v + ocarina::sqrt(a * a + b * b + n_dot_v * n_dot_v));
        };
        const auto smith_iso = [&](ocarina::Float n_dot_v, ocarina::Float alpha) {
            const ocarina::Float a = alpha * alpha;
            const ocarina::Float b = n_dot_v * n_dot_v;
            return 1.f / (n_dot_v + ocarina::sqrt(a + b - a * b));
        };
        const auto to_filmic = [](ocarina::Float3 c) {
            c = ocarina::max(ocarina::make_float3(0.f), c - ocarina::make_float3(0.004f));
            return (c * (6.2f * c + ocarina::make_float3(0.5f))) / (c * (6.2f * c + ocarina::make_float3(1.7f)) + ocarina::make_float3(0.06f));
        };
        const ocarina::Uint base = material_index * 4u;
        const ocarina::Float4 mat0 = material_data.read(base, false);
        const ocarina::Float4 mat1 = material_data.read(base + 1u, false);
        const ocarina::Float4 mat2 = material_data.read(base + 2u, false);
        const ocarina::Float4 mat3 = material_data.read(base + 3u, false);

        const ocarina::Float3 centre = ocarina::make_float3(mat3.x, mat3.y, 0.f);
        const ocarina::Float3 normal = ocarina::normalize(world - centre);
        const ocarina::Float3 view = ocarina::normalize(cam_pos_.xyz() - world);
        const ocarina::Float3 light = ocarina::normalize(light_dir_.xyz());

        const ocarina::Float metallic = mat0.w;
        const ocarina::Float roughness = ocarina::clamp(mat1.x, 0.001f, 1.f);
        const ocarina::Float specular = mat1.y;
        const ocarina::Float specular_tint = mat1.z;
        const ocarina::Float3 cd_lin = ocarina::pow(ocarina::abs(mat0.xyz()), ocarina::make_float3(2.2f));
        const ocarina::Float cd_lum = ocarina::dot(cd_lin, ocarina::make_float3(0.3f, 0.6f, 0.1f));
        const ocarina::Float3 c_tint = cd_lin / ocarina::max(cd_lum, 1e-5f);
        const ocarina::Float3 c_spec0 = mix(specular * 0.08f * mix(ocarina::make_float3(1.f), c_tint, specular_tint),
                                             cd_lin, metallic);
        const ocarina::Float n_dot_v = ocarina::dot(normal, view);

        // Select the implementation while building the fragment kernel. Both
        // paths use the same material values and image-based lighting below.
        const auto direct_lighting = [&]() -> ocarina::Float3 {
            if (mode_ == RasterMode::Slang) {
                return ocarina::shader_library::disney_slang::disneyDirect(
                    normal, view, light, cd_lin, c_tint, c_spec0, metallic, mat1, mat2, mat3.w);
            }
            const ocarina::Float subsurface = mat1.w;
            const ocarina::Float anisotropic = mat2.x;
            const ocarina::Float sheen = mat2.y;
            const ocarina::Float sheen_tint = mat2.z;
            const ocarina::Float clearcoat = mat2.w;
            const ocarina::Float clearcoat_gloss = mat3.w;

            const ocarina::Float3 c_sheen = mix(ocarina::make_float3(1.f), c_tint, sheen_tint);

            const ocarina::Float n_dot_l = ocarina::dot(normal, light);
            const ocarina::Float3 half_dir = ocarina::normalize(light + view);
            const ocarina::Float n_dot_h = ocarina::dot(normal, half_dir);
            const ocarina::Float l_dot_h = ocarina::dot(light, half_dir);
            ocarina::Float3 tangent = ocarina::cross(normal, ocarina::make_float3(0.f, 1.f, 0.f));
            if (indirect_draws) {
                $if (ocarina::dot(tangent, tangent) < 1e-4f) {
                    tangent = ocarina::cross(normal, ocarina::make_float3(1.f, 0.f, 0.f));
                };
            }
            const ocarina::Float3 aniso_x = ocarina::normalize(tangent);
            const ocarina::Float3 aniso_y = ocarina::normalize(ocarina::cross(normal, aniso_x));

            const ocarina::Float f_l = schlick(n_dot_l);
            const ocarina::Float f_v = schlick(n_dot_v);
            const ocarina::Float fd90 = 0.5f + 2.f * l_dot_h * l_dot_h * roughness;
            const ocarina::Float fd = mix(1.f, fd90, f_l) * mix(1.f, fd90, f_v);
            const ocarina::Float fss90 = l_dot_h * l_dot_h * roughness;
            const ocarina::Float fss = mix(1.f, fss90, f_l) * mix(1.f, fss90, f_v);
            const ocarina::Float ss = 1.25f * (fss * (1.f / (n_dot_l + n_dot_v) - 0.5f) + 0.5f);

            const ocarina::Float aspect = ocarina::sqrt(1.f - anisotropic * 0.9f);
            const ocarina::Float ax = ocarina::max(0.001f, roughness * roughness / aspect);
            const ocarina::Float ay = ocarina::max(0.001f, roughness * roughness * aspect);
            const ocarina::Float d_spec = gtr2(n_dot_h, ocarina::dot(half_dir, aniso_x), ocarina::dot(half_dir, aniso_y), ax, ay);
            const ocarina::Float f_h = schlick(l_dot_h);
            const ocarina::Float3 f_spec = mix(c_spec0, ocarina::make_float3(1.f), f_h);
            ocarina::Float g_spec = smith(n_dot_l, ocarina::dot(light, aniso_x), ocarina::dot(light, aniso_y), ax, ay);
            g_spec = g_spec * smith(n_dot_v, ocarina::dot(view, aniso_x), ocarina::dot(view, aniso_y), ax, ay);
            const ocarina::Float3 f_sheen = f_h * sheen * c_sheen;

            const ocarina::Float3 diffuse = ((1.f / 3.14159265f) * mix(fd, ss, subsurface) * cd_lin + f_sheen) *
                                            (1.f - metallic);
            ocarina::Float3 specular_part = g_spec * f_spec * d_spec;
            const auto add_clearcoat = [&] {
                const ocarina::Float d_clear = gtr1(n_dot_h, mix(0.1f, 0.001f, clearcoat_gloss));
                const ocarina::Float f_clear = mix(0.04f, 1.f, f_h);
                const ocarina::Float g_clear = smith_iso(n_dot_l, 0.25f) * smith_iso(n_dot_v, 0.25f);
                specular_part += 0.25f * clearcoat * g_clear * f_clear * d_clear;
            };
            // Only direct draws can select a specialized pipeline per sphere.
            if (indirect_draws) {
                $if (clearcoat > 0.f) { add_clearcoat(); }
            } else {
                $if (host_clearcoat_) { add_clearcoat(); }
            }
            return (diffuse + specular_part) * ocarina::clamp(n_dot_l, 0.f, 1.f) * 2.f;
        };
        ocarina::Float3 direct;
        if (mode_ == RasterMode::Edsl) {
            direct = ocarina::make_float3(0.f);
            $if ((n_dot_v > 0.f) && (ocarina::dot(normal, light) > 0.f)) {
                direct = direct_lighting();
            };
        } else {
            // The Slang helper performs its own hemisphere check.
            direct = direct_lighting();
        }

        // Cubemap sampling from the packed atlases: pick the face, then blend
        // the two neighbouring mip levels, like the ray traced example.
        const auto sample_environment = [&](const ocarina::Texture2D &atlas, ocarina::Float face_size,
                                            ocarina::Float levels, ocarina::Float3 d,
                                            ocarina::Float mip) -> ocarina::Float3 {
            const ocarina::Float3 axis = abs(d);
            const ocarina::Float major = max(axis.x, max(axis.y, axis.z));
            ocarina::Float face;
            ocarina::Float2 uv;
            $if (axis.x == major) {
                face = select(d.x > 0.f, 0.f, 1.f);
                uv = ocarina::make_float2(select(d.x > 0.f, -d.z, d.z), -d.y);
            }
            $else {
                $if (axis.y == major) {
                    face = select(d.y > 0.f, 2.f, 3.f);
                    uv = ocarina::make_float2(d.x, select(d.y > 0.f, d.z, -d.z));
                }
                $else {
                    face = select(d.z > 0.f, 4.f, 5.f);
                    uv = ocarina::make_float2(select(d.z > 0.f, d.x, -d.x), -d.y);
                };
            };
            uv = .5f * (uv / major + 1.f);
            const auto sample_level = [&](ocarina::Float level) -> ocarina::Float3 {
                const ocarina::Float side = face_size * exp2(-level);
                ocarina::Float2 xy = clamp(uv * side, ocarina::make_float2(.5f), ocarina::make_float2(side - .5f));
                xy += ocarina::make_float2(face * side, 2.f * (face_size - side));
                return atlas.sample(4, xy / ocarina::make_float2(6.f * face_size, 2.f * face_size)).as_vec4().xyz();
            };
            const ocarina::Float level = clamp(mip, 0.f, levels - 1.f);
            const ocarina::Float lo = floor(level);
            const ocarina::Float3 first = sample_level(lo);
            const ocarina::Float3 second = sample_level(min(lo + 1.f, levels - 1.f));
            return pow(abs(mix(first, second, level - lo)), ocarina::make_float3(2.2f));
        };
        const ocarina::Float env_mip = roughness * 5.f;
        const ocarina::Float3 reflected = normalize(2.f * n_dot_v * normal - view);
        const ocarina::Float3 reflect_axis = abs(reflected);
        const ocarina::Float reflect_major = max(reflect_axis.x, max(reflect_axis.y, reflect_axis.z));
        const ocarina::Float lookup_scale = 1.f - exp2(env_mip) / 256.f;
        const ocarina::Float3 lookup = reflected * ocarina::make_float3(
            select(reflect_axis.x == reflect_major, 1.f, lookup_scale),
            select(reflect_axis.y == reflect_major, 1.f, lookup_scale),
            select(reflect_axis.z == reflect_major, 1.f, lookup_scale));
        ocarina::Float env_fresnel = c_spec0.x;
        if (indirect_draws) env_fresnel = mix(c_spec0.x, 1.f, schlick(n_dot_v));
        const ocarina::Float3 indirect = cd_lin * (1.f - metallic) * sample_environment(irradiance, 128.f, 1.f, normal, 0.f) +
                                         c_spec0 * env_fresnel * sample_environment(radiance, 256.f, 9.f, lookup, env_mip);
        ocarina::target() = ocarina::make_float4(to_filmic(direct + indirect), 1.f);
    };
    if (indirect_draws) {
        ocarina::Kernel vertex = [&](ocarina::Float4 local) -> ocarina::Float4 {
            const ocarina::Uint index = ocarina::draw_id();
            const ocarina::Float4 sphere = material_data.read(index * 4u + 3u, false);
            const ocarina::Float3 world = ocarina::make_float3(sphere.x, sphere.y, 0.f) + sphere.z * local.xyz();
            ocarina::position() = view_projection_ * ocarina::make_float4(world, 1.f);
            return ocarina::make_float4(world, ocarina::cast<float>(index));
        };
        ocarina::Kernel fragment = [&](ocarina::Float4 point) {
            // All vertices of the primitive carry the same small integer.
            // Round away interpolation error before indexing the material.
            const ocarina::Uint index = ocarina::cast<uint32_t>(point.w + 0.5f);
            shade(point.xyz(), index);
        };
        program_ = ocarina::compile_raster(vertex, fragment, ComputePipeline<>::capabilities(),
                                           mode_ == RasterMode::Slang ? "disney_slang" : "disney_edsl");
        pipelines_[0] = ::RasterPipeline<>(program_.variant(), {.blend = ::RasterPipeline<>::Blend::Opaque});
        return;
    }

    ocarina::Kernel vertex = [&](ocarina::Float4 world) -> ocarina::Float3 {
        ocarina::position() = view_projection_ * world;
        return world.xyz();
    };
    ocarina::Kernel fragment = [&](ocarina::Float3 world) { shade(world, material_index_); };
    program_ = ocarina::compile_raster(vertex, fragment, ComputePipeline<>::capabilities(), "disney_raster");
    for (bool clearcoat : {false, true}) {
        host_clearcoat_ = clearcoat;
        pipelines_[clearcoat] = ::RasterPipeline<>(program_.variant(), {.blend = ::RasterPipeline<>::Blend::Opaque});
    }
}

void DisneyRaster::run(float) {
    program_.set(view_projection_, view_projection_value_);
    program_.set(cam_pos_, cam_pos_value_);
    program_.set(light_dir_, light_dir_value_);
    if (mode_ != RasterMode::Raster) {
        const auto args = program_.parameters();
        const ::RasterPipeline<>::DrawInfo draw{.color = host_.color, .depth = host_.depth,
                                                .vertices = vertex_buffer_, .indices = index_buffer_,
                                                .clearColor = {0.5f, 0.5f, 0.5f, 1.f}};
        host_.gpu << pipelines_[0].drawIndexedIndirect({draw, command_buffer_, instance_count},
                                                       args.push, args.bindings, args.uniform,
                                                       args.arguments, args.address_offset, args.pointers);
        raster_example::finish_frame(host_);
        return;
    }
    for (int instance = 0; instance < instance_count; ++instance) {
        const auto &pipeline = pipelines_[material_clearcoat_[instance] != 0u];
        program_.set(material_index_, static_cast<uint32_t>(instance));
        const auto args = program_.parameters();
        const ::RasterPipeline<>::DrawInfo draw{
            host_.color, host_.depth, vertex_buffer_, index_buffer_, indices_per_instance,
            true, instance == 0, {0.5f, 0.5f, 0.5f, 1.f}, 1.f,
            0u,
            static_cast<int32_t>(instance * vertices_per_instance)};
        host_.gpu << pipeline.drawIndexed(draw, args.push, args.bindings, args.uniform);
    }
    raster_example::finish_frame(host_);
}
