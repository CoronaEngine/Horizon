# Ocarina Rasterization Example

Builds a vertex/fragment raster pipeline in the Ocarina C++ DSL, renders a
rotating cube through the **Ocarina RHI** (`src/rhi`) and presents the frame
directly to the window through the RHI swapchain.

The Ocarina RHI is compute-first and has no rasterization of its own, so this
example is backed by the raster backend added next to it:

- `src/rhi/raster_pipeline.h` - `RasterPipeline`, `RasterPipelineDesc` and the
  draw command.
- `src/rhi/swapchain.h` - platform surface and presentation images.
- `src/backends/vulkan_compute/vk_raster_pipeline.{h,cpp}` - Vulkan graphics
  pipeline, render pass, framebuffer and draw recording.
- `src/backends/vulkan_compute/vk_swapchain.{h,cpp}` - surface, swapchain,
  acquire/present and readback.
- `src/dsl/api/external.h` - external GLSL/HLSL/Slang shader libraries.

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

## External shader libraries

A kernel can also call into a separate shader file instead of building
everything from the DSL. `ExternalShader` names a `.slang`, `.hlsl` or `.glsl`
file; the language follows the extension and the file is included by the
generated stage, so no declarations are duplicated on the C++ side and no extra
build step is needed.

```cpp
const std::filesystem::path shader_dir =
    std::filesystem::path(__FILE__).parent_path() / "shaders";
ExternalShader tinting{(shader_dir / "face_tint.glsl").string()};
ExternalShader lighting{(shader_dir / "lighting.hlsl").string()};
ExternalShader pattern{(shader_dir / "pattern.slang").string()};

auto face_tint    = tinting.function<Float3(Float2)>("faceTint");
auto shade_albedo = lighting.function<Float3(Float3, Float3)>("shadeAlbedo");
auto checker_fade = pattern.function<Float(Float2)>("checkerFade");
auto ambient      = lighting.variable<Float3>("gAmbient");

Kernel fragment = [&](Float2 uv) {
    Float3 albedo = face_tint(uv) * checker_fade(uv);
    Float3 normal = make_float3(uv.x * 2.f - 1.f, uv.y * 2.f - 1.f, 1.f);
    target() = make_float4(shade_albedo(albedo, normal) + ambient.get(), 1.f);
};
```

- `function<Sig>(name)` returns a callable that records a call to `name`. The
  C++ signature must match the shader declaration; the shader compiler reports
  mismatches when the stage is compiled.
- `variable<T>(name)` reads a global defined by the library. Only the name is
  emitted - the stage never declares it. Use `static` globals in the library;
  a non-static one becomes a shader parameter.
- A library is included once per stage even when it is used several times, and a
  callable that uses a library propagates the include to the entry point.
- Library paths are resolved to absolute paths when the library is created, so
  the stage does not depend on the process working directory.

The fragment stage of this example uses all three languages: GLSL for the face
tint, HLSL for the lighting and its `gAmbient` global, and Slang for the
checkerboard.

External sources cannot be validated by the AST checks, so the backend accepts
them only on devices with a known warp32 subgroup contract.

## Render targets

A render target is an ordinary `Texture2D` created with attachment usage:

```cpp
Texture2D color = device.create_render_target({800, 600}, PixelStorage::BYTE4,
                                              TextureUsageFlags::RenderTarget, "raster_color");
Texture2D depth = device.create_render_target({800, 600}, PixelStorage::D32F,
                                              TextureUsageFlags::DepthStencil, "raster_depth");
```

The depth target clears to `RasterPipelineDesc::clear_depth`; the colour target
uses `clear_color`. After the render pass the backend returns an offscreen image
to `VK_IMAGE_LAYOUT_GENERAL`, so compute kernels and readbacks can consume it.

## Presentation

Rendering goes straight to the window through `rhi/swapchain.h`: the RHI owns the
platform surface and the presentation images, so no CPU readback is involved.

```cpp
Swapchain swapchain = device.create_swapchain({uint2{800, 600}, window_handle});
for (;;) {
    swapchain.acquire();                       // next presentation image
    stream << vertex_buffer.upload(vertices.data())
           << pipeline.draw(swapchain.image(), depth, vertex_buffer.handle(),
                            index_buffer.handle(), index_count)
           << commit();
    stream.wait();                             // frame finished on the GPU
    swapchain.present();                       // hand it to the window
}
```

For a swapchain image the backend starts from an undefined layout (old contents
are discarded) and transitions to `PRESENT_SRC_KHR` instead of `GENERAL`, so the
same pipeline can also render into an ordinary render-target texture.

Measured on an RTX 3050 at 800x600: **0.30 ms per frame draw-only, 0.52 ms
including present** (about 1900 FPS). Recording the same frame through an
offscreen target with a CPU readback costs about 86-150 ms, which is why the
example presents through a swapchain.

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
- `VK_KHR_swapchain` plus a Win32 presentation surface for windowed output.
- The Slang compiler shipped next to the executable; both stages are compiled at
  run time to SPIR-V (their sources are cached under the Slang cache directory
  as `<name>.slang`).
