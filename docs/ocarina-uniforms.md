# Ocarina uniforms, inputs and outputs

Every Ocarina entry point classifies variables the same way. The DSL records the
classification while it builds the AST; the code generator only chooses the ABI
that carries each class.

| Class | How it is declared | VarClass | Raster ABI | Compute / raytracing ABI |
| --- | --- | --- | --- | --- |
| uniform | a `Var` declared *outside* the kernel lambda | `UNIFORM` | `OcarinaUniforms` push constant | `OcarinaUniforms` at set 2 |
| input | a kernel parameter (or a vertex attribute for raster) | `INPUT` | vertex attributes / fragment varyings | argument blob (push constants or BDA buffer) |
| output | the returned `Var`, or `position()` / `target()` | `OUTPUT` | SV_Position / SV_Target | kernel returns `void`; results go through buffer writes |

Captured textures, buffers and acceleration structures are not uniforms: they
travel as resource descriptors and are read through the device bindless set
(set 0). Nothing has to be bound explicitly for them.

## Writing a uniform

```cpp
ocarina::Float4 tint;            // outside the kernel: a uniform

ocarina::Kernel kernel = [&](ocarina::Float4 input) -> ocarina::Float4 {
    return input * tint;         // captured inside the kernel
};
```

The uniform context assigns the name (`uniformN`) that the generated shader
field, the host-side layout and `set()` all agree on. `Var::set_symbol("tint")`
overrides it before compilation if a readable name is wanted.

## Binding values

The binding call is the same for every stage and is keyed by the Var, so the call
order does not matter and a Var the shader does not use reports an error.

```cpp
// raster
ocarina::RasterPipeline pipeline = device.compile_raster(vertex, fragment, {}, "name");
pipeline.set(tint, value);
stream << pipeline.draw(color, depth, vertices, indices, count) << ocarina::commit();

// compute / raytracing
ocarina::Shader<void(ocarina::Buffer<uint32_t>)> shader = device.compile(kernel, "name");
shader.set(tint, value);
stream << shader(output).dispatch(width, height) << ocarina::commit();
```

`set()` writes into the shader's uniform bytes; `draw()` / `dispatch()` snapshot
those bytes into the command, so binding again only affects later work.

## Layout rules

- Value uniforms are packed in declaration order with their natural alignment,
  then rounded to 16 bytes.
  - raster: shared by both stages (vertex first), pushed as constants, **128-byte
    limit**.
  - compute / raytracing: one entry point, bound as a dynamic UBO at set 2.
- Resource descriptors use fixed 16-byte slots and live in the `OcarinaResources`
  UBO at set 1 (raster). Compute/raytracing pass descriptors in the argument
  blob.
- Set 0 is always the device global bindless set.

The generator (`AstToSlangSource`), the layout helper (`generator/uniforms.h`) and
the RHI (`Shader::set`, `RasterPipeline::set`) share the same packing code, so the
shader field offsets and the host offsets cannot drift apart.
