#include "dsl/compiler/raster.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace ocarina;

namespace {
using Pipeline = ::RasterPipeline<>;
using Format = HardwareImage::Format;
using Usage = HardwareBuffer::Usage;
using Pixel = std::array<uint8_t, 4>;
constexpr uint32_t size = 32u, pixels = size * size, image_bytes = pixels * sizeof(Pixel);

void expect_invalid(const char *message, auto make_command) {
    try {
        (void)make_command();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error(message);
}

void test_targets(const ComputePipeline<>::Capabilities &caps, uint32_t count) {
    Kernel vertex = [](Float2 p) { position() = make_float4(p.x, p.y, .5f, 1.f); };
    Kernel fragment = [count] {
        // Deliberately declare the outputs in reverse order.
        for (uint32_t i = count; i > 0; --i)
            target(i - 1u) = make_float4(float(i) / 255.f, 0.f, 0.f, 1.f);
    };
    const auto program = compile_raster(vertex, fragment, caps, "raster-mrt");
    if (program.variant().colorTargetCount != count) throw std::runtime_error("Wrong fragment output count");
    Pipeline pipeline(program.variant(), {.blend = Pipeline::Blend::Opaque});
    auto invalid_shader = program.variant();
    for (auto invalid_count : {0u, caps.maxColorAttachments + 1u}) {
        invalid_shader.colorTargetCount = invalid_count;
        expect_invalid("Accepted invalid target count", [&] { return Pipeline(invalid_shader); });
    }

    const float2 corners[]{make_float2(-1.f, -1.f), make_float2(3.f, -1.f), make_float2(-1.f, 3.f)};
    const uint32_t indices[]{0u, 1u, 2u};
    Pipeline::DrawInfo draw;
    draw.vertices = HardwareBuffer(corners, Usage::VertexBuffer);
    draw.indices = HardwareBuffer(indices, Usage::IndexBuffer);
    draw.indexCount = 3u;
    draw.scissor = Pipeline::ScissorRect{0, 0, size / 2, size};
    draw.depth = HardwareImage(size, size, Format::D32_FLOAT, HardwareImage::Usage::DepthImage);
    HardwareImage layers(size, size, Format::RGBA8_UNORM, HardwareImage::Usage::SampledImage, 2);
    for (uint32_t i = 0; i < count; ++i) {
        auto image = i < 2u ? layers[i] : HardwareImage(size, size, Format::RGBA8_UNORM);
        draw.colors.push_back({image, {0.f, float(i + 1u) / 255.f, 0.f, 1.f}});
    }

    const auto reject = [&](const char *message, auto change) {
        auto invalid = draw;
        change(invalid);
        expect_invalid(message, [&] { return pipeline.drawIndexed(invalid); });
    };
    reject("Accepted missing output", [](auto &d) { d.colors.pop_back(); });
    reject("Accepted extra output", [](auto &d) { d.colors.push_back(d.colors.front()); });
    reject("Accepted two target lists", [&](auto &d) { d.color = layers[0]; });
    reject("Accepted unbound color", [](auto &d) { d.colors.back().image = {}; });
    reject("Accepted depth as color", [](auto &d) { d.colors.back().image = d.depth; });
    reject("Accepted integer target for float4", [](auto &d) {
        d.colors.back().image = HardwareImage(size, size, Format::R32_UINT);
    });
    if (count > 1u) {
        reject("Accepted alias of layer zero", [&](auto &d) { d.colors[1].image = layers; });
        reject("Accepted mismatched extent", [](auto &d) {
            d.colors.back().image = HardwareImage(size, size / 2, Format::RGBA8_UNORM);
        });
    }

    HardwareExecutor gpu;
    const auto original = draw.colors;
    auto readback = HardwareBuffer::readback(count * image_bytes);
    std::vector<Pixel> data(count * pixels);
    auto check = [&](const char *message, auto expected) {
        for (uint32_t i = 0; i < count; ++i)
            gpu << original[i].image.copyTo(readback, 0, 0, i * image_bytes);
        gpu.commit().wait();
        if (!readback.copyToData(data)) throw std::runtime_error("MRT readback failed");
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t j = 0; j < pixels; ++j)
                if (data[i * pixels + j] != expected(i, j % size < size / 2)) throw std::runtime_error(message);
    };

    // The command owns the original targets and clear values even after rebinding.
    const auto left = pipeline.drawIndexed(draw);
    std::reverse(draw.colors.begin(), draw.colors.end());
    draw.clear = false;
    draw.scissor->x = size / 2;
    gpu << left;
    const auto expected_left = [](uint32_t i, bool left_half) {
        const auto value = uint8_t(i + 1u);
        return left_half ? Pixel{value, 0, 0, 255} : Pixel{0, value, 0, 255};
    };
    check("Per-output clear or indexed draw", expected_left);

    if (count == 1u) {
        // Reuse the same framebuffer through the original single-target API.
        Pipeline::DrawInfo legacy{original[0].image, draw.depth, draw.vertices, draw.indices, 3u};
        legacy.scissor = Pipeline::ScissorRect{0, 0, size / 2, size};
        legacy.clearColor = {0.f, 0.f, 1.f, 1.f};
        gpu << pipeline.drawIndexed(legacy);
        check("Legacy clearColor after a list draw", [](uint32_t, bool left_half) {
            return left_half ? Pixel{1, 0, 0, 255} : Pixel{0, 0, 255, 255};
        });

        // A fragment return value implicitly binds location zero.
        Kernel returned = []() -> Float4 { return make_float4(1.f / 255.f, 0.f, 0.f, 1.f); };
        const auto single = compile_raster(vertex, returned, caps, "raster-single-return");
        Pipeline implicit(single.variant(), {.blend = Pipeline::Blend::Opaque});
        legacy.clearColor = original[0].clearColor;
        gpu << implicit.drawIndexed(legacy);
        check("Single fragment return and explicit target(0) differ", expected_left);

        // Integer return values remain valid through the original opaque
        // path. Reject unsupported blending before it can poison the queue.
        Kernel integer = []() -> Uint { return Uint(7u); };
        const auto integers = compile_raster(vertex, integer, caps, "raster-single-uint");
        legacy.color = HardwareImage(size, size, Format::R32_UINT);
        legacy.clearColor = {};
        Pipeline blended(integers.variant());
        expect_invalid("Accepted blending on an integer attachment", [&] { return blended.drawIndexed(legacy); });
        Pipeline opaque(integers.variant(), {.blend = Pipeline::Blend::Opaque});
        gpu << opaque.drawIndexed(legacy) << legacy.color.copyTo(readback);
        gpu.commit().wait();
        std::array<uint32_t, pixels> values{};
        if (!readback.copyToData(values) || values.front() != 7u || values.back() != 0u)
            throw std::runtime_error("Legacy integer render target");
    }

    // Change only the last attachment of the cached framebuffer and render pass.
    if (count == caps.maxColorAttachments && HardwareImage::supportsFormat(Format::R32_FLOAT)) {
        auto mixed = draw;
        mixed.colors = original;
        mixed.colors.back() = {HardwareImage(size, size, Format::R32_FLOAT), {.5f, 0.f, 0.f, 1.f}};
        mixed.clear = true;
        mixed.scissor->x = 0;
        auto buffer = HardwareBuffer::readback(pixels * sizeof(float));
        gpu << pipeline.drawIndexed(mixed) << mixed.colors.back().image.copyTo(buffer);
        gpu.commit().wait();
        std::array<float, pixels> values{};
        if (!buffer.copyToData(values) || std::abs(values.front() - float(count) / 255.f) > 1e-6f ||
            values.back() != .5f) throw std::runtime_error("MRT mixed format or framebuffer reuse");
    }

    const Pipeline::IndexedIndirectPacket indexed[]{{3u}};
    gpu << pipeline.drawIndexedIndirect({draw, HardwareBuffer(indexed, Usage::RasterIndirect), 1u});
    check("MRT load or reordered indexed indirect draw", [count](uint32_t i, bool left_half) {
        return Pixel{uint8_t(left_half ? i + 1u : count - i), 0, 0, 255};
    });

    // No depth image. Add the fragment's red channel to each distinct green clear.
    Pipeline additive(program.variant(), {.blend = Pipeline::Blend::Additive});
    draw.colors = original;
    draw.depth = {};
    draw.clear = true;
    draw.scissor.reset();
    const Pipeline::IndirectPacket nonindexed[]{{3u}};
    gpu << additive.drawIndirect({draw, HardwareBuffer(nonindexed, Usage::RasterIndirect), 1u});
    check("MRT additive blend or non-indexed draw", [](uint32_t i, bool) {
        return Pixel{uint8_t(i + 1u), uint8_t(i + 1u), 0, 255};
    });
}
}// namespace

int main() try {
    const auto caps = ComputePipeline<>::capabilities();
    if (!caps.maxColorAttachments) throw std::runtime_error("Invalid device color attachment limit");
    for (uint32_t count = 1u; count <= caps.maxColorAttachments; ++count)
        test_targets(caps, count);
    std::cout << "MRT passed with 1 to " << caps.maxColorAttachments << " color targets\n";
    return EXIT_SUCCESS;
} catch (const std::exception &error) {
    std::cerr << "MRT test failed: " << error.what() << '\n';
    return EXIT_FAILURE;
}
