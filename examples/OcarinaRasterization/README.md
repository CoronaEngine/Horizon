# Ocarina Rasterization Example

Two rotating cubes share vertex and index buffers. Ocarina compiles their
vertex and fragment kernels to SPIR-V. The application uses
[`Horizon.h`](../../include/Horizon.h) to create GPU resources, select graphics
state, record indexed draws and present the result.

| Source | Responsibility |
| --- | --- |
| `src/dsl/compiler/raster.h` | Vertex inputs, shader variants and per-draw parameter encoding |
| `src/generator/slang/` | Slang generation, compilation and variant caching |
| `include/Horizon.h` | `RasterPipeline<>`, `HardwareImage`, `HardwareExecutor` and `HardwareDisplayer` |
| `src/dsl/api/external.h` | External GLSL, HLSL and Slang libraries |
| [example_ocarina_rasterization.cpp](example_ocarina_rasterization.cpp) | Cube shaders and draw commands shared by the example and benchmark |
| [ExampleOutput.h](../ExampleOutput.h) | Window presentation and headless snapshots for all seven Ocarina examples |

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

The compiler packs inputs in declaration order. Each kernel parameter
determines one attribute's location, format and byte offset. The application
supplies the device capabilities and chooses the graphics state.

```cpp
auto program = compile_raster(vertex, fragment, ComputePipeline<>::capabilities(),
                              "ocarina_rasterization");
::RasterPipeline<> pipeline(program.variant(), {.blend = ::RasterPipeline<>::Blend::Opaque});
```

`vertex_input_layout(*vertex.function())` returns the derived layout. For
padded vertex records, copy `program.variant()` and adjust `vertexStride` and
`vertexAttributes` before creating the pipeline.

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

When the condition is a host expression, Ocarina compiles both branch
bodies as separate Slang modules. Calling `program.variant()` evaluates the
host conditions across both stages and links the selected modules on the
first request for each combination. Repeated requests return the same
`RasterPipeline<>::RuntimeShader` record for the life of the program.

The example owns two optional native pipelines, one for each value of
`host_contrast_accent`. It creates each pipeline on first use and reuses it
when the condition switches back.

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
`src/generator/slang/ast_to_slang_source.cpp` and
`src/generator/slang/slang_compiler.cpp`, and the runtime tests
`test-branch-pruning` and `test-raster-branch-pruning`.

## External shader libraries

A kernel can call into separate GLSL, HLSL or Slang files. The build reflects
each file with Slang and generates a typed C++ header, so there is nothing to
declare by hand and every call is checked by the C++ compiler:

```cmake
ocarina_shader_library(OcarinaRasterScene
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

## Uniforms

Kernels can capture values declared outside their lambdas. Both stages share
the same push constant layout. Set the values and take a snapshot before
recording each draw.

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

auto program = compile_raster(vertex, fragment, ComputePipeline<>::capabilities(), "name");
::RasterPipeline<> pipeline(program.variant(), {.blend = ::RasterPipeline<>::Blend::Opaque});
program.set(view_projection, matrix);
program.set(tint, make_float4(1.f));
const auto args = program.parameters();
gpu << pipeline.drawIndexed(draw, args.push, args.bindings, args.uniform);
```

Binding uses the uniform variable as the key, so the order of `set()` calls
does not matter. Each `parameters()` call copies the current scalar, vector
and matrix values. Subsequent changes apply to later snapshots.

## Captured resources

Allocate images and buffers through Horizon. Use a typed argument to describe
how the kernel accesses a resource.

```cpp
HardwareImage image(HardwareImage::CreateInfo{
    .width = 64, .height = 64, .format = HardwareImage::Format::RGBA8_UNORM,
    .linearFiltering = true, .mirroredRepeat = true});
gpu << image.copyFrom(texels.data());
const Texture2D albedo{image};
Kernel fragment = [&](Float2 uv) {
    target() = make_float4(albedo.sample(4, uv).as_vec4().xyz(), 1.f);
};
```

`program.parameters()` encodes the captured descriptors. Vertex and fragment
captures have separate slots even when they share a local name. For bindless
tables, pass the additional arguments to `drawIndexed` as shown below.

## Render targets and shared buffers

```cpp
HardwareImage color(800, 600, HardwareImage::Format::RGBA8_SRGB);
HardwareImage depth(800, 600, HardwareImage::Format::D32_FLOAT, HardwareImage::Usage::DepthImage);
::RasterPipeline<>::DrawInfo draw{color, depth, vertices, indices, index_count};
program.set(view_projection, matrix_a);
const auto a = program.parameters();
gpu << pipeline.drawIndexed(draw, a.push, a.bindings, a.uniform,
                            a.arguments, a.address_offset, a.pointers);

draw.clear = false;
draw.firstIndex = index_count;
draw.vertexOffset = vertex_count;
program.set(view_projection, matrix_b);
const auto b = program.parameters();
gpu << pipeline.drawIndexed(draw, b.push, b.bindings, b.uniform,
                            b.arguments, b.address_offset, b.pointers);
```

`firstIndex` counts indices from the start of the index buffer. `vertexOffset`
adds a signed vertex offset to each index. The second draw keeps the first
draw's color and depth. The first draw can set `clearColor` and `clearDepth`.

## Presentation

`HardwareDisplayer` presents the application's RGBA8 sRGB target to the window.
The example submits the draws and display operation on one executor. It waits
before reusing the target for the next frame.

```cpp
HardwareDisplayer display(native_window, 3u, false);
gpu << display(color);
gpu.commit().wait();
```

For a snapshot, the shared frame code allocates
`HardwareBuffer::readback(color.transferByteSize())`, records
`gpu << color.copyTo(readback)` and waits for that copy to complete.
`readback.copyToData(pixels)` copies the RGBA bytes into a host vector for saving.
Interactive frames go straight to `HardwareDisplayer` without reading back pixels.
The native window must outlive the displayer. The platform selects supported
image counts and presentation modes.

## Build and run

```powershell
cmake --preset examples-release
cmake --build --preset examples-release --target OcarinaRasterizationExample
.\build\examples\release\bin\Release\OcarinaRasterizationExample.exe
```

The window shows two rotating cubes and reports its frame time in the title bar.

### Headless snapshot

Set `OCARINA_SNAPSHOT` to a file path to capture the scene one second into the
animation. The example renders one frame without a window, saves it and exits.
The same setting applies to the three `*_raster` and three `*_ocarina` scenes in
`HorizonExamples`. If the variable is unset or empty, these examples fall back
to `OCARINA_RASTER_SNAPSHOT`. Clear both variables to resume interactive rendering.

```powershell
$env:OCARINA_SNAPSHOT = "$PWD\snapshot.png"
.\build\examples\release\bin\Release\OcarinaRasterizationExample.exe
$env:OCARINA_SNAPSHOT = $null
$env:OCARINA_RASTER_SNAPSHOT = $null
```

### Readback benchmark

The [standalone benchmark](benchmark_raster_readback.cpp) requires a window
and ignores both snapshot variables.
It replays the same sequence of cube poses twice, with the same display and
swapchain settings. The `direct` run presents the color target. The `readback`
run copies each frame to the CPU, uploads those pixels to another image and
presents that image. Each run warms up both shader variants before timing.
The reported times include drawing, presentation and synchronization. The
optional argument sets the number of measured frames per run (default 300).

```powershell
cmake --build --preset examples-release --target OcarinaRasterReadbackBenchmark
.\build\examples\release\bin\Release\OcarinaRasterReadbackBenchmark.exe 600
```

## Requirements

- A Horizon device with graphics support.
- A native window supported by `HardwareDisplayer` for interactive presentation.
- The runtime Slang compiler and Horizon shader libraries installed by the
  example target. Compiled modules and diagnostic sources are cached in
  `slang_cache`.
