# Ocarina Rasterization Example

Builds a vertex/fragment raster pipeline in the Ocarina C++ DSL, renders a
rotating cube through the **Ocarina RHI** (`src/rhi`) and presents the frame the
same way the Baseline Ocarina example does: the rendered image is read back and
handed to `HardwareDisplayer`.

The Ocarina RHI is compute-first and has no rasterization of its own, so this
example is backed by the raster backend added next to it:

- `src/rhi/raster_pipeline.h` â€?`RasterPipeline`, `RasterPipelineDesc`,
  `RasterDrawCommand` recording.
- `src/backends/vulkan_compute/vk_raster_pipeline.{h,cpp}` â€?Vulkan graphics
  pipeline, render pass, framebuffer and draw recording.
- `SlangShaderCompiler::compile_raster_program` â€?compiles the two Slang stages
  the Ocarina raster code generator emits.

## Shaders

Both stages use the same `Kernel` entry point. The body only describes the
computation; `position()` and `target()` build their AST nodes directly, and the
stage each body becomes is a code-generation decision.

```cpp
Kernel vertex = [&](Float3 pos, Float2 uv) -> Float2
{
    position() = make_float4(pos.x, pos.y, pos.z * 0.5f + 0.5f, 1.f);
    return uv;                      // varying passed to the fragment stage
};

Kernel fragment = [&](Float2 uv)
{
    target() = make_float4(uv.x, uv.y, 1.f - uv.x, 1.f);   // SV_Target0
};
```

The raster pipeline adds the vertex ABI and fixed-function state:

```cpp
RasterPipelineDesc desc;
desc.vertex_stride = sizeof(Vertex);                    // float3 position + float2 uv
desc.vertex_attributes = {
    {0u, offsetof(Vertex, position), VertexFormat::FLOAT3},
    {1u, offsetof(Vertex, uv),       VertexFormat::FLOAT2},
};
RasterPipeline pipeline = create_raster_pipeline(device, vertex, fragment, desc, "ocarina_rasterization");
```

## Render targets

A render target is an ordinary `Texture2D` created with attachment usage:

```cpp
Texture2D color = device.create_render_target({800, 600}, PixelStorage::BYTE4,
                                              TextureUsageFlags::RenderTarget, "raster_color");
Texture2D depth = device.create_render_target({800, 600}, PixelStorage::D32F,
                                              TextureUsageFlags::DepthStencil, "raster_depth");
```

The depth target clears to `RasterPipelineDesc::clear_depth`; the colour target
uses `clear_color`. After the render pass the backend returns both images to
`VK_IMAGE_LAYOUT_GENERAL`, so compute kernels and readbacks can consume them.

## Recording a frame

```cpp
stream << vertex_buffer.upload(vertices.data())
       << pipeline.draw(color, depth, vertex_buffer.handle(), index_buffer.handle(), index_count)
       << color.download_sync(pixels.data())
       << commit();

executor << frame_image.copyFrom(pixels.data()) << display(frame_image);
executor.commit();
```

`pipeline.draw(...)` records one indexed draw into the enqueued stream; the
colour target is read back synchronously and presented. The readback is the
cost of the Baseline Ocarina presentation path â€?the Ocarina RHI has no
swapchain.

## Build and run

```powershell
cmake --preset examples-release
cmake --build --preset examples-release --target OcarinaRasterizationExample
.\build\conan\examples\release\bin\Release\OcarinaRasterizationExample.exe
```

The window shows a rotating cube and reports its frame time in the title bar.

### Frame modes and benchmarking

| Environment | Effect |
| --- | --- |
| `OCARINA_RASTER_MODE=swapchain` | default: render, present to the window |
| `OCARINA_RASTER_MODE=readback` | offscreen target + CPU readback + `HardwareDisplayer` |
| `OCARINA_RASTER_MODE=draw` | offscreen target only, no readback and no present |
| `OCARINA_RASTER_BENCHMARK=<frames>` | run that many frames, print average frame time, exit |

```powershell
$env:OCARINA_RASTER_MODE = "swapchain"
$env:OCARINA_RASTER_BENCHMARK = "600"
.\build\conan\examples\release\bin\Release\OcarinaRasterizationExample.exe
# benchmark mode=swapchain frames=600 total=... avg=0.5 ms fps=1900.0
```

### Headless snapshot

`OCARINA_RASTER_SNAPSHOT=<file.png>` renders a few frames, saves the frame and
exits, which makes the example verifiable without an interactive desktop. In
swapchain mode the presented image itself is copied back; the snapshot always
uses the same cube pose, so two runs are comparable:

```powershell
$env:OCARINA_RASTER_SNAPSHOT = "$PWD\snapshot.png"
.\build\conan\examples\release\bin\Release\OcarinaRasterizationExample.exe
```

## Requirements

- A Vulkan device whose selected queue family supports graphics. The device
  prefers a family that exposes both compute and graphics and reports a clear
  error when rasterization is unavailable.
- The Slang compiler shipped next to the executable; both stages are compiled at
  run time to SPIR-V (their sources are cached under the Slang cache directory
  as `<name>.slang`).
