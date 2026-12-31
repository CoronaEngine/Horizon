#pragma once

#include <functional>
#include <span>

namespace ocarina {

// Build the EDSL graphs on the owner thread first. Each task may compile an
// independent graph into a distinct destination. All jobs finish before return.
// The worker limit includes the caller. One worker preserves serial compilation.
void compile_independent_kernels(std::span<const std::function<void()>> jobs, unsigned workers);

} // namespace ocarina
