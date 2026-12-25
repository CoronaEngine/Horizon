#pragma once

#include <horizon/submission_observer.h>
#include <atomic>
#include <chrono>

namespace horizon::detail {

inline constinit std::atomic<SubmissionObserver> submissionObserver{};

template<class F>
auto observeSubmission(SubmissionEvent::Kind kind, std::uintptr_t queue, F operation) {
    const auto observer = submissionObserver.load(std::memory_order_acquire);
    if (!observer) return operation();
    using Clock = std::chrono::steady_clock;
    const auto before = Clock::now();
    const auto result = operation();
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - before);
    observer({kind, queue, static_cast<std::int32_t>(result), static_cast<std::uint64_t>(elapsed.count())});
    return result;
}

} // namespace horizon::detail
