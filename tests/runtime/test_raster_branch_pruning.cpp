#include "dsl/compiler/compute.h"
#include "dsl/compiler/raster.h"

#include <map>
#include <cstdlib>
#include <iostream>
#include <vector>

using namespace ocarina;

namespace {

struct Vertex {
    float position[3];
    float uv[2];
};

bool failures = false;

void check(bool condition, const char *what) {
    if (condition) return;
    if (!failures) std::cerr << "raster branch pruning: " << what << std::endl;
    failures = true;
}

}// namespace

int main() {
    using Pipeline = ::RasterPipeline<>;
    constexpr Pipeline::State opaque{.blend = Pipeline::Blend::Opaque};
    const auto caps = ComputePipeline<>::capabilities();
    constexpr uint32_t width = 64u;
    constexpr uint32_t height = 64u;
    HardwareImage color(width, height, HardwareImage::Format::RGBA8_UNORM);
    HardwareImage depth(width, height, HardwareImage::Format::D32_FLOAT, HardwareImage::Usage::DepthImage);
    HardwareExecutor gpu;

    // Host conditions in both raster stages: the vertex branch moves the
    // triangle offscreen, the fragment branch picks a red or a blue target.
    bool host_shift = false;
    bool host_red = true;

    Kernel vertex = [&](Float3 pos, Float2 uv) -> Float2 {
        $if(host_shift) {
            position() = make_float4(pos.x + 10.f, pos.y, 0.5f, 1.f);
        }
        $else {
            position() = make_float4(pos.x, pos.y, 0.5f, 1.f);
        }
        return uv;
    };
    Kernel fragment = [&](Float2 uv) {
        // Each branch writes target() directly; position()/target() become an
        // inout OcarinaVertexOutput/OcarinaFragmentOutput branch parameter.
        $if(host_red) {
            target() = make_float4(1.f, uv.y * 0.25f, 0.f, 0.5f);
        }
        $else {
            target() = make_float4(uv.x * 0.25f, 0.05f, 1.f, 1.f);
        }
    };

    auto code = compile_raster(vertex, fragment, caps, "branch-pruning-raster");
    auto configure_variant = [&](size_t index) {
        host_shift = (index & 1u) != 0u;
        host_red = (index & 2u) != 0u;
    };
    const size_t prepared = code.prepare_variants(4u, configure_variant, 2u);
    check(prepared == 4u, "raster batch should prepare every host variant");
    check(code.prepare_variants(4u, configure_variant, 2u) == 0u,
          "raster batch should reuse already prepared variants");
    host_shift = false;
    host_red = true;
    auto invalid = code.variant();
    invalid.vertexAttributes.front().format = static_cast<Pipeline::VertexFormat>(0xff);
    try {
        Pipeline rejected(std::move(invalid), opaque);
        check(false, "unknown vertex format must be rejected before drawing");
    } catch (const std::invalid_argument &) {}

    std::vector<Vertex> vertices{
        {{-1.f, -1.f, 0.f}, {0.f, 0.f}},
        {{3.f, -1.f, 0.f}, {2.f, 0.f}},
        {{-1.f, 3.f, 0.f}, {0.f, 2.f}},
    };
    std::vector<uint32_t> indices{0u, 1u, 2u};
    HardwareBuffer vertex_buffer, index_buffer;
    gpu << vertex_buffer.createDeviceLocal(HardwareBuffer::Usage::VertexBuffer, vertices.data(),
                                           vertices.size(), sizeof(Vertex))
        << index_buffer.createDeviceLocal(HardwareBuffer::Usage::IndexBuffer, indices.data(),
                                          indices.size(), sizeof(uint32_t));
    const Pipeline::DrawInfo triangle{color, depth, vertex_buffer, index_buffer, 3u};
    HardwareBuffer readback(color.transferByteSize(), HardwareBuffer::Usage::StorageBuffer);
    vector<uint8_t> pixels(size_t(width) * height * 4u);
    std::map<const Pipeline::RuntimeShader *, Pipeline> pipelines;
    auto center = [&]() -> const uint8_t * {
        return &pixels[(size_t(height / 2u) * width + width / 2u) * 4u];
    };

    // Switching back to red after blue must reuse the linked red variant.
    struct BranchCase { bool shift, red; };
    constexpr BranchCase cases[]{{true, true}, {false, true}, {false, false}, {false, true}};
    for (const auto &branch : cases) {
        host_shift = branch.shift;
        host_red = branch.red;
        const auto &variant = code.variant();
        auto &pipeline = pipelines.try_emplace(&variant, variant, opaque).first->second;
        gpu << pipeline.drawIndexed(triangle) << color.copyTo(readback);
        gpu.commit().wait();
        check(readback.copyToData(pixels), "render target readback failed");
        const auto *pixel = center();
        if (branch.shift)
            check(pixel[0] < 8u && pixel[1] < 8u && pixel[2] < 8u,
                  "vertex true branch should move the triangle offscreen");
        else if (branch.red)
            check(pixel[0] > 245u && pixel[2] < 64u && pixel[3] >= 127u && pixel[3] <= 128u,
                  "explicit opaque blending should preserve red and its alpha");
        else
            check(pixel[2] > 200u && pixel[0] < 64u, "fragment false branch should render blue");
    }
    check(pipelines.size() == 3u, "revisited host conditions must reuse the linked shader");

    // The default pipeline blends the same half-alpha red over blue.
    Pipeline blended(code.variant());
    auto background = triangle;
    background.clearColor = {0.f, 0.f, 1.f, 1.f};
    auto empty = triangle;
    empty.indexCount = 0u;
    gpu << blended.drawIndexed(background) << blended.drawIndexed(empty) << color.copyTo(readback);
    gpu.commit().wait();
    check(readback.copyToData(pixels), "render target readback failed");
    const auto *mixed = center();
    check(mixed[0] >= 127u && mixed[0] <= 128u && mixed[2] >= 127u && mixed[2] <= 128u &&
          mixed[3] == 255u, "default alpha blending must survive a zero-index draw with clear enabled");

    // Exercise two resource kinds whose host Type::size() is zero. The fragment
    // must see both the direct byte buffer and the bindless table.
    const auto red = make_float4(1.f, 0.f, 0.f, 0.f);
    const auto green = make_float4(0.f, 1.f, 0.f, 1.f);
    HardwareBuffer byte_storage(sizeof(red), HardwareBuffer::Usage::StorageBuffer, &red);
    HardwareBuffer palette(sizeof(green), HardwareBuffer::Usage::StorageBuffer, &green);
    ByteBuffer bytes{byte_storage};
    BindlessArray table;
    const uint slot = static_cast<uint>(table.emplace(palette));
    Kernel passthrough = [](Float3 pos, Float2 uv) -> Float2 {
        position() = make_float4(pos.x, pos.y, 0.5f, 1.f);
        return uv;
    };
    Kernel resources = [&](Float2) {
        Float4 direct = bytes.expr().load_as<float4>(0u, false);
        Float4 indexed = table.buffer_var<float4>(slot).read(0u);
        target() = direct + indexed;
    };
    const auto resources_code = compile_raster(passthrough, resources, caps, "raster-resource-layout");
    Pipeline resources_pipeline(resources_code.variant(), opaque);
    const auto args = resources_code.parameters();
    gpu << resources_pipeline.drawIndexed(triangle, args.push, args.bindings, args.uniform,
                                          args.arguments, args.address_offset, args.pointers);
    gpu << color.copyTo(readback);
    gpu.commit().wait();
    check(readback.copyToData(pixels), "render target readback failed");
    const uint8_t *pixel = center();
    check(pixel[0] > 245u && pixel[1] > 245u && pixel[2] < 8u && pixel[3] > 245u,
          "byte buffer and bindless captures should combine into yellow");

    // The first local capture in each stage has the same name. The vertex
    // stage passes red to the fragment stage, which independently adds green.
    HardwareBuffer vertex_color(sizeof(red), HardwareBuffer::Usage::StorageBuffer, &red);
    const float4 clip_positions[]{make_float4(-1.f, -1.f, 0.5f, 1.f),
                                  make_float4(3.f, -1.f, 0.5f, 1.f),
                                  make_float4(-1.f, 3.f, 0.5f, 1.f)};
    HardwareBuffer positions(clip_positions, HardwareBuffer::Usage::VertexBuffer);
    Kernel capture_vertex = [&](Float4 pos) -> Float4 {
        Float4 value = Buffer<float4>{vertex_color}.read(0u, false);
        position() = pos;
        return value;
    };
    Kernel capture_fragment = [&](Float4 value) {
        Float4 extra = Buffer<float4>{palette}.read(0u, false);
        target() = value + extra;
    };
    const auto capture_code = compile_raster(capture_vertex, capture_fragment, caps, "raster-stage-captures");
    Pipeline captures(capture_code.variant(), opaque);
    const auto colors = capture_code.parameters();
    gpu << captures.drawIndexed({color, depth, positions, index_buffer, 3u},
                                colors.push, colors.bindings, colors.uniform);
    gpu << color.copyTo(readback);
    gpu.commit().wait();
    check(readback.copyToData(pixels), "render target readback failed");
    pixel = center();
    check(pixel[0] > 245u && pixel[1] > 245u && pixel[2] < 8u && pixel[3] > 245u,
          "stage-local resource names must preserve the vertex and fragment colors");

    // Only the triangle at absolute vertex 4 and index 6 has area.
    const float4 padded_positions[]{clip_positions[0], clip_positions[0], clip_positions[0],
                                    clip_positions[0], clip_positions[0], clip_positions[1], clip_positions[2]};
    HardwareBuffer shared_vertices(padded_positions, HardwareBuffer::Usage::VertexBuffer);
    auto test_offsets = [&]<typename Index>() {
        const Index padded_indices[]{0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u, 2u, 2u};
        HardwareBuffer shared_indices(padded_indices, HardwareBuffer::Usage::IndexBuffer);
        Pipeline::DrawInfo info{color, depth, shared_vertices, shared_indices, 3u, sizeof(Index) == 4u};
        info.firstIndex = 6u;
        info.vertexOffset = 4;
        gpu << captures.drawIndexed(info, colors.push, colors.bindings, colors.uniform);
        gpu << color.copyTo(readback);
        gpu.commit().wait();
        check(readback.copyToData(pixels), "render target readback failed");
        const auto *p = center();
        check(p[0] > 245u && p[1] > 245u && p[2] < 8u, "indexed draw must apply both offsets");
        info.indexCount = 5u;
        try {
            (void)captures.drawIndexed(info, colors.push, colors.bindings, colors.uniform);
            check(false, "an index range crossing its allocation must be rejected");
        } catch (const std::invalid_argument &) {}
    };
    test_offsets.template operator()<uint16_t>();
    test_offsets.template operator()<uint32_t>();

    std::cout << (failures ? "raster branch pruning failed" : "raster branch pruning checks passed")
              << std::endl;
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
