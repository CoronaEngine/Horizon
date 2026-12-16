#include <Horizon.h>
#include <stdexcept>
#include <string_view>

using Caps = ComputePipeline<>::Capabilities;

static bool rejected(const Caps &caps, ktm::uvec3 dim, std::string_view reason) {
    try {
        caps.validateRayDispatch(dim);
    } catch (const std::out_of_range &error) {
        return std::string_view(error.what()).find(reason) != std::string_view::npos;
    }
    return false;
}

int main() {
    Caps caps{};
    caps.maxRayDimensions = ktm::uvec3(8, 16, 32);
    caps.maxRayDispatchInvocationCount = 64;
    caps.validateRayDispatch(ktm::uvec3(4, 4, 4));
    caps.validateRayDispatch(ktm::uvec3(8, 1, 8));
    if (!rejected(caps, ktm::uvec3(9, 2, 3), "axis 0") ||
        !rejected(caps, ktm::uvec3(1, 17, 3), "axis 1") ||
        !rejected(caps, ktm::uvec3(1, 2, 33), "axis 2") ||
        !rejected(caps, ktm::uvec3(5, 13, 1), "maxRayDispatchInvocationCount")) return 1;

    caps.maxRayDimensions = ktm::uvec3(UINT32_MAX);
    caps.maxRayDispatchInvocationCount = UINT32_MAX;
    caps.validateRayDispatch(ktm::uvec3(UINT32_MAX, 1, 1));
    caps.validateRayDispatch(ktm::uvec3(UINT32_MAX, UINT32_MAX, 0));
    caps.validateRayDispatch(ktm::uvec3(0, UINT32_MAX, UINT32_MAX));
    if (!rejected(caps, ktm::uvec3(65536, 65536, 1), "maxRayDispatchInvocationCount") ||
        !rejected(caps, ktm::uvec3(1u << 31u, 1u << 31u, 4), "maxRayDispatchInvocationCount")) return 1;
}
