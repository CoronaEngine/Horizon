#include "dsl/compiler/compute.h"
#include "dsl/compiler/raster.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace ocarina;

namespace {

using Pipeline = ::RasterPipeline<>;
using BufferUsage = HardwareBuffer::Usage;
using Pixel = std::array<uint8_t, 4>;
constexpr Pixel red{255, 0, 0, 255}, green{0, 255, 0, 255}, blue{0, 0, 255, 255};
constexpr uint prefix = 4u, stride = 6u, words = prefix + stride + 4u;
static_assert(sizeof(Pipeline::IndirectPacket) == 16);
static_assert(sizeof(Pipeline::IndexedIndirectPacket) == 20);

void expect_invalid(const char *message, auto make_command) {
    try {
        (void)make_command();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error(message);
}

}// namespace

int main() try {
    const auto caps = ComputePipeline<>::capabilities();
    Kernel vertex = [](Float4 input) -> Float2 {
        position() = make_float4(input.x, input.y, 0.5f, 1.f);
        return make_float2(input.z, input.w);
    };
    Kernel fragment = [](Float2 color) {
        target() = make_float4(color.x, color.y, 0.f, 1.f);
    };
    const auto program = compile_raster(vertex, fragment, caps, "indirect-draw");
    Pipeline pipeline(program.variant(), {.blend = Pipeline::Blend::Opaque});

    // The two packets draw disjoint triangles. A missing packet or an incorrect
    // first vertex cannot produce both expected center pixels.
    const float4 vertices[]{
        make_float4(-1.f, -1.f, 1.f, 0.f), make_float4(0.f, -1.f, 1.f, 0.f), make_float4(-0.5f, 1.f, 1.f, 0.f),
        make_float4(0.f, -1.f, 0.f, 1.f), make_float4(1.f, -1.f, 0.f, 1.f), make_float4(0.5f, 1.f, 0.f, 1.f),
    };
    constexpr uint32_t size = 64u;
    HardwareExecutor gpu;
    HardwareImage color(size, size, HardwareImage::Format::RGBA8_UNORM);
    HardwareImage depth(size, size, HardwareImage::Format::D32_FLOAT, HardwareImage::Usage::DepthImage);
    HardwareBuffer vertex_buffer(vertices, BufferUsage::VertexBuffer);
    auto readback = HardwareBuffer::readback(color.transferByteSize());
    std::vector<uint8_t> pixels(size * size * 4u);
    auto check_frame = [&](const char *message, Pixel left, Pixel right) {
        gpu << color.copyTo(readback);
        gpu.commit().wait();
        if (!readback.copyToData(pixels)) throw std::runtime_error("color readback failed");
        auto sample = [&](uint32_t x) {
            const auto *p = pixels.data() + ((size / 2u) * size + x) * 4u;
            return Pixel{p[0], p[1], p[2], p[3]};
        };
        if (sample(size / 4u) != left || sample(3u * size / 4u) != right)
            throw std::runtime_error(message);
    };

    // Write two native commands into a padded stream. Submit the dispatch and
    // the draw together so the indirect read depends on the GPU storage write.
    auto commands = HardwareBuffer::deviceLocal(words, sizeof(uint), BufferUsage::RasterIndirect);
    Kernel generate = [](BufferVar<uint> out) {
        Uint id = dispatch_id();
        Uint start = prefix + id * stride;
        out.write(start, 3u);
        out.write(start + 1u, 1u);
        out.write(start + 2u, 3u * id);
        out.write(start + 3u, 0u);
    };
    generate.function()->set_block_dim(1u);
    const auto writer = compile_kernel(generate, caps, "write-indirect-commands");
    ComputePipeline<> compute(writer.variant().compute);
    const auto args = writer.encode(2u, commands);
    gpu << commands.fill(0);
    for (const auto &part : args.parts)
        gpu << compute.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                args.arguments, args.address_offset, args.pointers);
    Pipeline::DrawInfo draw{color, depth, vertex_buffer};
    draw.clearColor = {0.f, 0.f, 1.f, 1.f};
    const Pipeline::IndirectDrawInfo stream{draw, commands, 2u, prefix * sizeof(uint), stride * sizeof(uint)};
    gpu << pipeline.drawIndirect(stream);
    check_frame("compute-generated indirect packets", red, green);

    // An empty stream must not open a new render pass or clear the target.
    auto empty = stream;
    empty.count = 0u;
    gpu << pipeline.drawIndirect(empty);
    check_frame("zero indirect count cleared the image", red, green);

    auto invalid = stream;
    invalid.commands = HardwareBuffer(words, sizeof(uint), BufferUsage::StorageBuffer);
    expect_invalid("accepted storage-only commands", [&] { return pipeline.drawIndirect(invalid); });
    invalid = stream;
    invalid.offset = 2u;
    expect_invalid("accepted an unaligned offset", [&] { return pipeline.drawIndirect(invalid); });
    invalid.offset = UINT64_MAX - 3u;
    expect_invalid("accepted an overflowing offset", [&] { return pipeline.drawIndirect(invalid); });
    invalid = stream;
    invalid.stride = 18u;
    expect_invalid("accepted an unaligned stride", [&] { return pipeline.drawIndirect(invalid); });
    invalid = stream;
    invalid.offset += 4u;
    expect_invalid("accepted a truncated final packet", [&] { return pipeline.drawIndirect(invalid); });

    // Tightly packed indexed packets use the default stride. The index prefix
    // is degenerate, and the first packet uses a negative base vertex.
    const Pipeline::IndexedIndirectPacket packets[]{{3u, 1u, 1u, -1}, {3u, 1u, 5u, 2}};
    HardwareBuffer indexed_commands(packets, BufferUsage::RasterIndirect);
    auto indexed_draw = [&]<class Index>() {
        const Index indices[]{1, 1, 2, 3, 1, 1, 2, 3};
        Pipeline::IndirectDrawInfo info{draw, indexed_commands, 2u};
        info.draw.index32 = sizeof(Index) == 4u;
        info.draw.indices = HardwareBuffer(indices, BufferUsage::IndexBuffer);
        info.draw.scissor = Pipeline::ScissorRect{0, 0, size / 2u, size};
        gpu << pipeline.drawIndexedIndirect(info);
        check_frame("indexed indirect scissor", red, blue);

        info.draw.scissor.reset();
        gpu << pipeline.drawIndexedIndirect(info);
        info.count = 0u;
        gpu << pipeline.drawIndexedIndirect(info);
        check_frame("indexed packets or zero indexed count", red, green);

        info.count = 2u;
        info.stride = sizeof(Pipeline::IndirectPacket);
        expect_invalid("accepted a short indexed stride", [&] { return pipeline.drawIndexedIndirect(info); });
        info.stride = 0u;
        info.draw.indices = {};
        expect_invalid("accepted missing indices", [&] { return pipeline.drawIndexedIndirect(info); });
    };
    indexed_draw.template operator()<uint16_t>();
    indexed_draw.template operator()<uint32_t>();

    // Both packets share exactly the same vertices and indices. Only the
    // draw number can move the second triangle and select its color.
    Float distance;
    bool tint = true;
    Kernel shared_vertex = [&](Float4 input) -> Float2 {
        const Float packet = cast<float>(draw_id());
        position() = make_float4(input.x + distance * packet, input.y, 0.5f, 1.f);
        Float2 result = make_float2(1.f, 0.f);
        $if (tint) { result = make_float2(1.f - packet, packet); }
        return result;
    };
    auto shared = compile_raster(shared_vertex, fragment, caps, "indirect-draw-id");
    if (!caps.shaderDrawParameters) {
        expect_invalid("accepted draw_id without shaderDrawParameters",
                       [&] { return Pipeline(shared.variant(), {.blend = Pipeline::Blend::Opaque}); });
        std::cout << "Indirect raster draws passed, unsupported draw_id rejected" << std::endl;
        return EXIT_SUCCESS;
    }
    shared.set(distance, 1.f);
    const auto params = shared.parameters();
    const uint indices[]{0u, 1u, 2u};
    draw.indices = HardwareBuffer(indices, BufferUsage::IndexBuffer);
    draw.indexCount = 3u;
    const Pipeline::IndexedIndirectPacket repeated[]{{3u}, {3u}};
    const HardwareBuffer repeats(repeated, BufferUsage::RasterIndirect);
    for (bool enabled : {true, false}) {
        tint = enabled;
        Pipeline shared_pipeline(shared.variant(), {.blend = Pipeline::Blend::Opaque});
        gpu << shared_pipeline.drawIndexedIndirect({draw, repeats, 2u}, params.push);
        check_frame("shared mesh draw_id or push constant", red, enabled ? green : red);
        gpu << shared_pipeline.drawIndexed(draw, params.push);
        check_frame("direct draw_id must start at zero", red, blue);
    }

    // The first packet at a nonzero offset still has ID zero. This vertex
    // kernel leaves the entire push constant range to the batch offset.
    Kernel unindexed_vertex = [](Float4 input) -> Float2 {
        const Float packet = cast<float>(draw_id());
        position() = make_float4(input.x + packet, input.y, 0.5f, 1.f);
        return make_float2(1.f - packet, packet);
    };
    const auto unindexed = compile_raster(unindexed_vertex, fragment, caps, "indirect-draw-id-unindexed");
    Pipeline unindexed_pipeline(unindexed.variant(), {.blend = Pipeline::Blend::Opaque});
    const Pipeline::IndirectPacket unindexed_packets[]{{0u}, {3u}, {3u}};
    const HardwareBuffer unindexed_commands(unindexed_packets, BufferUsage::RasterIndirect);
    draw.indices = {};
    draw.indexCount = 0u;
    gpu << unindexed_pipeline.drawIndirect({draw, unindexed_commands, 2u, sizeof(Pipeline::IndirectPacket)});
    check_frame("non-indexed draw_id with offset", red, green);
    std::cout << "Indirect raster draws passed" << std::endl;
    return EXIT_SUCCESS;
} catch (const std::exception &error) {
    std::cerr << "Indirect draw test failed: " << error.what() << std::endl;
    return EXIT_FAILURE;
}
