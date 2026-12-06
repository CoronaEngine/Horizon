# Ocarina Rasterization Example

This is a code-generation-only rasterization example. It uses the Ocarina C++
DSL to build a raster kernel AST and prints the generated Slang source. It does
not create a raster pipeline, compile a shader, or render a frame.

## Shader

```cpp
Float4 tint; // declared outside the kernel: becomes a uniform

Kernel fragment = [&](Float4 input) -> Float4
{
    Float4 output = input * tint;
    return output;
};
```

The non-void `Kernel` is a raster entry point:

- `input` becomes `TEXCOORD0` in the generated fragment input struct.
- `output` becomes `SV_Target0` in the generated fragment output struct.
- `tint` becomes a member of the generated `OcarinaUniforms` uniform buffer,
  with the automatically generated name `uniform0`.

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

The generated source is printed to stdout and written to
`ocarina_rasterization.slang` in the current directory. An optional output path
can be passed as the first argument.

Expected structure of the generated source:

```slang
struct OcarinaUniforms {
    float4 uniform0;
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
    float4 uniform0 = oc_uniforms.uniform0;
    ...
    oc_output.output = output;
    return oc_output;
}
```
