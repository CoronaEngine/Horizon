#include "ExampleBase.h"
#include "Baseline/EDSL/BaselineEdsl.h"
#include "Baseline/Mesh/BaselineMesh.h"
#include "Baseline/RayTrace/BaselineRayTrace.h"
#include "Baseline/Ocarina/BaselineOcarina.h"
#include "Baseline/Raster/BaselineRaster.h"
#include "Baseline/Slang/BaselineSlang.h"
#include "Disney/EDSL/DisneyEdsl.h"
#include "Disney/Mesh/DisneyMesh.h"
#include "Disney/RayTrace/DisneyRayTrace.h"
#include "Disney/Ocarina/DisneyOcarina.h"
#include "Disney/Raster/DisneyRaster.h"
#include "Disney/Slang/DisneySlang.h"
#include "DrawStress/EDSL/DrawStressEdsl.h"
#include "DrawStress/Mesh/DrawStressMesh.h"
#include "DrawStress/RayTrace/DrawStressRayTrace.h"
#include "DrawStress/Ocarina/DrawStressOcarina.h"
#include "DrawStress/Raster/DrawStressRaster.h"
#include "DrawStress/Slang/DrawStressSlang.h"
#include "Feature/EdslFeature.h"

#include <chrono>
#include <cstdint>
#include <format>
#include <memory>
#include <string_view>

#include <SDL3/SDL.h>
#if defined(__APPLE__)
#include <SDL3/SDL_metal.h>
#endif

int main(int argc, char** argv)
{
    const std::string_view mode = argc > 1 ? argv[1] : "baseline_slang";

#if defined(__linux__)
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "x11");
#endif

    if (SDL_Init(SDL_INIT_VIDEO)) {
        SDL_Window* window = SDL_CreateWindow(mode.data(), 800, 600, SDL_WINDOW_VULKAN);
        if (window == nullptr) {
            SDL_Quit();
            return 1;
        }

        SDL_PropertiesID properties = SDL_GetWindowProperties(window);
#if defined(_WIN32)
        void* native_window = SDL_GetPointerProperty(
            properties, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
#elif defined(__linux__)
        void* native_window = reinterpret_cast<void*>(static_cast<uintptr_t>(
            SDL_GetNumberProperty(properties, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)));
#elif defined(__APPLE__)
        SDL_MetalView metal_view = SDL_Metal_CreateView(window);
        void* native_window = metal_view;
#else
        void* native_window = nullptr;
#endif

        {
            std::unique_ptr<ExampleBase> example;
            if (mode == "baseline_edsl") example = std::make_unique<BaselineEdsl>(native_window);
            else if (mode == "baseline_slang") example = std::make_unique<BaselineSlang>(native_window);
            else if (mode == "baseline_mesh") example = std::make_unique<BaselineMesh>(native_window);
            else if (mode == "baseline_raytrace") example = std::make_unique<BaselineRayTrace>(native_window);
            else if (mode == "disney_edsl") example = std::make_unique<DisneyEdsl>(native_window);
            else if (mode == "disney_slang") example = std::make_unique<DisneySlang>(native_window);
            else if (mode == "disney_mesh") example = std::make_unique<DisneyMesh>(native_window);
            else if (mode == "disney_raytrace") example = std::make_unique<DisneyRayTrace>(native_window);
            else if (mode == "drawstress_edsl") example = std::make_unique<DrawStressEdsl>(native_window);
            else if (mode == "drawstress_slang") example = std::make_unique<DrawStressSlang>(native_window);
            else if (mode == "drawstress_mesh") example = std::make_unique<DrawStressMesh>(native_window);
            else if (mode == "drawstress_raytrace") example = std::make_unique<DrawStressRayTrace>(native_window);
            else if (mode == "edsl_feature") example = std::make_unique<EdslFeature>(native_window);
            else if (mode == "baseline_ocarina") example = std::make_unique<BaselineOcarina>(native_window);
            else if (mode == "baseline_raster") example = std::make_unique<BaselineRaster>(native_window);
            else if (mode == "disney_ocarina") example = std::make_unique<DisneyOcarina>(native_window);
            else if (mode == "disney_raster") example = std::make_unique<DisneyRaster>(native_window);
            else if (mode == "drawstress_ocarina") example = std::make_unique<DrawStressOcarina>(native_window);
            else if (mode == "drawstress_raster") example = std::make_unique<DrawStressRaster>(native_window);
            else example = std::make_unique<BaselineEdsl>(native_window);

            constexpr double fixed_dt = 0.0;
            double seconds = 0.0;
            auto previous = std::chrono::steady_clock::now();
            auto fps_window_start = previous;
            uint32_t fps_window_frames = 0u;
            bool running = true;
            SDL_Event event;
            while (running) {
                while (SDL_PollEvent(&event)) {
                    if (event.type == SDL_EVENT_QUIT) {
                        running = false;
                    }
                }
                if (!running) break;
                example->run(static_cast<float>(seconds));
                const auto now = std::chrono::steady_clock::now();
                const double dt = std::chrono::duration<double>(now - previous).count();
                previous = now;
                seconds += fixed_dt > 0.0 ? fixed_dt : dt;
                // SDL_GetTicks() is millisecond-quantized; at high frame rates
                // it reports 0 ms (0 FPS) or 1 ms (1000 FPS). Use a monotonic
                // clock and update the title with a rolling average.
                ++fps_window_frames;
                const double window_seconds =
                    std::chrono::duration<double>(now - fps_window_start).count();
                if (window_seconds >= 0.5) {
                    const double fps = fps_window_frames / window_seconds;
                    const double frame_ms = 1000.0 * window_seconds / fps_window_frames;
                    const auto title = std::format("{} | {:.1f} FPS | {:.2f} ms", mode, fps, frame_ms);
                    SDL_SetWindowTitle(window, title.c_str());
                    fps_window_start = now;
                    fps_window_frames = 0u;
                }
            }
        }

#if defined(__APPLE__)
        if (metal_view != nullptr) {
            SDL_Metal_DestroyView(metal_view);
        }
#endif
        SDL_DestroyWindow(window);
        SDL_Quit();
    }

    return 0;
}
