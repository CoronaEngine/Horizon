#pragma once

#include "ExampleWindow.h"
#include "Horizon.h"

#include <cstdint>
#include <optional>
#include <string>

namespace ocarina_example {

inline constexpr uint32_t width = 800;
inline constexpr uint32_t height = 600;

enum class RasterMode { Raster, Edsl, Slang };

struct Output {
    Output(void *native_window, HardwareImage::Format format, HardwareImage::Usage usage,
           uint32_t image_count = 0, bool vsync = true);

    std::optional<HardwareDisplayer> display;
    HardwareImage color;
    HardwareExecutor gpu;

    // Presentation submits asynchronously. Only a snapshot needs CPU access to the pixels.
    void finish_frame();
};

const std::string &snapshot_path();

template<typename Scene, typename... Options>
void run(const char *title, Options... options) {
    if (!snapshot_path().empty()) {
        // Use the same fixed pose without creating a window or polling events.
        Scene scene{nullptr, options...};
        scene.run(1.f);
        return;
    }
    ExampleWindow window{title, width, height};
    Scene scene{window.native_handle(), options...};
    window.run(title, [&](float seconds) { scene.run(seconds); });
}

} // namespace ocarina_example
