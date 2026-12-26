#include <Horizon.h>
#include "dsl/compiler/compute.h"
#include "texture_formats.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <type_traits>

using namespace ocarina;

namespace {

constexpr auto storage_buffer = HardwareBuffer::Usage::StorageBuffer;

void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "texture parity: " << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

template<typename Pixel>
auto &component(Pixel &pixel, uint channel) {
    if constexpr (type_dimension_v<Pixel> == 1u) return pixel;
    else return pixel[channel];
}

template<typename Pixel>
auto component(const Pixel &pixel, uint channel) {
    if constexpr (type_dimension_v<Pixel> == 1u) return pixel;
    else return pixel[channel];
}

template<uint Dimension>
using TextureArg = std::conditional_t<Dimension == 2u, Texture2D, Texture3D>;

template<typename Pixel, uint Dimension>
void test_surface_read_write() {
    std::cout << "surface read/write " << Dimension << "D format=" << uint(PixelStorageImpl<Pixel>::storage) << std::endl;
    constexpr uint channels = type_dimension_v<Pixel>;
    constexpr bool normalized = std::is_same_v<type_element_t<Pixel>, uchar>;
    using FloatPixel = std::conditional_t<channels == 1u, float,
                       std::conditional_t<channels == 2u, float2, float4>>;
    using Value = std::conditional_t<normalized, FloatPixel, Pixel>;
    constexpr uint3 extent = make_uint3(3u, 2u, Dimension == 2u ? 1u : 2u);
    constexpr uint count = extent.x * extent.y * extent.z;
    vector<Pixel> pixels(count), cleared(count), downloaded(count);
    vector<uint3> coordinates;
    for (uint z = 0; z < extent.z; ++z)
        for (uint y = 0; y < extent.y; ++y)
            for (uint x = 0; x < extent.x; ++x) {
                uint index = uint(coordinates.size());
                coordinates.push_back(make_uint3(x, y, z));
                for (uint channel = 0; channel < channels; ++channel)
                    component(pixels[index], channel) = type_element_t<Pixel>(11u + index * 7u + channel);
            }
    constexpr auto storage = PixelStorageImpl<Pixel>::storage;
    const auto info = test::texture_info(extent, Dimension, storage);
    HardwareImage source(info), target(info);
    TextureArg<Dimension> input{source, storage}, output{target, storage};
    HardwareBuffer positions(coordinates, storage_buffer);
    HardwareBuffer result(count, sizeof(Value), storage_buffer);
    // The final row includes the maximum valid coordinate in every dimension.
    constexpr uint boundary_count = extent.x;
    HardwareBuffer boundary_result(boundary_count, sizeof(Value), storage_buffer);
    using TextureVar = std::conditional_t<Dimension == 2u, Texture2DVar, Texture3DVar>;
    Kernel kernel = [](TextureVar input, TextureVar output, BufferVar<uint3> positions, BufferVar<Value> values) {
        Uint i = dispatch_id();
        Uint3 p = positions.read(i);
        if constexpr (Dimension == 2u) {
            Var<Value> value = input.template read<Value>(p.x, p.y);
            values.write(i, value);
            output.write(p.x, p.y, value);
        } else {
            Var<Value> value = input.template read<Value>(p.x, p.y, p.z);
            values.write(i, value);
            output.write(p.x, p.y, p.z, value);
        }
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "texture-parity-surface-read-write");
    const ComputePipeline<> pipeline{shader.variant().compute};
    HardwareExecutor gpu;
    vector<Value> actual(coordinates.size());
    vector<Value> boundary_actual(boundary_count);
    gpu << source.copyFrom(pixels.data()) << target.copyFrom(cleared.data());
    const auto args = shader.encode(count, input, output, positions, result);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    const auto boundary_args = shader.encode(boundary_count, input, output,
                                             Buffer<uint3>{positions, count - boundary_count, boundary_count}, boundary_result);
    for (const auto &part : boundary_args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, boundary_args.bindings, boundary_args.uniform,
                                 boundary_args.arguments, boundary_args.address_offset, boundary_args.pointers);
    HardwareBuffer readback(target.transferByteSize(), storage_buffer);
    gpu << target.copyTo(readback);
    gpu.commit().wait();
    if (!result.copyToData(actual) ||
        !boundary_result.copyToData(boundary_actual) ||
        !readback.copyToData(downloaded))
        throw std::runtime_error("Texture test readback failed");
    for (uint i = 0; i < coordinates.size(); ++i)
        for (uint channel = 0; channel < channels; ++channel) {
            double expected = double(component(pixels[i], channel));
            if constexpr (normalized) expected /= 255.0;
            require(std::abs(double(component(actual[i], channel)) - expected) <= 1e-6,
                    "surface read differs at a valid coordinate");
        }
    for (uint i = 0; i < boundary_count; ++i)
        for (uint channel = 0; channel < channels; ++channel) {
            double expected = double(component(pixels[count - boundary_count + i], channel));
            if constexpr (normalized) expected /= 255.0;
            require(std::abs(double(component(boundary_actual[i], channel)) - expected) <= 1e-6,
                    "boundary-only dispatch must read valid edge texels");
        }
    for (uint i = 0; i < count; ++i)
        for (uint channel = 0; channel < channels; ++channel)
            require(component(downloaded[i], channel) == component(pixels[i], channel),
                    "surface writes must preserve every valid texel");
}

float mirrored(float coordinate) {
    float period = coordinate - std::floor(coordinate * 0.5f) * 2.f;
    return period <= 1.f ? period : 2.f - period;
}

template<typename Pixel>
float reference_sample(const vector<Pixel> &pixels, uint3 extent, float3 uv, uint channel) {
    float3 position = make_float3(mirrored(uv.x) * float(extent.x) - 0.5f,
                                  mirrored(uv.y) * float(extent.y) - 0.5f,
                                  mirrored(uv.z) * float(extent.z) - 0.5f);
    int3 low = make_int3(int(std::floor(position.x)), int(std::floor(position.y)), int(std::floor(position.z)));
    float3 fraction = position - make_float3(float(low.x), float(low.y), float(low.z));
    float result = 0.f;
    for (uint dz = 0; dz < 2u; ++dz)
        for (uint dy = 0; dy < 2u; ++dy)
            for (uint dx = 0; dx < 2u; ++dx) {
                uint x = uint(std::clamp(low.x + int(dx), 0, int(extent.x) - 1));
                uint y = uint(std::clamp(low.y + int(dy), 0, int(extent.y) - 1));
                uint z = uint(std::clamp(low.z + int(dz), 0, int(extent.z) - 1));
                float value = float(component(pixels[(z * extent.y + y) * extent.x + x], channel));
                if constexpr (std::is_same_v<type_element_t<Pixel>, uchar>) value /= 255.f;
                result += value * (dx ? fraction.x : 1.f - fraction.x) *
                          (dy ? fraction.y : 1.f - fraction.y) * (dz ? fraction.z : 1.f - fraction.z);
            }
    return result;
}

template<typename Pixel, uint Dimension>
void test_sampling_and_bindless_updates() {
    std::cout << "mirror sampling " << Dimension << "D format=" << uint(PixelStorageImpl<Pixel>::storage) << std::endl;
    constexpr uint channels = type_dimension_v<Pixel>;
    constexpr uint3 extent = make_uint3(4u, 2u, Dimension == 2u ? 1u : 2u);
    constexpr uint count = extent.x * extent.y * extent.z;
    vector<Pixel> a(count), b(count);
    for (uint i = 0; i < count; ++i)
        for (uint channel = 0; channel < channels; ++channel) {
            if constexpr (std::is_same_v<type_element_t<Pixel>, uchar>) {
                component(a[i], channel) = uchar((i * 29u + channel * 47u) % 256u);
                component(b[i], channel) = uchar(255u - component(a[i], channel));
            } else {
                component(a[i], channel) = float(i * 3u + channel) / 16.f - 1.f;
                component(b[i], channel) = 2.f - component(a[i], channel);
            }
        }
    // Dyadic fractions make interpolation weights exactly representable by
    // DSL's texture units. These include texel centers, edges and mirror seams.
    array<float, 14> axes{-2.125f, -1.125f, -1.f, -0.125f, 0.f, 0.125f, 0.25f,
                          0.5f, 0.875f, 1.f, 1.125f, 1.75f, 2.f, 2.125f};
    vector<float3> coordinates;
    for (uint i = 0; i < axes.size(); ++i)
        coordinates.push_back(make_float3(axes[i], axes[(i * 3u + 2u) % axes.size()],
                                          Dimension == 2u ? 0.5f : axes[(i * 5u + 1u) % axes.size()]));
    constexpr auto storage = PixelStorageImpl<Pixel>::storage;
    const auto info = test::texture_info(extent, Dimension, storage);
    HardwareImage first_image(info), second_image(info);
    TextureArg<Dimension> first{first_image, storage}, second{second_image, storage};
    BindlessArray bindless;
    require(bindless.emplace(first) == 0u && bindless.emplace(second) == 1u,
            "texture slots must append in order");
    HardwareBuffer positions(coordinates, storage_buffer);
    HardwareBuffer result(uint(coordinates.size()) * 2u, sizeof(float4), storage_buffer);
    using TextureVar = std::conditional_t<Dimension == 2u, Texture2DVar, Texture3DVar>;
    Kernel kernel = [&bindless](TextureVar direct, BufferVar<float3> positions, BufferVar<float4> out) {
        Uint i = dispatch_id();
        Float3 p = positions.read(i);
        Float4 direct_value = make_float4(0.f);
        Float4 bindless_value = make_float4(0.f);
        if constexpr (Dimension == 2u) {
            auto sampled = direct.sample(channels, p.x, p.y);
            auto dynamic = bindless.tex2d_var(i % 2u).sample(channels, p.x, p.y);
            for (uint channel = 0; channel < channels; ++channel) {
                direct_value[channel] = sampled[channel];
                bindless_value[channel] = dynamic[channel];
            }
        } else {
            auto sampled = direct.sample(channels, p.x, p.y, p.z);
            auto dynamic = bindless.tex3d_var(i % 2u).sample(channels, p.x, p.y, p.z);
            for (uint channel = 0; channel < channels; ++channel) {
                direct_value[channel] = sampled[channel];
                bindless_value[channel] = dynamic[channel];
            }
        }
        out.write(i * 2u, direct_value);
        out.write(i * 2u + 1u, bindless_value);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "texture-parity-mirror-linear-bindless");
    const ComputePipeline<> pipeline{shader.variant().compute};
    HardwareExecutor gpu;
    vector<float4> actual(coordinates.size() * 2u);
    gpu << first_image.copyFrom(a.data()) << second_image.copyFrom(b.data());
    for (uint phase = 0; phase < 3u; ++phase) {
        if (phase == 1u) {
            if constexpr (Dimension == 2u) bindless.set_texture2d(0u, second);
            else bindless.set_texture3d(0u, second);
        } else if (phase == 2u) {
            if constexpr (Dimension == 2u) bindless.remove_texture2d(0u);
            else bindless.remove_texture3d(0u);
            require(bindless.emplace(first) == 1u, "removed texture slots must compact before append");
        }
        const auto args = shader.encode(uint(coordinates.size()), first, positions, result);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu.commit().wait();
        if (!result.copyToData(actual))
            throw std::runtime_error("Texture test readback failed");
        for (uint i = 0; i < coordinates.size(); ++i)
            for (uint channel = 0; channel < channels; ++channel) {
                bool use_a = phase == 0u ? i % 2u == 0u : phase == 2u && i % 2u != 0u;
                float direct = reference_sample(a, extent, coordinates[i], channel);
                float indexed = reference_sample(use_a ? a : b, extent, coordinates[i], channel);
                require(std::abs(actual[i * 2u][channel] - direct) <= 2e-4f,
                        "normalized mirror/linear sampling differs from the reference");
                require(std::abs(actual[i * 2u + 1u][channel] - indexed) <= 2e-4f,
                        "nonuniform bindless sampling or set/remove ordering differs");
            }
    }
}

template<uint Dimension>
void test_dimension() {
    test_surface_read_write<uchar, Dimension>();
    test_surface_read_write<uchar2, Dimension>();
    test_surface_read_write<uchar4, Dimension>();
    test_surface_read_write<float, Dimension>();
    test_surface_read_write<float2, Dimension>();
    test_surface_read_write<float4, Dimension>();
    test_surface_read_write<uint, Dimension>();
    test_surface_read_write<uint2, Dimension>();
    test_surface_read_write<uint4, Dimension>();
    test_sampling_and_bindless_updates<uchar, Dimension>();
    test_sampling_and_bindless_updates<uchar2, Dimension>();
    test_sampling_and_bindless_updates<uchar4, Dimension>();
    test_sampling_and_bindless_updates<float, Dimension>();
    test_sampling_and_bindless_updates<float2, Dimension>();
    test_sampling_and_bindless_updates<float4, Dimension>();
}

}

int main() {
    test_dimension<2u>();
    test_dimension<3u>();
    std::cout << "extended texture parity checks passed" << std::endl;
}
