# source/material: the material compiler

Plan section 4.4. Target `prismlab::material` (namespace `material::`), built for every preset; tests and the benchmark need metagen (host builds).
Evidence: level 1 (tests on the host compilers; DXIL and SPIR-V compiled and the SPIR-V header checked where DXC exists). GPU execution and golden images: the renderer session (`render-r0`), which consumes the API below.

```text
engine::graph Graph + SocketDefaults --Lower--> Ir (SSA, SoA) --Optimize (fold, CSE, DCE)--> +--> Interpret (CPU reference)
                                                                                             +--> EmitHlsl --ShaderService (DXC)--> DXIL | SPIR-V
```

## Node catalogue (data)

[nodes/openpbr_nodes.meta](nodes/openpbr_nodes.meta): 23 node kinds as `@node` records (sockets, types, defaults, IR op, HLSL and CPU function names), compiled in by `metagen_target(prismlab_material TABLES ...)`.
`material::RegisterNodeRecords(registry)` adds the records, `material::BuildCatalogue(registry, catalogue, &errors)` turns them into SoA rows (one error line per bad record), `material::FindKind(catalogue, "MixColor")` gives the row = the graph node's `kind`.
Kinds: Value, Rgb, TextureCoordinate, GeometryNormal, ViewDirection, Add, Subtract, Multiply, Divide, Power, Clamp, Mix, MixColor, MultiplyColor, DotProduct, Normalize, CombineXyz, SeparateXyz, ImageTexture (texture slot 0..3), CheckerTexture (procedural), Fresnel (Schlick), OpenPbrSurface (base_color, base_metalness, specular_roughness, specular_ior, emission_color, geometry_normal, geometry_opacity), MaterialOutput.
A new node that lowers to existing ops is one record; a new op touches [ir.h](ir.h), `Lower`, `EvaluateOp` ([compiler.cpp](compiler.cpp)), [hlsl.cpp](hlsl.cpp) and `kOps` in [catalogue.cpp](catalogue.cpp).

## Building a material graph

```cpp
graph::Graph g = graph::GraphCreate({ .rules = material::MakeTypeRules() });   // float -> vec2/vec3/color, color <-> vec3
graph::NodeHandle mix;
material::AddMaterialNode(g, catalogue, material::FindKind(catalogue, "MixColor"), &mix);   // sockets in catalogue order
material::SocketDefaults defaults;                                                         // values typed into unlinked inputs
material::SetDefault(defaults, graph::FindSocket(g, mix, graph::Direction::INPUT, 0), { 0.25f });
```

## Compile

```cpp
material::Ir ir;
std::vector<material::Diagnostic> diags;   // code, node, input slot, message: show them on the node
if (material::Lower(g, catalogue, defaults, { .m_BakeDefaults = false }, ir, diags))
{
    material::Optimize(ir);                // constant folding, CSE, DCE; renumbers values and parameter slots
    std::string hlsl = material::EmitHlsl(ir);
}
```

- `m_BakeDefaults = false` (editor): every unlinked input becomes a parameter slot `float4 g_MaterialParams[slot]`; `ir.m_Params` holds the initial values and `ir.m_ParamSource[slot]` the node and input it edits. Changing a value = writing that slot of the constant buffer, no recompile (research doc 3.2).
- `m_BakeDefaults = true` (final build): defaults are constants and fold away.
- Diagnostics: `UNKNOWN_KIND`, `SOCKET_MISMATCH`, `NO_OUTPUT`, `MULTIPLE_OUTPUTS`, `UNLINKED_REQUIRED`, `TYPE_MISMATCH`, `CYCLE`, `INVALID_IR`, `NOT_CONSTANT` (a link into ImageTexture's `slot`).
- `material::DumpIr(ir)` prints one line per instruction with its source node (term inspector, golden tests).

## CPU reference

`material::Interpret(ir, inputs, params, values, &surface)` evaluates every instruction (`values[i]` = value of instruction `i`, for the term inspector) and fills a `MaterialSurface`. `params` empty = `ir.m_Params`.
Textures: `inputs.m_Textures` points at `material::TEXTURE_SLOTS` `material::Texture` entries (RGBA8, rows top to bottom); `nullptr`, or an entry without pixels, reads white like the renderer's empty slots. `material::SampleTexture(texture, u, v)` is the sampler: bilinear, repeat, texel centres at `(i + 0.5) / size`.
`EvaluateOp` is the only definition of each op; `hlsl.cpp` writes the same arithmetic (division by zero gives 0, `pow` clamps the base to >= 0, normalising a zero vector gives zero), so GPU results can be compared with the interpreter (golden images: renderer session; tolerances to be recorded there).

## Shader API (for the renderer)

The HLSL text is self-contained. Contract:

```hlsl
struct MaterialInputs  { float2 uv; float3 normal; float3 position; float3 view; };   // world space, normalised
struct MaterialSurface { float3 base_color; float base_metalness; float specular_roughness; float specular_ior;
                         float3 emission_color; float3 geometry_normal; float geometry_opacity; };
cbuffer MaterialParams : register(b0, space3) { float4 g_MaterialParams[N]; };   // N = max(1, ir.m_Params.size())
MaterialSurface EvaluateMaterial(MaterialInputs input);
float4 prism_texture(uint slot, float2 uv);   // called by the TEXTURE op; declared by the host or by m_DeclareTextures
float4 PrismSwatchPS(PrismSwatchVaryings v) : SV_Target0;   // preview entry: one light + ambient (HlslOptions::m_SwatchEntry)
// PrismSwatchVaryings: SV_Position, TEXCOORD0 uv, TEXCOORD1 normal, TEXCOORD2 worldPosition, TEXCOORD3 view
```

- `register(b0, space3)` follows SDL GPU's fragment-shader convention for uniform buffers (DXIL space3; DXC maps it to SPIR-V set 3, binding 0). **Unverified at run time**: the renderer session confirms it against SDL 3.4.10 (`SDL_PushGPUFragmentUniformData(cmd, 0, params, size)` is the expected call).
- The renderer can include the text without the swatch entry (`EmitHlsl(ir, { .m_SwatchEntry = false })`) and write its own pixel shader around `EvaluateMaterial`.
- Textures (four Texture2D + sampler pairs per material in fragment set 2, the renderer's layout in [../render/material_pass.h](../render/material_pass.h)): `ImageTexture` lowers to `uv * scale` and `Op::TEXTURE` (`m_Imm` = slot, one f2 argument), emitted as `prism_texture(slot, uv).xyz`.
  Its `slot` input (0..3, clamped) is read at compile time: never a parameter, a link is `NOT_CONSTANT`, changing it changes the text and recompiles.
  The slots are `Texture2D g_Texture0..3 : register(t0..t3, space2)` with `SamplerState g_Sampler0..3 : register(s0..s3, space2)` (combined image samplers in SPIR-V).
  `EmitHlsl` leaves them out by default because the renderer puts its own declarations ahead of the text; `HlslOptions::m_DeclareTextures = true` adds the same block, guarded by `PRISM_TEXTURE_SLOTS_DECLARED`, for a self-contained text (tests, tools).
  `CheckerTexture` is the procedural checker the old `ImageTexture` stub drew.

### ShaderService: async compile, cancellation, last known good, cache

```cpp
material::ShaderService* service = material::ShaderServiceCreate({ .m_CacheDir = userCacheDir + "/shaders" });  // DXC: FindDxc()
material::Submit(*service, { .m_Key = materialId, .m_Hlsl = hlsl, .m_Target = material::ShaderTarget::SPIRV,
                             .m_Entry = "PrismSwatchPS", .m_Profile = "ps_6_0" });
material::ShaderResult r;                       // every frame, no blocking
material::Query(*service, materialId, material::ShaderTarget::SPIRV, &r);
// r.m_State: COMPILING / READY / FAILED; r.m_Blob: the last good DXIL or SPIR-V (kept while a newer one compiles or failed)
// r.m_Error: DXC's message for FAILED; r.m_Hash: content hash of the blob; r.m_FromCache
material::ShaderServiceDestroy(service);
```

- A new `Submit` for the same key and target supersedes the older one: queued requests are dropped, a running DXC process is terminated (polled every 2 ms).
- Cache key: DXC binary (size and time), target, profile, entry, HLSL text. Memory cache plus `<m_CacheDir>/<hash>.dxil|.spv`; a hit completes inside `Submit`.
- DXC runs as a child process (no compiler library in the editor). `material::FindDxc()`: `$PRISMLAB_DXC`, `$VULKAN_SDK/Bin`, `PATH`, then the newest `C:/VulkanSDK/*/Bin/dxc.exe`. SPIR-V targets Vulkan 1.1 (the Android baseline); DXIL is unsigned (the Vulkan SDK's DXC has no `dxil.dll`; D3D12 accepts unsigned DXIL only in developer mode; signing needs Microsoft's `dxil.dll`, a separate download).
- `material::WaitIdle(*service)` blocks until nothing is queued or running (tests, tools); `material::Stats` counts compiles, cache hits, cancellations, failures.

## Tests and benchmark

- `prismlab_material_tests` ([tests/material_tests.cpp](tests/material_tests.cpp)): catalogue from the records and bad records; interpreter against hand-computed values (every node kind, baked and parameter mode, before and after optimisation); folding, CSE and DCE counts; parameter edit without recompile; source mapping; malformed graphs (no output, two outputs, unlinked surface input, unknown kind, wrong sockets, type mismatch, cycle); textures (the sampler by hand, slot 2 bound alone, empty slots white, the slot clamped and never a parameter, a linked slot rejected); golden IR and HLSL in [tests/golden](tests/golden) (`MATERIAL_UPDATE_GOLDEN=1` rewrites them; review the diff); DXC compiles of DXIL and SPIR-V, memory and disk cache, last known good after a broken compile, a burst of six superseding edits, a textured material with its own declarations (skipped with a message when DXC is not found, e.g. in WSL).
- `prismlab_material_bench` ([bench/material_bench.cpp](bench/material_bench.cpp)), Release, MSVC 19.40, 2026-11-01:

| Nodes | Lower | Optimize | HLSL | Total | Instructions | HLSL size |
|---|---|---|---|---|---|---|
| 20 | 0.007 ms | 0.004 ms | 0.007 ms | 0.019 ms | 44 | 4.4 KB |
| 200 | 0.043 ms | 0.029 ms | 0.079 ms | 0.151 ms | 449 | 19.8 KB |
| 2000 | 0.396 ms | 0.365 ms | 0.796 ms | 1.557 ms | 4499 | 184 KB |

DXC (Vulkan SDK 1.4.321.1) for the 200-node material: 57.9 ms to DXIL, 57.6 ms to SPIR-V, best of 3, process start included. The compiler front end is negligible next to DXC; the cache and the parameter slots are what keep editing interactive.
