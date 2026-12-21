#pragma once

#include "ExampleOutput.h"
#include "dsl/compiler/compute.h"

#include <iostream>
#include <stdexcept>
#include <variant>

namespace ocarina_example {

// BYTE4 texture stores truncate. Preserve the examples' rounding to the nearest byte.
inline ocarina::Float3 quantize_rgb8(const ocarina::Float3 &rgb) {
    const ocarina::Float3 bytes = ocarina::clamp(rgb, 0.f, 1.f) * 255.f + .5f;
    return ocarina::floor(bytes) / 255.f;
}

using TracePipeline = std::variant<ComputePipeline<>, RayTracePipeline<>>;

// Check the requested backend before preparing a hardware or software scene.
inline ocarina::TargetCapabilities trace_target(ocarina::TraceMode mode) {
    const auto caps = ComputePipeline<>::capabilities();
    if (mode == ocarina::TraceMode::RayTracingPipeline) {
        if (!caps.accelerationStructure || !caps.rayTracingPipeline)
            throw std::runtime_error("RayTracingPipeline unavailable without VK_KHR_acceleration_structure "
                                     "and VK_KHR_ray_tracing_pipeline");
        if (!ocarina::trace_capabilities(caps).ray_tracing_pipeline)
            throw std::runtime_error("RayTracingPipeline unavailable while OC_SOFTWARE_TRACE=1 forces software tracing");
    }
    return caps;
}

template<typename Signature>
void init_trace_pipeline(TracePipeline &pipeline, const ocarina::KernelProgram<Signature> &shader) {
    using Mode = ocarina::ShaderExecutionMode;
    const auto actual = shader.execution_mode();
    if (shader.requested_options().trace_mode == ocarina::TraceMode::RayTracingPipeline &&
        actual != Mode::RayTracingPipeline)
        throw std::runtime_error("RayTracingPipeline requested but the kernel did not compile for native ray tracing");
    if (actual == Mode::RayTracingPipeline) {
        pipeline.emplace<RayTracePipeline<>>(shader.variant().rays);
        std::cout << "trace_mode=RayTracingPipeline\n";
    } else if (actual == Mode::ComputeRayQuery || actual == Mode::ComputeSoftwareTrace) {
        pipeline.emplace<ComputePipeline<>>(shader.variant().compute);
        std::cout << (actual == Mode::ComputeRayQuery ? "trace_mode=ComputeRayQuery\n"
                                                      : "trace_mode=ComputeSoftwareTrace\n");
    } else {
        throw std::logic_error("Expected a ray tracing kernel");
    }
}

template<typename Signature, typename... Args>
void trace_frame(Output &frame, const TracePipeline &pipeline,
                 const ocarina::KernelProgram<Signature> &shader, const Args &...inputs) {
    const auto args = shader.encode(ocarina::make_uint2(width, height), inputs..., frame.color);
    std::visit([&](const auto &active) {
        for (const auto &part : args.parts)
            frame.gpu << active.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                         args.arguments, args.address_offset, args.pointers);
    }, pipeline);
    frame.finish_frame();
}

} // namespace ocarina_example
