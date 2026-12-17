#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>

namespace horizon::detail {

struct DescriptorCapacity
{
    static constexpr std::uint32_t preferred = 100000u; // Shared by 2D and 3D resources in each table.
    static constexpr std::uint32_t tableCount = 3u;
    static constexpr std::uint32_t poolHeadroom = 2u;

    std::uint64_t aggregateBudget;
    std::array<std::uint32_t, tableCount> counts;
};

// Accept the device's descriptor-indexing properties or a CPU fixture with the same limits.
[[nodiscard]] constexpr DescriptorCapacity calculateDescriptorCapacity(const auto &props)
{
    if (props.maxUpdateAfterBindDescriptorsInAllPools == 0u &&
        props.maxPerStageUpdateAfterBindResources == 0u)
    {
        throw std::runtime_error(
            "Device does not support update-after-bind descriptor indexing: "
            "maxUpdateAfterBindDescriptorsInAllPools and maxPerStageUpdateAfterBindResources are both 0");
    }

    // A zero limit is ignored when another limit is available.
    const auto nonzeroMin = [](std::initializer_list<std::uint64_t> values, std::uint64_t fallback)
    {
        std::uint64_t result = fallback;
        for (std::uint64_t value : values)
            if (value != 0u) result = std::min(result, value);
        return result;
    };

    // The preferred capacity applies to each table. Share the aggregate limits
    // across all tables, allowing for the extra descriptors reserved in each pool.
    constexpr std::uint64_t scale = DescriptorCapacity::tableCount * DescriptorCapacity::poolHeadroom;
    const auto aggregateBudget = nonzeroMin({props.maxUpdateAfterBindDescriptorsInAllPools,
                                             props.maxPerStageUpdateAfterBindResources},
                                            DescriptorCapacity::preferred * scale) / scale;
    const auto capacity = [=](std::initializer_list<std::uint64_t> limits)
    {
        return static_cast<std::uint32_t>(std::min(aggregateBudget, std::min(limits)));
    };

    // A combined image sampler consumes one slot of both types.
    return {aggregateBudget,
            {capacity({props.maxPerStageDescriptorUpdateAfterBindSampledImages,
                       props.maxDescriptorSetUpdateAfterBindSampledImages,
                       props.maxPerStageDescriptorUpdateAfterBindSamplers,
                       props.maxDescriptorSetUpdateAfterBindSamplers}),
             capacity({props.maxPerStageDescriptorUpdateAfterBindStorageBuffers,
                       props.maxDescriptorSetUpdateAfterBindStorageBuffers}),
             capacity({props.maxPerStageDescriptorUpdateAfterBindStorageImages,
                       props.maxDescriptorSetUpdateAfterBindStorageImages})}};
}

} // namespace horizon::detail
