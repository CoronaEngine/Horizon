#include <cmath>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <stdexcept>

#include "core/image/image.h"
#include "core/stl.h"
#include "math/base.h"
#include <Horizon.h>
#include "dsl/compiler/compute.h"

using namespace ocarina;

namespace {

constexpr auto storage_buffer = HardwareBuffer::Usage::StorageBuffer;

[[nodiscard]] size_t pixel_index(uint2 res, uint x, uint y) {
    return static_cast<size_t>(y) * res.x + x;
}

[[nodiscard]] bool close_float(float lhs, float rhs, float eps = 1e-5f) {
    return std::abs(lhs - rhs) <= eps;
}

[[nodiscard]] bool equal_float4(float4 lhs, float4 rhs, float eps = 1e-5f) {
    return close_float(lhs.x, rhs.x, eps) &&
           close_float(lhs.y, rhs.y, eps) &&
           close_float(lhs.z, rhs.z, eps) &&
           close_float(lhs.w, rhs.w, eps);
}

[[nodiscard]] float4 make_read_write_source(uint2 res, uint x, uint y) {
    float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(res.x);
    float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(res.y);
    float checker = static_cast<float>(((x * 17u + y * 31u) % 19u)) / 19.f;
    return make_float4(u, v, checker, 0.5f + 0.25f * u - 0.125f * v);
}

[[nodiscard]] float4 transform_read_write(uint x, uint y, float4 value) {
    float parity = static_cast<float>((x ^ y) & 1u) * 0.5f;
    return make_float4(value.z + 0.25f,
                       value.x * 2.f,
                       value.y + parity,
                       value.w + value.x - value.z * 0.5f);
}

[[nodiscard]] float4 make_affine_sample_source(uint2 res, uint x, uint y) {
    float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(res.x);
    float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(res.y);
    return make_float4(0.5f * u + 0.25f * v + 0.1f,
                       -0.125f * u + 0.75f * v + 0.2f,
                       0.33f * u - 0.2f * v + 0.3f,
                       1.f);
}

[[nodiscard]] float4 eval_affine_sample(float2 uv) {
    return make_float4(0.5f * uv.x + 0.25f * uv.y + 0.1f,
                       -0.125f * uv.x + 0.75f * uv.y + 0.2f,
                       0.33f * uv.x - 0.2f * uv.y + 0.3f,
                       1.f);
}

[[nodiscard]] float2 sample_uv(uint index) {
    float gx = static_cast<float>(index % 4u);
    float gy = static_cast<float>(index / 4u);
    return make_float2((gx + 0.35f) / 4.5f,
                       (gy + 0.4f) / 4.7f);
}

void log_pixel_mismatch(const char *label, uint x, uint y, float4 actual, float4 expected) {
    std::cerr << "  FAIL [" << label << "] at (" << x << ", " << y << ")"
              << " expected=(" << expected.x << ", " << expected.y << ", " << expected.z << ", " << expected.w << ")"
              << " actual=(" << actual.x << ", " << actual.y << ", " << actual.z << ", " << actual.w << ")"
              << std::endl;
}

void log_sample_mismatch(const char *label, uint index, float2 uv, float4 actual, float4 expected) {
    std::cerr << "  FAIL [" << label << "] at sample " << index
              << " uv=(" << uv.x << ", " << uv.y << ")"
              << " expected=(" << expected.x << ", " << expected.y << ", " << expected.z << ", " << expected.w << ")"
              << " actual=(" << actual.x << ", " << actual.y << ", " << actual.z << ", " << actual.w << ")"
              << std::endl;
}

int test_texture_param(HardwareExecutor &gpu) {
    std::cout << "=== test_texture_param ===" << std::endl;
    constexpr uint2 res = make_uint2(17u, 11u);
    vector<float4> host_src(res.x * res.y);
    vector<float4> host_dst(res.x * res.y, make_float4(0.f));
    for (uint y = 0; y < res.y; ++y) {
        for (uint x = 0; x < res.x; ++x) {
            host_src[pixel_index(res, x, y)] = make_read_write_source(res, x, y);
        }
    }

    HardwareImage src(res.x, res.y, HardwareImage::Format::RGBA32_FLOAT, HardwareImage::Usage::SampledStorageImage);
    HardwareImage dst(res.x, res.y, HardwareImage::Format::RGBA32_FLOAT, HardwareImage::Usage::SampledStorageImage);
    gpu << src.copyFrom(host_src.data());

    Kernel kernel = [&](Texture2DVar input, Texture2DVar output) {
        Uint2 xy = dispatch_idx().xy();
        Float4 value = input.read<float4>(xy);
        Float parity = cast<float>((xy.x ^ xy.y) & 1u) * 0.5f;
        Float4 transformed = make_float4(value.z + 0.25f,
                                         value.x * 2.f,
                                         value.y + parity,
                                         value.w + value.x - value.z * 0.5f);
        output.write(xy, transformed);
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_texture_param");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(res, src, dst);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    HardwareBuffer readback(dst.transferByteSize(), storage_buffer);
    gpu << dst.copyTo(readback);
    gpu.commit().wait();
    if (!readback.copyToData(host_dst))
        throw std::runtime_error("Texture test readback failed");

    int failures = 0;
    for (uint y = 0; y < res.y; ++y) {
        for (uint x = 0; x < res.x; ++x) {
            float4 expected = transform_read_write(x, y, host_src[pixel_index(res, x, y)]);
            float4 actual = host_dst[pixel_index(res, x, y)];
            if (!equal_float4(actual, expected)) {
                log_pixel_mismatch("texture_param", x, y, actual, expected);
                ++failures;
            }
        }
    }

    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_sampler_selection(HardwareExecutor &gpu) {
    // The same image must support default repeat, point clamp and linear clamp in one kernel.
    const float4 texels[]{make_float4(1.f, 0.f, 11.f, 1.f), make_float4(2.f, 0.f, 12.f, 1.f),
                          make_float4(3.f, 0.f, 13.f, 1.f), make_float4(4.f, 0.f, 14.f, 1.f)};
    const uint ids[]{0x80000001u, 2u, 3u, 0xffffffffu};
    HardwareImage image(2, 2, HardwareImage::Format::RGBA32_FLOAT);
    HardwareImage labels(2, 2, HardwareImage::Format::R32_UINT);
    HardwareBuffer colors(9, sizeof(float4), storage_buffer), integers(2, sizeof(uint4), storage_buffer);
    Buffer<float4> dst{colors};
    Buffer<uint4> raw{integers};
    Kernel kernel = [&](Texture2DVar color, Texture2DVar id) {
        auto center = make_float2(.5f);
        auto edge = make_float2(1.25f, .25f);
        dst.write(0u, color.sample(4u, edge).as_vec4());
        dst.write(1u, color.sample(edge, TextureSampler::PointClamp));
        dst.write(2u, color.sample(center, TextureSampler::LinearClamp));
        dst.write(3u, color.gather<0>(center));
        dst.write(4u, color.gather<2>(center));
        dst.write(5u, color.gather<0>(edge));
        dst.write(6u, color.gather<1>(center));
        dst.write(7u, color.gather<3>(center));
        dst.write(8u, color.sample(edge, TextureSampler::LinearClamp));
        raw.write(0u, id.gather<0, uint4>(center));
        raw.write(1u, id.gather<3, uint4>(center));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "texture_sampler_selection");
    try {
        (void)shader.encode(1u, image, Texture2D{});
        std::cerr << "Unsigned gather accepted an empty texture\n";
        return 1;
    } catch (const std::invalid_argument &) {}
    const ComputePipeline<> pipeline{shader.variant().compute};
    gpu << image.copyFrom(texels) << labels.copyFrom(ids);
    const auto args = shader.encode(1u, image, labels);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    float4 values[9]{};
    uint4 gathered[2]{};
    if (!colors.copyToData(values) || !integers.copyToData(gathered))
        throw std::runtime_error("Sampler readback failed");
    const float4 expected[]{texels[0], texels[1], make_float4(2.5f, 0.f, 12.5f, 1.f),
                            make_float4(3.f, 4.f, 2.f, 1.f), make_float4(13.f, 14.f, 12.f, 11.f),
                            make_float4(4.f, 4.f, 2.f, 2.f), make_float4(0.f), make_float4(1.f), texels[1]};
    int failures = 0;
    for (uint i = 0; i < std::size(expected); ++i)
        if (!equal_float4(values[i], expected[i])) {
            log_pixel_mismatch("sampler_selection", i, 0, values[i], expected[i]);
            ++failures;
        }
    const auto &red = gathered[0];
    const auto &alpha = gathered[1];
    if (red.x != ids[2] || red.y != ids[3] || red.z != ids[1] || red.w != ids[0] ||
        alpha.x || alpha.y || alpha.z || alpha.w) {
        std::cerr << "Incorrect unsigned gather order or precision\n";
        ++failures;
    }
    return failures;
}

int test_host_image_sampler(HardwareExecutor &gpu) {
    std::cout << "=== test_host_image_sampler ===" << std::endl;
    const float2 pixels[]{make_float2(0.25f, 0.5f), make_float2(0.75f, 1.f)};
    auto image = Image::from_data(pixels, make_uint2(2u, 1u));
    // Horizon defaults to point filtering and repeat. Select linear filtering
    // and mirrored repeat explicitly for the original EDSL sampling behavior.
    HardwareImage point(2u, 1u, HardwareImage::Format::RG32_FLOAT);
    HardwareImage linear(HardwareImage::CreateInfo{
        .width = 2u, .height = 1u, .format = HardwareImage::Format::RG32_FLOAT,
        .usage = HardwareImage::Usage::SampledStorageImage, .linearFiltering = true, .mirroredRepeat = true});
    HardwareImage volume(HardwareImage::CreateInfo{
        .width = 2u, .height = 1u, .format = HardwareImage::Format::RG32_FLOAT, .depth = 1u});
    gpu << linear.copyFrom(image.pixel_ptr()) << point.copyFrom(image.pixel_ptr())
        << volume.copyFrom(image.pixel_ptr());
    const Texture2D mirrored{linear}, wrapped{point};
    const Texture3D wrapped3d{volume};
    const auto red = make_float4(0.25f, 0.f, 0.f, 0.f);
    const auto rgba = make_float4(0.25f, 0.5f, 0.75f, 0.125f);
    HardwareImage one(1, 1, HardwareImage::Format::R32_FLOAT);
    HardwareImage four(1, 1, HardwareImage::Format::RGBA32_FLOAT);
    gpu << one.copyFrom(&red.x) << four.copyFrom(&rgba);
    const Texture2D single{one}, color{four};

    // Texel centers are at 0.25 and 0.75. A negative coordinate also
    // distinguishes mirrored repeat from clamping to the nearest edge.
    const auto first = make_float4(0.25f, 0.5f, 0.f, 0.f);
    const auto second = make_float4(0.75f, 1.f, 0.f, 0.f);
    const float4 expected[]{second, first, make_float4(0.375f, 0.625f, 0.f, 0.f), first,
                            second, first, first, second, second, first, first,
                            red, red, red, rgba, rgba, rgba};
    float4 actual[std::size(expected)]{};
    HardwareBuffer results(std::size(expected), sizeof(float4), storage_buffer);
    Buffer<float4> output{results};
    Kernel sample = [&] {
        output.write(0u, mirrored.sample(4, 1.25f, 0.5f).as_vec4());
        output.write(1u, wrapped.sample(4, 1.25f, 0.5f).as_vec4());
        output.write(2u, mirrored.sample(4, 0.375f, 0.5f).as_vec4());
        output.write(3u, wrapped.sample(4, 0.375f, 0.5f).as_vec4());
        output.write(4u, mirrored.sample(4, -0.75f, 0.5f).as_vec4());
        output.write(5u, wrapped.sample(4, -0.75f, 0.5f).as_vec4());
        output.write(6u, wrapped.read<float4>(0u, 0u));
        output.write(7u, mirrored.read<float4>(make_uint2(1u, 0u)));
        output.write(8u, wrapped3d.read<float4>(1u, 0u, 0u));
        output.write(9u, wrapped3d.sample(4, 1.25f, 0.5f, 0.5f).as_vec4());
        output.write(10u, wrapped3d.sample(4, 0.375f, 0.5f, 0.5f).as_vec4());
        output.write(11u, single.sample(4, 0.5f, 0.5f).as_vec4());
        output.write(12u, single.read<float4>(0u, 0u));
        output.write(13u, single.read<float4>(make_int2(0, 0)));
        output.write(14u, color.sample(4, 0.5f, 0.5f).as_vec4());
        output.write(15u, color.read<float4>(0u, 0u));
        output.write(16u, color.read<float4>(make_uint2(0u, 0u)));
    };
    auto shader = compile_kernel(sample, ComputePipeline<>::capabilities(), "test_host_image_sampler");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(1u);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!results.copyToData(actual))
        throw std::runtime_error("Texture test readback failed");
    int failures = 0;
    if (linear.viewInfo().usage != HardwareImage::Usage::SampledStorageImage ||
        point.viewInfo().usage != HardwareImage::Usage::SampledImage) {
        std::cerr << "  FAIL [host_image_sampler] host image access was ignored" << std::endl;
        ++failures;
    }
    for (uint i = 0; i < std::size(expected); ++i) {
        if (!equal_float4(actual[i], expected[i])) {
            log_pixel_mismatch("host_image_sampler", i, 0u, actual[i], expected[i]);
            ++failures;
        }
    }

    try {
        HardwareImage labels(HardwareImage::CreateInfo{
            .width = 1u, .height = 1u, .format = HardwareImage::Format::R32_UINT, .linearFiltering = true});
        Texture2D unexpected{labels};
        std::cerr << "  FAIL [host_image_sampler] accepted linear filtering for uint" << std::endl;
        ++failures;
    } catch (const std::invalid_argument &) {
    }
    return failures;
}

int test_sampled_only_views(HardwareExecutor &gpu) {
    std::cout << "=== test_sampled_only_views ===" << std::endl;
    constexpr uint2 res = make_uint2(2u, 1u);
    HardwareImage colors(res.x, res.y, HardwareImage::Format::RGBA32_FLOAT);
    HardwareImage id_image(res.x, res.y, HardwareImage::Format::R32_UINT);
    HardwareImage volume_image(HardwareImage::CreateInfo{
        .width = 1u, .height = 1u, .format = HardwareImage::Format::RGBA8_SRGB, .depth = 2u});
    Texture2D ids{id_image};
    Texture3D volume{volume_image};
    const float4 pixels[]{make_float4(0.25f, 0.5f, 0.75f, 1.f), make_float4(3.f, 2.f, 1.f, 0.f)};
    const uint labels[]{0xfedcba98u, 0x12345678u};
    const uchar4 slices[]{make_uchar4(255, 0, 0, 255), make_uchar4(0, 255, 0, 255)};
    const float4 linear[]{make_float4(1.f, 0.f, 0.f, 1.f), make_float4(0.f, 1.f, 0.f, 1.f)};
    HardwareBuffer value_buffer(6u, sizeof(float4), storage_buffer);
    HardwareBuffer integer_buffer(4u, sizeof(uint), storage_buffer);
    Buffer<float4> values{value_buffer};
    Buffer<uint> integers{integer_buffer};
    // A parameter that the kernel never accesses can still be left unbound.
    Kernel read = [&](Texture2DVar input, Texture2DVar) {
        Uint2 p = dispatch_idx().xy();
        values.write(p.x, input.read<float4>(p));
        values.write(p.x + 2u, input.read<float4>(p.x, p.y));
        values.write(p.x + 4u, volume.read<float4>(0u, 0u, p.x));
        integers.write(p.x, ids.read<uint>(p));
        integers.write(p.x + 2u, ids.read<uint>(p.x, p.y));
    };
    const ShaderCompileOptions sampled_inputs{.sampled_texture_inputs = true};
    auto shader = compile_kernel(read, ComputePipeline<>::capabilities(), "test_sampled_only_views", sampled_inputs);
    const ComputePipeline<> pipeline{shader.variant().compute};
    float4 actual[6]{};
    uint actual_ids[4]{};
    gpu << colors.copyFrom(pixels) << id_image.copyFrom(labels) << volume_image.copyFrom(slices);
    const auto args = shader.encode(res, colors, Texture2D{});
    if (args.arguments.empty() || !args.uniform.empty())
        throw std::runtime_error("Unexpected default argument placement");
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!value_buffer.copyToData(actual) ||
        !integer_buffer.copyToData(actual_ids))
        throw std::runtime_error("Texture test readback failed");

    int failures = 0;
    for (uint x = 0; x < res.x; ++x) {
        const float4 expected[]{pixels[x], pixels[x], linear[x]};
        for (uint row = 0; row < 3u; ++row) {
            const auto value = actual[row * 2u + x];
            if (!equal_float4(value, expected[row])) {
                log_pixel_mismatch("sampled_only", x, row, value, expected[row]);
                ++failures;
            }
        }
        if (actual_ids[x] != labels[x] || actual_ids[x + 2u] != labels[x]) {
            std::cerr << "  FAIL [sampled_only] incorrect unsigned texel at x=" << x << std::endl;
            ++failures;
        }
    }

    // Exercise both explicit and captured descriptors in the uniform block.
    // Constraining the device limit must leave the same kernel usable via BDA.
    auto caps = ComputePipeline<>::capabilities();
    const ShaderCompileOptions uniform_inputs{.sampled_texture_inputs = true, .prefer_uniform_arguments = true};
    auto uniform_shader = compile_kernel(read, caps, "test_uniform_texture_inputs", uniform_inputs);
    const auto ubo = uniform_shader.encode(res, colors, Texture2D{});
    if (!ubo.arguments.empty() || ubo.uniform.empty() || ubo.uniform.size() % 16u != 0u)
        throw std::runtime_error("Expected a padded uniform argument block");
    caps.maxUniformBytes = static_cast<uint32_t>(ubo.uniform.size() - 1u);
    auto limited = compile_kernel(read, caps, "test_uniform_size_fallback", uniform_inputs);
    const auto fallback = limited.encode(res, colors, Texture2D{});
    if (!fallback.uniform.empty() || fallback.arguments.size() != args.arguments.size())
        throw std::runtime_error("Uniform size limit did not restore address-based arguments");
    const ComputePipeline<> uniform_pipeline{uniform_shader.variant().compute};
    const float4 reversed[]{pixels[1], pixels[0]};
    gpu << colors.copyFrom(reversed);
    for (const auto &part : ubo.parts)
        gpu << uniform_pipeline.dispatch(part.groups, part.push, ubo.bindings, ubo.uniform,
                                         ubo.arguments, ubo.address_offset, ubo.pointers);
    gpu.commit().wait();
    if (!value_buffer.copyToData(actual) || !integer_buffer.copyToData(actual_ids))
        throw std::runtime_error("Uniform texture test readback failed");
    for (uint x = 0; x < res.x; ++x) {
        if (!equal_float4(actual[x], reversed[x]) || !equal_float4(actual[x + 2u], reversed[x]) ||
            !equal_float4(actual[x + 4u], linear[x]) || actual_ids[x] != labels[x] || actual_ids[x + 2u] != labels[x])
            throw std::runtime_error("Uniform texture descriptor patch mismatch");
    }
    gpu << colors.copyFrom(pixels);

    // Reject invalid bindings while encoding, before creating a native GPU command.
    auto reject_binding = [&](const char *label, const auto &program, const auto &...args) {
        try {
            (void)program.encode(1u, args...);
            std::cerr << "  FAIL [" << label << "] accepted an invalid texture binding" << std::endl;
            ++failures;
        } catch (const std::invalid_argument &) {
        }
    };
    reject_binding("empty read", shader, Texture2D{}, Texture2D{});
    Kernel store = [](Texture2DVar output) { output.write(0u, 0u, make_float4(1.f)); };
    auto writer = compile_kernel(store, ComputePipeline<>::capabilities(), "test_invalid_texture_write");
    reject_binding("read-only argument", writer, colors);
    reject_binding("empty argument", writer, Texture2D{});
    HardwareImage depth(res.x, res.y, HardwareImage::Format::D32_FLOAT, HardwareImage::Usage::DepthImage);
    reject_binding("depth attachment", writer, depth);
    HardwareImage sampled_volume(HardwareImage::CreateInfo{
        .width = 1u, .height = 1u, .format = HardwareImage::Format::RGBA32_FLOAT, .depth = 2u});
    Kernel store_volume = [](Texture3DVar output) { output.write(0u, 0u, 0u, make_float4(1.f)); };
    auto volume_writer = compile_kernel(store_volume, ComputePipeline<>::capabilities(), "test_invalid_volume_write");
    reject_binding("empty volume", volume_writer, Texture3D{});
    reject_binding("read-only volume", volume_writer, sampled_volume);
    reject_binding("sRGB volume", volume_writer, volume);
    Kernel store_ids = [&] { ids.write(make_uint2(0u), 1u); };
    auto id_writer = compile_kernel(store_ids, ComputePipeline<>::capabilities(), "test_read_only_uint_write");
    reject_binding("read-only uint capture", id_writer);

    // A write to one caller argument must not turn a shared reader into a writer.
    Kernel combine = [](Texture2DVar dst, Texture2DVar src) {
        Callable load = [](Texture2DVar image) -> Float4 {
            return image.read<float4>(0u, 0u);
        };
        Float4 a = load(Texture2DVar{dst.expression()});
        Float4 b = load(Texture2DVar{src.expression()});
        dst.write(0u, 0u, a + b);
    };
    auto add = compile_kernel(combine, ComputePipeline<>::capabilities(), "test_shared_texture_reader", sampled_inputs);
    const ComputePipeline<> add_pipeline{add.variant().compute};
    HardwareImage dst(res.x, res.y, HardwareImage::Format::RGBA32_FLOAT, HardwareImage::Usage::StorageImage);
    Kernel sample = [](Texture2DVar image, BufferVar<float4> out) {
        out.write(0u, image.sample(4u, 0.25f, 0.5f).as_vec4() + image.read<float4>(0u, 0u));
    };
    auto sampler = compile_kernel(sample, ComputePipeline<>::capabilities(), "test_storage_only_sample");
    reject_binding("storage-only sample", sampler, dst, value_buffer);
    reject_binding("empty sample", sampler, Texture2D{}, value_buffer);
    BindlessArray textures;
    try {
        textures.emplace(Texture2D{dst});
        std::cerr << "Bindless table accepted a storage-only texture\n";
        ++failures;
    } catch (const std::invalid_argument &) {
    }

    // A read-only parameter needs a single view, including when it is also sampled.
    HardwareImage dual(res.x, res.y, HardwareImage::Format::RGBA32_FLOAT, HardwareImage::Usage::SampledStorageImage);
    const auto dual_args = shader.encode(res, dual, Texture2D{});
    reject_binding("storage-only input to sampled kernel", shader, dst, Texture2D{});
    auto general = compile_kernel(read, ComputePipeline<>::capabilities(), "test_storage_only_input");
    const auto storage_args = general.encode(res, dst, Texture2D{});
    if (dual_args.bindings.size() != args.bindings.size() ||
        storage_args.bindings.size() != args.bindings.size() ||
        writer.encode(1u, dual).bindings.size() != writer.encode(1u, dst).bindings.size() ||
        sampler.encode(1u, dual, value_buffer).bindings.size() !=
            sampler.encode(1u, colors, value_buffer).bindings.size()) {
        std::cerr << "  FAIL [texture_views] unexpected descriptor count" << std::endl;
        ++failures;
    }
    gpu << dual.copyFrom(linear);
    for (const auto &part : dual_args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, dual_args.bindings, dual_args.uniform,
                                 dual_args.arguments, dual_args.address_offset, dual_args.pointers);

    // Storage-only images support unfiltered reads and full-texel writes.
    float4 result[2]{};
    gpu << dst.copyFrom(linear);
    const auto add_args = add.encode(1u, dst, colors);
    if (add.encode(1u, dst, dual).bindings.size() != add_args.bindings.size()) {
        std::cerr << "  FAIL [shared_reader] ordinary read bound an extra descriptor" << std::endl;
        ++failures;
    }
    for (const auto &part : add_args.parts)
        gpu << add_pipeline.dispatch(part.groups, part.push, add_args.bindings, add_args.uniform,
                                     add_args.arguments, add_args.address_offset, add_args.pointers);
    HardwareBuffer readback(dst.transferByteSize(), storage_buffer);
    gpu << dst.copyTo(readback);
    gpu.commit().wait();
    if (!readback.copyToData(result) || !value_buffer.copyToData(actual))
        throw std::runtime_error("Texture test readback failed");
    for (uint x = 0u; x < res.x; ++x) {
        if (!equal_float4(actual[x], linear[x]) || !equal_float4(actual[x + 2u], linear[x])) {
            std::cerr << "  FAIL [texture_views] incorrect dual-use read at x=" << x << std::endl;
            ++failures;
        }
    }
    const float4 expected = linear[0] + pixels[0];
    if (!equal_float4(result[0], expected)) {
        log_pixel_mismatch("shared_reader", 0u, 0u, result[0], expected);
        ++failures;
    }
    reject_binding("read-only destination of shared reader", add, colors, colors);
    return failures;
}

int test_texture_capture(HardwareExecutor &gpu) {
    std::cout << "=== test_texture_capture ===" << std::endl;
    constexpr uint2 res = make_uint2(17u, 11u);
    vector<float4> host_src(res.x * res.y);
    vector<float4> host_dst(res.x * res.y, make_float4(0.f));
    for (uint y = 0; y < res.y; ++y) {
        for (uint x = 0; x < res.x; ++x) {
            host_src[pixel_index(res, x, y)] = make_read_write_source(res, x, y);
        }
    }

    HardwareImage src(res.x, res.y, HardwareImage::Format::RGBA32_FLOAT, HardwareImage::Usage::SampledStorageImage);
    HardwareImage dst(res.x, res.y, HardwareImage::Format::RGBA32_FLOAT, HardwareImage::Usage::SampledStorageImage);
    gpu << src.copyFrom(host_src.data());

    Texture2D input{src}, output{dst};
    Kernel kernel = [&]() {
        Uint2 xy = dispatch_idx().xy();
        Float4 value = input.read<float4>(xy);
        Float parity = cast<float>((xy.x ^ xy.y) & 1u) * 0.5f;
        Float4 transformed = make_float4(value.z + 0.25f,
                                         value.x * 2.f,
                                         value.y + parity,
                                         value.w + value.x - value.z * 0.5f);
        output.write(xy, transformed);
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_texture_capture");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(res);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    HardwareBuffer readback(dst.transferByteSize(), storage_buffer);
    gpu << dst.copyTo(readback);
    gpu.commit().wait();
    if (!readback.copyToData(host_dst))
        throw std::runtime_error("Texture test readback failed");

    int failures = 0;
    for (uint y = 0; y < res.y; ++y) {
        for (uint x = 0; x < res.x; ++x) {
            float4 expected = transform_read_write(x, y, host_src[pixel_index(res, x, y)]);
            float4 actual = host_dst[pixel_index(res, x, y)];
            if (!equal_float4(actual, expected)) {
                log_pixel_mismatch("texture_capture", x, y, actual, expected);
                ++failures;
            }
        }
    }

    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_bindless_texture_capture(HardwareExecutor &gpu) {
    std::cout << "=== test_bindless_texture_capture ===" << std::endl;
    constexpr uint2 res = make_uint2(8u, 6u);
    constexpr uint sample_count = 16u;
    vector<float4> host_src(res.x * res.y);
    vector<float4> host_samples(sample_count, make_float4(0.f));
    for (uint y = 0; y < res.y; ++y) {
        for (uint x = 0; x < res.x; ++x) {
            host_src[pixel_index(res, x, y)] = make_affine_sample_source(res, x, y);
        }
    }

    HardwareImage tex(HardwareImage::CreateInfo{
        .width = res.x, .height = res.y, .format = HardwareImage::Format::RGBA32_FLOAT,
        .linearFiltering = true, .mirroredRepeat = true});
    HardwareBuffer out(sample_count, sizeof(float4), storage_buffer);
    gpu << tex.copyFrom(host_src.data());

    BindlessArray bindless;
    uint tex_slot = bindless.emplace(Texture2D{tex});

    Kernel kernel = [&](BufferVar<float4> output, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Float gx = cast<float>(index % 4u);
            Float gy = cast<float>(index / 4u);
            Float2 uv = make_float2((gx + 0.35f) / 4.5f,
                                    (gy + 0.4f) / 4.7f);
            Float4 value = bindless.tex2d_var(tex_slot).sample(4, uv).as_vec4();
            output.write(index, value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_bindless_texture_capture");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(sample_count, out, sample_count);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!out.copyToData(host_samples))
        throw std::runtime_error("Texture test readback failed");

    int failures = 0;
    for (uint index = 0; index < sample_count; ++index) {
        float2 uv = sample_uv(index);
        float4 expected = eval_affine_sample(uv);
        float4 actual = host_samples[index];
        if (!equal_float4(actual, expected, 3e-4f)) {
            log_sample_mismatch("bindless_texture_capture", index, uv, actual, expected);
            ++failures;
        }
    }

    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

int test_bindless_texture_param(HardwareExecutor &gpu) {
    std::cout << "=== test_bindless_texture_param ===" << std::endl;
    constexpr uint2 res = make_uint2(8u, 6u);
    constexpr uint sample_count = 16u;
    vector<float4> host_src(res.x * res.y);
    vector<float4> host_samples(sample_count, make_float4(0.f));
    for (uint y = 0; y < res.y; ++y) {
        for (uint x = 0; x < res.x; ++x) {
            host_src[pixel_index(res, x, y)] = make_affine_sample_source(res, x, y);
        }
    }

    HardwareImage tex(HardwareImage::CreateInfo{
        .width = res.x, .height = res.y, .format = HardwareImage::Format::RGBA32_FLOAT,
        .linearFiltering = true, .mirroredRepeat = true});
    HardwareBuffer out(sample_count, sizeof(float4), storage_buffer);
    gpu << tex.copyFrom(host_src.data());

    BindlessArray bindless;
    (void)bindless.emplace(Texture2D{tex});

    Kernel kernel = [&](BindlessArrayVar ba, BufferVar<float4> output, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Float gx = cast<float>(index % 4u);
            Float gy = cast<float>(index / 4u);
            Float2 uv = make_float2((gx + 0.35f) / 4.5f,
                                    (gy + 0.4f) / 4.7f);
            Float4 value = ba.tex2d_var(0u).sample(4, uv).as_vec4();
            output.write(index, value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_bindless_texture_param");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(sample_count, bindless, out, sample_count);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!out.copyToData(host_samples))
        throw std::runtime_error("Texture test readback failed");

    int failures = 0;
    for (uint index = 0; index < sample_count; ++index) {
        float2 uv = sample_uv(index);
        float4 expected = eval_affine_sample(uv);
        float4 actual = host_samples[index];
        if (!equal_float4(actual, expected, 3e-4f)) {
            log_sample_mismatch("bindless_texture_param", index, uv, actual, expected);
            ++failures;
        }
    }

    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

}// namespace

int main() {
    HardwareExecutor gpu;

    int total_failures = 0;
    total_failures += test_texture_param(gpu);
    total_failures += test_sampler_selection(gpu);
    total_failures += test_host_image_sampler(gpu);
    total_failures += test_sampled_only_views(gpu);
    total_failures += test_texture_capture(gpu);
    total_failures += test_bindless_texture_capture(gpu);
    total_failures += test_bindless_texture_param(gpu);

    if (total_failures != 0) {
        std::cerr << "[test-texture-access-modes] failed with " << total_failures << " mismatches" << std::endl;
        return EXIT_FAILURE;
    }
    std::cout << "[test-texture-access-modes] all checks passed" << std::endl;
    return EXIT_SUCCESS;
}
