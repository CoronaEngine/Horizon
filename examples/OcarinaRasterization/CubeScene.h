#pragma once

#include "../RasterExamples/RasterOutput.h"
#include "dsl/compiler/raster.h"

#include <array>
#include <optional>

namespace raster_example {

class CubeScene {
public:
    explicit CubeScene(void *native_window);
    // The host branch detector retains this scene's address.
    CubeScene(const CubeScene &) = delete;
    CubeScene &operator=(const CubeScene &) = delete;

    void draw(float seconds);
    void run(float seconds) {
        draw(seconds);
        finish_frame(host);
    }

    Host host;

private:
    ocarina::Float4x4 view_projection;
    bool host_contrast_accent = true;
    ocarina::RasterProgram program;
    std::array<std::optional<::RasterPipeline<>>, 2> pipelines;
    HardwareBuffer vertex_buffer;
    HardwareBuffer index_buffer;
};

} // namespace raster_example
