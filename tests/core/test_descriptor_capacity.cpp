#include "../../src/HardwareWrapper/HardwareVulkan/DescriptorCapacity.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {

struct Limits
{
    std::uint32_t maxUpdateAfterBindDescriptorsInAllPools;
    std::uint32_t maxPerStageUpdateAfterBindResources;
    std::uint32_t maxPerStageDescriptorUpdateAfterBindSamplers = 1000000;
    std::uint32_t maxDescriptorSetUpdateAfterBindSamplers = 1000000;
    std::uint32_t maxPerStageDescriptorUpdateAfterBindSampledImages = 1000000;
    std::uint32_t maxDescriptorSetUpdateAfterBindSampledImages = 1000000;
    std::uint32_t maxPerStageDescriptorUpdateAfterBindStorageBuffers = 1000000;
    std::uint32_t maxDescriptorSetUpdateAfterBindStorageBuffers = 1000000;
    std::uint32_t maxPerStageDescriptorUpdateAfterBindStorageImages = 1000000;
    std::uint32_t maxDescriptorSetUpdateAfterBindStorageImages = 1000000;
};

struct Case
{
    std::uint32_t pool;
    std::uint32_t stage;
    std::uint32_t storageLimit;
    std::array<std::uint32_t, 3> expected;
};

} // namespace

int main()
{
    using horizon::detail::calculateDescriptorCapacity;
    constexpr Case cases[] = {
        {1000000, 1000000, 1000000, {100000, 100000, 100000}},
        {599999, 1000000, 1000000, {99999, 99999, 99999}},
        {60000, 60000, 1000000, {10000, 10000, 10000}},
        {10000, 10000, 1000000, {1666, 1666, 1666}},
        {6000, 1000000, 1000000, {1000, 1000, 1000}},
        {1000000, 1000000, 512, {100000, 512, 100000}},
        {0, 10000, 1000000, {1666, 1666, 1666}},
    };
    for (const auto &test : cases)
    {
        Limits limits{test.pool, test.stage};
        limits.maxDescriptorSetUpdateAfterBindStorageBuffers = test.storageLimit;
        const auto counts = calculateDescriptorCapacity(limits).counts;
        if (counts != test.expected)
        {
            std::cerr << "Unexpected descriptor capacities for limits " << test.pool << ", "
                      << test.stage << ", " << test.storageLimit << ". Got " << counts[0]
                      << ", " << counts[1] << ", " << counts[2] << '\n';
            return 1;
        }
    }

    Limits limits{1000000, 1000000};
    limits.maxDescriptorSetUpdateAfterBindSamplers = 32000;
    if (calculateDescriptorCapacity(limits).counts[0] != 32000) return 1;
    limits.maxPerStageDescriptorUpdateAfterBindSamplers = 16000;
    if (calculateDescriptorCapacity(limits).counts[0] != 16000) return 1;
    limits.maxPerStageDescriptorUpdateAfterBindStorageImages = 0;
    if (calculateDescriptorCapacity(limits).counts[2] != 0 ||
        calculateDescriptorCapacity(Limits{5, 5}).counts[0] != 0) return 1;

    try
    {
        (void)calculateDescriptorCapacity(Limits{0, 0});
    }
    catch (const std::runtime_error &error)
    {
        if (std::string_view(error.what()).find("does not support update-after-bind") != std::string_view::npos)
            return 0;
        std::cerr << "Unexpected descriptor-indexing error. " << error.what() << '\n';
        return 1;
    }
    std::cerr << "Accepted a device with no update-after-bind descriptor support\n";
    return 1;
}
