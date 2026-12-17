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
        output.write(transformed, xy);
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
        output.write(7u, mirrored.read_native<float4>(make_uint2(1u, 0u)));
        output.write(8u, wrapped3d.read<float4>(1u, 0u, 0u));
        output.write(9u, wrapped3d.sample(4, 1.25f, 0.5f, 0.5f).as_vec4());
        output.write(10u, wrapped3d.sample(4, 0.375f, 0.5f, 0.5f).as_vec4());
        output.write(11u, single.sample(4, 0.5f, 0.5f).as_vec4());
        output.write(12u, single.read<float4>(0u, 0u));
        output.write(13u, single.read_native<float4>(make_uint2(0u, 0u)));
        output.write(14u, color.sample(4, 0.5f, 0.5f).as_vec4());
        output.write(15u, color.read<float4>(0u, 0u));
        output.write(16u, color.read_native<float4>(make_uint2(0u, 0u)));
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
    HardwareBuffer value_buffer(10u, sizeof(float4), storage_buffer);
    HardwareBuffer integer_buffer(4u, sizeof(uint), storage_buffer);
    Buffer<float4> values{value_buffer};
    Buffer<uint> integers{integer_buffer};
    Kernel read = [&](Texture2DVar input, Texture2DVar missing) {
        Uint2 p = dispatch_idx().xy();
        values.write(p.x, input.read<float4>(p));
        values.write(p.x + 2u, input.read_native<float4>(p));
        values.write(p.x + 4u, volume.read<float4>(0u, 0u, p.x));
        values.write(p.x + 6u, missing.read<float4>(p));
        values.write(p.x + 8u, missing.read_native<float4>(p));
        integers.write(p.x, ids.read<uint>(p));
        integers.write(p.x + 2u, ids.read_native<uint>(p));
    };
    auto shader = compile_kernel(read, ComputePipeline<>::capabilities(), "test_sampled_only_views");
    const ComputePipeline<> pipeline{shader.variant().compute};
    float4 actual[10]{};
    uint actual_ids[4]{};
    gpu << colors.copyFrom(pixels) << id_image.copyFrom(labels) << volume_image.copyFrom(slices);
    const auto args = shader.encode(res, colors, Texture2D{});
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!value_buffer.copyToData(actual) ||
        !integer_buffer.copyToData(actual_ids))
        throw std::runtime_error("Texture test readback failed");

    int failures = 0;
    for (uint x = 0; x < res.x; ++x) {
        const float4 expected[]{pixels[x], pixels[x], linear[x], make_float4(0.f), make_float4(0.f)};
        for (uint row = 0; row < 5u; ++row) {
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

    // Reject invalid bindings while encoding, before creating a native GPU command.
    auto reject_binding = [&](const char *label, const auto &program, const auto &...args) {
        try {
            (void)program.encode(1u, args...);
            std::cerr << "  FAIL [" << label << "] accepted an invalid texture binding" << std::endl;
            ++failures;
        } catch (const std::invalid_argument &) {
        }
    };
    Kernel store = [](Texture2DVar output) { output.write(make_float4(1.f), 0u, 0u); };
    auto writer = compile_kernel(store, ComputePipeline<>::capabilities(), "test_invalid_texture_write");
    reject_binding("read-only argument", writer, colors);
    reject_binding("empty argument", writer, Texture2D{});
    HardwareImage depth(res.x, res.y, HardwareImage::Format::D32_FLOAT, HardwareImage::Usage::DepthImage);
    reject_binding("depth attachment", writer, depth);
    HardwareImage sampled_volume(HardwareImage::CreateInfo{
        .width = 1u, .height = 1u, .format = HardwareImage::Format::RGBA32_FLOAT, .depth = 2u});
    Kernel store_volume = [](Texture3DVar output) { output.write(make_float4(1.f), 0u, 0u, 0u); };
    auto volume_writer = compile_kernel(store_volume, ComputePipeline<>::capabilities(), "test_invalid_volume_write");
    reject_binding("read-only volume", volume_writer, sampled_volume);
    reject_binding("sRGB volume", volume_writer, volume);
    Kernel store_native = [&] { ids.write_native(make_uint2(0u), 1u); };
    auto native_writer = compile_kernel(store_native, ComputePipeline<>::capabilities(), "test_read_only_native_write");
    reject_binding("read-only native capture", native_writer);

    // A write to one caller argument must not turn a shared reader into a writer.
    Kernel combine = [](Texture2DVar dst, Texture2DVar src) {
        Callable load = [](Texture2DVar image) -> Float4 {
            return image.read<float4>(0u, 0u);
        };
        Float4 a = load(Texture2DVar{dst.expression()});
        Float4 b = load(Texture2DVar{src.expression()});
        dst.write(a + b, 0u, 0u);
    };
    auto add = compile_kernel(combine, ComputePipeline<>::capabilities(), "test_shared_texture_reader");
    const ComputePipeline<> add_pipeline{add.variant().compute};
    HardwareImage dst(res.x, res.y, HardwareImage::Format::RGBA32_FLOAT, HardwareImage::Usage::StorageImage);
    reject_binding("storage-only native read", shader, dst, Texture2D{});
    Kernel sample = [](Texture2DVar image, BufferVar<float4> out) {
        out.write(0u, image.sample(4u, 0.25f, 0.5f).as_vec4());
    };
    auto sampler = compile_kernel(sample, ComputePipeline<>::capabilities(), "test_storage_only_sample");
    reject_binding("storage-only sample", sampler, dst, value_buffer);
    BindlessArray textures;
    textures.emplace(Texture2D{dst});
    Kernel indirect = [&](BufferVar<float4> out) {
        out.write(0u, textures.tex2d_var(0u).sample(4u, 0.25f, 0.5f).as_vec4());
    };
    auto indexed = compile_kernel(indirect, ComputePipeline<>::capabilities(), "test_storage_only_bindless");
    reject_binding("storage-only bindless sample", indexed, value_buffer);

    Kernel partial = [](Texture2DVar image) { image.write(1u, 0u, 0u); };
    auto masked = compile_kernel(partial, ComputePipeline<>::capabilities(), "test_masked_texture_write");
    reject_binding("missing texture lock table", masked, dst);
    masked.texture_locks = HardwareBuffer(TextureDesc::write_lock_count - 1u, sizeof(uint), storage_buffer);
    reject_binding("undersized texture lock table", masked, dst);

    // Ordinary and native reads of the same dual-use image need both descriptors.
    HardwareImage dual(res.x, res.y, HardwareImage::Format::RGBA32_FLOAT, HardwareImage::Usage::SampledStorageImage);
    const auto dual_args = shader.encode(res, dual, Texture2D{});
    if (dual_args.bindings.size() != args.bindings.size() + 1u ||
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

    // Ordinary storage reads and full-pixel writes need neither a sampler nor a lock table.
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
            std::cerr << "  FAIL [texture_views] incorrect mixed-view read at x=" << x << std::endl;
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
        output.write(transformed, xy);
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
