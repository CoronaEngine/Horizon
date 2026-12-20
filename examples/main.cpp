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

#include "ExampleWindow.h"
#include "ExampleOutput.h"

#include <iostream>
#include <memory>
#include <string_view>

int main(int argc, char** argv)
{
    const std::string_view mode = argc > 1 ? argv[1] : "baseline_slang";
    try {
        if (mode == "baseline_raster") ocarina_example::run<BaselineRaster>(mode.data());
        else if (mode == "disney_raster") ocarina_example::run<DisneyRaster>(mode.data());
        else if (mode == "drawstress_raster") ocarina_example::run<DrawStressRaster>(mode.data());
        else if (mode == "baseline_ocarina") ocarina_example::run<BaselineOcarina>(mode.data());
        else if (mode == "disney_ocarina") ocarina_example::run<DisneyOcarina>(mode.data());
        else if (mode == "drawstress_ocarina") ocarina_example::run<DrawStressOcarina>(mode.data());
        else {
            ExampleWindow window{mode.data(), 800, 600};
            void* native_window = window.native_handle();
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
            else example = std::make_unique<BaselineEdsl>(native_window);

            window.run(mode.data(), [&](float seconds) { example->run(seconds); });
        }
    } catch (const std::exception& error) {
        std::cerr << mode << ": " << error.what() << '\n';
        return 1;
    }
    return 0;
}
