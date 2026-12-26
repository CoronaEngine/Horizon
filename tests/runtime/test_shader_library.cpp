#include "dsl/compiler/compute.h"
#include "dsl/compiler/raster.h"
#include "generator/slang/ast_to_slang_source.h"

#include OCARINA_HLSL(shaders/values.hlsl)
#include OCARINA_GLSL(shaders/scale.glsl)
#include OCARINA_SLANG(shaders/color.slang)
#include OCARINA_SLANG(shaders/implicit.slang)

#include <array>
#include <iostream>
#include <stdexcept>

using namespace ocarina;

namespace {
using Values = shader_library::values_hlsl;
using Scale = shader_library::scale_glsl;
using Color = shader_library::color_slang;

static_assert(!std::is_same_v<Values::SampleValue, Color::SampleValue>);
static_assert(!std::is_constructible_v<ComputePipeline<>, Values>);
static_assert(!std::is_constructible_v<RasterPipeline<>, Scale, Color>);
static_assert(!std::is_constructible_v<RayTracePipeline<>, Values>);
static_assert(!std::is_constructible_v<RayTracePipeline<>, Values, Scale, Color>);

void check(bool ok, const char *message) {
    if (!ok) throw std::runtime_error(message);
}

void check_entry(std::span<const uint32_t> words, const std::string &name) {
    constexpr uint32_t op_entry_point = 15u;
    size_t entries = 0;
    for (size_t i = 5; i < words.size();) {
        const uint32_t count = words[i] >> 16;
        check(count && count <= words.size() - i, "malformed SPIR-V");
        if ((words[i] & 0xffffu) == op_entry_point) ++entries;
        i += count;
    }
    check(name == "main" && entries == 1u, "only the Ocarina entry should reach the pipeline");
}

void compute(HardwareExecutor &gpu) {
    constexpr std::array data{0.f, 1.f, 5.f, 11.f};
    constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;
    HardwareBuffer input(data, storage), output(uint(data.size()), sizeof(float), storage);
    auto run = [&](auto &program, float scale, float bias) {
        const auto &variant = program.variant().compute;
        check_entry(variant.spirv, variant.entryPoint);
        const ComputePipeline<> pipeline(variant);
        const auto args = program.encode(uint(data.size()), input, output);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
        gpu.commit().wait();
        std::array<float, data.size()> result{};
        check(output.copyToData(result), "compute readback failed");
        for (size_t i = 0; i < data.size(); ++i)
            check(result[i] == data[i] * scale + bias, "incorrect external compute result");
    };

    // Only the callable references the HLSL library. Its argument originates
    // from a buffer load, and the returned struct has to survive both calls.
    Kernel direct = [](BufferVar<float> src, BufferVar<float> dst) {
        Callable evaluate = [](Float x) {
            auto pair = Values::makeValue(x);
            auto matrix = make_float3x2(make_float3(x, 1.f, 2.f), make_float3(3.f, 4.f, 5.f));
            return Values::combine(pair) + Values::corner(matrix) + Values::kBias();
        };
        Uint i = dispatch_id();
        Float result = Scale::adjust(evaluate(src.read(i)));
        dst.write(i, Color::extract(Color::SampleValue{result}));
    };
    const auto emitted = AstToSlangSource::generate(*direct.function(), {}, false, false);
    check(emitted.libraries.size() == 3u, "missing transitive library dependencies");
    for (const auto &lib : emitted.libraries) {
        const auto line = "import " + lib->name + ";";
        check(emitted.source.find(line) != string::npos &&
                  emitted.source.find(line) == emitted.source.rfind(line), "duplicate or missing import");
    }
    auto compiled = compile_kernel(direct, ComputePipeline<>::capabilities(), "library_compute");
    run(compiled, 8.f, 36.f);
    auto cached = compile_kernel(direct, ComputePipeline<>::capabilities(), "library_compute");
    run(cached, 8.f, 36.f);

    bool multiply = true;
    Kernel branch = [&](BufferVar<float> src, BufferVar<float> dst) {
        Callable add_bias = [](Float v) { return Values::adjust(v); };
        Uint i = dispatch_id();
        Float x = src.read(i);
        $if(multiply) { x = Scale::adjust(x); }
        $else { x = add_bias(x); }
        dst.write(i, x);
    };
    auto selected = compile_kernel(branch, ComputePipeline<>::capabilities(), "library_branch");
    run(selected, 4.f, 0.f);
    multiply = false;
    run(selected, 1.f, 3.f);
}

void raster(HardwareExecutor &gpu) {
    using Pipeline = RasterPipeline<>;
    constexpr uint size = 8u;
    HardwareImage target_image(size, size, HardwareImage::Format::RGBA8_UNORM);
    HardwareBuffer readback(target_image.transferByteSize(), HardwareBuffer::Usage::StorageBuffer);
    const std::array vertices{float2(-1.f, -1.f), float2(3.f, -1.f), float2(-1.f, 3.f)};
    const std::array indices{0u, 1u, 2u};
    HardwareBuffer vb, ib;
    gpu << vb.createDeviceLocal(HardwareBuffer::Usage::VertexBuffer, vertices.data(), 3, sizeof(float2))
        << ib.createDeviceLocal(HardwareBuffer::Usage::IndexBuffer, indices.data(), 3, sizeof(uint));
    const Pipeline::DrawInfo draw{target_image, {}, vb, ib, 3u};
    Kernel vertex = [](Float2 p) -> Float2 {
        position() = make_float4(p, 0.5f, 1.f);
        return make_float2(Scale::adjust(0.25f), 0.f);
    };
    Kernel fragment = [](Float2 uv) {
        target() = Color::paint(uv.x);
    };
    const auto sources = AstToSlangSource::generate_raster_pipeline(
        *vertex.function(), *fragment.function(), {}, false, false);
    check(sources.vertex.libraries.size() == 1 && sources.fragment.libraries.size() == 1 &&
              sources.vertex.libraries.front()->name != sources.fragment.libraries.front()->name,
          "raster library dependencies must be stage-local");
    auto render = [&](const auto &variant, bool red) {
        check_entry(variant.vertex, variant.vertexEntry);
        check_entry(variant.fragment, variant.fragmentEntry);
        Pipeline pipeline(variant, {.blend = Pipeline::Blend::Opaque});
        gpu << pipeline.drawIndexed(draw) << target_image.copyTo(readback);
        gpu.commit().wait();
        std::array<uint8_t, size * size * 4> pixels{};
        check(readback.copyToData(pixels), "raster readback failed");
        constexpr auto center = (size / 2 * size + size / 2) * 4;
        check(pixels[center] == (red ? 255 : 0) && pixels[center + 2] == (red ? 0 : 255),
              "incorrect library fragment result");
    };
    const auto caps = ComputePipeline<>::capabilities();
    auto program = compile_raster(vertex, fragment, caps, "library_raster");
    render(program.variant(), true);
    bool red = false;
    Kernel pruned = [&](Float2 uv) {
        $if(red) { target() = Color::paint(uv.x); }
        $else { target() = Color::paint(uv.y); }
    };
    auto branches = compile_raster(vertex, pruned, caps, "library_raster_pruned");
    render(branches.variant(), false);
    red = true;
    render(branches.variant(), true);
}
}// namespace

int main(int argc, char **argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--implicit-resource") {
        // Compile only. Never submit this invalid shader to a device.
        Kernel invalid = [](BufferVar<float> dst) {
            dst.write(0u, shader_library::implicit_slang::lookup(dispatch_id()));
        };
        (void)detail::shader_compiler({})->compile_program(*invalid.function(), make_uint3(1u), {});
        return 0;
    }
    HardwareExecutor gpu;
    compute(gpu);
    raster(gpu);
    std::cout << "Shader library compute and raster readbacks passed\n";
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
