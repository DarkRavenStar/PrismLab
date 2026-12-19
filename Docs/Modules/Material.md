# Source/Material: the material compiler

This page explains `Source/Material`, which turns a material node graph into an optimised IR and then into HLSL, with a CPU interpreter as the reference.
Read it to add a node kind, compile a material, or change shader compilation and MaterialX import and export.

Target `prismlab::material` has the namespace `material::`.
It is built for every preset.
The tests and the benchmark need metagen, so they build only on the host.
The tests run on the host compilers.
Where DXC exists, they compile DXIL and SPIR-V and check the SPIR-V header; the glslang tests ([Tests/GlslangTests.cpp](../../Source/Material/Tests/GlslangTests.cpp)) compile SPIR-V without DXC.
The renderer tests cover GPU execution and golden images. They use the API below.

```text
engine::graph Graph + SocketDefaults --Lower--> IR (SSA, SOA) --Optimize (fold, CSE, DCE)--> +--> Interpret (CPU reference)
                                                                                             +--> EmitHLSL --ShaderService (DXC)--> DXIL | SPIR-V
```

## Node catalogue (data)

[Nodes/material_nodes.meta](../../Source/Material/Nodes/material_nodes.meta): 34 node kinds as `@node` records (sockets, types, defaults, IR op, HLSL and CPU function names), compiled in by `metagen_target(prismlab_material TABLES ...)`.
Three functions use it:

- `material::RegisterNodeRecords(registry)` adds the records.
- `material::BuildNodeCatalog(registry, catalogue, &errors)` turns them into SOA rows. Each bad record gives one error line.
- `material::FindNodeType(catalogue, "MixColor")` gives the row, which is the graph node's `m_Type`.

The node kinds are:

- Value, RGB, TextureCoordinate, GeometryNormal, ViewDirection.
- Add, Subtract, Multiply, Divide, Power, Clamp, Mix, MixColor, MultiplyColor.
- Absolute, Minimum, Maximum, SquareRoot, Sine, Cosine, Floor, Fraction, SmoothStep, Remap.
- DotProduct, Length, Normalize, CombineXyz, SeparateXyz.
- ImageTexture, which reads texture slot 0..3.
- CheckerTexture, which is procedural.
- Fresnel, which uses the Schlick term.
- OpenPbrSurface, with the inputs base_color, base_metalness, specular_roughness, specular_ior, emission_color, geometry_normal and geometry_opacity.
- MaterialOutput.

A new node that lowers to existing ops is one record. A new op touches [IR.h](../../Source/Material/IR.h), [IR.cpp](../../Source/Material/IR.cpp) (its name), the shape check in [NodeCatalog.cpp](../../Source/Material/NodeCatalog.cpp), `ValidateIR` and `EvaluateOp` ([Compiler.cpp](../../Source/Material/Compiler.cpp)) (`Lower` too when it needs more than its arguments), and [HLSLBackend.cpp](../../Source/Material/HLSLBackend.cpp).

## Building a material graph

```cpp
graph::Graph g = graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules() });   // float -> vec2/vec3/color, color <-> vec3
graph::NodeHandle mix;
material::AddMaterialNode(g, catalogue, material::FindNodeType(catalogue, "MixColor"), &mix);   // sockets in catalogue order
material::SocketDefaults defaults;                                                         // values typed into unlinked inputs
material::SetDefault(defaults, graph::FindSocket(g, mix, graph::Direction::INPUT, 0), { 0.25f });
```

## Compile

```cpp
material::IR ir;
std::vector<material::Diagnostic> diags;   // code, node, input slot, message: show them on the node
if (material::Lower(g, catalogue, defaults, { .m_BakeDefaults = false }, ir, diags))
{
    material::Optimize(ir);                // constant folding, CSE, DCE; renumbers values and parameter slots
    std::string hlsl = material::EmitHLSL(ir);
}
```

- `m_BakeDefaults = false` is the editor mode.
  Every unlinked input becomes a parameter slot in the constant buffer `float4 g_MaterialParams[rows]`.
  `ir.m_Parameters` holds the initial values (one `Vec4` per slot), and `ir.m_ParameterSource[slot]` holds the node and input the slot edits.
  `material::PlaceParameters(ir)` gives each slot its row and first component: a slot takes the components of its type and never crosses a 16-byte row.
  `PackParameterBlock` builds the buffer from the values, and `WriteParameter` writes one slot into it. No recompile is needed.
  `PlaceParameters` and `PackParameterBlock` can fill a `core::Array` you pass in, so the memory comes from your allocator; the forms that return a `std::vector` use the heap.
- `m_BakeDefaults = true` (final build): defaults are constants and fold away.
- Diagnostics: `UNKNOWN_TYPE`, `SOCKET_MISMATCH`, `NO_OUTPUT`, `MULTIPLE_OUTPUTS`, `REQUIRED_INPUT_UNLINKED`, `TYPE_MISMATCH`, `CYCLE`, `INVALID_IR`, `NOT_CONSTANT` (a link into ImageTexture's `slot`), `NON_FINITE_CONSTANT`, `OUT_OF_MEMORY`.
- `material::CheckFiniteConstants(ir, diags)` runs after `Optimize` and before `EmitHLSL`.
  A folded value such as `0 ^ -1` is infinite, and HLSL text has no spelling for it.
  The check adds one `NON_FINITE_CONSTANT` diagnostic on the node the value came from. `CompileMaterials` and the CLI run it.
- `ValidateIR` checks the argument count of every operation and the immediate of attributes, components, builtins and slots.
- `material::DumpIR(ir)` prints one line per instruction with its source node (term inspector, golden tests).

## CPU reference

`material::Interpret(ir, inputs, params, values, &surface)` evaluates every instruction (`values[i]` = value of instruction `i`, for the term inspector) and fills a `MaterialSurface`. `params` empty = `ir.m_Parameters`.
Textures: `inputs.m_Textures` points at `material::TEXTURE_SLOT_COUNT` `material::RGBA8Image` entries. They are RGBA8, rows top to bottom.
`nullptr`, or an entry without pixels, reads white like the renderer's empty slots.
`material::SampleTexture(texture, u, v)` is the sampler. It is bilinear with repeat, and texel centres are at `(i + 0.5) / size`.
`EvaluateOp` is the only definition of each op.
`HLSLBackend.cpp` writes the same arithmetic:

- Division by zero gives 0.
- `pow` clamps the base to >= 0, and an exponent of 0 gives 1.
- Normalising a zero vector gives zero.
- The square root of a negative number is 0.
- `SmoothStep` is 1 from `high` up, otherwise 0 up to `low`, so equal edges make a step.
- `Remap` is not clamped, and an empty source range gives `to_low`.

GPU results can therefore be compared with the interpreter. The renderer tests do this with golden images.

## Shader API (for the renderer)

The HLSL text is self-contained. Contract:

```hlsl
struct MaterialInputs  { float2 uv; float3 normal; float3 position; float3 view; };   // world space, normalised
struct MaterialSurface { float3 base_color; float base_metalness; float specular_roughness; float specular_ior;
                         float3 emission_color; float3 geometry_normal; float geometry_opacity; };
cbuffer MaterialParams : register(b0, space3) { float4 g_MaterialParams[N]; };   // N = ParameterRowCount(PlaceParameters(ir))
MaterialSurface EvaluateMaterial(MaterialInputs input);
float4 prism_texture(uint slot, float2 uv);   // called by the TEXTURE op; declared by the host or by m_DeclareTextures
float4 PrismSwatchPS(PrismSwatchVaryings v) : SV_Target0;   // preview entry: one light + ambient (HLSLOptions::m_HasSwatchEntry)
// PrismSwatchVaryings: SV_Position, TEXCOORD0 uv, TEXCOORD1 normal, TEXCOORD2 worldPosition, TEXCOORD3 view
```

- `register(b0, space3)` follows SDL GPU's fragment-shader convention for uniform buffers. It is DXIL space3, and DXC maps it to SPIR-V set 3, binding 0.
  The renderer tests check this at run time against SDL main at commit dedb925 (2026-10-25).
  The expected call is `SDL_PushGPUFragmentUniformData(cmd, 0, params, size)`.
- The renderer can include the text without the swatch entry (`EmitHLSL(ir, { .m_HasSwatchEntry = false })`) and write its own pixel shader around `EvaluateMaterial`.
- Textures: each material has four Texture2D + sampler pairs in fragment set 2.
  The renderer's layout is in [../Render/MaterialProgram.h](../../Source/Render/MaterialProgram.h).
  `ImageTexture` lowers to `uv * scale` and `Op::TEXTURE`, with `m_Immediate` = slot and one f2 argument. It is emitted as `prism_texture(slot, uv).xyz`.
  Its `slot` input (0..3, clamped) is read at compile time: never a parameter, a link is `NOT_CONSTANT`, infinity or NaN is `NON_FINITE_CONSTANT`, changing it changes the text and recompiles.
  The slots are `Texture2D g_Texture0..3 : register(t0..t3, space2)` with `SamplerState g_Sampler0..3 : register(s0..s3, space2)` (combined image samplers in SPIR-V).
  `EmitHLSL` leaves them out by default, because the renderer puts its own declarations ahead of the text.
  `HLSLOptions::m_DeclareTextures = true` adds the same block, guarded by `PRISMLAB_TEXTURE_SLOTS_DECLARED`.
  Use it for a self-contained text, as in tests and tools.
  `CheckerTexture` is the procedural checker the old `ImageTexture` stub drew.

### ShaderService: async compile, cancellation, last known good, cache

```cpp
material::ShaderService* service = material::ShaderServiceCreate({ .m_CacheDirectory = userCacheDir + "/shaders" }, &jobSystem);  // DXC: FindDxc()
const material::ShaderKey key = { .m_Material = materialId };
material::SubmitShader(*service, { .m_Key = key, .m_Hlsl = hlsl, .m_Target = material::ShaderTarget::SPIRV,
                                   .m_EntryPoint = "PrismSwatchPS", .m_Profile = "ps_6_0" });
material::ShaderResult r;                       // every frame, no blocking
material::QueryShader(*service, key, material::ShaderTarget::SPIRV, &r);
// r.m_State: COMPILING / READY / FAILED; r.m_Blob: the last good DXIL or SPIR-V (kept while a newer one compiles or failed)
// r.m_Error: DXC's message for FAILED; r.m_Hash: content hash of the blob; r.m_IsFromCache
material::ShaderServiceDestroy(service);
```

- A per-frame poll calls `material::QueryShaderStatus` (state, hash and a revision that changes with every new result).
  It calls `material::QueryShader`, which copies the blob and the error text, only when the status shows something new.
- A key (`material::ShaderKey`) is a record: the requester, its material number and the part.
  Two users of one service therefore never share a result slot, whatever numbers they use.
- A new `SubmitShader` for the same key and target supersedes the older one.
  Queued requests are dropped. A running DXC child process is terminated (polled every 2 ms); a running in-process compile finishes and its result is discarded.
- Cache key: DXC binary (size and time), in process or child process, target, for DXIL the signing `dxil.dll` (size and time), profile, entry, HLSL text.
  Without a cache folder, Linux and Android make a new private folder (`mkdtemp`, mode 0700) under the user's cache folder for DXC's temporary files and remove it at destroy.
  The cache is in memory plus `<m_CacheDirectory>/<hash>.dxil|.spv`. A hit completes inside `SubmitShader`.
- DXC compiles in this process by default.
  `dxcompiler` is loaded once, with one `IDxcCompiler3` per compiling thread ([DxcInProcess.h](../../Source/Material/DxcInProcess.h)).
  `ShaderServiceDesc::m_UseInProcessCompiler = false` uses the dxc child process instead.
  So does a build without the DXC API header, such as Linux, Android and builds with no Vulkan SDK.
  Measurements are in [Benchmarks/Material.md](../Benchmarks/Material.md).
- `material::FindDxc()` looks in `$PRISMLAB_DXC`, `$VULKAN_SDK/Bin`, `PATH`. No install folder is searched (the Vulkan SDK installer sets `VULKAN_SDK`; [BUILDING.md](../BUILDING.md) lists every variable).
- `material::FindDxilFolder()` finds the Windows SDK folder with `dxil.dll` (`$PRISMLAB_DXIL_DIR`, `$WindowsSdkDir`, the registry, Program Files).
  The application passes it in `ShaderServiceDesc::m_DxilFolder`; the in-process compiler loads that `dxil.dll` by path and the dxc child process gets it in front of `PATH` in its own environment block.
  The `PATH` of the editor process is never changed.
- SPIR-V targets Vulkan 1.1, the Android baseline.
- When no DXC is found, a SPIR-V request is compiled in process by glslang 15.4.0 ([GlslangCompiler.h](../../Source/Material/GlslangCompiler.h), built when `PRISMLAB_ENABLE_GLSLANG` is ON, the default); a DXIL request then fails, because glslang makes no DXIL.
  The glslang version is part of the cache key.
- DXIL is signed only when a `dxil.dll` is found (see above).
  The Vulkan SDK's DXC has no `dxil.dll`.
  Signing needs Microsoft's `dxil.dll`.
- `material::WaitIdle(*service)` blocks until nothing is queued or running. Tests and tools use it.
- `material::Stats` counts compiles, cache hits, cancellations and failures.

## MaterialX (.mtlx) import and export

[MaterialX.h](../../Source/Material/MaterialX.h) reads and writes MaterialX 1.39 documents.
The file format itself is handled by the official MaterialX library (MaterialXCore and MaterialXFormat 1.39.5, vendored in `ThirdParty/materialx`); the node mapping is ours.

- [MaterialXDocument.h](../../Source/Material/MaterialXDocument.h) is the only place that calls the library.
  The library parses the XML (with the pugixml it carries), upgrades older MaterialX versions to 1.39, validates the document and writes the text.
  It reports errors by throwing; `MaterialXDocument.cpp` catches every exception and turns it into an ERROR line, so the rest of the material code stays exception-free.
  What comes out is a plain table: one `mtlx::Element` row per XML element (category, name, attributes, child indices), parents before children, readable in the debugger as it is.
- [MaterialXExport.cpp](../../Source/Material/MaterialXExport.cpp) and [MaterialXImport.cpp](../../Source/Material/MaterialXImport.cpp) map nodes between that table and `MaterialDescription`. They never see a library type.

```
 .mtlx text --ReadDocument--> MaterialX library --copy--> mtlx::Document table --ImportMaterialX--> MaterialDescription
 .mtlx text <--WriteDocument-- MaterialX library <--copy-- mtlx::Document table <--ExportMaterialX-- MaterialDescription
```

Both directions go through `MaterialDescription` (nodes by catalogue row, links, typed values, positions). The editor document, a bare `graph::Graph` (`DescribeGraph` / `BuildGraph`) and files therefore share one path.

```cpp
material::MaterialDescription description; material::Report report;
if (material::ImportMaterialX(text, catalogue, { .m_MaterialName = "" }, description, report))   // report: INFO / WARNING / ERROR lines
{
    material::BuildGraph(description, catalogue, graph, defaults);                                // then Lower as usual
}
std::string out; material::ExportMaterialX(material::DescribeGraph(graph, catalogue, defaults), catalogue, out, report);
```

`BuildGraph` never indexes outside the description.
A link that names a missing node or socket makes it return an error.
Its optional last parameter receives the index of that link (`NO_FAILED_LINK` when the failure was not a link).
Numbers in `.mtlx` files are read without the C locale, and `nan`, `inf` and hex floats are refused with a warning.
A `boolean` input reads `true` as 1 and `false` as 0.

On export, a node kind without a mapping gives a warning, and the written document is validated by the library (a validation message is a warning).
On import, an unsupported node, input or value gives a warning that names it. The input it fed stays at its default.
These are warnings too:

- an input of an imported node that no import step reads (an image's `default` or `layer`, a third input on a two-input node, a `surfacematerial`'s `displacementshader`); an input with neither a value nor a connection says nothing and is not listed;
- an `output` name the source node does not have;
- a `prismlab-slot-<n>` file past the last slot (slot 3 is used);
- a second element with the name of an earlier one in the same parent (the library keeps the first);
- an `xi:include` (never followed: files are not opened on behalf of a document).

The library's own validation messages for an imported file are INFO lines: the warnings above already name what the import leaves out.
`material::AreEquivalent(a, b, catalogue, tolerance, &difference)` compares two descriptions.
It compares kinds, links and effective values, and ignores positions.
The round-trip tests use it.

### Node mapping

The mapping is data in the node records, read through the reflected catalogue. It is not a table in C++.
Each `@node` in [Nodes/material_nodes.meta](../../Source/Material/Nodes/material_nodes.meta) carries these entries:

- `mtlx`: the MaterialX category.
- `mtlx_type`.
- `mtlx_form`: the code path. One of constant, texcoord, geometry, direct, clamp, separate, image, checker, fresnel, surface, output.
- `mtlx_inputs` / `mtlx_outputs`: `[our socket: MaterialX name]`.

`BuildNodeCatalog` validates them (`NodeCatalog::m_MaterialX*`).
A node of an existing form, such as a new `direct` math node, is exported and imported by declaring those entries.
A new form needs a case in the writer and the reader.
`ImportMaterialXBatch` / `ExportMaterialXBatch` run many files as chunks of a `jobs::JobSystem` the caller passes in (null = serial).

| PrismLab kind | MaterialX | Notes |
|---|---|---|
| `Value`, `RGB` | `constant` (float, color3) | |
| `TextureCoordinate` | `texcoord` (vector2, index 0) | other indices read set 0 with a warning |
| `GeometryNormal` | `normal` (vector3, space world) | model and object space read as world with a warning, and so does a `normal` without `space` (MaterialX's default is object) |
| `ViewDirection` | `viewdirection` (vector3, space world) times -1 | MaterialX points from the eye to the surface, PrismLab to the camera: written as a `viewdirection` named `<node>__raw` and a `multiply` (vector3 by float -1) with the node's name; a `viewdirection` read without that multiply gets a `MultiplyColor` by -1 |
| `Add`, `Subtract`, `Multiply`, `Divide`, `Power` | `add`, `subtract`, `multiply`, `divide`, `power` (float) | `in1`, `in2` |
| `Mix`, `MixColor` | `mix` (float, color3) | `a` = `bg`, `b` = `fg`, `factor` = `mix` |
| `Absolute`, `Minimum`, `Maximum` | `absval`, `min`, `max` (float) | |
| `SquareRoot` | `sqrt` (float) | a negative input gives 0 here; MaterialX does not define it |
| `Sine`, `Cosine`, `Floor`, `Fraction` | `sin`, `cos`, `floor`, `fract` (float) | |
| `SmoothStep` | `smoothstep` (float) | `value` = `in` |
| `Remap` | `remap` (float) | `value` = `in`, `from_low` = `inlow`, `from_high` = `inhigh`, `to_low` = `outlow`, `to_high` = `outhigh` |
| `MultiplyColor` | `multiply` (color3) | a float second operand is read too |
| `Clamp` | `clamp` (float) with `low` 0, `high` 1 | other ranges warn and import as [0, 1] |
| `DotProduct`, `Normalize`, `CombineXyz` | `dotproduct`, `normalize`, `combine3` | |
| `Length` | `magnitude` (float) of a vector3 | |
| `SeparateXyz` | `separate3` (multioutput `outx`, `outy`, `outz`) | |
| `ImageTexture` | `image` (color3) | file `prismlab-slot-<n>.png` = texture slot n; `texcoord` = `multiply` (vector2 by float) of uv and scale, a helper named `<node>__uvscale`, folded back on import; other file names get the slots no `prismlab-slot-<n>` file names, in order of appearance (INFO line; one that finds none shares slot 3 with a warning; an image without a file name reads slot 0 with a warning); non-periodic address modes and `closest` filtering warn |
| `CheckerTexture` | `checkerboard` (color3) | `color1` 0.8, `color2` 0.2 (`color2` is the tile at the origin), `uvtiling` = (scale, scale); other or absent colours (MaterialX: white and black) and offsets warn and are ignored; without a `texcoord` a `TextureCoordinate` node is added |
| `Fresnel` | `prism_fresnel`: a `nodedef` plus a `nodegraph` of standard nodes written into the file | Schlick term: `f0 + (1 - f0) * (1 - clamp(dot(n, v), 0, 1))^5`, `f0 = ((ior - 1) / (ior + 1))^2` |
| `OpenPbrSurface` | `open_pbr_surface` | `base_color`, `base_metalness`, `specular_roughness`, `specular_ior`, `emission_color` (with `emission_luminance` 1: the nodedef default is 0), `geometry_opacity`, `geometry_normal` (omitted when unlinked) |
| `MaterialOutput` | `surfacematerial` | its `surfaceshader` input |

- Links whose types differ are written with a `convert` node named `<node>__convert_<input>`.
  Examples are a float into a colour or a colour into a vec3.
  On import every `convert` is transparent.
  A colour or vector feeding a float input gets a `SeparateXyz` and a warning. PrismLab's graph does not allow this link.
- Attribute defaults of unlinked `uv`, `normal` and `view` become helper nodes named `<node>__attr_<name>` where MaterialX needs a connection.
  The importer treats those as unlinked.
  The helper of `view` is the `multiply` by -1 over a `viewdirection` named `<node>__attr_view_raw`.
- Node names are `<Type>_<index>`.
  The order of the nodes in the file is the order in the graph, so a PrismLab file imports back to the same indices.
  `xpos` / `ypos` carry the canvas position divided by 200.
- Import maps two shaders onto `OpenPbrSurface`:
  - `standard_surface`: `base` x `base_color`, `metalness`, `specular_roughness`, `specular_IOR`, `emission` x `emission_color`, `normal`, and `opacity` as colour.
  - `gltf_pbr`: `base_color`, `metallic`, `roughness`, `ior`, `emissive` x `emissive_strength`, `normal`, and the opacity its `alpha_mode` makes of `alpha`.
    OPAQUE (the default) gives 1, MASK compares a constant `alpha` with `alpha_cutoff`, BLEND takes `alpha`.
    A linked `alpha` under MASK, or a linked `alpha_mode`, warns and takes `alpha`.
  - A weight of 1 or 0, or a constant weight on a constant colour, is folded. Otherwise it becomes a `MultiplyColor` node.
  - Absent inputs take the default of that shader's nodedef, not PrismLab's.
  Inputs of any of the three shaders that PrismLab has no socket for (coat, fuzz, transmission, ...) warn unless they are a `*_weight` of 0.
- A file with several materials imports the first one, or the one named in `ImportOptions::m_MaterialName`.
  A name the file does not have is an error, also when there is only one material.
  It imports the nodes that material uses and says which were left.
  A file without a `surfacematerial` offers its surface shaders the same way, and the chosen one gets a `MaterialOutput`.
  The import fails with an ERROR when no mapped surface shader feeds the material's `surfaceshader` input.
  Nodes inside plain `nodegraph` elements are read, through `nodegraph` + `output` connections.
  Nodegraphs that implement a `nodedef`, `interfacename` inputs and `xi:include` are not followed. A warning appears where something refers to them.
- The writer and reader agree on every fixture, and the interpreter results match after a round trip.
  The output has not been loaded into another MaterialX tool.
  The colour order of `checkerboard` and the direction of `viewdirection` follow MaterialX's own node definitions (`stdlib_ng.mtlx`, `nprlib`).
  One point is assumed and not checked against them: `convert` from float to vector2.

Command line ([../Cli/main.cpp](../../Source/Cli/main.cpp)):

- `prismlab_cli --import-mtlx in.mtlx [--material name] [--export-mtlx out.mtlx] [--hlsl out.hlsl]`
- `prismlab_cli --export-mtlx out.mtlx [--sample copper]`

Editor: File > Import MaterialX... / Export MaterialX... ([../Editor/MaterialXFile.h](../../Source/Editor/MaterialXFile.h)).
`MaterialDocument::Describe` and `MakeMaterialDocument` bridge the editor document and the description.

## Work on the job system ([CompileSystem.h](../../Source/Material/CompileSystem.h), [ShaderService.h](../../Source/Material/ShaderService.h))

`material::CompileMaterials(context, catalogue, requests, results)` lowers, optimises and emits HLSL for several graphs, one job per material, on the job system in `MaterialContext`.
`material::InterpretImage(context, ir, parameters, width, height, valueIds, colors)` evaluates a material over an image, one job per row.
The editor's node thumbnails use it.
Both give the same result for any worker count.
`ShaderServiceCreate(desc, &jobSystem)` runs each DXC compile as a blocking job (`SubmitBlocking`).
The job system's `m_BlockingThreadCount` is the number of compiles that overlap.
The service starts no thread of its own.


## Tests and benchmark

- `prismlab_material_tests` ([Tests/MaterialTests.cpp](../../Source/Material/Tests/MaterialTests.cpp), [Tests/MaterialXTests.cpp](../../Source/Material/Tests/MaterialXTests.cpp)) covers:
  - MaterialX round trips of the graph fixtures.
  - The exporter against [Tests/Golden/copper.mtlx](../../Source/Material/Tests/Golden/copper.mtlx).
  - The importer against the hand-written files in [Tests/Mtlx](../../Source/Material/Tests/Mtlx), and against malformed and truncated input.
  - The library boundary: escaping, malformed text, a foreign root, a tree deeper than the library allows, `xi:include` and duplicate names, a 1.38 file upgraded.
  - Every dropped input, output name, texture slot and duplicate name is reported, and what is kept round-trips without warnings.
  - The catalogue built from the records, and bad records.
  - The interpreter against hand-computed values: a graph of most node kinds in baked and parameter mode, before and after optimisation, and a second graph for the other math nodes.
  - The math nodes on zero and negative inputs, their HLSL spelling and their MaterialX round trip.
  - Folding, CSE and DCE counts.
  - Parameter edit without recompile, and source mapping.
  - Malformed graphs: no output, two outputs, unlinked surface input, unknown kind, wrong sockets, type mismatch and cycle.
  - Textures: the sampler by hand, slot 2 bound alone, empty slots white, the slot clamped and never a parameter, and a linked or non-finite slot rejected.
  - Golden IR and HLSL in [Tests/Golden](../../Source/Material/Tests/Golden). `MATERIAL_UPDATE_GOLDEN=1` rewrites them. Review the diff.
  - DXC compiles of DXIL and SPIR-V, memory and disk cache, last known good after a broken compile, and a cache key that names the compile path and the DXIL signer.
  - A burst of six superseding edits, and a textured material with its own declarations.
  - The DXC tests are skipped with a message when DXC is not found, for example in WSL.
- `prismlab_material_bench` ([Bench/MaterialBench.cpp](../../Source/Material/Bench/MaterialBench.cpp)), Release, MSVC 19.40, 2026-11-01:

| Nodes | Lower | Optimize | HLSL | Total | Instructions | HLSL size |
|---|---|---|---|---|---|---|
| 20 | 0.007 ms | 0.004 ms | 0.007 ms | 0.019 ms | 44 | 4.4 KB |
| 200 | 0.043 ms | 0.029 ms | 0.079 ms | 0.151 ms | 449 | 19.8 KB |
| 2000 | 0.396 ms | 0.365 ms | 0.796 ms | 1.557 ms | 4499 | 184 KB |

DXC (Vulkan SDK 1.4.321.1) for the 200-node material: 57.9 ms to DXIL, 57.6 ms to SPIR-V, best of 3.
These 2026-11-01 times include the child process start.
The benchmark's output line names the path it timed.
The in-process path and its split of start-up from compile time are in [Benchmarks/Material.md](../Benchmarks/Material.md).
The compiler front end is negligible next to DXC.
The cache and the parameter slots are what keep editing interactive.
