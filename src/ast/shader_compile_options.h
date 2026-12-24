#pragma once

namespace ocarina {

enum class TraceMode {
    Auto,
    RayQuery,
    RayTracingPipeline,
};

enum class Float32FmaMode {
    Software,
    // Uses the device's fused instruction and the shader's rounding mode.
    // The device may flush subnormal inputs and results to zero.
    Native,
    // Prefers Native on supported devices.
    Auto,
};

struct ShaderCompileOptions {
    TraceMode trace_mode = TraceMode::Auto;
    Float32FmaMode float32_fma_mode = Float32FmaMode::Auto;
    // Compute kernels with separate input and output textures can require
    // sampled inputs and omit the storage-image fallback on each load.
    bool sampled_texture_inputs = false;
    // Prefer the uniform buffer for compute arguments that exceed push constants.
    // An explicit uniform block or a device size limit keeps the address path.
    bool prefer_uniform_arguments = false;
    // Static compute only. Index previous disk entries by the typed function graph.
    bool reuse_static_program = false;
};

enum class ShaderExecutionMode {
    Compute,
    ComputeRayQuery,
    RayTracingPipeline,
    ComputeSoftwareTrace,
};

struct TraceCapabilities {
    bool ray_query = false;
    bool ray_tracing_pipeline = false;
    bool software = false;
};

enum class TraceModeSelectionError {
    None,
    InvalidMode,
    NoSupportedPath,
    RayQueryUnavailable,
    PipelineUnavailable,
    NativeIncompatible,
};

struct TraceModeSelection {
    // Meaningful only when error is None.
    ShaderExecutionMode execution_mode;
    TraceModeSelectionError error;
};

[[nodiscard]] constexpr TraceModeSelection select_trace_mode(
    TraceMode request, TraceCapabilities capabilities, bool uses_trace, bool native_compatible) noexcept {
    using Mode = ShaderExecutionMode;
    using Error = TraceModeSelectionError;

    if (request != TraceMode::Auto && request != TraceMode::RayQuery &&
        request != TraceMode::RayTracingPipeline) {
        return {Mode::Compute, Error::InvalidMode};
    }
    if (!uses_trace) return {Mode::Compute, Error::None};

    if (request == TraceMode::RayQuery) {
        if (!capabilities.ray_query) return {Mode::Compute, Error::RayQueryUnavailable};
        return {Mode::ComputeRayQuery, Error::None};
    }
    if (request == TraceMode::Auto) {
        if (capabilities.ray_query) return {Mode::ComputeRayQuery, Error::None};
        if (!capabilities.ray_tracing_pipeline && capabilities.software)
            return {Mode::ComputeSoftwareTrace, Error::None};
        if (!capabilities.ray_tracing_pipeline) return {Mode::Compute, Error::NoSupportedPath};
    }
    if (!native_compatible) return {Mode::Compute, Error::NativeIncompatible};
    if (!capabilities.ray_tracing_pipeline) return {Mode::Compute, Error::PipelineUnavailable};
    return {Mode::RayTracingPipeline, Error::None};
}

}// namespace ocarina
