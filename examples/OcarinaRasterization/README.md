# Ocarina Rasterization Example

Builds a vertex/fragment raster pipeline in the Ocarina C++ DSL, emits both
Slang stages, compiles them at run time and renders the result through the
Horizon raster pipeline. Presentation uses the same RHI plumbing as the
Baseline Ocarina example (`HardwareDisplayer`, `HardwareImage`,
`HardwareExecutor`).

## Shaders

Both stages use the same `Kernel` entry point. The body only describes the
computation: `position()`, `target()` and the return value build their AST nodes
directly, so no stage is recorded while the AST is built. The stage is chosen
when Slang is generated — `generate_raster_pipeline()` treats its first argument
as the vertex stage and its second argument as the fragment stage.

```cpp
// Vertex stage: pulls pos/uv from the indirect-draw root, writes SV_Position
// through position(), and returns the varying consumed by the fragment stage.
Kernel vertex = [&](Float3 pos, Float2 uv) -> Float2
{
    position() = make_float4(pos.x, pos.y, pos.z * 0.5f + 0.5f, 1.f);
    return uv;
};

// Fragment stage: target(index) writes SV_Target<index>.
Kernel fragment = [&](Float2 uv)
{
    target() = make_float4(uv.x, uv.y, 1.f - uv.x, 1.f);
};
```

The pipeline generator emits a matching pair:

- `position()` writes `SV_Position`.
- The vertex return value is emitted as the non-SV `TEXCOORD0` varying.
- The fragment parameter matches that `TEXCOORD0` input.
- `target()` becomes `SV_Target0` (MRT uses `target(1)`, `target(2)`, ...).

## Vertex ABI: pulled vertices

`RasterPipelineVulkan` issues `vkCmdDrawIndirect` with an empty vertex input
layout, so a vertex shader may not declare vertex attributes. Passing
`AstToSlangSource::RasterVertexInput::Pulled` (the default is `Attributes`)
generates the ABI the pipeline provides: the entry reads a 32-byte root push
constant block holding the draw packet table, the geometry table and the
per-draw parameter area, then fetches its vertex record itself.

```slang
struct OcarinaDrawPacket { uint vertexCount, instanceCount, firstVertex, firstInstance;
                           uint geometryIndex, firstIndex; int baseVertex; uint parameterWord; };
struct OcarinaGeometry   { uint* vertices; uint* indices;
                           uint strideWords, indexBytes, vertexCount, reserved; };
struct OcarinaRasterRoot { OcarinaDrawPacket* packets; OcarinaGeometry* geometries;
                           uint* parameters; uint groupBase, drawBase; };
[[vk::push_constant]] ConstantBuffer<OcarinaRasterRoot> oc_raster;

[shader("vertex")]
OcarinaVertexOutput main(uint oc_vertex_index : SV_VertexID, uint oc_draw_index : SV_DrawIndex)
{
    OcarinaDrawPacket packet = oc_raster.packets[oc_raster.groupBase + oc_draw_index];
    OcarinaGeometry geometry = oc_raster.geometries[packet.geometryIndex];
    // index fetch -> vertex address -> attribute fetch in declaration order
    oc_input.pos = oc_vertex_attribute<float3>(oc_attribute_word);
}
```

Parameters map onto the vertex record in declaration order, so a
`Kernel(Float3 pos, Float2 uv)` reads `float3` at word 0 and `float2` at word 3.
The CPU side only has to pass ordinary vertex and index buffers to
`RasterPipeline::operator()`; the pipeline builds the geometry table itself.

## Build and run

From the repository root, with the examples preset:

```powershell
cmake --preset examples-release
cmake --build --preset examples-release --target OcarinaRasterizationExample
```

Run the built executable:

```powershell
.\build\conan\examples\release\bin\Release\OcarinaRasterizationExample.exe
```

The window shows a rotating cube. The two generated sources are printed to
stdout and written to `ocarina_rasterization.vert.slang` and
`ocarina_rasterization.frag.slang` in the current directory. An optional output
basename can be passed as the first argument:

```powershell
OcarinaRasterizationExample.exe .\build\my_pipeline
```

### Headless snapshot

`OCARINA_RASTER_SNAPSHOT=<file.png>` renders a few frames, reads the colour
target back and exits, which makes the example verifiable without an interactive
desktop:

```powershell
$env:OCARINA_RASTER_SNAPSHOT = "$PWD\snapshot.png"
.\build\conan\examples\release\bin\Release\OcarinaRasterizationExample.exe
```

The snapshot always uses the same cube pose, so two runs are comparable.

## Requirements

- A Vulkan device with `bufferDeviceAddress` and `shaderDrawParameters`
  (the pulled-raster ABI), which the pipeline validates on creation.
- The Slang compiler shipped next to the executable; the stages are compiled at
  run time with the SPIR-V target only.
