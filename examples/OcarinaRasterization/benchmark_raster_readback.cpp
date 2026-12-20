#include "CubeScene.h"
#include "../ExampleWindow.h"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <format>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

int main(int argc, char **argv) {
    uint32_t frames = 300u;
    if (argc > 1) {
        const std::string_view arg{argv[1]};
        const auto end = arg.data() + arg.size();
        const auto [ptr, error] = std::from_chars(arg.data(), end, frames);
        if (argc != 2 || error != std::errc{} || ptr != end || frames == 0u) {
            std::cerr << "Usage: " << argv[0] << " [positive-frame-count]\n";
            return 1;
        }
    }

    try {
        ExampleWindow window{"Raster readback benchmark", raster_example::width, raster_example::height};
        raster_example::CubeScene scene{window.native_handle()};
        auto &host = scene.host;
        auto &display = host.display.value();

        const auto bytes = host.color.transferByteSize();
        auto readback = HardwareBuffer::readback(bytes);
        std::vector<uint8_t> pixels(bytes);
        HardwareImage frame_image{host.color.viewInfo()};

        const auto measure = [&](std::string_view name, auto present) {
            const auto render = [&](float seconds) {
                if (!window.poll()) return false;
                scene.draw(seconds);
                present();
                host.gpu.commit().wait();
                return true;
            };

            // Exercise both shader variants and initialize the presentation path before timing.
            for (float seconds : {0.f, 2.f, 0.f, 2.f}) {
                if (!render(seconds)) return false;
            }
            using Clock = std::chrono::steady_clock;
            const auto start = Clock::now();
            for (uint32_t i = 0; i < frames; ++i) {
                // Replay identical poses regardless of the measured frame rate.
                if (!render(static_cast<float>(i) / 60.f)) return false;
            }
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            std::cout << std::format("benchmark {} frames={} total={:.1f} ms avg={:.3f} ms fps={:.1f}\n",
                                     name, frames, ms, ms / frames, 1000.0 * frames / ms);
            return true;
        };

        if (!measure("direct", [&] { host.gpu << display(host.color); })) return 0;
        measure("readback", [&] {
            host.gpu << host.color.copyTo(readback);
            host.gpu.commit().wait();
            if (!readback.copyToData(pixels)) throw std::runtime_error("Raster readback failed");
            host.gpu << frame_image.copyFrom(pixels.data()) << display(frame_image);
        });
    } catch (const std::exception &error) {
        std::cerr << "Raster readback benchmark: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
