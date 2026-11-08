# source/material: the material compiler

Target `prismlab::material` (namespace `material::`), built for every preset; tests and the benchmark need metagen (host builds).
Tested on the host compilers; DXIL and SPIR-V are compiled and the SPIR-V header checked where DXC exists. GPU execution and golden images are covered by the renderer tests, which consume the API below.

```text
engine::graph Graph + SocketDefaults --Lower--> Ir (SSA, SoA) --Optimize (fold, CSE, DCE)--> +--> Interpret (CPU reference)
                                                                                             +--> EmitHlsl --ShaderService (DXC)--> DXIL | SPIR-V
```

## Node catalogue (data)

[nodes/material_nodes.meta](nodes/material_nodes.meta): 23 node kinds as `@node` records (sockets, types, defaults, IR op, HLSL and CPU function names), compiled in by `metagen_target(prismlab_material TABLES ...)`.
`material::RegisterNodeRecords(registry)` adds the records, `material::BuildNodeCatalog(registry, catalogue, &errors)` turns them into SoA rows (one error line per bad record), `material::FindKind(catalogue, "MixColor")` gives the row = the graph node's `kind`.
Kinds: Value, Rgb, TextureCoordinate, GeometryNormal, ViewDirection, Add, Subtract, Multiply, Divide, Power, Clamp, Mix, MixColor, MultiplyColor, DotProduct, Normalize, CombineXyz, SeparateXyz, ImageTexture (texture slot 0..3), CheckerTexture (procedural), Fresnel (Schlick), OpenPbrSurface (base_color, base_metalness, specular_roughness, specular_ior, emission_color, geometry_normal, geometry_opacity), MaterialOutput.
A new node that lowers to existing ops is one record; a new op touches [Ir.h](Ir.h), `Lower`, `EvaluateOp` ([Compiler.cpp](Compiler.cpp)), [HlslBackend.cpp](HlslBackend.cpp) and `kOps` in [NodeCatalog.cpp](NodeCatalog.cpp).

## Building a material graph

```cpp
graph::Graph g = graph::CreateGraph({ .rules = material::MakeTypeRules() });   // float -> vec2/vec3/color, color <-> vec3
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
Textures: `inputs.m_Textures` points at `material::TEXTURE_SLOT_COUNT` `material::Texture` entries (RGBA8, rows top to bottom); `nullptr`, or an entry without pixels, reads white like the renderer's empty slots. `material::SampleTexture(texture, u, v)` is the sampler: bilinear, repeat, texel centres at `(i + 0.5) / size`.
`EvaluateOp` is the only definition of each op; `HlslBackend.cpp` writes the same arithmetic (division by zero gives 0, `pow` clamps the base to >= 0, normalising a zero vector gives zero), so GPU results can be compared with the interpreter (golden images: the renderer tests).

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

- `register(b0, space3)` follows SDL GPU's fragment-shader convention for uniform buffers (DXIL space3; DXC maps it to SPIR-V set 3, binding 0). Checked at run time by the renderer tests against SDL main of 2026-10-25 (dedb925) (`SDL_PushGPUFragmentUniformData(cmd, 0, params, size)` is the expected call).
- The renderer can include the text without the swatch entry (`EmitHlsl(ir, { .m_SwatchEntry = false })`) and write its own pixel shader around `EvaluateMaterial`.
- Textures (four Texture2D + sampler pairs per material in fragment set 2, the renderer's layout in [../render/MaterialProgram.h](../render/MaterialProgram.h)): `ImageTexture` lowers to `uv * scale` and `Op::TEXTURE` (`m_Imm` = slot, one f2 argument), emitted as `prism_texture(slot, uv).xyz`.
  Its `slot` input (0..3, clamped) is read at compile time: never a parameter, a link is `NOT_CONSTANT`, changing it changes the text and recompiles.
  The slots are `Texture2D g_Texture0..3 : register(t0..t3, space2)` with `SamplerState g_Sampler0..3 : register(s0..s3, space2)` (combined image samplers in SPIR-V).
  `EmitHlsl` leaves them out by default because the renderer puts its own declarations ahead of the text; `HlslOptions::m_DeclareTextures = true` adds the same block, guarded by `PRISMLAB_TEXTURE_SLOTS_DECLARED`, for a self-contained text (tests, tools).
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
- DXC compiles in this process by default (`dxcompiler` loaded once, one `IDxcCompiler3` per compiling thread, [DxcInProcess.h](DxcInProcess.h)); `ShaderServiceDesc::m_UseInProcessCompiler = false`, or a build without the DXC API header (Linux, Android, no Vulkan SDK), uses the dxc child process instead. Measurements: [BENCHMARKS.md](BENCHMARKS.md). `material::FindDxc()`: `$PRISMLAB_DXC`, `$VULKAN_SDK/Bin`, `PATH`, then the newest `C:/VulkanSDK/*/Bin/dxc.exe`. SPIR-V targets Vulkan 1.1 (the Android baseline); DXIL is unsigned (the Vulkan SDK's DXC has no `dxil.dll`; D3D12 accepts unsigned DXIL only in developer mode; signing needs Microsoft's `dxil.dll`, a separate download).
- `material::WaitIdle(*service)` blocks until nothing is queued or running (tests, tools); `material::Stats` counts compiles, cache hits, cancellations, failures.

## MaterialX (.mtlx) import and export

[MaterialX.h](MaterialX.h) reads and writes MaterialX 1.39 documents without the MaterialX SDK: [Xml.h](Xml.h) is a small XML reader (elements, attributes, comments, entities; depth limited), [MaterialXExport.cpp](MaterialXExport.cpp) and [MaterialXImport.cpp](MaterialXImport.cpp) map nodes.
Both directions go through `MaterialDescription` (nodes by catalogue row, links, typed values, positions), so the editor document, a bare `graph::Graph` (`DescribeGraph` / `BuildGraph`) and files share one path.

```cpp
material::MaterialDescription description; material::Report report;
if (material::ImportMaterialX(text, catalogue, { .m_MaterialName = "" }, description, report))   // report: INFO / WARNING / ERROR lines
{
    material::BuildGraph(description, catalogue, graph, defaults);                                // then Lower as usual
}
std::string out; material::ExportMaterialX(material::DescribeGraph(graph, catalogue, defaults), catalogue, out, report);
```

Nothing is dropped silently: a node kind without a mapping is a warning on export; an unsupported node, input or value on import is a warning that names it, and the input it fed stays at its default.
`material::AreEquivalent(a, b, catalogue, tolerance, &difference)` compares two descriptions (kinds, links, effective values; positions ignored): the round-trip tests use it.

### Node mapping

The mapping is data of the node records, read through the reflected catalogue, not a table in C++: each `@node` in [nodes/material_nodes.meta](nodes/material_nodes.meta) carries `mtlx` (MaterialX category), `mtlx_type`, `mtlx_form` (the code path: constant, texcoord, geometry, direct, clamp, separate, image, checker, fresnel, surface, output) and `mtlx_inputs` / `mtlx_outputs` (`[our socket: MaterialX name]`); `BuildNodeCatalog` validates them (`NodeCatalog::m_MaterialX*`).
A node of an existing form (a new `direct` math node) is exported and imported by declaring those entries; a new form needs a case in the writer and the reader.
`ImportMaterialXBatch` / `ExportMaterialXBatch` run many files as chunks of a `jobs::JobSystem` the caller passes in (null = serial).

| PrismLab kind | MaterialX | Notes |
|---|---|---|
| `Value`, `Rgb` | `constant` (float, color3) | |
| `TextureCoordinate` | `texcoord` (vector2, index 0) | other indices read set 0 with a warning |
| `GeometryNormal`, `ViewDirection` | `normal`, `viewdirection` (vector3, space world) | model and object space read as world with a warning |
| `Add`, `Subtract`, `Multiply`, `Divide`, `Power` | `add`, `subtract`, `multiply`, `divide`, `power` (float) | `in1`, `in2` |
| `Mix`, `MixColor` | `mix` (float, color3) | `a` = `bg`, `b` = `fg`, `factor` = `mix` |
| `MultiplyColor` | `multiply` (color3) | a float second operand is read too |
| `Clamp` | `clamp` (float) with `low` 0, `high` 1 | other ranges warn and import as [0, 1] |
| `DotProduct`, `Normalize`, `CombineXyz` | `dotproduct`, `normalize`, `combine3` | |
| `SeparateXyz` | `separate3` (multioutput `outx`, `outy`, `outz`) | |
| `ImageTexture` | `image` (color3) | file `prismlab-slot-<n>.png` = texture slot n; `texcoord` = `multiply` (vector2 by float) of uv and scale, a helper named `<node>__uvscale`, folded back on import; foreign file names get slots 0..3 in order of appearance (INFO line, a 5th distinct file warns); non-periodic address modes and `closest` filtering warn |
| `CheckerTexture` | `checkerboard` (color3) | `color1` 0.2, `color2` 0.8, `uvtiling` = (scale, scale); other colours or offsets warn and are ignored |
| `Fresnel` | `prism_fresnel`: a `nodedef` plus a `nodegraph` of standard nodes written into the file | Schlick term: `f0 + (1 - f0) * (1 - clamp(dot(n, v), 0, 1))^5`, `f0 = ((ior - 1) / (ior + 1))^2` |
| `OpenPbrSurface` | `open_pbr_surface` | `base_color`, `base_metalness`, `specular_roughness`, `specular_ior`, `emission_color` (with `emission_luminance` 1: the nodedef default is 0), `geometry_opacity`, `geometry_normal` (omitted when unlinked) |
| `MaterialOutput` | `surfacematerial` | its `surfaceshader` input |

- Links whose types differ (float into a colour, colour into a vec3) are written with a `convert` node named `<node>__convert_<input>`; on import every `convert` is transparent. A colour or vector feeding a float input (not allowed in PrismLab's graph) gets a `SeparateXyz` and a warning.
- Attribute defaults (unlinked `uv`, `normal`, `view`) become helper nodes named `<node>__attr_<name>` where MaterialX needs a connection; the importer treats those as unlinked.
- Node names are `<Kind>_<index>`; the order of the nodes in the file is the order in the graph, so a PrismLab file imports back to the same indices. `xpos` / `ypos` carry the canvas position divided by 200.
- Import maps `standard_surface` (`base` x `base_color`, `metalness`, `specular_roughness`, `specular_IOR`, `emission` x `emission_color`, `normal`, `opacity` as colour) and `gltf_pbr` (`base_color`, `metallic`, `roughness`, `ior`, `emissive` x `emissive_strength`, `normal`, `alpha`) onto `OpenPbrSurface`; a weight of 1 or 0 is folded, any other weight becomes a `MultiplyColor` node; absent inputs take the default of that shader's nodedef, not PrismLab's.
  Inputs of any of the three shaders that PrismLab has no socket for (coat, fuzz, transmission, ...) warn unless they are a `*_weight` of 0.
- A file with several materials imports the first (or `ImportOptions::m_MaterialName`) with the nodes it uses and says which were left; a file without a `surfacematerial` gets a `MaterialOutput`. Nodes inside plain `nodegraph` elements are read (`nodegraph` + `output` connections); nodegraphs that implement a `nodedef`, `interfacename` inputs and `xi:include` are not followed (warning).
- Evidence: the writer and reader agree on every fixture and the interpreter results match after a round trip (level 1: tests on this machine); the output was not loaded into another MaterialX tool (no SDK or viewer on this machine).
  **Unverified** against MaterialX's own sources: which of `checkerboard`'s two colours is the tile at the origin (`color1` assumed), the direction of `viewdirection` (surface to eye assumed), and `convert` from float to vector2.

Command line: `prismlab_cli --import-mtlx in.mtlx [--material name] [--export-mtlx out.mtlx] [--hlsl out.hlsl]` and `prismlab_cli --export-mtlx out.mtlx [--sample copper]` ([../cli/main.cpp](../cli/main.cpp)); editor: File > Import MaterialX... / Export MaterialX... ([../editor/MaterialXFile.h](../editor/MaterialXFile.h)); `MaterialDocument::Describe` and `MakeMaterialDocument` bridge the editor document and the description.

## Work on the job system ([CompileSystem.h](CompileSystem.h), [ShaderService.h](ShaderService.h))

`material::CompileMaterials(context, catalogue, requests, results)` lowers, optimises and emits HLSL for several graphs, one job per material, on the job system in `MaterialContext`.
`material::InterpretImage(context, ir, parameters, width, height, valueIds, colors)` evaluates a material over an image, one job per row; the editor's node thumbnails use it.
Both give the same result for any worker count.
`ShaderServiceCreate(desc, &jobSystem)` runs each DXC compile as a blocking job (`SubmitBlocking`); the job system's `m_BlockingThreadCount` is the number of compiles that overlap, and the service starts no thread of its own.


## Tests and benchmark

- `prismlab_material_tests` ([tests/MaterialTests.cpp](tests/MaterialTests.cpp), [tests/MaterialXTests.cpp](tests/MaterialXTests.cpp)): MaterialX round trips of the graph fixtures, the exporter against [tests/golden/copper.mtlx](tests/golden/copper.mtlx), the importer against the hand-written files in [tests/mtlx](tests/mtlx), malformed and truncated input; catalogue from the records and bad records; interpreter against hand-computed values (every node kind, baked and parameter mode, before and after optimisation); folding, CSE and DCE counts; parameter edit without recompile; source mapping; malformed graphs (no output, two outputs, unlinked surface input, unknown kind, wrong sockets, type mismatch, cycle); textures (the sampler by hand, slot 2 bound alone, empty slots white, the slot clamped and never a parameter, a linked slot rejected); golden IR and HLSL in [tests/golden](tests/golden) (`MATERIAL_UPDATE_GOLDEN=1` rewrites them; review the diff); DXC compiles of DXIL and SPIR-V, memory and disk cache, last known good after a broken compile, a burst of six superseding edits, a textured material with its own declarations (skipped with a message when DXC is not found, e.g. in WSL).
- `prismlab_material_bench` ([bench/MaterialBench.cpp](bench/MaterialBench.cpp)), Release, MSVC 19.40, 2026-11-01:

| Nodes | Lower | Optimize | HLSL | Total | Instructions | HLSL size |
|---|---|---|---|---|---|---|
| 20 | 0.007 ms | 0.004 ms | 0.007 ms | 0.019 ms | 44 | 4.4 KB |
| 200 | 0.043 ms | 0.029 ms | 0.079 ms | 0.151 ms | 449 | 19.8 KB |
| 2000 | 0.396 ms | 0.365 ms | 0.796 ms | 1.557 ms | 4499 | 184 KB |

DXC (Vulkan SDK 1.4.321.1) for the 200-node material: 57.9 ms to DXIL, 57.6 ms to SPIR-V, best of 3, child process start included (the in-process path and its split of start-up from compile time: [BENCHMARKS.md](BENCHMARKS.md)). The compiler front end is negligible next to DXC; the cache and the parameter slots are what keep editing interactive.
