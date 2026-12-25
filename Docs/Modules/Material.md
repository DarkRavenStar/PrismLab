# Source/Material: the material compiler

This page explains `Source/Material`, which turns a material node graph into an optimised IR and then into HLSL, with a CPU interpreter as the reference.
Read it to add a node kind, compile a material, or change shader compilation and MaterialX import and export.

Target `prismlab::material` has the namespace `material::`.
It is built for every preset.
The tests and the benchmark need metagen, so they build only on the host.
The tests run on the host compilers.
Where DXC exists, they compile DXIL and SPIR-V and check the SPIR-V header; the glslang tests ([Tests/GlslangTests.cpp](../../Source/Material/Tests/GlslangTests.cpp)) compile SPIR-V without DXC.
The renderer tests cover GPU execution and golden images.
They use the API below.

```text
engine::graph Graph + SocketDefaults --Lower--> IR (SSA, SOA) --Optimize (fold, CSE, DCE)--> +--> Interpret (CPU reference)
                                                                                             +--> EmitHLSL --ShaderService (DXC)--> DXIL | SPIR-V
```

## How a material is compiled

A material is a `graph::Graph` of catalogue nodes.
Compiling it is four passes over flat arrays, and each one is a free function ([Compiler.h](../../Source/Material/Compiler.h), [HLSLBackend.h](../../Source/Material/HLSLBackend.h)).

```mermaid
flowchart LR
    G["graph::Graph<br/>nodes, sockets, links"] -->|"TopologicalOrder<br/>(cached Kahn order)"| L["Lower<br/>one pass over the nodes"]
    D["SocketDefaults<br/>values typed into unlinked inputs"] --> L
    L -->|"IR: SSA in SOA tables"| O["Optimize<br/>fold + CSE in one forward pass,<br/>then DCE and compaction"]
    O --> V["CheckFiniteConstants"]
    V --> H["EmitHLSL<br/>one line per instruction"]
    O --> I["Interpret<br/>CPU reference"]
    H -->|"text"| S["ShaderService<br/>DXC or glslang, cache"]
    S --> B["DXIL or SPIR-V blob"]
```

### The IR

The IR ([IR.h](../../Source/Material/IR.h#L132-L153)) is SSA stored as columns: `m_Op`, `m_Type`, `m_ArgumentBegin`, `m_ArgumentCount`, `m_Immediate`, `m_Source`, plus the operand list `m_Arguments` and the pools `m_Constants` and `m_Parameters`.
Instruction `i` defines value `i`, and its operands are always smaller indices, so a pass that walks `0..n` sees every operand first.
`m_Source` keeps the node and socket each instruction came from, which is what the error badges and `NON_FINITE_CONSTANT` use.
An instruction is one of 30 ops (PASS_THROUGH is a catalogue marker and never an instruction, [IR.h](../../Source/Material/IR.h#L40-L74)); the value types are `F1` to `F4` (colour and vec3 share `F3`), `SURFACE` (the seven OpenPBR fields) and `NONE` for the output.

### Lower: graph to IR

`Lower` ([Compiler.cpp](../../Source/Material/Compiler.cpp#L1044-L1119)) works like this:

1. Take the cached topological order of the graph.
   A cycle is the `CYCLE` diagnostic and nothing else happens.
   Nodes are lowered in that order, so every node's inputs already have values.
2. Build a link index once: for every input socket, the output socket that feeds it ([BuildLinkIndex](../../Source/Material/Compiler.cpp#L178-L203)).
3. For each node ([LowerNode](../../Source/Material/Compiler.cpp#L805-L863)):
   - find its sockets and check that they match the catalogue row (`SOCKET_MISMATCH`);
   - lower each input.
     A linked input takes the value of the output it is linked from, with a `SPLAT` instruction when a float feeds a vector input ([LowerLinkedInput](../../Source/Material/Compiler.cpp#L409-L463)).
     An unlinked input follows its catalogue default: `LINK_REQUIRED` is the `REQUIRED_INPUT_UNLINKED` error, `ATTRIBUTE` becomes an `ATTRIBUTE` instruction (uv, normal, position, view), and a value becomes a `PARAMETER` slot in editor mode or a `CONSTANT` when `m_BakeDefaults` is true ([LowerUnlinkedInput](../../Source/Material/Compiler.cpp#L466-L548));
   - emit the instruction of each output socket from the catalogue's `op`. `ImageTexture` becomes `SPLAT`, `MULTIPLY` (uv times scale) and `TEXTURE`.
     A node that is bypassed (`LowerOptions::m_IsBypassed`) passes its first linked type-compatible input through instead (else the first unlinked input of that type) ([FindBypassValue](../../Source/Material/Compiler.cpp#L621-L665)).
   - the one `MaterialOutput` node becomes the `OUTPUT` instruction.
4. No output node, or a second one, is `NO_OUTPUT` or `MULTIPLE_OUTPUTS`.
   If nothing failed, `ValidateIR` checks argument counts and types and every immediate.

`Lower` lowers every node of the graph, also a node nothing reads.
That is on purpose: the editor builds a thumbnail for every node from the unoptimised IR ([MaterialDocument.cpp](../../Source/Editor/MaterialDocument.cpp#L1061-L1066)); the dead ones are removed by `Optimize`.
All temporaries come from the `scratch` allocator, a per-thread arena in the editor.
Cost: O(nodes + links) plus the cached order (O(nodes log nodes + links) only after a structural edit, see [Graph.md](Graph.md#topological-order-kahn)).

### Optimize: fold, merge, remove

`Optimize` ([Compiler.cpp](../../Source/Material/Compiler.cpp#L1848-L1945)) first walks the instructions forward once, and for each instruction `i`:

1. Rewrites its operands through `remap`, so an operand that was merged earlier points at its representative.
2. Constant folding ([FoldIfConstant](../../Source/Material/Compiler.cpp#L1613-L1645)):
   when every operand is a `CONSTANT`, the instruction is evaluated now with `EvaluateOp` (the same function the interpreter uses) and becomes a `CONSTANT`.
   `PARAMETER`, `ATTRIBUTE`, `TEXTURE`, `SURFACE` and `OUTPUT` are never folded.
   In editor mode the unlinked inputs are parameters, so very little folds; in a baked build (`m_BakeDefaults = true`) all defaults are constants and whole subgraphs fold away.
3. Common-subexpression elimination ([BuildCSEKey](../../Source/Material/Compiler.cpp#L1654-L1683)):
   the key is the op, the type, the immediate (for a constant its four floats) and the operand ids, as raw bytes, looked up in an open-addressing hash table on the scratch allocator.
   An instruction with a key seen before is recorded as a duplicate of the first.
   `PARAMETER` is never merged, because two slots with equal values are two separate edit points.

Then a backward walk marks the instructions reachable from the `OUTPUT` (dead code elimination), and a forward walk copies the live ones into a new IR with new ids, a compacted constant pool and compacted parameter slots (`m_ParametersRemoved` counts the dropped ones, [CompactLiveInstructions](../../Source/Material/Compiler.cpp#L1789-L1835)).
`OptimizeStats` returns the folded, merged and removed counts.
Cost: O(instructions), one hash insert per instruction.
If the scratch allocator runs out, the IR is left unoptimised and still valid.

### EmitHLSL: IR to text

`EmitHLSL` ([HLSLBackend.cpp](../../Source/Material/HLSLBackend.cpp#L467-L520)) writes a fixed prelude (the structs, and helpers such as `prism_div` and `prism_pow` that spell the safe-division and clamped-power rules), the constant buffer declaration, and then one statement per instruction in instruction order: `float3 v12 = v10 * v11;`.
A `PARAMETER` is `g_MaterialParams[row]` with a swizzle for a slot that is narrower than a row; a `CONSTANT` is a literal printed with 9 significant digits.
There is no register allocation or scheduling here: the text stays in SSA form and DXC does the rest.
Cost: O(instructions), 186 KB of text for a 2000-node material (table below).

### Why this shape

- **An IR, not text per node.**
  One function, `EvaluateOp`, defines what every op means, and three consumers share it: the interpreter, constant folding and (by matching it line by line) the HLSL backend.
  The passes are loops over arrays, and the IR can be read in the debugger as rows.
  A node-to-text generator would need fold, merge and dead-code removal on strings.
- **Parameters in a constant buffer.**
  Typing a number into an unlinked input changes `g_MaterialParams`, not the HLSL text, so there is no recompile: the shader compile is 22.9 ms in process and 46.5 ms as a child process for a 200-node material, DXIL, one worker ([Benchmarks/Material.md](../Benchmarks/Material.md#results-all-times-in-ms)).
  Only a structural edit (a link, a node, a texture slot) changes the text, up to 256 parameter rows: past them values are written into the text, and editing one of those recompiles.
- **The front end is cheap.**
  The table at the end of this page gives 0.748 ms for Lower, Optimize and EmitHLSL on 2000 nodes and 0.076 ms on 200, against 57.9 ms for DXC on the 200-node material as a child process.
  The three passes are linear in the node count (0.012, 0.076 and 0.748 ms at 20, 200 and 2000 nodes), so the time goes to DXC and the caches, not the passes.

### What happens when the user edits a node

```mermaid
sequenceDiagram
    participant U as editor user
    participant D as MaterialDocument.Update
    participant R as render MaterialCompile (per frame)
    participant S as ShaderService
    participant W as blocking job (DXC)
    U->>D: edit a node or a value
    D->>D: Lower (editor mode), thumbnails, Optimize, EmitHLSL
    alt only parameter values changed
        D->>R: same HLSL text, new parameter values
        R->>R: WriteParameter into the constant buffer, no compile
    else the HLSL text changed
        D->>R: new text
        R->>S: SubmitShader (returns at once)
        S->>W: compile (or answer from the cache)
        loop every frame
            R->>S: QueryShaderStatus (state, hash, revision)
        end
        W-->>S: blob, or the error text
        R->>S: QueryShader once the revision is new, then build the pipeline
    end
```

- [MaterialDocument::Update](../../Source/Editor/MaterialDocument.cpp#L991-L1088) lowers in editor mode with the bypass flags, files the diagnostics on the nodes, builds the thumbnails, optimises, emits, and compares the new text with the last one.
  Only a changed text bumps the material version that the renderer reacts to.
- The renderer side is [Render/MaterialCompile.cpp](../../Source/Render/MaterialCompile.cpp#L116-L204).
  `PollMaterialCompile` runs every frame and reads only states, hashes and revisions.
  If every part is `READY` and its hash is the one already built, only the parameter block is swapped.
  If the hash is the one that failed before, the old error is kept.
  Only a new hash makes it copy the blobs and build the pipeline.
  While the compile runs, or after it failed, the pipeline already in use keeps drawing (last known good).

## Node catalogue (data)

[Nodes/MaterialNodes.meta](../../Source/Material/Nodes/MaterialNodes.meta):
34 node kinds as `@node` records (sockets, types, defaults, IR op, HLSL and CPU function names), compiled in by `metagen_target(prismlab_material TABLES ...)`.
Three functions use it:

- `material::RegisterNodeRecords(registry)` adds the records.
- `material::BuildNodeCatalog(registry, catalogue, &errors)` turns them into SOA rows.
  Each bad record gives one error line.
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

A new node that lowers to existing ops is one record.
A new op touches [IR.h](../../Source/Material/IR.h), [IR.cpp](../../Source/Material/IR.cpp) (its name), the shape check in [NodeCatalog.cpp](../../Source/Material/NodeCatalog.cpp), `ValidateIR` and `EvaluateOp` ([Compiler.cpp](../../Source/Material/Compiler.cpp)) (`Lower` too when it needs more than its arguments), and [HLSLBackend.cpp](../../Source/Material/HLSLBackend.cpp).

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
  Every unlinked input with a value default becomes a parameter slot in the constant buffer `float4 g_MaterialParams[rows]`.
  `ir.m_Parameters` holds the initial values (one `Vec4` per slot), and `ir.m_ParameterSource[slot]` holds the node and input the slot edits.
  `material::PlaceParameters(ir)` gives each slot its row and first component: a slot takes the components of its type and never crosses a 16-byte row.
  `PackParameterBlock` builds the buffer from the values, and `WriteParameter` writes one slot into it.
  No recompile is needed.
  `PlaceParameters` and `PackParameterBlock` can fill a `core::Array` you pass in, so the memory comes from your allocator; the forms that return a `std::vector` use the heap.
- `m_BakeDefaults = true` (final build): defaults are constants and fold away.
- Diagnostics:
  `UNKNOWN_TYPE`, `SOCKET_MISMATCH`, `NO_OUTPUT`, `MULTIPLE_OUTPUTS`, `REQUIRED_INPUT_UNLINKED`, `TYPE_MISMATCH`, `CYCLE`, `INVALID_IR`, `NOT_CONSTANT` (a link into ImageTexture's `slot`), `OUT_OF_MEMORY`, `NON_FINITE_CONSTANT`, `TOO_MANY_INSTRUCTIONS` (more than `MAX_SHADER_INSTRUCTIONS` IR instructions: the stack a compile takes grows with them), and the one warning `TEXTURE_SLOT_CLAMPED` (an ImageTexture `slot` outside 0..3 is clamped; `Diagnostic::m_Severity` tells a warning from an error, and `CountErrorDiagnostics` counts the errors: `Lower` and `CheckFiniteConstants` fail only on those).
- `material::CheckFiniteConstants(ir, diags)` runs after `Optimize` and before `EmitHLSL`.
  A folded value such as `1e30 ^ 10` is infinite, and HLSL text has no spelling for it.
  The check adds one `NON_FINITE_CONSTANT` diagnostic on the node the value came from. `CompileMaterials` and the CLI run it.
- `ValidateIR` checks the argument count of every operation and the immediate of attributes, components, builtins and slots.
- `material::DumpIR(ir)` prints one line per instruction with its source node (golden tests).

## CPU reference

`material::Interpret(ir, inputs, params, values, &surface)` evaluates every instruction (`values[i]` = value of instruction `i`) and fills a `MaterialSurface`. `params` empty = `ir.m_Parameters`.
Textures: `inputs.m_Textures` points at `material::TEXTURE_SLOT_COUNT` `material::RGBA8Image` entries.
They are RGBA8, rows top to bottom.
`nullptr`, or an entry without pixels, reads white like the renderer's empty slots.
`material::SampleTexture(texture, u, v)` is the sampler.
It is bilinear with repeat, and texel centres are at `(i + 0.5) / size`.
`EvaluateOp` is the only definition of each op.
`HLSLBackend.cpp` writes the same arithmetic:

- Division by zero gives 0.
- `pow` clamps the base to >= 0, and an exponent of 0 gives 1.
- Normalising a zero vector gives zero.
- The square root of a negative number is 0.
- `SmoothStep` is 1 from `high` up, otherwise 0 up to `low`, so equal edges make a step.
- `Remap` is not clamped, and an empty source range gives `to_low`.

GPU results can therefore be compared with the interpreter.
The renderer tests do this with golden images.

## Shader API (for the renderer)

The HLSL text is self-contained.
Contract:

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

- `register(b0, space3)` follows SDL GPU's fragment-shader convention for uniform buffers.
  It is DXIL space3, and DXC maps it to SPIR-V set 3, binding 0.
  The GPU material test ([MaterialGPUTest.cpp](../../Source/Render/Tests/MaterialGPUTest.cpp)) exercises these bindings; they were checked against the SDL version pinned in `Deps.tsv`.
  The expected call is `SDL_PushGPUFragmentUniformData(cmd, 0, params, size)`.
- The renderer can include the text without the swatch entry (`EmitHLSL(ir, { .m_HasSwatchEntry = false })`) and write its own pixel shader around `EvaluateMaterial`.
- `geometry_opacity` is the presence of the surface: both previews blend a material whose opacity can be below 1.
  `material::IsSurfaceOpaque` answers that from the IR.
  An opaque material keeps the pipeline without blending; a blended one casts no shadow and still writes depth.
  What remains: inside one see-through mesh some of the back layers are not shown.
- Textures:
  each material has four Texture2D + sampler pairs in fragment set 2.
  The renderer's layout is in [../Render/MaterialProgram.h](../../Source/Render/MaterialProgram.h).
  `ImageTexture` lowers to `uv * scale` and `Op::TEXTURE`, with `m_Immediate` = slot and one f2 argument.
  It is emitted as `prism_texture(slot, uv).xyz`.
  Its `slot` input (0..3, clamped with a `TEXTURE_SLOT_CLAMPED` warning) is read at compile time: never a parameter, a link is `NOT_CONSTANT`, infinity or NaN is `NON_FINITE_CONSTANT`, changing it changes the text and recompiles.
  The slots are `Texture2D g_Texture0..3 : register(t0..t3, space2)` with `SamplerState g_Sampler0..3 : register(s0..s3, space2)` (combined image samplers in SPIR-V).
  `EmitHLSL` leaves them out by default, because the renderer puts its own declarations ahead of the text.
  `HLSLOptions::m_DeclareTextures = true` adds the same block, guarded by `PRISMLAB_TEXTURE_SLOTS_DECLARED`.
  Use it for a self-contained text, as in tests and tools.
  `CheckerTexture` is a procedural checker.

### ShaderService: async compile, cancellation, last known good, cache

```cpp
material::ShaderService* service = material::ShaderServiceCreate({ .m_CacheDirectory = userCacheDir + "/shaders" }, &jobSystem);  // DXC: FindDXC()
const material::ShaderKey key = { .m_Material = materialId };
material::SubmitShader(*service, { .m_Key = key, .m_Hlsl = hlsl, .m_Target = material::ShaderTarget::SPIRV,
                                   .m_EntryPoint = "PrismSwatchPS", .m_Profile = "ps_6_0" });
material::ShaderResult r;                       // every frame, no blocking
material::QueryShader(*service, key, material::ShaderTarget::SPIRV, &r);
// r.m_State: COMPILING / READY / FAILED; r.m_Blob: the last good DXIL or SPIR-V (kept while a newer one compiles or failed)
// r.m_Error: DXC's message for FAILED; r.m_Hash: content hash of the blob's request; r.m_IsFromCache
material::ShaderServiceDestroy(service);
```

- A per-frame poll calls `material::QueryShaderStatus` (state, hash and a revision that changes with every new result).
  It calls `material::QueryShader`, which copies the blob and the error text, only when the status shows something new.
- A key (`material::ShaderKey`) is a record: the requester, its material number and the part.
  Two users of one service therefore never share a result slot, whatever numbers they use.
- A new `SubmitShader` for the same key and target supersedes the older one.
  Queued requests are dropped.
  A running DXC child process is terminated (polled every 2 ms); a running in-process compile finishes and its result is discarded.
- Cache key:
  DXC binary and the compiler library beside it (size and content hash), in process or child process, target, for DXIL the signing `dxil.dll` (size and content hash), profile, entry, HLSL text.
  Without a cache folder, every platform except Windows makes a new private folder (`mkdtemp`, mode 0700) under `$XDG_CACHE_HOME/prismlab`, else `~/.cache/prismlab`, else the temp folder, for DXC's temporary files and removes it at destroy; Windows uses `%TEMP%\prismlab_shaders` and keeps it.
  The hash is a chain of XXH3 over those inputs ([ShaderHash](../../Source/Material/ShaderService.cpp#L1311-L1336)).
  The cache is in memory plus `<m_CacheDirectory>/<hash>.dxil|.spv`.
  The memory cache holds the plain blobs (immutable, reference counted), at most 512 of them: a new key arriving when it is full empties it ([BoundMemoryCache](../../Source/Material/ShaderService.cpp#L674-L689)).
  The disk file is a compressed frame of [Source/Compression](Compress.md).
  A hit completes inside `SubmitShader`.
- DXC compiles in this process by default.
  `dxcompiler` is loaded once, with one `IDxcCompiler3` per compiling thread ([DXCInProcess.h](../../Source/Material/DXCInProcess.h)).
  `ShaderServiceDesc::m_UseInProcessCompiler = false` uses the dxc child process instead.
  So does a build without the DXC API header, such as Linux, Android and builds with no Vulkan SDK.
  Measurements are in [Benchmarks/Material.md](../Benchmarks/Material.md).
- `material::FindDXC()` looks in `$PRISMLAB_DXC`, `$VULKAN_SDK/Bin`, `PATH`.
  No install folder is searched (the Vulkan SDK installer sets `VULKAN_SDK`; [BUILDING.md](../BUILDING.md) lists every variable).
- Without a dxc, `ShaderServiceDesc::m_PackagedCompilerFolder` names the folder whose `dxcompiler.dll` compiles DXIL in process; the editor passes its own folder, where a release archive keeps the library.
- `material::FindDxilFolder()` finds the Windows SDK folder with `dxil.dll` (`$PRISMLAB_DXIL_DIR`, `$WindowsSdkDir`, the registry, Program Files).
  The application passes it in `ShaderServiceDesc::m_DxilFolder`; the in-process compiler loads that `dxil.dll` by path and the dxc child process gets it in front of `PATH` in its own environment block.
  The `PATH` of the editor process is never changed.
- SPIR-V targets Vulkan 1.1, the Android baseline.
- When no DXC is found, or the DXC found was built without SPIR-V (the Windows SDK's), a SPIR-V request is compiled in process by glslang 15.4.0 ([GlslangCompiler.h](../../Source/Material/GlslangCompiler.h), built when `PRISMLAB_ENABLE_GLSLANG` is ON, the default); without a DXC a DXIL request fails, because glslang makes no DXIL.
  Whether a DXC can write SPIR-V shows at its first SPIR-V compile, whose answer the service keeps.
  The glslang version is part of every SPIR-V cache key.
- DXIL is signed only when a `dxil.dll` is found (see above).
  The Vulkan SDK's DXC has no `dxil.dll`.
  Signing needs Microsoft's `dxil.dll`.
- `material::WaitIdle(*service)` blocks until nothing is queued or running.
  Tests and tools use it.
- `material::Stats(*service)` returns a `ShaderServiceStats` that counts compiles, cache hits, cancellations and failures.

### How a request moves through ShaderService

`SubmitShader` ([ShaderService.cpp](../../Source/Material/ShaderService.cpp#L1474-L1513)) and the compile job do this:

1. Compute the hash of the request (above).
2. Take a ticket under the lock:
   a counter, so the order of the tickets is the order of the calls.
3. Look for a blob outside the result table ([LoadReusableBlob](../../Source/Material/ShaderService.cpp#L1348-L1400)).
   A packaged blob (`SetPackagedShaderReader`, the read-only cache shipped with a build) wins.
   Otherwise, if the memory cache lacks the hash, the disk file is read and decompressed; a file that is not a valid frame is a miss.
   This runs on the calling thread and outside the lock.
4. Under the lock ([BeginCompileJob](../../Source/Material/ShaderService.cpp#L1409-L1474)):
   - publish the blob that was found into the memory cache;
   - if the key's slot already holds a newer ticket, return (a slow older call never replaces a newer one);
   - set the cancel flag of the slot's previous request and give the slot a new ticket and a new flag;
   - bump the revision;
   - if the memory cache now holds the hash, the slot becomes `READY` (`m_IsFromCache`) and nothing else happens; otherwise it becomes `COMPILING` and a `CompileJob` is made.
5. The job is queued with `jobs::SubmitBlocking` on the blocking lane of the job system; with no job system it runs on the calling thread.
6. When the job runs it first looks at its cancel flag and is skipped when set ([RunQueuedCompile](../../Source/Material/ShaderService.cpp#L856-L870)).
   Otherwise [RunCompileJob](../../Source/Material/ShaderService.cpp#L787-L851) compiles in process, or with glslang (SPIR-V, no DXC that can write it), or by writing the HLSL to a temporary file and starting the dxc child process, which is polled every 2 ms and killed when the flag is set.
   Only the child-process path writes files; the temporary files it wrote are removed afterwards.
   The lock is not held during the compile.
7. A successful blob goes into the memory cache and, as a compressed frame, to the disk cache, even when the request was superseded, because the user may go back to that graph.
8. [PublishCompileResult](../../Source/Material/ShaderService.cpp#L724-L756) takes the lock again.
   If the job was cancelled or its ticket is no longer the slot's latest, the result is dropped and counted as cancelled.
   Otherwise the revision moves, and the slot becomes `READY` with the new blob, or `FAILED` with DXC's text while the old blob stays in place.

```mermaid
stateDiagram-v2
    [*] --> NONE
    NONE --> READY: SubmitShader, cache hit
    NONE --> COMPILING: SubmitShader, miss
    COMPILING --> READY: latest ticket compiled
    COMPILING --> FAILED: latest ticket failed (old blob kept)
    COMPILING --> COMPILING: newer SubmitShader (the older result is dropped)
    READY --> COMPILING: SubmitShader, miss
    READY --> READY: SubmitShader, cache hit
    FAILED --> COMPILING: SubmitShader, miss
    FAILED --> READY: SubmitShader, cache hit
```

Last known good is a property of the slot:
`m_Blob` is replaced only by a result of the latest ticket (a successful compile or a cache hit), so a render pass can keep using it while a newer request compiles or after one failed.
The slot table, the memory cache and the counters sit behind one mutex, held for table lookups and small copies only.
`QueryShaderStatus` copies three numbers under it; `QueryShader` also copies the blob and the error text, which is why a per-frame poll uses the first.
Cost of a compile: the compile itself (22.9 to 57.7 ms for the 200-node material, [Benchmarks/Material.md](../Benchmarks/Material.md#results-all-times-in-ms)); cost of a hit: one hash of the text (linear in its size) and one lock, or one file read and one block decode.

## MaterialX (.mtlx) import and export

[MaterialX.h](../../Source/Material/MaterialX.h) reads and writes MaterialX 1.39 documents.
The file format itself is handled by the official MaterialX library (MaterialXCore and MaterialXFormat, [version pin](../../Cmake/MaterialXVersion.cmake), vendored in `ThirdParty/materialx`); the node mapping is ours.

- [MaterialXDocument.h](../../Source/Material/MaterialXDocument.h) is the only place that calls the library.
  The library parses the XML (with the pugixml it carries), upgrades older MaterialX versions to 1.39, validates the document and writes the text.
  It reports errors by throwing; `MaterialXDocument.cpp` catches every exception and turns it into an ERROR line, so the rest of the material code stays exception-free.
  What comes out is a plain table: one `mtlx::Element` row per XML element (category, name, attributes, child indices), parents before children, readable in the debugger as it is.
- [MaterialXExport.cpp](../../Source/Material/MaterialXExport.cpp) and [MaterialXImport.cpp](../../Source/Material/MaterialXImport.cpp) map nodes between that table and `MaterialDescription`.
  They never see a library type.

```
 .mtlx text --ReadDocument--> MaterialX library --copy--> mtlx::Document table --ImportMaterialX--> MaterialDescription
 .mtlx text <--WriteDocument-- MaterialX library <--copy-- mtlx::Document table <--ExportMaterialX-- MaterialDescription
```

Both directions go through `MaterialDescription` (nodes by catalogue row, links, typed values, positions).
The editor document, a bare `graph::Graph` (`DescribeGraph` / `BuildGraph`) and files therefore share one path.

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
Numbers in `.mtlx` files are read in the C locale, and `nan`, `inf` and hex floats are refused with a warning.
A `boolean` input reads `true` as 1 and `false` as 0.

On export, a node kind without a mapping gives a warning, a graph without a surface gives one (PrismLab cannot import that file), the editor adds one when the document has frames (MaterialX has none), and the written document is validated by the library (a validation message is a warning).
On import, an unsupported node, input or value gives a warning that names it.
The input it fed stays at its default.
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

The mapping is data in the node records, read through the reflected catalogue.
It is not a table in C++.
Each `@node` in [Nodes/MaterialNodes.meta](../../Source/Material/Nodes/MaterialNodes.meta) carries these entries:

- `mtlx`: the MaterialX category.
- `mtlx_type`.
- `mtlx_form`:
  the code path.
  One of constant, texcoord, geometry, direct, clamp, separate, image, checker, fresnel, surface, output.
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
| `Add`, `Subtract`, `Multiply`, `Divide`, `Power` | `add`, `subtract`, `multiply`, `divide`, `power` (float) | `in1`, `in2`; PrismLab gives 0 for a division by 0 and raises a negative base as 0, another renderer may not |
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
| `SeparateXyz` | `separate3` (multioutput `outx`, `outy`, `outz`) | The import also reads the colour form (`outr`, `outg`, `outb`). |
| `ImageTexture` | `image` (color3) | file `prismlab-slot-<n>.png` = texture slot n; `texcoord` = `multiply` (vector2 by float) of uv and scale, a helper named `<node>__uvscale`, folded back on import; other file names, with their `fileprefix`, get the slots no `prismlab-slot-<n>` file names, in order of appearance (each with a warning that the picture is not loaded; one that finds none shares slot 3 with a warning; an image without a file name reads slot 0 with a warning); non-periodic address modes and `closest` filtering warn |
| `CheckerTexture` | `checkerboard` (color3) | `color1` 0.8, `color2` 0.2 (`color2` is the tile at the origin), `uvtiling` = (scale, scale); other or absent colours (MaterialX: white and black) and offsets warn and are ignored; without a `texcoord` a `TextureCoordinate` node is added |
| `Fresnel` | `prism_fresnel`: a `nodedef` plus a `nodegraph` of standard nodes written into the file | Schlick term: `f0 + (1 - f0) * (1 - clamp(dot(n, v), 0, 1))^5`, `f0 = ((ior - 1) / (ior + 1))^2` |
| `OpenPbrSurface` | `open_pbr_surface` | `base_color`, `base_metalness`, `specular_roughness`, `specular_ior`, `emission_color` (with `emission_luminance` 1: the nodedef default is 0), `geometry_opacity`, `geometry_normal` (omitted when unlinked) |
| `MaterialOutput` | `surfacematerial` | its `surfaceshader` input |

- Links whose types differ are written with a `convert` node named `<node>__convert_<n>`, where `n` is the index of the input.
  Examples are a float into a colour or a colour into a vec3.
  On import every `convert` is transparent.
  A colour or vector feeding a float input gets a `SeparateXyz` and a warning.
  PrismLab's graph does not allow this link.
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
  - A weight of 1 or 0, or a constant weight on a constant colour, is folded.
    Otherwise it becomes a `MultiplyColor` node.
  - Absent inputs take the default of that shader's nodedef, not PrismLab's.
  Inputs of any of the three shaders that PrismLab has no socket for (coat, fuzz, transmission, ...) warn unless they are a `*_weight` of 0, or a `specular_weight` of 1.
- An input another node leaves out reads as its MaterialX node definition's default: `multiply`'s `in1` is 0 and
  `mix`'s factor is 0, where PrismLab's new nodes start at 1 and 0.5.
- A file with several materials imports the first one, or the one named in `ImportOptions::m_MaterialName`.
  A name the file does not have is an error, also when there is only one material.
  It imports the nodes that material uses and says which were left.
  A file without a `surfacematerial` offers its surface shaders the same way, and the chosen one gets a `MaterialOutput`.
  The import fails with an ERROR when no mapped surface shader feeds the material's `surfaceshader` input.
  Nodes inside plain `nodegraph` elements are read, through `nodegraph` + `output` connections.
  Nodegraphs that implement a `nodedef`, `interfacename` inputs and `xi:include` are not followed.
  A warning appears where something refers to them.
- The writer and reader agree on every fixture, and the interpreter results match after a round trip.
  The output has not been loaded into another MaterialX tool.
  The colour order of `checkerboard` and the direction of `viewdirection` follow MaterialX's own node definitions (`stdlib_ng.mtlx`, `nprlib`).
  One point is assumed and not checked against them: `convert` from float to vector2.

Command line ([../CLI/Main.cpp](../../Source/CLI/Main.cpp)):

- `PrismLabCLI --import-mtlx in.mtlx [--material name] [--export-mtlx out.mtlx] [--hlsl out.hlsl]`
- `PrismLabCLI --export-mtlx out.mtlx [--sample copper]`

Editor:
File > Import MaterialX... / Export MaterialX...
([../Editor/MaterialXFile.h](../../Source/Editor/MaterialXFile.h)).
`MaterialDocument::Describe` and `MakeMaterialDocument` bridge the editor document and the description.

## Work on the job system ([CompileSystem.h](../../Source/Material/CompileSystem.h), [ShaderService.h](../../Source/Material/ShaderService.h))

`material::CompileMaterials(context, catalogue, requests, results)` lowers, optimises and emits HLSL for several graphs, one job per material, on the job system in `MaterialContext`.
`material::InterpretImage(context, ir, parameters, width, height, valueIds, colors)` evaluates a material over an image, in parallel over rows and four pixels at a time.
The editor's node thumbnails use it.
Both give the same result for any worker count.
`ShaderServiceCreate(desc, &jobSystem)` runs each DXC compile as a blocking job (`SubmitBlocking`).
The job system's `m_BlockingThreadCount` is the number of compiles that overlap.
The service starts no thread of its own.


## Tests and benchmark

- `PrismLabMaterialTests` ([Tests/MaterialTests.cpp](../../Source/Material/Tests/MaterialTests.cpp), [Tests/MaterialXTests.cpp](../../Source/Material/Tests/MaterialXTests.cpp)) covers:
  - MaterialX round trips of the graph fixtures.
  - The exporter against [Tests/Golden/Copper.mtlx](../../Source/Material/Tests/Golden/Copper.mtlx).
  - The importer against the hand-written files in [Tests/Mtlx](../../Source/Material/Tests/Mtlx), and against malformed and truncated input.
  - The library boundary:
    escaping, malformed text, a foreign root, a tree deeper than the library allows, `xi:include` and duplicate names, a 1.38 file upgraded.
  - Every dropped input, output name, texture slot and duplicate name is reported, and what is kept round-trips without warnings.
  - The catalogue built from the records, and bad records.
  - The interpreter against hand-computed values:
    a graph of most node kinds in baked and parameter mode, before and after optimisation, and a second graph for the other math nodes.
  - The math nodes on zero and negative inputs, their HLSL spelling and their MaterialX round trip.
  - Folding, CSE and DCE counts.
  - Parameter edit without recompile, and source mapping.
  - Malformed graphs:
    no output, two outputs, unlinked surface input, unknown kind, wrong sockets, type mismatch and cycle.
  - Textures:
    the sampler by hand, slot 2 bound alone, empty slots white, the slot clamped and never a parameter, and a linked or non-finite slot rejected.
  - Golden IR and HLSL in [Tests/Golden](../../Source/Material/Tests/Golden). `MATERIAL_UPDATE_GOLDEN=1` rewrites them.
    Review the diff.
  - DXC compiles of DXIL and SPIR-V, memory and disk cache, last known good after a broken compile, and a cache key that names the compile path and the DXIL signer.
  - A burst of six superseding edits, and a textured material with its own declarations.
  - The DXC tests are skipped with a message when DXC is not found, for example in WSL.
- `PrismLabMaterialBench` ([Bench/MaterialBench.cpp](../../Source/Material/Bench/MaterialBench.cpp)), Release, MSVC 19.40:

| Nodes | Lower | Optimize | HLSL | Total | Instructions | HLSL size |
|---|---|---|---|---|---|---|
| 20 | 0.006 ms | 0.004 ms | 0.002 ms | 0.012 ms | 46 | 6.7 KB |
| 200 | 0.033 ms | 0.015 ms | 0.027 ms | 0.076 ms | 451 | 22.1 KB |
| 2000 | 0.301 ms | 0.172 ms | 0.276 ms | 0.748 ms | 4501 | 185.7 KB |

DXC (Vulkan SDK 1.4.321.1) as a child process for the 200-node material of `PrismLabMaterialBench`:
57.9 ms to DXIL, 57.6 ms to SPIR-V, best of 3; [Benchmarks/Material.md](../Benchmarks/Material.md) measures a different 200-node chain.
These times include the child process start.
Source: `PrismLabMaterialBench`.
The benchmark's output line names the path it timed.
The in-process path and its split of start-up from compile time are in [Benchmarks/Material.md](../Benchmarks/Material.md).
The compiler front end is negligible next to DXC.
The cache and the parameter slots are what keep editing interactive.
