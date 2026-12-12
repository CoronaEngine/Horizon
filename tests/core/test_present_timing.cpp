#include "../../src/HardwareWrapperVulkan/DisplayVulkan/PresentTiming.h"

#include <cmath>
#include <stdexcept>

namespace {
void require(bool value) {
    if (!value) throw std::runtime_error("Present-to-Present interval mismatch");
}
}

int main() {
    PresentTiming first(1000000);
    require(!first.record(1000000, true));
    const auto interval = first.record(1016000, true);
    require(interval && std::abs(*interval - 16.0) < 1e-9);

    PresentTiming second(1000000);
    require(!second.record(2000000, true));
    require(std::abs(*first.record(1036000, true) - 20.0) < 1e-9);
    require(std::abs(*second.record(2033000, true) - 33.0) < 1e-9);

    first.reset(); // A new swapchain has no preceding presentation.
    require(first.generation() == 1);
    require(!first.record(3000000, true));
    require(std::abs(*first.record(3010000, true) - 10.0) < 1e-9);

    require(!first.record(3020000, false));
    require(!first.record(4000000, true));
    require(std::abs(*first.record(4017000, true) - 17.0) < 1e-9);
}
