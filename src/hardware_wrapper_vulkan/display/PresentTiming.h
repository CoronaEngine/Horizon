#pragma once

#include <cstdint>
#include <optional>
#include <utility>

// One instance belongs to one displayer. Never subtract across swapchain lifetimes
// or a failed presentation. Timestamps are sampled at the actual API entry point.
class PresentTiming
{
public:
    explicit PresentTiming(std::int64_t frequency) : frequency_(frequency) {}

    void reset()
    {
        previous_.reset();
        ++generation_;
    }

    [[nodiscard]] std::uint64_t generation() const { return generation_; }

    std::optional<double> record(std::int64_t timestamp, bool presented)
    {
        if (!presented)
        {
            previous_.reset();
            return std::nullopt;
        }
        const auto previous = std::exchange(previous_, timestamp);
        if (!previous) return std::nullopt;
        return static_cast<double>(timestamp - *previous) * 1000.0 / static_cast<double>(frequency_);
    }

private:
    std::int64_t frequency_;
    std::uint64_t generation_{};
    std::optional<std::int64_t> previous_;
};
