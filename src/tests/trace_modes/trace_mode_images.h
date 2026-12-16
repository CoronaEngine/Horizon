#pragma once

#include "dsl/dsl.h"
#include "math/geometry.h"
#include "dsl/compiler/compute.h"
#include <Horizon.h>
#include <stdexcept>

namespace ocarina::test {

inline int trace_mode_images(TraceMode mode) {
    const auto caps = trace_capabilities(::ComputePipeline<>::capabilities());
    if (mode == TraceMode::RayQuery ? !caps.ray_query : !caps.ray_tracing_pipeline) return 77;
    HardwareExecutor gpu;
    const Accel empty;
    const auto extent = make_uint3(2u, 2u, 2u);
    const HardwareImage::CreateInfo plane_info{4, 2, HardwareImage::Format::RGBA32_UINT,
                                                HardwareImage::Usage::SampledStorageImage};
    const HardwareImage::CreateInfo volume_info{.width = 2, .height = 2, .format = HardwareImage::Format::RGBA32_UINT,
                                                .usage = HardwareImage::Usage::SampledStorageImage, .depth = 2};
    HardwareImage plane(plane_info), plane_copy(plane_info), volume(volume_info), volume_copy(volume_info);
    // This 128-byte argument exercises the batch parameter arena in both shader stages.
    Kernel kernel = [&](Texture2DVar a, Texture3DVar b, Var<array<uint, 32>> offsets) {
        Uint i = dispatch_id();
        Uint3 xyz = dispatch_idx();
        Uint2 xy = make_uint2(i % 4u, i / 4u);
        Float origin_x = 0.f;
        auto ray = make_ray(make_float3(origin_x, 0.f, 0.f), make_float3(0.f, 0.f, 1.f), 3.f);
        Uint increment = offsets[i] + cast<uint>(empty.trace_occlusion(ray));
        a.write(a.read<uint4>(xy) + increment, xy);
        b.write(b.read<uint4>(xyz) + 2u * increment, xyz);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "trace-mode-image-transfer", {mode});
    const auto expected_mode = mode == TraceMode::RayQuery ? ShaderExecutionMode::ComputeRayQuery :
                                                              ShaderExecutionMode::RayTracingPipeline;
    if (shader.execution_mode() != expected_mode) throw std::runtime_error("Image dispatch resolved to the wrong trace mode");
    array<uint, 32> offsets{};
    array<uint4, 8> seed{}, result2d{}, result3d{};
    for (uint i = 0; i < seed.size(); ++i) {
        offsets[i] = 3u * i + 1u;
        seed[i] = make_uint4(11u, 17u, 23u, 29u) + i;
    }
    gpu << plane.copyFrom(seed.data()) << volume.copyFrom(seed.data());
    auto run = [&](const auto &pipeline) {
        const auto args = shader.encode(extent, plane, volume, offsets);
        for (const auto &part : args.parts)
            gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                     args.arguments, args.address_offset, args.pointers);
    };
    const auto &variant = shader.variant();
    if (shader.execution_mode() == ShaderExecutionMode::RayTracingPipeline) run(RayTracePipeline<>(variant.rays));
    else run(ComputePipeline<>(variant.compute));
    gpu << plane.copyTo(plane_copy) << volume.copyTo(volume_copy);
    HardwareBuffer read2d(plane_copy.transferByteSize(), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer read3d(volume_copy.transferByteSize(), HardwareBuffer::Usage::StorageBuffer);
    gpu << plane_copy.copyTo(read2d) << volume_copy.copyTo(read3d);
    gpu.commit().wait();
    if (!read2d.copyToData(result2d) || !read3d.copyToData(result3d))
        throw std::runtime_error("Trace image readback failed");
    for (uint i = 0; i < seed.size(); ++i) {
        if (!all(result2d[i] == seed[i] + offsets[i])) throw std::runtime_error("2D trace image transfer differs");
        if (!all(result3d[i] == seed[i] + 2u * offsets[i])) throw std::runtime_error("3D trace image transfer differs");
    }
    return 0;
}

}// namespace ocarina::test
