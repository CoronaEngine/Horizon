#pragma once

#include "core/stl.h"
#include "../core/expr.h"
#include "ast/function.h"
#include "math/basic_types.h"

namespace ocarina {

// Assignment proxy for an SV-semantic raster output.
template<typename T>
class RasterOutput {
private:
    const RefExpr *output_;

public:
    explicit RasterOutput(const RefExpr *output) noexcept : output_(output) {}

    template<typename U>
    void operator=(U &&value) const {
        Function::current()->assign(output_, OC_EXPR(OC_FORWARD(value)));
    }

    [[nodiscard]] const RefExpr *expression() const noexcept { return output_; }
};

// Vertex shader clip-space position: position() = clip_pos;
[[nodiscard]] inline RasterOutput<Float4> position() noexcept {
    return RasterOutput<Float4>{
        Function::current()->semantic_output(Variable::Tag::RASTER_POSITION, 0u,
                                             Type::of<remove_device_t<Float4>>())};
}

// Fragment shader render target: target() = color; or target(1) = color2;
[[nodiscard]] inline RasterOutput<Float4> target(uint index = 0u) noexcept {
    return RasterOutput<Float4>{
        Function::current()->semantic_output(Variable::Tag::RASTER_TARGET, index,
                                             Type::of<remove_device_t<Float4>>())};
}

}// namespace ocarina
