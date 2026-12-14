//
// State for the native `$for (init; cond; step)` header.
//

#pragma once

#include "core/util/logging.h"

#include <cstdint>

namespace ocarina {

class Expression;

namespace detail {

// Ocarina's Var is not a host value, so the native `$for` header is only used
// to build the AST: the host `for` runs one iteration, the loop variable is a
// regular DSL local declared by the init, the condition is the device
// expression converted to bool once by the host loop, and the body is recorded
// while the body phase is active. While the header is evaluated, expression
// temporaries are not materialized into locals (they would be emitted before
// the loop and become stale); the body behaves like any other DSL code.
enum class ForHeaderPhase : uint8_t { Header, Body, Step };

struct ForHeaderState {
    ForHeaderState *previous{};
    const Expression *condition{};
    uint32_t condition_checks{};
    ForHeaderPhase phase{ForHeaderPhase::Header};
};

inline thread_local ForHeaderState *current_for_header{nullptr};

[[nodiscard]] inline bool for_header_suppressed() noexcept {
    const ForHeaderState *state = current_for_header;
    return state != nullptr && state->phase != ForHeaderPhase::Body;
}

// Called by Var<bool>'s host conversion. The first check captures the device
// condition and lets the host `for` enter its body once; the second check ends
// the host loop. A conversion outside a for header is an error: device bools
// must be used through $if/$while/$for.
[[nodiscard]] inline bool for_header_condition(const Expression *condition) noexcept {
    ForHeaderState *state = current_for_header;
    if (state == nullptr || state->phase == ForHeaderPhase::Body) {
        OC_ERROR("A device bool can only be converted to host bool as a $for condition");
        return false;
    }
    if (state->condition_checks++ == 0u) {
        state->condition = condition;
        return true;
    }
    return false;
}

}// namespace detail
}// namespace ocarina
