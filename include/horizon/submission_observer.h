#pragma once

#include <cstdint>

namespace horizon {

// Optional telemetry at the actual Vulkan calls. Submission count and host
// duration are independent of the number of high-level commit() operations.
struct SubmissionEvent {
    enum class Kind : std::uint8_t { Submit, Present, Wait, Acquire };
    Kind kind;
    std::uintptr_t queue; // Opaque handle, zero for swapchain acquire or device wait.
    std::int32_t result;  // VkResult, including failures and retries.
    std::uint64_t elapsed_ns;
};

// Runs synchronously on the calling thread, potentially under a queue lock.
// Observers must not re-enter Horizon and must outlive any in-flight callbacks.
using SubmissionObserver = void (*)(const SubmissionEvent&) noexcept;
SubmissionObserver exchangeSubmissionObserver(SubmissionObserver observer) noexcept;

} // namespace horizon
