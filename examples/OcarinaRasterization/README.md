# Ocarina Rasterization Example

This is a code-generation-only rasterization example. It builds a vertex and a
fragment shader with the Ocarina C++ DSL, generates both Slang stages, and
prints the sources. It does not create a raster pipeline, compile a shader, or
render a frame.

## Shaders

```cpp
Float4 vertex_tint;   // uniform0, used by the vertex stage
Float4 fragment_tint; // uniform1, used by the fragment stage

Kernel vertex = [&](Float3 position) -> Float4
{
    Float4 clip = make_float4(position.x, position.y, position.z, 1.f);
    return clip * vertex_tint;
};

Kernel fragment = [&](Float4 varying) -> Float4
{
    Float4 output = varying * fragment_tint;
    return output;
};
```

The pipeline generator emits a matching pair:

- Vertex input `position` becomes `POSITION0`.
- Vertex output becomes `SV_Position` plus `TEXCOORD0`.
- Fragment input `varying` reads that `TEXCOORD0` value.
- Fragment output becomes `SV_Target0`.
- Both shaders use the same `OcarinaUniforms` block. The block is the union of
  the uniforms used by either stage, so it contains `uniform0` and `uniform1`
  even though the vertex shader only reads `uniform0` and the fragment shader
  only reads `uniform1`.

## Build and run

From the repository root, with the examples preset:

```powershell
cmake --preset examples-relwithdebinfo -DHORIZON_BUILD_OCARINA=ON
cmake --build --preset examples-relwithdebinfo --target OcarinaRasterizationExample
```

Run from the repository root:

```powershell
.\build\conan\examples\relwithdebinfo\bin\RelWithDebInfo\OcarinaRasterizationExample.exe
```

The two sources are printed to stdout and written to
`ocarina_rasterization.vert.slang` and
`ocarina_rasterization.frag.slang` in the current directory. An optional output
basename can be passed as the first argument:

```powershell
OcarinaRasterizationExample.exe .\build\my_pipeline
```

## Expected structure

Vertex shader:

```slang
struct OcarinaUniforms {
    float4 uniform0;
    float4 uniform1;
};
[[vk::binding(0, 0)]] ConstantBuffer<OcarinaUniforms> oc_uniforms;

struct OcarinaVertexInput {
    float3 input : POSITION0;
};
struct OcarinaVertexOutput {
    float4 position : SV_Position;
    float4 varying : TEXCOORD0;
};

[shader("vertex")]
OcarinaVertexOutput main(OcarinaVertexInput oc_input)
{
    float3 input = oc_input.input;
    float4 uniform0 = oc_uniforms.uniform0;
    ...
    oc_output.position = oc_raster_result;
    oc_output.varying = oc_raster_result;
    return oc_output;
}
```

Fragment shader:

```slang
struct OcarinaUniforms {
    float4 uniform0;
    float4 uniform1;
};
[[vk::binding(0, 0)]] ConstantBuffer<OcarinaUniforms> oc_uniforms;

struct OcarinaFragmentInput {
    float4 input : TEXCOORD0;
};
struct OcarinaFragmentOutput {
    float4 output : SV_Target0;
};

[shader("fragment")]
OcarinaFragmentOutput main(OcarinaFragmentInput oc_input)
{
    float4 input = oc_input.input;
    float4 uniform1 = oc_uniforms.uniform1;
    ...
    oc_output.output = output;
    return oc_output;
}
```
