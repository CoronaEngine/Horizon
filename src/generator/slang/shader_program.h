#pragma once

#include "core/stl.h"
#include "ast/shader_compile_options.h"

namespace ocarina {

enum class ShaderStage : uint8_t { Compute, Vertex, Fragment, RayGen, Miss, ClosestHit, Callable };

struct ShaderModuleCode {
    ShaderStage stage;
    string entry;
    vector<uint32_t> spirv;
};

struct ShaderProgram {
    ShaderExecutionMode execution_mode;
    vector<ShaderModuleCode> modules;
};

}// namespace ocarina
