#include "CubeScene.h"

#include <exception>
#include <iostream>

int main() {
    try {
        ocarina_example::run<raster_example::CubeScene>("ocarina_rasterization");
    } catch (const std::exception &error) {
        std::cerr << "Ocarina rasterization example: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
