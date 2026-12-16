#include "dsl/dsl.h"
#include "DisneyOcarina.h"

#include "dsl/arguments/software_scene.h"
#include "math/ktm_bridge.h"

#include <ktm/ktm.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <utility>
#include <vector>

DisneyOcarina::DisneyOcarina(void* native_window)
    : ExampleBase(native_window), display(native_window)
{
    const auto caps = ComputePipeline<>::capabilities();
    constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;
    using ocarina::Float, ocarina::Float2, ocarina::Float3, ocarina::Float4;
    using ocarina::make_float2, ocarina::make_float3, ocarina::make_float4;

    struct Environment {
        ocarina::Texture2D atlas;
        unsigned face_size, levels;
    };
    Environment radiance{{}, 256, 9}, irradiance{{}, 128, 1};

    // Pack the six faces of each DDS mip into a row of a 2D texture.
    const auto assets = std::filesystem::path(__FILE__).parent_path().parent_path() / "assets" / "env";
    for (auto [filename, env] : {std::pair{"bolonga_lod.dds", &radiance}, std::pair{"bolonga_irr.dds", &irradiance}}) {
        std::ifstream file(assets / filename, std::ios::binary);
        file.seekg(148); // Skip the DX10 DDS header to the first RGBA16F face.
        const unsigned side = env->face_size;
        const unsigned atlas_width = 6 * side, atlas_height = 2 * side;
        ocarina::vector<uint64_t> texels(size_t(atlas_width) * atlas_height);
        for (unsigned face = 0; face < 6; ++face) {
            for (unsigned mip = 0; mip < env->levels; ++mip) {
                const unsigned mip_side = side >> mip;
                const unsigned top = 2 * (side - mip_side);
                const size_t row_bytes = size_t(mip_side) * sizeof(uint64_t);
                for (unsigned y = 0; y < mip_side; ++y) {
                    auto* row = texels.data() + size_t(top + y) * atlas_width + face * mip_side;
                    file.read(reinterpret_cast<char*>(row), row_bytes);
                }
            }
        }
        HardwareImage image(HardwareImage::CreateInfo{.width = atlas_width, .height = atlas_height,
            .format = HardwareImage::Format::RGBA16_FLOAT, .linearFiltering = true, .mirroredRepeat = true});
        gpu << image.copyFrom(texels.data());
        env->atlas = ocarina::Texture2D{image};
    }

    // Trace the same indexed sphere at each of the 110 chart positions.
    ocarina::vector<ocarina::float3> positions;
    ocarina::vector<ocarina::Triangle> triangles;
    constexpr int slices = 48, stacks = 24;
    positions.reserve((slices + 1) * (stacks + 1));
    triangles.reserve(2 * slices * stacks);
    for (int y = 0; y <= stacks; ++y)
    {
        const float phi = (static_cast<float>(y) / stacks) * ktm::pi<float>;
        const float sin_phi = ktm::sin(phi);
        const float cos_phi = ktm::cos(phi);

        for (int x = 0; x <= slices; ++x)
        {
            const float theta = (static_cast<float>(x) / slices) * ktm::two_pi<float>;
            positions.push_back(ocarina::make_float3(sin_phi * ktm::cos(theta), cos_phi, sin_phi * ktm::sin(theta)));
        }
    }

    // Match the winding and primitive order of the chart's sphere mesh.
    for (int y = 0; y < stacks; ++y) {
        for (int x = 0; x < slices; ++x) {
            const unsigned top = y * (slices + 1) + x;
            const unsigned bottom = top + slices + 1;
            triangles.emplace_back(top, bottom, top + 1);
            triangles.emplace_back(top + 1, bottom, bottom + 1);
        }
    }
    HardwareBuffer vertex_buffer, index_buffer;
    gpu << vertex_buffer.createDeviceLocal(storage, positions.data(), positions.size(), sizeof(ocarina::float3))
        << index_buffer.createDeviceLocal(storage, triangles.data(), triangles.size(), sizeof(ocarina::Triangle));
    const ocarina::Buffer<ocarina::float3> vertices{vertex_buffer};
    const ocarina::Buffer<ocarina::Triangle> indices{index_buffer};
    std::vector<ktm::fmat4x4> transforms;

    struct Material {
        ocarina::float4 baseColorMetallic;
        float roughness = 0.5f, specular = 0.5f, specularTint = 0.0f, subsurface = 0.0f;
        float anisotropic = 0.0f, sheen = 0.0f, sheenTint = 0.5f, clearcoat = 0.0f;
        float clearcoatGloss = 1.0f;
    };
    constexpr int rows = 10, columns = 11;
    constexpr float radius = 0.42f, spacing = 1.12f;
    ocarina::vector<ocarina::float4> material_data;
    for (int col = 0; col < columns; ++col) {
        const float x = (col - (columns - 1) * 0.5f) * spacing;
        const float t = static_cast<float>(col) / (columns - 1);
        const Material column[rows] = {
            {.baseColorMetallic = {1.00f, 1.00f, 1.00f, 0.f}, .subsurface = t},
            {.baseColorMetallic = {1.00f, 0.86f, 0.12f, t}},
            {.baseColorMetallic = {0.92f, 0.12f, 0.12f, 0.f}, .specular = t},
            {.baseColorMetallic = {0.92f, 0.12f, 0.12f, 0.f}, .specularTint = t},
            {.baseColorMetallic = {0.42f, 0.32f, 0.92f, 0.f}, .roughness = t},
            {.baseColorMetallic = {0.92f, 0.18f, 0.78f, 0.f}, .anisotropic = t},
            {.baseColorMetallic = {0.62f, 0.18f, 0.14f, 0.f}, .sheen = t},
            {.baseColorMetallic = {0.62f, 0.18f, 0.14f, 0.f}, .sheenTint = t},
            {.baseColorMetallic = {0.10f, 0.34f, 0.40f, 0.f}, .clearcoat = t},
            {.baseColorMetallic = {0.10f, 0.34f, 0.40f, 0.f}, .clearcoat = 1.f, .clearcoatGloss = t},
        };
        for (int row = 0; row < rows; ++row) {
            const float y = ((rows - 1) * 0.5f - row) * spacing;
            const auto model = ktm::translate3d(ktm::fvec3(x, y, 0.0f)) * ktm::scale3d(ktm::fvec3(radius));
            transforms.push_back(model);

            // The hit instance indexes four float4s in this same insertion order.
            const auto& material = column[row];
            material_data.push_back(material.baseColorMetallic);
            material_data.push_back(make_float4(material.roughness, material.specular, material.specularTint, material.subsurface));
            material_data.push_back(make_float4(material.anisotropic, material.sheen, material.sheenTint, material.clearcoat));
            material_data.push_back(make_float4(x, y, radius, material.clearcoatGloss));
        }
    }

    HardwareBuffer material_buffer;
    gpu << material_buffer.createDeviceLocal(storage, material_data.data(), material_data.size(), sizeof(ocarina::float4));
    const ocarina::Buffer<ocarina::float4> materials{material_buffer};

    ocarina::Accel chart;
    if (ocarina::trace_capabilities(caps).software) {
        const std::array meshes{ocarina::build_software_mesh(positions, triangles)};
        std::vector<ocarina::SoftwareInstance> instances;
        for (const auto &model : transforms) instances.push_back({0, ocarina::bridge::from_ktm(model)});
        const auto data = ocarina::build_software_scene(meshes, instances);
        std::array<HardwareBuffer, 1> mesh_buffers;
        HardwareBuffer scene_buffer;
        gpu << mesh_buffers[0].createDeviceLocal(storage, meshes[0].bytes.data(), meshes[0].bytes.size(), 1)
            << scene_buffer.createDeviceLocal(storage, data.bytes.data(), data.bytes.size(), 1);
        chart = ocarina::Accel{data, scene_buffer, mesh_buffers};
    } else {
        using Trace = RayTracePipeline<>;
        Trace::AccelerationStructure mesh, tlas;
        const Trace::AccelerationStructure::TriangleRange range{0, 0, sizeof(ocarina::float3),
            uint32_t(positions.size()), uint32_t(triangles.size() * 3)};
        gpu << mesh.build(vertex_buffer, index_buffer, range);
        std::vector<Trace::Instance> instances;
        for (const auto &model : transforms) instances.push_back({mesh, model, uint32_t(instances.size())});
        gpu << tlas.build(instances);
        chart = ocarina::Accel{tlas};
    }

    // Each invocation traces one camera ray and shades the surface it hits.
    ocarina::Kernel trace = [&](ocarina::BufferVar<unsigned> output) {
        ocarina::Uint2 xy = ocarina::dispatch_idx().xy();
        ocarina::Uint2 extent = ocarina::dispatch_dim().xy();
        auto pixel = xy.y * extent.x + xy.x;
        Float3 forward = normalize(-eye_uniform);
        Float3 right = normalize(cross(make_float3(0.f, 1.f, 0.f), forward));
        Float3 up = cross(forward, right);
        Float screen_x = (ocarina::cast<float>(xy.x) + .5f) / ocarina::cast<float>(extent.x) * 2.f - 1.f;
        Float screen_y = 1.f - (ocarina::cast<float>(xy.y) + .5f) / ocarina::cast<float>(extent.y) * 2.f;
        ocarina::Float aspect = ocarina::cast<float>(extent.x) / ocarina::cast<float>(extent.y);
        constexpr float half_fov = .41421356f; // tan(45 degrees / 2)
        auto ray = make_ray(eye_uniform, normalize(forward + half_fov * (right * screen_x * aspect + up * screen_y)));
        auto hit = chart.trace_closest(ray);
        Float3 color = make_float3(.5f);
        $if (hit->is_hit()) {
            auto tri = indices.read(hit->prim_id);
            Float3 local = hit->triangle_lerp(vertices.read(tri.i), vertices.read(tri.j), vertices.read(tri.k));
            ocarina::Uint start = 4u * hit->inst_id;
            Float4 m0 = materials.read(start), m1 = materials.read(start + 1u), m2 = materials.read(start + 2u);
            Float clearcoatGloss = materials.read(start + 3u).w;
            Float3 n = normalize(local), v = -ray->direction();
            Float3 base = pow(m0.xyz(), make_float3(2.2f));
            Float3 tint = base / max(dot(base, make_float3(.3f, .6f, .1f)), .0001f);
            Float3 spec = lerp(m0.w, m1.y * .08f * lerp(m1.z, make_float3(1.f), tint), base);
            Float3 direct = make_float3(0.f);
            Float nl = dot(n, light_uniform), nv = dot(n, v);
            $if ((nl > 0.f) && (nv > 0.f)) {
                // Disney diffuse, anisotropic reflection and clearcoat under the directional light.
                Float metallic = m0.w, roughness = max(.001f, m1.x), subsurface = m1.w;
                Float anisotropy = m2.x, sheen_strength = m2.y, sheen_tint = m2.z, clearcoat = m2.w;
                constexpr float pi = 3.14159265f;
                Float3 h = normalize(v + light_uniform);
                Float nh = max(dot(n, h), 0.f);
                Float lh = clamp(dot(light_uniform, h), 0.f, 1.f);
                Float fl = pow(1.f - nl, 5.f), fv = pow(1.f - nv, 5.f), fh = pow(1.f - lh, 5.f);
                Float fd90 = .5f + 2.f * lh * lh * roughness;
                Float fd = lerp(fl, 1.f, fd90) * lerp(fv, 1.f, fd90);
                Float fss90 = lh * lh * roughness;
                Float fss = lerp(fl, 1.f, fss90) * lerp(fv, 1.f, fss90);
                Float ss = 1.25f * (fss * (1.f / max(nl + nv, .0001f) - .5f) + .5f);
                Float3 sheen = fh * sheen_strength * lerp(sheen_tint, make_float3(1.f), tint);
                Float3 diffuse = (1.f - metallic) * (base / pi * lerp(subsurface, fd, ss) + sheen);

                Float3 tangent = cross(n, make_float3(0.f, 1.f, 0.f));
                $if (dot(tangent, tangent) < .0001f) {
                    tangent = cross(n, make_float3(1.f, 0.f, 0.f));
                };
                tangent = normalize(tangent);
                Float3 bitangent = cross(n, tangent);
                Float aspect = sqrt(1.f - .9f * anisotropy);
                Float ax = max(.001f, roughness * roughness / aspect), ay = max(.001f, roughness * roughness * aspect);
                Float q = sqr(dot(h, tangent) / ax) + sqr(dot(h, bitangent) / ay) + nh * nh;
                Float distribution = 1.f / (pi * ax * ay * q * q);
                auto smith = [&](Float3 w, Float nw) {
                    return 1.f / max(.0001f, nw + sqrt(sqr(dot(w, tangent) * ax) + sqr(dot(w, bitangent) * ay) + nw * nw));
                };
                Float3 reflection = lerp(fh, spec, make_float3(1.f)) * distribution * smith(v, nv) * smith(light_uniform, nl);

                Float a2 = sqr(lerp(clearcoatGloss, .1f, .001f));
                Float coat_d = (a2 - 1.f) / (pi * log(a2) * (1.f + (a2 - 1.f) * nh * nh));
                auto coat_g = [](Float nw) { return 1.f / (nw + sqrt(.0625f + .9375f * nw * nw)); };
                Float coat = .25f * clearcoat * coat_d * lerp(fh, .04f, 1.f) * coat_g(nl) * coat_g(nv);
                direct = 2.f * (diffuse + reflection + coat) * nl;
            };
            // Select a cube face and blend the two neighboring levels of its atlas.
            auto sample_environment = [](const Environment& env, Float3 d, Float mip) -> Float3 {
                Float3 axis = abs(d);
                Float major = max(axis.x, max(axis.y, axis.z));
                Float face;
                Float2 uv;
                $if (axis.x == major) {
                    face = select(d.x > 0.f, 0.f, 1.f);
                    uv = make_float2(select(d.x > 0.f, -d.z, d.z), -d.y);
                }
                $else {
                    $if (axis.y == major) {
                        face = select(d.y > 0.f, 2.f, 3.f);
                        uv = make_float2(d.x, select(d.y > 0.f, d.z, -d.z));
                    }
                    $else {
                        face = select(d.z > 0.f, 4.f, 5.f);
                        uv = make_float2(select(d.z > 0.f, d.x, -d.x), -d.y);
                    };
                };
                uv = .5f * (uv / major + 1.f);
                auto sample_level = [&](Float level) -> Float3 {
                    Float side = float(env.face_size) * exp2(-level);
                    Float2 xy = clamp(uv * side, make_float2(.5f), make_float2(side - .5f));
                    xy += make_float2(face * side, 2.f * (float(env.face_size) - side));
                    return env.atlas.sample(4, xy / make_float2(6.f * env.face_size, 2.f * env.face_size)).as_vec4().xyz();
                };
                Float level = clamp(mip, 0.f, float(env.levels - 1));
                Float lo = floor(level);
                Float3 first = sample_level(lo);
                Float3 second = sample_level(min(lo + 1.f, float(env.levels - 1)));
                return pow(abs(lerp(level - lo, first, second)), make_float3(2.2f));
            };
            Float mip = m1.x * 5.f;
            Float3 reflected = normalize(2.f * nv * n - v);
            Float3 axis = abs(reflected);
            Float major = max(axis.x, max(axis.y, axis.z));
            Float scale = 1.f - exp2(mip) / float(radiance.face_size);
            Float3 lookup = reflected * make_float3(select(axis.x == major, 1.f, scale),
                select(axis.y == major, 1.f, scale), select(axis.z == major, 1.f, scale));
            Float fresnel = pow(1.f - clamp(nv, 0.f, 1.f), 5.f);
            Float3 indirect = base * (1.f - m0.w) * sample_environment(irradiance, n, 0.f) +
                              spec * lerp(fresnel, spec.x, 1.f) * sample_environment(radiance, lookup, mip);
            Float3 lit = direct + indirect;
            Float3 x = max(lit - .004f, make_float3(0.f));
            color = x * (6.2f * x + .5f) / (x * (6.2f * x + 1.7f) + .06f);
        };
        Float3 bytes = clamp(color, 0.f, 1.f) * 255.f + .5f;
        output.write(pixel, ocarina::cast<unsigned>(bytes.x) | (ocarina::cast<unsigned>(bytes.y) << 8u) |
                            (ocarina::cast<unsigned>(bytes.z) << 16u) | 0xff000000u);
    };
    shader = ocarina::compile_kernel(trace, caps, "disney_ocarina");
    const auto &variant = shader.variant();
    if (shader.execution_mode() == ocarina::ShaderExecutionMode::RayTracingPipeline)
        pipeline.emplace<RayTracePipeline<>>(variant.rays);
    else
        pipeline.emplace<ComputePipeline<>>(variant.compute);
    gpu.commit();

    light_direction = ocarina::bridge::from_ktm(ktm::normalize(ktm::fvec3(-0.35f, 0.55f, -0.75f)));
    constexpr float yaw = ktm::pi<float>, pitch = 0.42f * ktm::pi<float>;
    const auto eye = 13.5f * ktm::fvec3(ktm::sin(pitch) * ktm::sin(yaw), ktm::cos(pitch), ktm::sin(pitch) * ktm::cos(yaw));
    camera_position = ocarina::bridge::from_ktm(eye);
}

void DisneyOcarina::run(float)
{
    shader.set(eye_uniform, camera_position);
    shader.set(light_uniform, light_direction);
    const auto args = shader.encode(ocarina::make_uint2(width, height), output_buffer);
    std::visit([&](const auto &active) {
        for (const auto &part : args.parts)
            gpu << active.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                   args.arguments, args.address_offset, args.pointers);
    }, pipeline);
    gpu << output_buffer.copyTo(frame) << display(frame);
    gpu.commit();
}
