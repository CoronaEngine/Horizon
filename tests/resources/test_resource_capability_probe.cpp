#include <Horizon.h>
#include "dsl/compiler/compute.h"
#include "texture_formats.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <limits>
#include <sstream>
#include <type_traits>

using namespace ocarina;

namespace {

constexpr auto storage_buffer = HardwareBuffer::Usage::StorageBuffer;

template<uint Dimension>
using TextureArg = std::conditional_t<Dimension == 2u, Texture2D, Texture3D>;

template<typename Pixel>
auto &component(Pixel &pixel, uint channel) {
    if constexpr (type_dimension_v<Pixel> == 1u) return pixel;
    else return pixel[channel];
}

// Compose the typed argument view base and the relative transfer offset.
template<uint Dimension>
int probe_texture_buffer_view(std::ostream &diagnostics) {
    constexpr uint3 extent = make_uint3(3u, 2u, Dimension == 2u ? 1u : 2u);
    constexpr uint count = extent.x * extent.y * extent.z;
    constexpr uint prefix = 5u;
    constexpr uint relative_offset = 2u;
    vector<uint> source(prefix + relative_offset + count + 3u);
    for (uint i = 0; i < source.size(); ++i) source[i] = 1009u + i * 73u;
    HardwareBuffer buffer(source, storage_buffer);
    HardwareImage texture(test::texture_info(extent, Dimension, PixelStorage::UINT1));
    const Buffer<uint> view{buffer, prefix, relative_offset + count};
    vector<uint> actual(count);
    HardwareExecutor gpu;
    gpu << buffer.copyTo(texture, view.view(relative_offset, count).offset_in_byte());
    HardwareBuffer readback(texture.transferByteSize(), storage_buffer);
    gpu << texture.copyTo(readback);
    gpu.commit().wait();
    if (!readback.copyToData(actual))
        throw std::runtime_error("Texture test readback failed");
    int failures = 0;
    for (uint i = 0; i < count; ++i) {
        const uint expected = source[prefix + relative_offset + i];
        diagnostics << "VIEW dimension=" << Dimension << " index=" << i
                  << " actual=" << actual[i] << " expected=" << expected << '\n';
        failures += actual[i] != expected;
    }
    return failures;
}

// DSL returns zero for every absent channel, including alpha. Preserve that
// observed backend contract for both direct and bindless sample(4).
template<typename Pixel, uint Dimension>
int probe_narrow_channels(std::ostream &diagnostics) {
    constexpr uint channels = type_dimension_v<Pixel>;
    constexpr bool normalized = std::is_same_v<type_element_t<Pixel>, uchar>;
    constexpr uint3 extent = make_uint3(2u, 2u, Dimension == 2u ? 1u : 2u);
    constexpr uint count = extent.x * extent.y * extent.z;
    vector<Pixel> pixels(count);
    vector<float3> positions(count);
    for (uint i = 0; i < count; ++i) {
        for (uint c = 0; c < channels; ++c) {
            if constexpr (normalized) component(pixels[i], c) = uchar(13u + 17u * i + 31u * c);
            else component(pixels[i], c) = float(2u + 3u * i + c) * 0.125f;
        }
        positions[i] = make_float3((float(i % 2u) + 0.5f) / 2.f,
                                    (float((i / 2u) % 2u) + 0.5f) / 2.f,
                                    Dimension == 2u ? 0.5f : (float(i / 4u) + 0.5f) / 2.f);
    }
    constexpr auto storage = PixelStorageImpl<Pixel>::storage;
    HardwareImage image(test::texture_info(extent, Dimension, storage));
    TextureArg<Dimension> texture{image, storage};
    BindlessArray bindless;
    bindless.emplace(texture);
    HardwareBuffer coordinates(positions, storage_buffer);
    HardwareBuffer output(count * 2u, sizeof(float4), storage_buffer);
    using TextureVar = std::conditional_t<Dimension == 2u, Texture2DVar, Texture3DVar>;
    Kernel kernel = [&bindless](TextureVar texture, BufferVar<float3> coordinates, BufferVar<float4> out) {
        Uint i = dispatch_id();
        Float3 p = coordinates.read(i);
        Float4 direct = make_float4(0.f);
        Float4 indexed = make_float4(0.f);
        if constexpr (Dimension == 2u) {
            auto a = texture.sample(4u, p.x, p.y);
            auto b = bindless.tex2d_var(0u).sample(4u, p.x, p.y);
            for (uint c = 0; c < 4u; ++c) { direct[c] = a[c]; indexed[c] = b[c]; }
        } else {
            auto a = texture.sample(4u, p.x, p.y, p.z);
            auto b = bindless.tex3d_var(0u).sample(4u, p.x, p.y, p.z);
            for (uint c = 0; c < 4u; ++c) { direct[c] = a[c]; indexed[c] = b[c]; }
        }
        out.write(i * 2u, direct);
        out.write(i * 2u + 1u, indexed);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "resource-probe-narrow-texture");
    const ComputePipeline<> pipeline{shader.variant().compute};
    vector<float4> actual(count * 2u);
    HardwareExecutor gpu;
    gpu << image.copyFrom(pixels.data());
    const auto args = shader.encode(count, texture, coordinates, output);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!output.copyToData(actual))
        throw std::runtime_error("Texture test readback failed");
    int failures = 0;
    for (uint i = 0; i < count; ++i)
        for (uint c = 0; c < 4u; ++c) {
            const float direct = actual[i * 2u][c];
            const float indexed = actual[i * 2u + 1u][c];
            diagnostics << "NARROW dimension=" << Dimension << " format=" << uint(PixelStorageImpl<Pixel>::storage)
                      << " index=" << i << " channel=" << c << " direct=" << direct << " bindless=" << indexed;
            const float expected = c < channels ? float(component(pixels[i], c)) / (normalized ? 255.f : 1.f) : 0.f;
            diagnostics << " expected=" << expected;
            failures += !std::isfinite(direct) || std::abs(direct - expected) > 1e-6f;
            diagnostics << '\n';
            failures += !std::isfinite(direct) || !std::isfinite(indexed) || direct != indexed;
        }
    return failures;
}

// Access width selects channels within one texel. Only odd columns are
// copied, so neighboring columns must keep every original bit.
template<typename Pixel, typename Value, uint Dimension>
int probe_uint_texels(std::ostream &diagnostics) {
    constexpr uint channels = type_dimension_v<Pixel>;
    constexpr uint value_channels = type_dimension_v<Value>;
    constexpr auto storage = PixelStorageImpl<Pixel>::storage;
    constexpr uint3 extent = make_uint3(8u, 3u, Dimension == 2u ? 1u : 2u);
    constexpr uint count = extent.x * extent.y * extent.z;
    vector<Pixel> source(count), initial(count), downloaded(count);
    for (uint i = 0; i < count; ++i) {
        for (uint c = 0; c < channels; ++c) {
            // Distinct high bits and low bits also catch a round trip through float.
            component(source[i], c) = 0xfedc0001u + 17u * i + c;
            component(initial[i], c) = 0x89ab0001u + 13u * i + c;
        }
    }

    using TextureVar = std::conditional_t<Dimension == 2u, Texture2DVar, Texture3DVar>;
    Kernel kernel = [](TextureVar input, TextureVar target, BufferVar<Value> out) {
        Uint3 p = dispatch_idx();
        if constexpr (Dimension == 2u) {
            Uint2 xy = p.xy();
            Var<Value> value = input.template read<Value>(xy);
            out.write(dispatch_id(), value);
            $if(p.x % 2u == 1u) { target.write(xy, value); };
        } else {
            Var<Value> value = input.template read<Value>(p.x, p.y, p.z);
            out.write(dispatch_id(), value);
            $if(p.x % 2u == 1u) { target.write(p.x, p.y, p.z, value); };
        }
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "resource-probe-uint-texels");
    const ComputePipeline<> pipeline{shader.variant().compute};
    auto info = test::texture_info(extent, Dimension, storage);
    info.usage = HardwareImage::Usage::StorageImage;
    HardwareImage target_image(info);
    TextureArg<Dimension> target{target_image, storage};
    HardwareBuffer output(count, sizeof(Value), storage_buffer);
    HardwareBuffer readback(target_image.transferByteSize(), storage_buffer);
    vector<Value> actual(count);
    int failures = 0;
    for (const auto usage : {HardwareImage::Usage::SampledImage, HardwareImage::Usage::StorageImage}) {
        info.usage = usage;
        HardwareImage input_image(info);
        TextureArg<Dimension> input{input_image, storage};
        HardwareExecutor gpu;
        gpu << input_image.copyFrom(source.data()) << target_image.copyFrom(initial.data());
        const auto args = shader.encode(extent, input, target, output);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu << target_image.copyTo(readback);
        gpu.commit().wait();
        if (!output.copyToData(actual) || !readback.copyToData(downloaded))
            throw std::runtime_error("Texture test readback failed");

        for (uint i = 0; i < count; ++i) {
            const bool changed = (i % extent.x) % 2u == 1u;
            for (uint c = 0; c < value_channels; ++c) {
                const uint expected = c < channels ? component(source[i], c) : 0u;
                failures += component(actual[i], c) != expected;
            }
            for (uint c = 0; c < channels; ++c) {
                const uint value = c < value_channels ? component(source[i], c) : 0u;
                const uint expected = changed ? value : component(initial[i], c);
                failures += component(downloaded[i], c) != expected;
            }
        }
    }
    diagnostics << "TEXELS dimension=" << Dimension << " format=" << uint(storage)
                << " value_channels=" << value_channels << " tested_texels=" << 2u * count
                << " oracle_failures=" << failures << '\n';
    return failures;
}

template<uint Dimension>
int probe_uint_formats(std::ostream &diagnostics) {
    int failures = 0;
    failures += probe_uint_texels<uint, uint, Dimension>(diagnostics);
    failures += probe_uint_texels<uint, uint2, Dimension>(diagnostics);
    failures += probe_uint_texels<uint, uint4, Dimension>(diagnostics);
    failures += probe_uint_texels<uint2, uint, Dimension>(diagnostics);
    failures += probe_uint_texels<uint2, uint2, Dimension>(diagnostics);
    failures += probe_uint_texels<uint2, uint4, Dimension>(diagnostics);
    failures += probe_uint_texels<uint4, uint, Dimension>(diagnostics);
    failures += probe_uint_texels<uint4, uint2, Dimension>(diagnostics);
    failures += probe_uint_texels<uint4, uint4, Dimension>(diagnostics);
    return failures;
}

double mirror_coordinate(double value) {
    const double period = value - std::floor(value * 0.5) * 2.0;
    return period <= 1.0 ? period : 2.0 - period;
}

double linear_reference(const vector<float4> &pixels, uint3 extent, float3 uv,
                        uint channel, bool quantized) {
    double position[3] = {mirror_coordinate(uv.x) * extent.x - 0.5,
                          mirror_coordinate(uv.y) * extent.y - 0.5,
                          mirror_coordinate(uv.z) * extent.z - 0.5};
    int low[3];
    double fraction[3];
    for (uint axis = 0; axis < 3u; ++axis) {
        low[axis] = int(std::floor(position[axis]));
        fraction[axis] = position[axis] - low[axis];
        if (quantized) fraction[axis] = std::round(fraction[axis] * 256.0) / 256.0;
    }
    double result = 0.0;
    for (uint z = 0; z < 2u; ++z)
        for (uint y = 0; y < 2u; ++y)
            for (uint x = 0; x < 2u; ++x) {
                const uint ix = uint(std::clamp(low[0] + int(x), 0, int(extent.x) - 1));
                const uint iy = uint(std::clamp(low[1] + int(y), 0, int(extent.y) - 1));
                const uint iz = uint(std::clamp(low[2] + int(z), 0, int(extent.z) - 1));
                result += pixels[(iz * extent.y + iy) * extent.x + ix][channel] *
                          (x ? fraction[0] : 1.0 - fraction[0]) *
                          (y ? fraction[1] : 1.0 - fraction[1]) *
                          (z ? fraction[2] : 1.0 - fraction[2]);
            }
    return result;
}

template<uint Dimension>
int probe_linear_fraction(std::ostream &diagnostics) {
    constexpr uint3 extent = make_uint3(4u, 3u, Dimension == 2u ? 1u : 3u);
    vector<float4> pixels(extent.x * extent.y * extent.z);
    float low[4], high[4];
    std::fill_n(low, 4, std::numeric_limits<float>::infinity());
    std::fill_n(high, 4, -std::numeric_limits<float>::infinity());
    for (uint i = 0; i < pixels.size(); ++i)
        for (uint c = 0; c < 4u; ++c) {
            pixels[i][c] = float(int((i * 19u + c * 11u) % 67u) - 29) / 16.f;
            low[c] = std::min(low[c], pixels[i][c]);
            high[c] = std::max(high[c], pixels[i][c]);
        }
    const float axes[] = {-1.713123f, -1.00031f, -0.01377f, 0.11937f, 0.25113f,
                          0.49327f, 0.78841f, 0.99913f, 1.19731f, 2.36591f};
    constexpr uint count = uint(sizeof(axes) / sizeof(axes[0]));
    vector<float3> positions(count);
    for (uint i = 0; i < count; ++i)
        positions[i] = make_float3(axes[i], axes[(i * 3u + 1u) % count],
                                    Dimension == 2u ? 0.5f : axes[(i * 7u + 2u) % count]);
    constexpr auto storage = PixelStorage::FLOAT4;
    HardwareImage image(test::texture_info(extent, Dimension, storage));
    TextureArg<Dimension> texture{image, storage};
    BindlessArray bindless;
    bindless.emplace(texture);
    HardwareBuffer coordinates(positions, storage_buffer);
    HardwareBuffer output(count * 2u, sizeof(float4), storage_buffer);
    using TextureVar = std::conditional_t<Dimension == 2u, Texture2DVar, Texture3DVar>;
    Kernel kernel = [&bindless](TextureVar texture, BufferVar<float3> coordinates, BufferVar<float4> out) {
        Uint i = dispatch_id();
        Float3 p = coordinates.read(i);
        Float4 direct = make_float4(0.f);
        Float4 indexed = make_float4(0.f);
        if constexpr (Dimension == 2u) {
            auto a = texture.sample(4u, p.x, p.y);
            auto b = bindless.tex2d_var(0u).sample(4u, p.x, p.y);
            for (uint c = 0; c < 4u; ++c) { direct[c] = a[c]; indexed[c] = b[c]; }
        } else {
            auto a = texture.sample(4u, p.x, p.y, p.z);
            auto b = bindless.tex3d_var(0u).sample(4u, p.x, p.y, p.z);
            for (uint c = 0; c < 4u; ++c) { direct[c] = a[c]; indexed[c] = b[c]; }
        }
        out.write(i * 2u, direct);
        out.write(i * 2u + 1u, indexed);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "resource-probe-fractional-texture-filter");
    const ComputePipeline<> pipeline{shader.variant().compute};
    vector<float4> actual(count * 2u);
    HardwareExecutor gpu;
    gpu << image.copyFrom(pixels.data());
    const auto args = shader.encode(count, texture, coordinates, output);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!output.copyToData(actual))
        throw std::runtime_error("Texture test readback failed");
    int failures = 0;
    for (uint i = 0; i < count; ++i)
        for (uint c = 0; c < 4u; ++c) {
            const double ideal = linear_reference(pixels, extent, positions[i], c, false);
            const double quantized = linear_reference(pixels, extent, positions[i], c, true);
            const double direct = actual[i * 2u][c];
            const double indexed = actual[i * 2u + 1u][c];
            // Each axis can perturb a convex interpolation by at most its
            // channel range times one 8-bit fractional step. The second CPU
            // reference models nearest 1/256 weights for diagnostic output;
            // it is not used to demand unspecified rounding from the driver.
            const double tolerance = double(high[c] - low[c]) * Dimension / 256.0 + 1e-5;
            diagnostics << "FILTER dimension=" << Dimension << " index=" << i << " channel=" << c
                      << " direct=" << direct << " bindless=" << indexed << " ideal=" << ideal
                      << " quantized8=" << quantized << " error=" << direct - ideal
                      << " tolerance=" << tolerance << '\n';
            failures += !std::isfinite(direct) || std::abs(direct - ideal) > tolerance;
            failures += !std::isfinite(indexed) || direct != indexed;
        }
    return failures;
}

}// namespace

int main(int argc, char **argv) {
    if (argc != 3 || std::strcmp(argv[1], "--case") != 0) {
        std::cerr << "Usage: test_resource_capability_probe --case "
                     "texture-buffer-view-offset|texture-narrow-channels|texture-linear-fraction|texture-uint-texels\n";
        return 2;
    }
    const bool view = std::strcmp(argv[2], "texture-buffer-view-offset") == 0;
    const bool narrow = std::strcmp(argv[2], "texture-narrow-channels") == 0;
    const bool fraction = std::strcmp(argv[2], "texture-linear-fraction") == 0;
    const bool texels = std::strcmp(argv[2], "texture-uint-texels") == 0;
    if (!view && !narrow && !fraction && !texels) {
        std::cerr << "Unknown resource probe case: " << argv[2] << '\n';
        return 2;
    }
    std::ostringstream diagnostics;
    diagnostics << std::setprecision(17);
    int failures = 0;
    {
        if (view) {
            failures += probe_texture_buffer_view<2u>(diagnostics);
            failures += probe_texture_buffer_view<3u>(diagnostics);
        } else if (narrow) {
            failures += probe_narrow_channels<float, 2u>(diagnostics);
            failures += probe_narrow_channels<float2, 2u>(diagnostics);
            failures += probe_narrow_channels<uchar, 2u>(diagnostics);
            failures += probe_narrow_channels<uchar2, 2u>(diagnostics);
            failures += probe_narrow_channels<float, 3u>(diagnostics);
            failures += probe_narrow_channels<float2, 3u>(diagnostics);
            failures += probe_narrow_channels<uchar, 3u>(diagnostics);
            failures += probe_narrow_channels<uchar2, 3u>(diagnostics);
        } else if (texels) {
            failures += probe_uint_formats<2u>(diagnostics);
            failures += probe_uint_formats<3u>(diagnostics);
        } else {
            failures += probe_linear_fraction<2u>(diagnostics);
            failures += probe_linear_fraction<3u>(diagnostics);
        }
    }
    // Finish all resource/device destruction before emitting the diagnostics in
    // one write, so asynchronous engine logs cannot split individual fields.
    diagnostics << "RESOURCE_PROBE case=" << argv[2] << " oracle_failures=" << failures << '\n';
    const auto output = diagnostics.str();
    std::cout.write(output.data(), static_cast<std::streamsize>(output.size()));
    std::cout.flush();
    return failures == 0 ? 0 : 1;
}
