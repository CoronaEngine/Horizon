#pragma once

#include <SDL3/SDL.h>
#if defined(__APPLE__)
#include <SDL3/SDL_metal.h>
#endif

#include <chrono>
#include <cstdint>
#include <format>
#include <stdexcept>
#include <string>

class ExampleWindow
{
    SDL_Window* window_ = nullptr;
    void* native_handle_ = nullptr;

    // Delegate so the destructor also cleans up partially initialized windows.
    ExampleWindow() = default;

public:
    ExampleWindow(const char* title, int width, int height) : ExampleWindow()
    {
#if defined(__linux__)
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "x11");
#endif
        if (!SDL_Init(SDL_INIT_VIDEO))
            throw std::runtime_error(std::string("SDL video initialization failed: ") + SDL_GetError());

        window_ = SDL_CreateWindow(title, width, height, SDL_WINDOW_VULKAN);
        if (!window_)
            throw std::runtime_error(std::string("SDL window creation failed: ") + SDL_GetError());

#if defined(_WIN32)
        native_handle_ = SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
#elif defined(__linux__)
        native_handle_ = reinterpret_cast<void*>(static_cast<std::uintptr_t>(
            SDL_GetNumberProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)));
#elif defined(__APPLE__)
        native_handle_ = SDL_Metal_CreateView(window_);
#endif
        if (!native_handle_)
            throw std::runtime_error(std::string("Could not get the native window handle: ") + SDL_GetError());
    }

    ExampleWindow(const ExampleWindow&) = delete;
    ExampleWindow& operator=(const ExampleWindow&) = delete;

    ~ExampleWindow()
    {
#if defined(__APPLE__)
        if (native_handle_) SDL_Metal_DestroyView(native_handle_);
#endif
        if (window_) SDL_DestroyWindow(window_);
        SDL_Quit();
    }

    [[nodiscard]] void* native_handle() const { return native_handle_; }

    [[nodiscard]] bool poll()
    {
        bool running = true;
        SDL_Event event;
        while (SDL_PollEvent(&event))
        {
            if (event.type == SDL_EVENT_QUIT) running = false;
        }
        return running;
    }

    template<typename Draw>
    void run(const char* title, Draw draw)
    {
        using Clock = std::chrono::steady_clock;
        constexpr double fixed_dt = 0.0;
        double seconds = 0.0;
        auto previous = Clock::now();
        auto fps_start = previous;
        uint32_t frames = 0;
        while (poll())
        {
            draw(static_cast<float>(seconds));
            const auto now = Clock::now();
            seconds += fixed_dt > 0.0 ? fixed_dt : std::chrono::duration<double>(now - previous).count();
            previous = now;
            // Average over half a second to keep the title stable at high frame rates.
            ++frames;
            const double elapsed = std::chrono::duration<double>(now - fps_start).count();
            if (elapsed >= 0.5)
            {
                const auto text = std::format("{} | {:.1f} FPS | {:.2f} ms", title, frames / elapsed,
                                              1000.0 * elapsed / frames);
                SDL_SetWindowTitle(window_, text.c_str());
                fps_start = now;
                frames = 0;
            }
        }
    }
};
