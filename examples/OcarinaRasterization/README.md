# Ocarina Rasterization Example

This is a code-generation-only rasterization example. It builds a vertex and a
fragment shader with the Ocarina C++ DSL, generates both Slang stages, and
prints the sources. It does not create a raster pipeline, compile a shader, or
render a frame.

## Shaders

Both stages use the same `Kernel` entry point. The body only describes the
computation: `position()`, `target()` and the return value build their AST nodes
directly, so no stage is recorded while the AST is built. The stage is chosen
when Slang is generated — `generate_raster_pipeline()` treats its first argument
as the vertex stage and its second argument as the fragment stage.

```cpp
Float4 vertex_tint;   // uniform0, used by the vertex stage
Float4 fragment_tint; // uniform1, used by the fragment stage

Kernel vertex = [&](Float3 pos) -> Float2
{
    // SV_Position is written through the semantic output function.
    position() = make_float4(pos.x, pos.y, pos.z, 1.f) * vertex_tint;

    // Non-SV output: this is the varying consumed by the fragment stage.
    return make_float2(pos.x, pos.y);
};

Kernel fragment = [&](Float2 uv)
{
    Float4 color = make_float4(uv.x, uv.y, 1.f, 1.f) * fragment_tint;

    // SV_Target outputs are written through target(index).
    target() = color;
    target(1) = make_float4(1.f - color.x, 1.f - color.y, 1.f - color.z, 1.f);
};
```

The pipeline generator emits a matching pair:

- Vertex input `pos` becomes `POSITION0`.
- `position()` writes `SV_Position`.
- The vertex return value is emitted as the non-SV `TEXCOORD0` varying.
- The fragment parameter matches that `TEXCOORD0` input.
- `target()` and `target(1)` become `SV_Target0` and `SV_Target1` (MRT).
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
    float2 varying : TEXCOORD0;
};

[shader("vertex")]
OcarinaVertexOutput main(OcarinaVertexInput oc_input)
{
    float3 input = oc_input.input;
    float4 uniform0 = oc_uniforms.uniform0;
    ...
    oc_output.position = v30;       // position()
    oc_output.varying = oc_raster_result; // return value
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
    float2 input : TEXCOORD0;
};
struct OcarinaFragmentOutput {
    float4 target0 : SV_Target0;
    float4 target1 : SV_Target1;
};

[shader("fragment")]
OcarinaFragmentOutput main(OcarinaFragmentInput oc_input)
{
    float2 input = oc_input.input;
    float4 uniform1 = oc_uniforms.uniform1;
    ...
    oc_output.target0 = v28; // target()
    oc_output.target1 = v47; // target(1)
    return oc_output;
}
```
