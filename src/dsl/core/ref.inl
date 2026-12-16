//
// Created by Zero on 14/01/2023.
//

#pragma once

#include "../types/rtx.h"
#include "../api/stmt_builder.h"
#include "../diagnostics/printer.h"

namespace ocarina::detail {

Var<bool> Ref<Accel>::trace_occlusion(const Var<Ray> &ray) const noexcept {
    const CallExpr *expr = Function::current()->call_builtin(Type::of<bool>(),
                                                             CallOp::TRACE_OCCLUSION,
                                                             {expression(), OC_EXPR(ray)});
    return eval<bool>(expr);
}

Var<TriangleHit> Ref<Accel>::trace_closest(const Var<Ray> &ray) const noexcept {
    const CallExpr *expr = Function::current()->call_builtin(Type::of<TriangleHit>(),
                                                             CallOp::TRACE_CLOSEST,
                                                             {expression(), OC_EXPR(ray)});
    return eval<TriangleHit>(expr);
}

Var<TriangleHit> Ref<Accel>::trace_closest(const Var<Ray> &ray, Var<float> &distance) const noexcept {
    const Expression *output = OC_EXPR(distance);
    output->mark(Usage::READ_WRITE);
    const CallExpr *expr = Function::current()->call_builtin(Type::of<TriangleHit>(),
                                                             CallOp::TRACE_CLOSEST_WITH_DISTANCE,
                                                             {expression(), OC_EXPR(ray), output});
    return eval<TriangleHit>(expr);
}

}// namespace ocarina::detail
