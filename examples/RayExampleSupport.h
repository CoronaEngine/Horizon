#pragma once

#include "ExampleOutput.h"
#include "dsl/compiler/compute.h"

#include <variant>

namespace ocarina_example {

// BYTE4 texture stores truncate. Preserve the examples' rounding to the nearest byte.
inline ocarina::Float3 quantize_rgb8(const ocarina::Float3 &rgb) {
    const ocarina::Float3 bytes = ocarina::clamp(rgb, 0.f, 1.f) * 255.f + .5f;
    return ocarina::floor(bytes) / 255.f;
}

using TracePipeline = std::variant<ComputePipeline<>, RayTracePipeline<>>;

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
