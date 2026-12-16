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

The raster pipeline derives the vertex ABI from the vertex kernel's parameter
list: input *i* becomes attribute *i*, tightly packed, with the format taken
from its type (Float/Float2/Float3/Float4/Uint...). Only the fixed-function
state that has no default is written down:

```cpp
// Same shape as device.compile(kernel) for compute: creation goes through the
// device, the description only carries fixed-function state.
ocarina::RasterPipeline pipeline =
    device.compile_raster(vertex, fragment, {}, "ocarina_rasterization");
```

`ocarina::vertex_input_layout(vertex_function)` exposes the same derivation, and
`RasterPipelineDesc::vertex_attributes` still overrides it when a custom layout
is needed.

## Control flow

`$if`/`$else`, `$for`, `$while`, `$loop` and `$switch`/`$case`/`$default` build
the usual Ocarina statement nodes. They expand to plain C++ `for`/`if`
statements whose header declares an RAII guard, and the `{ ... }` block is the
statement body, so the DSL code runs in the caller's stack (no lambda per
statement) and each line can be stepped through in a debugger. There is no
`$elif`: write `$else $if (...)` like Helicon.

`$for` takes a native C++ header. The loop variable must be a DSL variable
(`Uint`, `Int`, ...), the condition a device bool expression and the step an
update of that variable (`i += 1`, `--i`, `++i`, `i = i + 1`). The init may use
any DSL expression (`Uint i = 0`, `Uint i = start`, `Uint i = start + 1`).

```cpp
$if (uv.y > 0.66f) {
    contrast = 1.f;
}
$else $if (uv.y > 0.33f) {
    contrast = 0.93f;
}
$else {
    contrast = 0.85f;
}

$for (Uint i = 0u; i < 2u; ++i) {
    palette_tint += tint_palette.read(i, false).xyz();
}

$switch (face) {
    $case(0u) { roughness = 0.28f; $break; }
    $default { roughness = 0.38f; $break; }
}
```

`$while (cond) { ... }`, `$loop { ... $break; }`, `$scope { ... }` and
`$continue` follow the same rules. The fragment kernel in
`example_ocarina_rasterization.cpp` uses `$switch/$case/$default`, `$for`,
`$while`, `$loop` with `$break`, `$if/$else $if/$else` (per-face roughness,
a palette sum, an exposure ramp, a rim loop and the contrast bands), and a
host-condition `$if` for branch pruning.

### Host-condition `$if` (branch pruning)

When the condition of `$if` is a plain C++ expression (a host `bool`, `int`
comparison, ...) rather than a DSL `Var`, Ocarina emits **both** branch bodies as
separate Slang modules and prunes the shader at runtime:

- the shared declarations (structs, uniforms, captured resources, helper
  functions, callables) live once in a `type_header` module;
- every host `$if` gets `branch_N_true` and `branch_N_false` modules, compiled
  once;
- the core shader imports `type_header` and calls the selected branch module;
- when a draw is recorded, the runtime re-evaluates the captured host expression
  and links the matching modules into a cached variant. The selected SPIR-V has
  no dynamic branch for that `$if`, and switching the host bool only links/builds
  another variant — the shader itself is not recompiled.

```cpp
bool host_contrast_accent = true;

Kernel fragment = [&](Float2 uv) {
    // ...
    Float3 accent = make_float3(1.f);
    $if(host_contrast_accent) {                      // host bool -> branch pruning
        contrast *= 1.12f;
        accent = make_float3(1.10f, 0.98f, 0.82f) * (0.9f + 0.1f * texel.x);
    }
    $else {
        contrast *= 0.82f;
        accent = make_float3(0.82f, 0.95f, 1.12f) * (0.95f + 0.05f * texel.y);
    }
    target() = make_float4(shaded * (0.45f + 0.55f * texel * contrast) * accent
                               * exposure * rim, 1.f);
};
```

The fragment kernel in the example toggles `host_contrast_accent` every two
seconds in interactive mode (snapshots keep it `true` so two runs are
comparable), so the running example shows both linked variants.

A DSL condition (`$if(uv.y > 0.66f)`) still generates a normal device `if`.
Branch-pruning details and limits:

- both branches are emitted with a `bool`/`void` return depending on whether
  they contain a bare `$return()`; a bare return (including the one generated by
  a checked buffer write) also returns from the kernel, while returning a value
  from inside a host branch is rejected;
- `$break`/`$continue` cannot cross the branch function boundary;
- host conditions and captured callable closures are kept alive by the
  `Kernel`/`Callable`/`Lambda` host owner; host variables captured by reference
  must outlive the shader. Callables are analyzed after `Function::correct()`
  expands their captures and appended arguments, so capturing callables work as
  usual;
- the Slang SPIR-V cache uses `ocarina_pruned_*_<basekey>_<condition bits>.spv`,
  with a `.slang` file containing all modules for inspection;
- native ray-tracing pipelines are not supported with branch pruning; compute,
  ray-query compute, software-trace compute and raster vertex/fragment stages are.

See the branch-pruning codegen/compiler in
`src/backends/vulkan_compute/ast_to_slang_source.cpp` and
`src/backends/vulkan_compute/slang_compiler.cpp`, and the runtime tests
`test-branch-pruning` and `test-raster-branch-pruning`.

## External shader libraries

A kernel can call into separate GLSL, HLSL or Slang files. The build reflects
each file with Slang and generates a typed C++ header, so there is nothing to
declare by hand and every call is checked by the C++ compiler:

```cmake
ocarina_shader_library(OcarinaRasterizationExample
    BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/OcarinaRasterization"
    FILES
        shaders/face_tint.glsl
        shaders/lighting.hlsl
        shaders/pattern.slang)
```

```cpp
#include OCARINA_GLSL(shaders/face_tint.glsl)
#include OCARINA_HLSL(shaders/lighting.hlsl)
#include OCARINA_SLANG(shaders/pattern.slang)

Kernel fragment = [&](Float2 uv) {
    Float3 albedo = shader_library::face_tint_glsl::faceTint(uv) *
                    shader_library::pattern_slang::checkerFade(uv);
    Float3 normal = make_float3(uv.x * 2.f - 1.f, uv.y * 2.f - 1.f, 1.f);
    // The shader's struct as a C++ value: fill it, then pass it by reference.
    shader_library::lighting_hlsl::Material material{albedo, 0.35f};
    target() = make_float4(shader_library::lighting_hlsl::shadeMaterial(material, normal) +
                               shader_library::lighting_hlsl::gAmbient,
                           1.f);
};
```

What the generator writes for `shaders/lighting.hlsl`:

```cpp
namespace ocarina::shader_library {
struct lighting_hlsl {
    struct impl {
        // The shader text itself, so the compiled program never reads the file.
        inline static const ::ocarina::string source = R"OCARINA_SHADER(...)OCARINA_SHADER";
        inline static const ::ocarina::ExternalShader library{
            "ocarina_embedded/shaders/lighting.hlsl", source};
    };

    // Float3 shadeAlbedo(Float3 albedo, Float3 normal)
    static ::ocarina::Float3 shadeAlbedo(const ::ocarina::Float3 &albedo,
                                         const ::ocarina::Float3 &normal) noexcept {
        return impl::library.call<::ocarina::Float3>("shadeAlbedo", albedo, normal);
    }

    // Float3 gAmbient
    static ::ocarina::Float3 gAmbient() noexcept {
        return impl::library.variable_of<::ocarina::Float3>("gAmbient");
    }
};
}
```

- Every generated header carries the shader text (and the SPIR-V when the file
  declares entry points). The emitted stage includes the library by name and
  the Slang session resolves that include from memory, so a built executable
  never reads shader files and needs no asset directory next to it.
- The FILES spelling is the include spelling: `FILES shaders/lighting.hlsl`
  generates `shaders/lighting.hlsl.hpp`, which is exactly what
  `OCARINA_HLSL(shaders/lighting.hlsl)` expands to, so an editor resolves the
  macro against the build include directory and only that one header is pulled
  into a translation unit.
- The header is regenerated by the build whenever the shader file changes.
- Signatures come from Slang declaration reflection, so a wrong argument or
  return type is a compile error at the call site instead of a shader error at
  run time.
- Only `in` parameters and scalar/vector/matrix types are exposed; functions
  with `out`/`inout` parameters or unsupported types are skipped with a message
  during generation.
- Functions and globals are static members addressed by class name
  (`lighting_hlsl::shadeAlbedo`, `lighting_hlsl::gAmbient`). A global is a
  native `Var` created while the program starts, just like a uniform declared
  outside a kernel: it generates only a name, no definition, and the kernel that
  uses it imports the reference together with the library source. Use `static`
  globals in the library; a non-static one becomes a shader parameter.
- A struct declared by a shader is mirrored as a C++ struct inside the library
  (`lighting_hlsl::Material`) whose fields are DSL values: fill it with constants
  or kernel expressions and pass it to the generated function, which emits the
  shader-side `Material(...)` for you. Functions may also return it, and the
  wrapper turns the result back into the C++ struct.
- The language is chosen by the file extension: the embedded text is handed to
  the GLSL, HLSL or Slang front-end exactly as a file include would be. Each
  library is included once, and a callable that uses one propagates the include
  to the entry point.
- The low-level API (`ocarina::ExternalShader` with explicit
  `function<...>()`/`variable<...>()` members) is still available for generated
  code and for cases the reflection cannot express.

External sources cannot be validated by the AST checks, so the backend accepts
them only on devices with a known warp32 subgroup contract.
## Uniforms

Value uniforms are `Var`s the kernels capture from outside the lambda. Both
stages declare the same block, which the draw pushes as push constants (128-byte
limit):

```cpp
Float4x4 view_projection;
Float4 tint;

Kernel vertex = [&](Float3 pos, Float2 uv) -> Float2 {
    position() = view_projection * make_float4(pos, 1.f);
    return uv;
};
Kernel fragment = [&](Float2 uv) {
    target() = make_float4(uv.x, uv.y, 1.f - uv.x, 1.f) * tint;
};

ocarina::RasterPipeline pipeline = device.compile_raster(vertex, fragment, {}, "name");
pipeline.set(view_projection, matrix);    // bind by the uniform Var itself
pipeline.set(tint, make_float4(1.f));     // same style as compute's shader(args...)
stream << pipeline.draw(color, depth, vertex_buffer, index_buffer, index_count) << commit();
```

Binding is keyed by the Var (`final_name()`), so the order of `set()` calls does
not matter and a uniform the pipeline does not use reports an error. Layout is
shared with the generated shader struct. Texture and buffer uniforms are the
next step; today the block only carries scalars, vectors and matrices.

## Captured resources

A texture or buffer the kernel captures from outside is bound automatically,
exactly like the compute examples:

```cpp
Texture2D albedo = device.create_texture2d({64, 64}, PixelStorage::BYTE4);
Kernel fragment = [&](Float2 uv) {
    target() = make_float4(albedo.sample(4, uv).as_vec4().xyz(), 1.f);
};
```

The RHI packs the captured descriptor (bindless slot) into the same block as the
value uniforms, so there is no `set()` call for resources. Set 0 of the pipeline
layout is the device's global bindless set.

## Multiple objects from shared buffers

`draw(..., first_index, vertex_offset)` addresses a sub-range of the shared index
and vertex buffers, and `set()` before each `draw()` rebinds that command's
uniforms:

```cpp
pipeline.set(view_projection, matrix_a);
stream << pipeline.draw(target, depth, vertices, indices, index_count);
pipeline.set(view_projection, matrix_b);
stream << pipeline.draw(target, depth, vertices, indices, index_count,
                        true, false, {}, 1.f, first_index, vertex_offset);
```

Value uniforms and captured descriptors share the 128-byte push-constant budget:
a matrix plus two resources is about the practical limit. Moving resources to a
dedicated uniform buffer is the next step.

## Render targets

A render target is an ordinary `Texture2D` created with attachment usage:

```cpp
Texture2D color = device.create_texture2d({800, 600}, PixelStorage::BYTE4,
                                          TextureUsageFlags::RenderTarget, "raster_color");
Texture2D depth = device.create_texture2d({800, 600}, PixelStorage::D32F,
                                          TextureUsageFlags::DepthStencil, "raster_depth");
```

`create_texture2d` is the single texture entry point; the usage flags make it a
render target. Clear values belong to the draw (`draw(..., clear_color,
clear_depth)`), so one pipeline can render into targets with different clears.
After the render pass the backend returns an offscreen image to
`VK_IMAGE_LAYOUT_GENERAL`, so compute kernels and readbacks can consume it.

## Presentation

Rendering goes straight to the window through `rhi/swapchain.h`: the RHI owns the
platform surface and the presentation images, so no CPU readback is involved.

```cpp
Swapchain swapchain = device.create_swapchain({uint2{800, 600}, window_handle});
for (;;) {
    const Texture2D &frame = swapchain.begin_frame(stream);   // acquire
    stream << vertex_buffer.upload(vertices.data())
           << pipeline.draw(frame, depth, vertex_buffer, index_buffer, index_count)
           << ocarina::commit();
    swapchain.end_frame(stream);                              // wait + present
}
```

The draw takes the typed buffers directly, and `end_frame` waits for the frame
before handing the image to the presentation engine, so the wait cannot be
forgotten. The low-level `acquire()`/`present()` pair is still available for
custom loops such as snapshots.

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
