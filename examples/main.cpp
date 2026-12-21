#include "Baseline/Ocarina/BaselineOcarina.h"
#include "Baseline/Raster/BaselineRaster.h"
#include "Disney/Ocarina/DisneyOcarina.h"
#include "Disney/Raster/DisneyRaster.h"
#include "DrawStress/Ocarina/DrawStressOcarina.h"
#include "DrawStress/Raster/DrawStressRaster.h"
#include "ExampleOutput.h"

#include <exception>
#include <iostream>
#include <string_view>

namespace {

template<class Raster, class Trace>
bool run_scene(const char *title, std::string_view variant)
{
    using ocarina_example::RasterMode;
    using ocarina_example::run;
    if (variant == "raster") run<Raster>(title);
    else if (variant == "edsl") run<Raster>(title, RasterMode::Edsl);
    else if (variant == "slang") run<Raster>(title, RasterMode::Slang);
    else if (variant == "ocarina") run<Trace>(title);
    else if (variant == "raytrace") run<Trace>(title, ocarina::TraceMode::RayTracingPipeline);
    else return false;
    return true;
}

void list_scenes(std::ostream &out)
{
    for (auto scene : {"baseline", "disney", "drawstress"}) {
        for (auto variant : {"raster", "edsl", "slang", "ocarina", "raytrace"})
            out << "  " << scene << '_' << variant;
        out << '\n';
    }
}

} // namespace

int main(int argc, char** argv)
{
    const std::string_view mode = argc > 1 ? argv[1] : "baseline_raster";
    if (mode == "--help") {
        list_scenes(std::cout);
        return 0;
    }
    try {
        const auto separator = mode.find('_');
        if (separator != mode.npos) {
            const auto scene = mode.substr(0, separator);
            const auto variant = mode.substr(separator + 1);
            if (scene == "baseline" && run_scene<BaselineRaster, BaselineOcarina>(mode.data(), variant)) return 0;
            if (scene == "disney" && run_scene<DisneyRaster, DisneyOcarina>(mode.data(), variant)) return 0;
            if (scene == "drawstress" && run_scene<DrawStressRaster, DrawStressOcarina>(mode.data(), variant)) return 0;
        }
        std::cerr << "Unknown scene '" << mode << "'. Available scenes:\n";
        list_scenes(std::cerr);
        return 1;
    } catch (const std::exception& error) {
        std::cerr << mode << ": " << error.what() << '\n';
        return 1;
    }
}
