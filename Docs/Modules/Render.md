# Source/Render (`render::`)

The renderer draws a scene of instances, a material preview and glTF models.
Its measurements are in [Benchmarks/Render.md](../Benchmarks/Render.md).
It has two GPU backends:

- Native Vulkan 1.3, written for this project.
- SDL GPU, which runs on Vulkan or Direct3D 12 drivers.

By default it tries native Vulkan first and falls back to SDL GPU with SDL's choice of driver.
Choose a backend with `--backend`:

- `--backend vulkan`: native Vulkan only.
- `--backend sdlgpu-vulkan`: SDL GPU on Vulkan.
- `--backend direct3d12`: SDL GPU on Direct3D 12.
- `--backend sdlgpu`: SDL GPU, with SDL choosing its driver.

## Use it

Material preview from the editor (no window needed, the editor uploads the pixels into its own texture):

```cpp
render::Device device;
render::CreateDevice(device, {});                       // native Vulkan when the probe passes, else SDL GPU
render::ShaderBlobs blobs;
// Tools/CompileShaders.py writes the blobs into this folder, next to the executable.
render::LoadShaderBlobs("<exe folder>/Shaders", render::UsesSPIRVShaders(device), blobs);
render::MaterialPreview preview;
render::CreateMaterialPreview(preview, device, blobs, 256, { .m_Jobs = &jobSystem });
render::SetPreviewShape(preview, render::MeshShape::SPHERE);
render::SetMaterial(preview.m_Materials, preview.m_Material, { .m_BaseColor = { 0.8f, 0.3f, 0.2f }, .m_Metallic = 0.0f, .m_Roughness = 0.4f });
std::vector<u8> rgba;                                    // 256 x 256 x 4, top row first
render::RenderPreview(preview, rgba);
```

For your own scene, fill a `MeshTable`, a `MaterialTable` and an `InstanceTable` with `AddMesh`, `AddMaterial` and `AddInstance`.
Make a `CullView` with `MakeCullView(viewProj, cameraPosition, farDistance, pass)` and call `RenderScene` with a `Renderer`.
Move instances with `SetTransform`, because only dirty rows go to the GPU.
After `RemoveMesh`, code that culls without `RenderScene` calls `HideInstancesOfRemovedMeshes` first.
Without a GPU, `PrepareDrawStream` gives the `DrawList` and `RunDrawList(stream, sink)` decodes it.

An experiment, off by default: `renderer.m_UsesPackedInstances = true` (`PrismLabRender --packed-instances on`) uploads a 32-byte instance record instead of the 64-byte one.
Only the fixed-shader pipeline reads it.

Command line, with no window and no input.
Windows needs the Vulkan SDK for DXC when the shaders are built:

```
PrismLabRender --caps [--backend vulkan|sdlgpu|direct3d12|sdlgpu-vulkan] [--disable-tier bindless,...]
PrismLabRender --preview out.png --shape sphere|plane|cube|torus|cylinder --size 256 --color 0.8,0.3,0.2 --metallic 0 --roughness 0.4
PrismLabRender --golden-check Source/Render/Tests/Golden/PreviewSphere.png --backend vulkan      # exit 77 = skipped
PrismLabRender --scene stress --bench --instances 100000 --frames 200                             # CPU
PrismLabRender --scene stress --instances 10000 --frames 60 --animate 1 --screenshot out.png      # GPU
PrismLabRender --scene stress --instances 100000 --frames 100 --cull gpu --occlusion on        # GPU culling with Hi-Z occlusion
```

`--meshes N` registers N mesh slots (up to 4096) in the stress scene, so `--meshes 64` creates 64 draws when all are visible.
Values up to the primitive shape count keep one mesh per shape.
`--meshes` cannot be combined with `--models`.

## One frame, start to finish

The renderer builds each frame as a frame graph (next section):

1. **Uploads:** only the changed rows of the instance table go to the GPU.
2. **Particles,** when a particle system is attached: a compute pass simulates them.
3. **Culling:** on the CPU inside the `Forward` prepare job, or in compute kernels on the GPU.
   Both pick a level of detail for each instance.
4. **Forward:** the instances are drawn.
5. **Occlusion,** off by default: a Hi-Z pyramid is built from the depth, a second culling phase tests the other instances against it, and `ForwardPhase2` draws what survived.
6. **Readback,** when the pixels are wanted: `EndFrame` copies the picture to the CPU.

On the GPU path with occlusion the passes are `Uploads` -> `Particles` -> `CullPhase1` -> `Forward` -> `HizPass0..2` -> `CullPhase2` -> `UpdateHistory` -> `ForwardPhase2` -> `Readback`.
`PrismLabRender --scene stress --cull gpu --occlusion on --frame-graph` prints the plan.
The editor's Frame Graph panel draws the plan of the material preview only, which runs without occlusion.

## Frame graph

Source files: [FrameGraph/FrameGraph.h](../../Source/Render/FrameGraph/FrameGraph.h), [FrameGraph/FrameGraphExecutor.h](../../Source/Render/FrameGraph/FrameGraphExecutor.h).

A typed frame graph in the declare / compile / execute style, where declaration order is the timeline.
Passes declare their colour and depth attachments, sampled reads, readbacks and transient textures.
Compute and transfer passes also declare imported buffers and storage textures.

`CompileFrameGraph`:

- Culls passes that contribute to no output or side effect.
  A pass that writes an imported buffer is never culled, because the data outlives the frame.
- Rejects read-before-write and feedback loops with errors that name the pass and the resource.
  A graph with errors is not executed.
- Merges adjacent passes with the same attachments into one render pass when the later one loads what the earlier drew, which matters on tile-based mobile GPUs.
- Plans the transitions every pass needs (see "Planned transitions").
- Derives each attachment's load and store op.
  `STORE` is chosen only when the result is read later or leaves the graph, so a transient nobody reads again never leaves tile memory.
- Assigns transient textures to pool slots by lifetime.

The executor turns each compiled render pass into one device render pass.
Compute and transfer callbacks record their own work, and `ResolveGraphTexture` / `ResolveGraphBuffer` turn a graph handle into the GPU object.
CPU work that a pass needs before recording goes in an optional prepare callback: `AddPass(graph, name, setup, prepare, execute)`.
`ExecuteFrameGraph(..., context)` runs the prepares as jobs, waits for them, then records in plan order on the calling thread.
Prepares may overlap, so each one writes only what its own recording reads and makes no GPU call.

A readback pass copies the texture as it is at that place in the plan.
Call `QueueFrameGraphReadbacks(device, result, pixels)` between `ExecuteFrameGraph` and `EndFrame` to receive the copies.

`BuildDebugView(graph)` returns plain data for the editor, and `DescribeFrameGraph(graph)` prints it as text (`PrismLabRender --preview out.png --frame-graph`).
`FrameGraphStats` records pass, copy and memory counts.
Buffers are imported only: there is no transient buffer pool yet.
The material surface-dump pass is not in the graph yet.

### Lifetimes, pool slots and aliasing

A transient texture lives from the first compiled pass that touches it to the last one.
A readback source lives to the end of the frame, so no later pass takes its memory before the pixels are copied.
There are two reuse levels:

1. **Pool slots (every backend).**
   `AssignPoolSlots` gives textures of equal format and size with disjoint lifetimes one shared slot.
   The pool lives across frames, so a steady frame creates no GPU texture.
   A slot idle for more than 8 frames is released (`FRAME_GRAPH_POOL_IDLE_FRAMES`).
2. **Memory aliasing (native Vulkan, `aliasing` tier).**
   `PlanAliasing` places the slots into one memory block, largest first, so that slots whose lifetimes do not overlap share bytes.
   Lazily allocated slots (the `transient` tier) take no real memory and are left out.
   Where bytes are reused, a hand-off barrier makes the GPU finish the old user first; these barriers need planned transitions.

A test builds 500 passes over 1,000 resources and holds compile's row and slot count under a ceiling.

### Planned transitions

A GPU must be told when work has to wait and how a texture's memory is arranged for its next use.
Without a plan, the safe answer is a full barrier at every pass boundary.
The plan knows every use of every resource, so it can name only the stages and accesses that matter.

Each use maps to one row of one table, `GetUsageState` in [FrameGraph/FrameGraphBarriers.cpp](../../Source/Render/FrameGraph/FrameGraphBarriers.cpp).
`PlanTransitions` walks the compiled passes and records a `FrameGraphTransition` when a pass writes, changes the layout, or reads at a stage no earlier transition covered.
The rows are plain structs, and [FrameGraph/FrameGraph.natvis](../../Source/Render/FrameGraph/FrameGraph.natvis) summarises each one in the debugger.

On native Vulkan planned transitions are on by default (`DeviceDesc::m_ShouldUsePlannedBarriers`); `PRISMLAB_PLANNED_BARRIERS=0` turns them off.
If a planned layout disagrees with the layout the backend tracked, the backend keeps its own and counts it (`Device::m_PlannedLayoutMismatchCount`), and the planned-barrier tests fail.
SDL GPU places its own barriers and ignores the switch.

On an RTX 4070 (960 x 540, median of 9 runs per side), frame wall time fell in every scene tried, by 0.3 % to 18.9 %, and GPU time by 2.8 % to 22.5 % ([Benchmarks/Render.md](../Benchmarks/Render.md), "Planned barriers").

## Frame preparation on the job system

Source files: [RenderSystems.h](../../Source/Render/RenderSystems.h).

The application owns one `jobs::JobSystem` and hands it down in a `render::RenderContext { .m_Jobs = &jobSystem }`.
No render code starts a thread.
`CullSystem`, `DrawItemSystem`, `SortSystem` and `PrepareDrawStreamSystem` give the same result as the serial functions for any worker count and steal seed.
`CreateRenderer`, `CreateMaterialPreview`, the editor previews and glTF import (`GLTFImportOptions`) take the job system the same way.
`FrameStats` and the renderer stats panel show the native Vulkan frame-data ring's peak use, capacity and rollovers.

## CPU frustum culling

Source files: [Cull.h](../../Source/Render/Cull.h), [Cull.cpp](../../Source/Render/Cull.cpp), [RenderSystems.h](../../Source/Render/RenderSystems.h).

The CPU path is the default and turns the instance table, a struct of arrays, into draws:

1. **Cull.**
   `CullInstances` tests bounding spheres against the six frustum planes with SIMD, reading 20 bytes per row.
2. **Keys.**
   `BuildDrawItems` makes one 64-bit key per visible row: pass (4 bits), pipeline (8), mesh (12), level of detail (2), material (16) and distance (22), from the most significant bit down.
3. **Sort.**
   `SortDrawItems` is a stable radix sort, 6 passes of 11 bits, so the result is the same for any worker count.
4. **Stream.**
   `BuildDrawStream` merges neighbours with the same pipeline, mesh and level into one instanced draw.
   Each command is one 32-bit word, and state words appear only when the state changes.

The most expensive state change sits in the highest bits, and depth in the lowest, so one material draws near to far.

On the stress scene at 100,000 instances (22,549 visible, 5 draws; Intel Core i7-14700KF) the cull took 0.317 ms, keys and sort 0.294 ms and the stream 0.017 ms, 0.631 ms CPU in total ([Benchmarks/Render.md](../Benchmarks/Render.md), "CPU").
The cull figure comes from the scalar loop that the SIMD `CullSpheres` replaced.
A scene with more than `MAX_CULL_ROWS` instance rows (4194240) is always culled on the CPU, because the GPU path cannot take it.

## GPU-driven culling (compute and indirect draws)

Source files: [GPUCuller.h](../../Source/Render/GPUCuller.h), [Shaders/Cull.hlsl](../../Source/Render/Shaders/Cull.hlsl).

Four compute kernels cull the instance table on the GPU with the same sphere test as `CullInstances`.
They count the visible instances per bucket, one bucket per (level of detail, mesh slot) pair, and turn the counts into indexed indirect draws.
The forward pass issues them with one `DrawIndexedIndirectCount`; a device that takes one draw per indirect call, such as Mali-G78, gets one GPU call per draw instead.
The CPU never sees the visible set, and only a few hundred bytes of counters come back.

The header of [Shaders/Cull.hlsl](../../Source/Render/Shaders/Cull.hlsl) describes each kernel:

1. `CSReset` zeroes the counters.
2. `CSCount` tests visibility, picks the level of detail and takes a position in the bucket with one atomic add.
   It keeps bucket and position (8 bytes per row), so the test runs once per row and phase.
3. `CSOffsets` runs a prefix sum over the buckets and writes the compacted draws and the draw count.
4. `CSScatter` writes each visible row number at `offset[bucket] + position`.

```mermaid
flowchart LR
    rec["cull records<br/>sphere, mesh, pass mask"] --> count["CSCount<br/>visible? level? atomic position<br/>per row: bucket + position"]
    count --> offs["CSOffsets (1 group)<br/>prefix sum of bucket counts<br/>compact indirect draws + draw count"]
    count --> scat["CSScatter<br/>row to offset + position"]
    offs --> scat
    offs --> draw["DrawIndexedIndirectCount"]
    scat --> draw
```

The order of rows inside a bucket is not deterministic (atomics), but the set of rows per mesh is.
Measured at 100,000 instances (RTX 4070, Vulkan): the CPU spends 0.017 ms per frame on the GPU path against 0.636 ms on the CPU path, and the frame wall time is 0.972 ms against 1.470 ms.
At 1,000,000 instances it is 6.503 ms against 13.168 ms ([Benchmarks/Render.md](../Benchmarks/Render.md), "GPU-driven tier").

It is a capability tier, and the CPU path is the default:

```cpp
render::EnableGPUCulling(renderer, shaderDir);               // creates the compute pipelines; false = not available
renderer.m_CullMode = render::CullMode::AUTO;                // CPU (default), GPU, or AUTO: GPU from 30000 instances (it stays on the GPU down to 24000), when `EnableGPUCulling` succeeded
const render::GPUCullingProbe probe = render::ProbeGPUCulling(device, shaderDir);   // supported / recommended / reason
```

`PrismLabRender --scene stress --cull cpu|gpu|auto` runs either path.
`auto`, the default of this option, follows the probe (`ChooseCullMode`): the GPU path on mobile, `CullMode::AUTO` on desktop, and the CPU path where the probe does not recommend the GPU.
It recommends the GPU wherever the compute pipelines are created and the device has indirect draw.
On a Pixel 6 Pro (ARM Mali) at 10,000 instances the GPU path takes less CPU time than the CPU path and about the same GPU time ([PERFORMANCE.md](../PERFORMANCE.md#frame-time)); other mobile GPUs are untested.
`PrismLabRenderGPUCullGPUTests` checks that the GPU visible set equals the CPU one.

## Hi-Z occlusion culling (off by default)

Source files: [Occlusion.h](../../Source/Render/Occlusion.h), [Shaders/Hiz.hlsl](../../Source/Render/Shaders/Hiz.hlsl), [Shaders/Cull.hlsl](../../Source/Render/Shaders/Cull.hlsl).

Two-phase occlusion on top of the GPU-driven tier (`renderer.m_Occlusion.m_IsEnabled = true`, `--cull gpu --occlusion on`).
A depth pyramid needs depth, so last frame's visible set is drawn first:

1. **Phase 1** draws the instances that are in the frustum and were drawn last frame.
2. **Pyramid.**
   Three compute dispatches write up to four levels each (12 at most, `HIZ_MAX_LEVELS`).
   Level 0 is half the depth resolution, and each texel holds the farthest depth below it.
   The levels are separate `R32F` textures, because SDL GPU cannot sample one mip of a texture while another is a storage target.
3. **Phase 2** tests every other instance in the frustum against the pyramid and draws what survives.
   When the level limit cuts the pyramid short, a sphere that would need more than `HIZ_MAX_SAMPLES_PER_AXIS` (4) texels per axis counts as visible, which bounds the work per thread.
4. `UpdateHistory` re-tests every instance with the final pyramid and stores the result for the next frame.

```mermaid
flowchart LR
    hist["history<br/>1 per row: drawn last frame"] --> p1["CullPhase1<br/>frustum + in history"]
    p1 --> f1["Forward<br/>draws, writes depth"]
    f1 --> hiz["HizPass0..2<br/>farthest-depth pyramid"]
    hiz --> p2["CullPhase2<br/>frustum + not in history<br/>+ not behind the pyramid"]
    p2 --> uh["UpdateHistory<br/>re-test every row<br/>write history"]
    p2 --> f2["ForwardPhase2<br/>loads colour and depth,<br/>draws the rest"]
    uh --> hist
```

The test is conservative: an instance is dropped only when it is behind depth that this frame's phase 1 drew.
A moved camera or a new object cannot make it disappear wrongly; the history only decides how the two phases share the work.

Measured on the stress scene at 1280 x 720 (RTX 4070, [Benchmarks/Render.md](../Benchmarks/Render.md), "Hi-Z occlusion culling"): at 1,000,000 instances the frame wall time fell from 6.673 ms to 2.204 ms, because 16.3 M triangles were drawn instead of 63.9 M.
At 100,000 instances the gain was 31 % (0.907 to 0.628 ms).

Limits:

- Only opaque geometry occludes.
- The bounding sphere is loose, so fewer instances are culled than could be.
- A box that reaches the camera plane is never culled.

`PrismLabRenderOcclusionGPUTests` checks the GPU pyramid against the CPU's and that the pictures with and without occlusion match.
[Tests/OcclusionTests.cpp](../../Source/Render/Tests/OcclusionTests.cpp) tests the maths without a GPU.

## Level of detail

Source files: [MeshOptimize.h](../../Source/Render/MeshOptimize.h), [Cull.h](../../Source/Render/Cull.h).

A mesh can carry up to three simplified index ranges behind the full mesh (see "Mesh optimisation"); by default a model has the full mesh only.
Each instance takes the coarsest level whose error on screen stays under a limit (`LOD_MAX_ERROR_PIXELS`, 1 pixel; 0 means always the full mesh).
The limits are `Renderer::m_CpuLodMaxErrorPixels` and `m_GpuCuller.m_LodMaxErrorPixels`, and the editor scales both with its thermal policy.

## Back-face culling

Source files: [Device.h](../../Source/Render/Device.h).

Back faces are removed by the rasteriser, not by a compute pass.
`GraphicsPipelineDesc::m_IsBackFaceCullingEnabled` is true by default.
Front faces wind counter-clockwise, as in glTF.
An instance whose transform mirrors the model (a negative determinant, `ModelInstance::m_IsMirrored`) flips the winding on screen, so its draws use a pipeline with `m_IsFrontFaceClockwise` set.
The model viewer draws single-sided instances before double-sided ones, because the two have their own pipelines.

## Backends

Source files: [Device.h](../../Source/Render/Device.h), [Vulkan/VulkanDevice.h](../../Source/Render/Vulkan/VulkanDevice.h).

### What each backend is

`render::Device` is one API over two backends, with the same generational handles on both.

- **Native Vulkan:** our own Vulkan 1.3 backend, with entry points loaded through SDL and memory from VulkanMemoryAllocator.
- **SDL GPU:** SDL3's GPU API, with Direct3D 12 on Windows and Vulkan elsewhere.

What SDL GPU lacks: a second frame slot, memory aliasing, planned barriers, compacted indirect draws, a per-wave particle counter, bindless tables (so textured showcase models are not drawn) and sampling one mip while another is a storage target.

Native Vulkan needs a device with the features below, does not use `local-read` yet, and keeps its resource tables in `std` containers on the global heap, outside the passed-down allocator.

### Choice at start-up

With no `--backend`, native Vulkan is used when the probe finds a Vulkan 1.3 device with dynamic rendering, synchronization2, timeline semaphores, maintenance4 and `drawIndirectFirstInstance`.
Otherwise SDL GPU is used, and `--caps` prints why.
On a device without these features, a run that names native Vulkan fails.

### Frames

A device keeps one or two frame slots ([FrameSlots.h](../../Source/Render/FrameSlots.h)); one is the default.
`DeviceDesc::m_FrameSlotCount` (`--frame-slots`) asks for the count, `PRISMLAB_FRAME_SLOTS` overrides it, and SDL GPU keeps one.
`EndFrame` waits for the GPU with any slot count, so one frame is in flight.
Each further slot on native Vulkan adds its own pools, an upload ring and a frame-data ring.

### Binding

Both backends use SDL GPU's slot convention, so one SPIR-V blob runs on both.

- Vertex shader: textures and storage buffers in set 0, uniforms in set 1.
- Fragment shader: sets 2 and 3.
- Compute: sampled textures and read-only buffers in set 0, read-write storage textures and buffers in set 1, uniforms in set 2.

#### The bindless heap (native Vulkan, `bindless` tier)

With the tier, the backend makes one descriptor set at start-up and writes none per draw ([Shaders/BindlessCommon.hlsli](../../Source/Render/Shaders/BindlessCommon.hlsli)).
It holds sampled images, samplers and storage buffers, 4096 entries of each (`BINDLESS_TEXTURE_CAPACITY`, `BINDLESS_BUFFER_CAPACITY`), `PARTIALLY_BOUND` and `UPDATE_AFTER_BIND`.
A new texture or storage buffer gets a heap index from the vendored `OffsetAllocator`.
A texture created while the heap is full is logged once and gets no index.
A draw names its tables in push constants (128 bytes at most), as heap indices or as addresses with the `buffer-address` tier.

```mermaid
flowchart LR
    create["CreateTexture / CreateBuffer"] --> idx["OffsetAllocator<br/>heap index"]
    idx --> heap["heap set 0<br/>images[4096] samplers[4096]<br/>buffers[4096]"]
    push["push constants<br/>(128 bytes max)<br/>table indices or addresses"] --> vs["vertex shader<br/>instance row, transform,<br/>material id"]
    heap --> vs
    vs --> ps["pixel shader<br/>material, textures by index"]
    heap --> ps
```

Without the tier the backend uses the cached per-stage sets below.

#### Descriptor sets and uniform data (native Vulkan)

The backend writes a descriptor set once per tuple of resources and reuses it ([DescriptorSetCache.h](../../Source/Render/DescriptorSetCache.h)).
When the table is full, the set unused longest is freed, but never one that the GPU may still use; extra sets then come from per-frame pools.

A uniform push is a copy into the frame-data ring ([FrameDataRing.h](../../Source/Render/FrameDataRing.h)).
The ring starts at `FRAME_DATA_RING_BYTES` (8 MiB) and doubles up to `MAX_FRAME_DATA_RING_BYTES` when a frame does not fit.
If it cannot grow, a fresh ring of the same size replaces it, at most `MAX_FRAME_DATA_ROLLOVERS` times between two waits.
When that fails too, the draws that would read the data are skipped and `EndFrame` returns false.

CPU memory of the backend, driver and VMA included, comes from `DeviceDesc::m_Allocator`.

### Resource caps and lifetimes

Textures and buffers are capped at 4096 each, graphics pipelines at 256 (one per compiled material, plus the renderer's own) and compute pipelines at 64.
A destroyed image, buffer or pipeline is freed only after the frame's wait, and its heap slot goes back with it.
A slot freed at once could be rewritten while recorded commands still read it.
When a wait for the GPU fails, the device is treated as lost and no new frame begins.

### Capability tiers of the native backend

The native backend probes its tiers per device.
`--disable-tier <name>[,...]` (or `all`) forces the fallback, so the tests can compare both paths.

| Tier | With the tier | Fallback |
|---|---|---|
| `bindless` | one global heap; no per-draw sets ([ForwardBindless.hlsl](../../Source/Render/Shaders/ForwardBindless.hlsl)) | cached per-stage sets |
| `buffer-address` (needs `bindless`) | tables read through GPU addresses | heap indices |
| `indirect-count` | only the non-empty draws are issued | every mesh slot is drawn |
| `local-read` | reported only, not used yet | separate render passes |
| `transient` | attachments never loaded, stored, sampled or read back get lazily allocated memory, which can stay on chip on a tile GPU | device memory |
| `aliasing` | pool slots share one memory block | one allocation per slot |
| `async-compute` | the culling phases that read no pyramid of this frame run on the compute queue | the frame's command buffer |
| `timestamps` | GPU times in `Device::m_LastFrameGpuTimings` | CPU wall time only |
| `pipeline-cache` | `VkPipelineCache` saved in the user's preference folder | no cache file |
| `debug-labels` | names and pass labels for RenderDoc and validation | none |
| `wave-ops` | particle and culling counters add once per wave | one atomic add each |

Set `PRISMLAB_VULKAN_VALIDATION=1` to load the Khronos validation layer when it is installed.
Messages are logged and counted (`GetValidationMessageCount`), so a test can fail on them.

## Shaders

[Tools/CompileShaders.py](../../Tools/CompileShaders.py) compiles every `Shaders/*.hlsl` with DXC into `.dxil` and `.spv` beside the executable.
Entry points are declared in the HLSL header as `// shader: VSMain vs`.
SPIR-V targets Vulkan 1.1, except the entries marked `vulkan1.3`, which only native Vulkan loads.
The script uses `--dxc` or `PRISMLAB_DXC`, else looks first in the Vulkan SDK, because only that DXC emits SPIR-V.
Without DXC the build still succeeds and the GPU tests report SKIP, unless `PRISMLAB_REQUIRE_DXC` is ON.
GPU record structs are not copied by hand: metagen writes the C++ structs tagged `.Hlsl = true` to `GpuStructs.generated.hlsli`, which the shaders include.

### Two tiers: precompiled shaders and graphs compiled on the device

#### Tier 1: fixed shaders, precompiled

The fixed shaders are compiled on the build machine and packaged with the app.

- Android: `Assets/Shaders/` in the APK; `Tools/Android.py build` compiles them or copies `--shaders`.
- OpenHarmony/HarmonyOS: `resources/rawfile/Shaders/` in the HAP; `Tools/OHOS.py app` requires `--shaders` from a desktop build of the same commit.

#### Tier 2: material graphs, compiled on the device

An edited MaterialX graph lowers to HLSL, which the vendored `glslang` compiles in process to SPIR-V on Android and OpenHarmony/HarmonyOS (and on desktop when DXC is absent).
A package may also carry a precompiled `preview_cache` (`ReadPackagedPreviewShader`).

### Vulkan binding attributes (`[[vk::binding(0, 2)]]`)

In `[[vk::binding(0, 2)]] ... : register(b0, space2)`, `register` is the Direct3D 12 address and the attribute is the Vulkan one (binding 0, set 2).
SDL GPU fixes the set layout:

| Stage | Set 0 | Set 1 | Set 2 | Set 3 |
|---|---|---|---|---|
| Vertex | sampled textures, then storage textures, then storage buffers | uniform buffers | | |
| Fragment | | | sampled textures, then storage textures, then storage buffers | uniform buffers |
| Compute | sampled textures, read-only storage textures, read-only storage buffers | read-write storage textures, read-write storage buffers | uniform buffers | |

Bindings inside a set count up in the order of the row (SDL documentation, `SDL_CreateGPUShader` and `SDL_CreateGPUComputePipeline`).
Our shaders use the register spaces SDL uses, so DXC already maps them to the right sets and the attributes only document it.
The bindless shaders have no `register`, so there the attributes are the only mapping.

## Multisample anti-aliasing

Source files: [SampleCount.h](../../Source/Render/SampleCount.h).

`CreateRenderer(..., requestedSampleCount)` asks for MSAA, and `ChooseSampleCount` takes the largest supported count not above the request.
The renderer keeps that count for its life.
The editor's stress view and material preview ask for 4 (`DEFAULT_VIEW_SAMPLE_COUNT`).
Libraries, golden images and the model viewer use one sample; `PrismLabRender --preview` and `--scene stress` use one unless `--msaa 1|2|4|8` asks for more.

The forward pass draws into a multisampled colour and depth and resolves the colour at the end of the render pass.
The samples are not stored, so a tile GPU with the `transient` tier keeps them on chip.
Hi-Z occlusion reads a single-sample depth, so on native Vulkan the first pass resolves depth with MAX.
Depth is forward Z (0 near, 1 far), so MAX keeps the farthest sample and the pyramid stays conservative.
Where MAX depth resolve is missing, and on SDL GPU, a multisampled renderer culls with the frustum only.

## Compiled materials

Source files: [MaterialProgram.h](../../Source/Render/MaterialProgram.h), [MaterialCompile.h](../../Source/Render/MaterialCompile.h).

A material graph becomes pixels in four steps:

1. `material::Lower` + `Optimize` give the IR.
2. `EmitHLSL` gives the material text.
3. [MaterialProgram.cpp](../../Source/Render/MaterialProgram.cpp) adds the renderer's wrapper: vertex shader, lighting and a surface-dump entry.
4. `material::ShaderService` compiles it into DXIL or SPIR-V, asynchronously and cached, and keeps the last good result.

```cpp
material::ShaderService* service = material::ShaderServiceCreate({}, &jobSystem);
render::MaterialProgram program;
render::SubmitMaterial(program, device, *service, materialId, ir, /*withDump*/ false);   // returns at once
while (render::PollMaterial(program) == render::MaterialProgramState::COMPILING) { /* the preview keeps its last good pipeline */ }
render::SetPreviewProgram(preview, &program);                                           // the sphere now shows the graph
render::SetMaterialParameter(program, slot, { 0.5f });                                      // value edit: no recompile
```

The wrapper gets the material parameters in fragment uniform slot 0 (`b0, space3`) and the frame constants in slot 1.
Four texture slots sit in fragment set 2, sampled with `prism_texture(slot, uv)`; empty slots read a 1 x 1 white texture (`SetMaterialTexture` fills them).
The textures are RGBA8 with a linear, repeating sampler.

### Editor feed ([EditorPreview.h](../../Source/Render/EditorPreview.h))

`render::EditorPreview` is everything the editor's Viewport panel needs, drawn into an `SDL_Texture`.
The editor shares one device and one shader service between its GPU panels ([EditorGPU.h](../../Source/Editor/EditorGPU.h)).
Once per frame the host passes the latest material:

```cpp
static render::EditorPreview preview;   // with a device of its own; no GPU or no DXC means nullptr and the placeholder stays
preview.m_Context = { .m_Jobs = &jobSystem };
const editor::MaterialResult* m = workspace.m_Document->Material();
if (m && m->m_Version != 0)
{
    SDL_Texture* t = render::UpdateEditorPreview(preview, renderer, { .m_Version = m->m_Version, .m_Hlsl = &m->m_Hlsl, .m_Parameters = &m->m_Parameters, .m_ParameterPlaces = &m->m_ParameterPlaces });
    slot.m_TextureId = reinterpret_cast<u64>(t);
    slot.m_Width = slot.m_Height = render::EDITOR_PREVIEW_SIZE;
}
// at exit: render::DestroyEditorPreview(preview);
```

A new version recompiles in the background while the old pipeline keeps drawing, and a broken text keeps the last good picture.
The same version with other values rewrites the parameter block only, and nothing is rendered when nothing changed.
`SyncMaterial` is the same logic without the texture, for other hosts.

## glTF import and test assets

Source files: [GLTFImport.h](../../Source/Render/GLTFImport.h), [ModelAsset.h](../../Source/Render/ModelAsset.h).

`ImportGLTFFile` / `ImportGLTFMemory` turn a `.gltf` or `.glb` into a `ModelAsset` that needs no GPU, using [cgltf](../../ThirdParty/cgltf/README.md) and [stb_image](../../ThirdParty/stb/README.md).
What is not imported is listed in the header and reported as warnings.
A primitive without a material is drawn as a light grey, half rough dielectric, not as glTF's white, metallic, rough default.
`ImportGLTFFile(path, model, report, { .m_Jobs = &jobSystem })` decodes images in parallel.

A model file can come from anywhere, so the importer treats it as untrusted:

- A file that requires an unimplemented extension (for example `KHR_draco_mesh_compression`) is refused by name.
- `EXT_meshopt_compression` is decoded ([GLTFMeshopt.h](../../Source/Render/GLTFMeshopt.h)), to at most 1 GiB per file (`MAX_MESHOPT_DECODED_BYTES`).
- External buffers and images are read only from the model's folder and below.
- An image above `MAX_DECODED_IMAGE_PIXELS` is refused from its header, before any pixel memory is allocated.
- stb_image 2.27 is not made for hostile files.
  `fuzz_image` ([TESTING.md](../TESTING.md)) tests it, but open images and models only from sources you trust.

The tests are [Tests/GLTFImportTests.cpp](../../Source/Render/Tests/GLTFImportTests.cpp) and [Tests/GLTFMeshoptTests.cpp](../../Source/Render/Tests/GLTFMeshoptTests.cpp).
Four small CC0 showcase models are committed in [Assets/](../../Assets); other real models are never committed.
For the sample test, `PRISMLAB_GLTF_SAMPLES` names the `Models` folder of a clone of Khronos glTF-Sample-Assets ([Tools/Check.py](../../Tools/Check.py) reads it from `Deps.local.tsv`).
The models the tests use and their licences, from each model's own README:

| Model | Licence |
|---|---|
| Box, MetalRoughSpheres | CC BY 4.0 (Cesium; Analytical Graphics) |
| BoxTextured | CC BY 4.0 with trademark limitations (Cesium) |
| Avocado, BoomBox, WaterBottle, FlightHelmet | CC0 1.0 |
| DamagedHelmet | excluded: the README credits an earlier version under CC BY-NC 4.0 |

## PBR model viewer

Source files: [ModelViewer.h](../../Source/Render/ModelViewer.h), [IBL.h](../../Source/Render/IBL.h), [Shaders/PBR.hlsl](../../Source/Render/Shaders/PBR.hlsl).

A `ModelAsset` (glTF or the built-in material grid) drawn offscreen with metallic-roughness PBR, image based lighting and an orbit camera.

### Image based lighting

`IBL.h` builds the lighting on the CPU: spherical harmonics for diffuse, a GGX-prefiltered specular cube and the split-sum BRDF table.
`BuildIBL` can run on a job system, and the bytes are the same for any thread count.
Release build, studio environment, 8 threads (`PrismLabRender --ibl-bench`):

| Bake | One thread (ms) | Job system (ms) | Speed-up (x) |
|---|---|---|---|
| `IBLDesc` default: 128 texels, 8 mips, 96 samples | 225 | 38 | 6.0 |
| Showcase: 256 texels, 9 mips, 128 samples | 1070 | 145 to 163 | 6.6 to 7.4 |

The environment is the procedural sky, a `.hdr` image or an OpenEXR file.
[tinyexr](../../ThirdParty/tinyexr/README.md) reads only EXR compressions none, RLE, ZIPS, ZIP and PIZ, and others are refused by name.
The default showcase lighting is [Assets/Studio.exr](../../Assets/Studio.exr), the CC0 "studio" HDRI from Blender, converted to ZIP with [ConvertEXR.py](../../Source/Render/Environments/ConvertEXR.py).

### Passes and draws

`PBR.hlsl` writes linear light into a transient HDR target: `RGBA16F`, or `RG11B10F` on tile GPUs by default (`--hdr-format auto|rgba16f|rg11b10f`).
[Shaders/Post.hlsl](../../Source/Render/Shaders/Post.hlsl) adds bloom, exposure, the ACES filmic fit and the sRGB transfer, and writes `ModelViewer::m_ColorTarget`.
`ViewerSetBloom` turns the bloom off or shapes it.
`ModelViewer::m_FrameCost` counts the draws, pushes and bytes of the last frame.

### Not supported

- KHR_materials_iridescence, anisotropy, diffuse transmission, dispersion, variants and unlit.
- Two textures that share a shader slot with different UV sets, transforms or samplers: they are read with the first one's mapping.
- Transmissive surfaces seen through other transmissive surfaces.
- Order-independent transparency.
- Skins and animation.
- EXT_mesh_gpu_instancing copies: the mesh is drawn once.
- Cascaded, point and spot light shadows: one shadow map serves the first shadow-casting directional light.
- Area lights.

### Command line and goldens

```
PrismLabRender --viewer grid|lit-grid|model.glb [--env studio|sky|file.hdr|file.exr] [--bloom on|off] [--bloom-intensity F] [--exposure F] [--distance-scale F] [--ibl-size N] [--yaw R] [--pitch R] [--size 512x512] [--light model|none|sun|point|spot[,...]] [--shadow on|off] [--shadow-size N] --screenshot out.png
PrismLabRender --viewer-golden Source/Render/Tests/Golden/ViewerMaterialGrid.png [--write] [--backend direct3d12|vulkan]
PrismLabRender --viewer grid|lit-grid|model.glb --bench [--frames 200] [--instances 5000] [--size 512x512] [--backend vulkan|direct3d12]
PrismLabRender --ibl-bench [--env studio|sky|file]
```

`--viewer-lights-golden`, `--viewer-alpha-golden`, `--viewer-coat-golden` and `--viewer-studio-golden` take the matching image in the same folder.
The benchmark prints the median and 95th percentile CPU time of each stage (default 60 frames after 3 warm-up frames); use a Release build.

Hero captures: [FlightHelmet](../Screenshots/RenderHeroFlightHelmetCourtyard.png), [ToyCar](../Screenshots/RenderHeroToyCarCourtyard.png), [ClearCoatCarPaint](../Screenshots/RenderHeroClearcoatCourtyard.png).
The command for each: `PrismLabRender --viewer Assets/<model>.glb --env Assets/Courtyard.exr --exposure 2 --env-yaw 1 --background-peak 1 --size 1280x1280 --screenshot out.png`.
[FlightHelmet in the sky](../Screenshots/RenderViewerFlightHelmet.png): `PrismLabRender --viewer Assets/FlightHelmet_1k.glb --env sky --screenshot out.png`.
[Material grid](../Screenshots/RenderViewerMaterialGrid.png): `PrismLabRender --viewer grid --env sky --yaw 0 --pitch 0 --size 256x256 --screenshot out.png`.

### Material graphs

`ViewerSetGraphMaterial` compiles the generated surface with [Shaders/PBRLighting.hlsli](../../Source/Render/Shaders/PBRLighting.hlsli) into one pixel shader, and `ViewerUseGraphMaterial` switches the draw to it.
A graph looks the same as a glTF material under one environment, and a failed build keeps the last good material.
`SetMaterialCompileParameter` edits values without a recompile.
The editor renders again only when `HashViewerPicture` changes.

### Uploads and buffer growth ([TextureUploadRegions.h](../../Source/Render/TextureUploadRegions.h), [BufferGrowth.h](../../Source/Core/BufferGrowth.h), [GrowBuffer](../../Source/Render/BufferGrowth.h))

Every upload goes through a ring of `UPLOAD_RING_BYTES` (32 MiB).
A texture level larger than the ring goes in bands of block rows.
Growing tables use `GrowBuffer`; when the bigger buffer cannot be created, the old one stays and the frame ends without drawing.

## glTF materials

Source files: [ModelMaterial.h](../../Source/Render/ModelMaterial.h), [PBRConstants.h](../../Source/Render/PBRConstants.h), [Shaders/PBR.hlsl](../../Source/Render/Shaders/PBR.hlsl).

`ModelMaterial` carries the metallic-roughness core plus these, all reflected for the inspector and JSON:

- Alpha `MASK`: discards below `alphaCutoff` and casts alpha-tested shadows.
  Only some entry points contain the discard, so other opaque draws keep early depth testing on tile GPUs.
- Alpha `BLEND`: a `Transparent` pass after the opaque one, back to front, without depth writes or shadows.
  Sorting is per instance, so intersecting geometry can sort wrongly.
  A see-through material graph writes depth, so the near side of a mesh stays in front.
- `KHR_materials_transmission` and `KHR_materials_volume`: a `Transmission` pass between the two.
  It refracts the opaque picture in screen space, dims it by Beer-Lambert attenuation and picks a blurrier level for rough glass.
  Blended surfaces behind the glass are drawn into the copy it refracts.
- `KHR_texture_transform`, UV sets 0 and 1, and glTF samplers.
- `KHR_materials_emissive_strength`.
- `KHR_materials_ior` and `KHR_materials_specular`: the dielectric reflectance.
- `KHR_materials_clearcoat`: a second specular lobe with its own roughness and normal.
- `KHR_materials_sheen`: a fibre layer with the "Charlie" distribution ([albedo table](../../Tools/SheenAlbedoTable.py)).

`PBRMaterialConstants` is the one C++ definition of the fragment material block, with `static_assert`s on the layout.
The model pixel shader uses up to 16 samplers, the most SDL GPU allows in one stage, so some slots share a packed image.
Feature bits (`PBR_FEATURE_*`) let `PSModel` skip the samples of parts a material lacks, with one set of pipelines.

`ViewerSetModel` prepares and uploads one image at a time, which bounds the memory held.
The viewer packs each vertex into 28 bytes: float position, octahedral normal and tangent, half-float UVs ([PackedVertex.h](../../Source/Render/PackedVertex.h)).

Glass reads a scene colour atlas ([SceneColorAtlas.h](../../Source/Render/SceneColorAtlas.h)): blurred half-size copies of the opaque picture packed into one texture.
There are at most 7 levels, none under 8 texels on the short side.
One atlas is used instead of a mipped texture because the device draws into whole textures only and the shader can take just one more sampler.

## Mesh optimisation

Source files: [MeshOptimize.h](../../Source/Render/MeshOptimize.h).

The importer reorders every primitive with [meshoptimizer](../../ThirdParty/meshoptimizer/README.md) 1.2 for the vertex cache and vertex fetch, unless `GLTFImportOptions::m_IsMeshOptimized` is false.
This keeps every triangle, so the picture does not change.
`MeshOptimizeOptions::m_LodCount` (`--lods N`; the model showcase asks for three) also adds simplified levels, which can change the picture.
Their error counts normal and UV as well as position, borders are locked, and the levels share the vertex array.
The shadow pass always draws the full mesh.
`PrismLabRender --viewer model.glb` prints ACMR and fetch overfetch before and after.
`OptimizeModel` runs one job per primitive.

## Tangents

Source files: [Tangents.h](../../Source/Render/Tangents.h).

glTF authors normal maps against the [MikkTSpace](../../ThirdParty/mikktspace/README.md) tangent basis.
The importer reads `TANGENT` when the file has it, and otherwise generates tangents for primitives with a normal texture (`m_AreTangentsGenerated`).
The sign follows glTF: `bitangent = cross(normal, tangent.xyz) * tangent.w`.
`PBR.hlsl` uses the vertex tangent when the normal texture reads UV set 0 without a rotation or scale, and otherwise derives the frame from screen-space derivatives.

`PrismLabRender --viewer normal-map` draws a sphere of domes, and `--tangents on|off` switches between the two frames.
The golden `--viewer-normal-golden` fails when the two differ by more than 3 of 255 on average; a flipped tangent turns the domes into dents.
Stored goldens sample RGBA8 on every GPU, so codec differences do not change them.

## Direct lights and shadows

Source files: [Lights.h](../../Source/Render/Lights.h), [Shaders/PBRLighting.hlsli](../../Source/Render/Shaders/PBRLighting.hlsli).

The image based lighting is the ambient term, and lights add to it for glTF materials and material graphs alike.

- **Lights:** directional, point or spot records in a `LightTable` handle pool, in glTF units (lux, candela), attenuated as in KHR_lights_punctual.
  The first 8 enabled lights reach the shader (`MAX_SHADER_LIGHTS`).
- **Sun:** the sky's sun stays in the image based lighting; `--light sun` adds a matching directional light for sharp shadows.
- **Shadows:** the first enabled directional light with `m_CastsShadow` renders a D16 map (2048 by default).
  The box fits the model and snaps to whole texels, so the map does not shimmer.
  `ShadowSettings` has the resolution, both biases (in texels), the PCF radius and an on/off switch.
  The editor panel sets all but the resolution.
- **glTF:** `KHR_lights_punctual` lights are added to the table.
  They keep the place the file gives them: moving or deleting their node in the Outliner changes only the drawn parts.
- **Editor:** the Model Viewer's Lights section has the model's lights on/off, four editable lights and the shadow settings.
- **Test:** `prismlab_render_viewer_lights_golden_<backend>`; `Tests/LightTests.cpp` covers the light maths without a GPU.
  [Lit grid picture](../Screenshots/RenderViewerLitGrid.png): `PrismLabRender --viewer lit-grid --env sky --light sun --sun-scale 5 --yaw 0.35 --pitch 0.5 --size 768x768 --screenshot out.png`.
  [Point and spot picture](../Screenshots/RenderViewerPointSpot.png): the same command with `--light none,point,spot` and no `--sun-scale`.

## Texture compression

Source files: [TextureCompression.h](../../Source/Render/TextureCompression.h), [TextureCache.h](../../Source/Render/TextureCache.h), [TextureUpload.h](../../Source/Render/TextureUpload.h).

Model images are compressed when they are uploaded, so they take a quarter to an eighth of the GPU memory and bandwidth of RGBA8.
`ChooseTextureFormat` chooses by the image's role and what the device samples:

| Image role | Desktop (Direct3D 12, Vulkan on Windows) | Devices that sample ASTC 4x4 (the Android and OpenHarmony/HarmonyOS targets; OpenHarmony/HarmonyOS has only run in an emulator) | Neither |
|---|---|---|---|
| base colour, emissive, specular colour, sheen (`COLOR`, sRGB) | BC7 sRGB | ASTC 4x4 sRGB | RGBA8 sRGB |
| metallic-roughness, other data (`DATA`) | BC7 | ASTC 4x4 | RGBA8 |
| normal map used only as a normal (`NORMAL`) | BC5 (red and green; `PBR.hlsl` reads `.xy`) | ASTC 4x4 | RGBA8 |
| occlusion map no other slot shares (`SINGLE_CHANNEL`) | BC4 (red) | ASTC 4x4, red copied to rgb | RGBA8 |

BC7, BC5 and ASTC 4x4 are 8 bits per texel against 32 for RGBA8, and BC4 is 4.
Images whose size is not a multiple of 4 stay RGBA8, because block codecs need whole blocks.
Mip chains are built on the CPU with a box filter, sRGB in linear light, normals renormalised, and masked or blended colour weighted by alpha.

```cpp
// Uses of the pieces:
const render::TextureCodecSupport support = render::QueryTextureCodecSupport(device.m_Capabilities);   // the device probe
const render::TextureFormat format = render::ChooseTextureFormat(support, role, isSrgb, width, height);  // the one place that chooses
render::CompressedTexture texture;
render::LoadOrCompressTexture("cache/textures", rgba, width, height, role, format, { .m_Jobs = &jobs }, texture, nullptr);
render::TextureHandle handle = render::CreateTextureFromCompressed(device, texture, "Albedo");     // creates the texture, queues every level

// ModelViewer does this for every glTF image; set these before ViewerSetModel:
viewer.m_TextureCacheDirectory = "cache/textures";   // empty = compress on every load
viewer.m_TextureQuality = render::CompressionQuality::BALANCED;   // FAST, BALANCED, HIGH
viewer.m_IsTextureCompressionEnabled = false;   // RGBA8 only (golden images)
render::ViewerSetModel(viewer, model, &jobs);          // blocks are compressed in parallel (chunks of 32 block rows)
```

Blocks are encoded in parallel, 32 block rows per job.
The result is cached as one KTX2 file per image and settings, named by a 64-bit hash of pixels, size, role, format, quality, cache version and encoder revision.
A damaged file is rejected and the image compressed again.

Vendored libraries ([notices](../THIRD_PARTY_NOTICES.md)): [bc7enc_rdo](../../ThirdParty/bc7enc_rdo) for BC7, BC4 and BC5, [astcenc](../../ThirdParty/astcenc) 5.3.0 for ASTC, and [libktx](../../ThirdParty/libktx) 4.4.2 with zstd 1.5.7 for KTX2.
astcenc is the slowest encoder; [Benchmarks/Render.md](../Benchmarks/Render.md) has the encode times.

## Mouse camera control

Source files: [CameraControls.h](../../Source/Render/CameraControls.h).

In the editor, a left drag turns the preview shape or orbits the Model Viewer camera, the wheel zooms and a middle-button drag pans the preview.
A double click goes back to the first view.
Both cameras stop short of a vertical view, and the distance and the preview pan have limits.
Without input the Model Viewer turns while Orbit is on (the default).

## Model showcase

Source files: [ModelShowcase.h](../../Source/Render/ModelShowcase.h).

`PrismLabRender --scene stress --models a.glb,b.glb,grid --instances 20000 --cull gpu --screenshot out.png` fills the stress lattice with copies of real models, tinted by variant (`--material-variants N`, 32 by default; `--no-tint` keeps their colours).
[20,000 helmets](../Screenshots/RenderShowcaseModels20000.png): `PrismLabRender --scene stress --models Assets/FlightHelmet_1k.glb,Assets/SciFiHelmet_1k.glb --instances 20000 --cull gpu --env Assets/Courtyard.exr --env-yaw 5 --size 1600x900 --screenshot out.png`.

On native Vulkan with the bindless tier it draws base colour, metallic-roughness, normal, occlusion and emissive textures, solid and single-sided.
The other material features and uneven node scale shading need the model viewer, and `--models` warns about them (samplers excepted).
It uses the studio environment when found (`--no-env`, `--env sky|file`).
Without the bindless tier the run ends with an error for textured models.
It stores normal maps as BC7, not BC5, because it reads the blue channel.

## GPU particles

Source files: [ParticleSystem.h](../../Source/Render/ParticleSystem.h), [Shaders/Particles.hlsl](../../Source/Render/Shaders/Particles.hlsl).

Compute kernels simulate and compact a particle pool, and one indirect draw draws camera-facing quads; the CPU only supplies the time step.
Set `renderer.m_Particles = &system` to use them.
[A fountain among glTF models](../Screenshots/RenderShowcaseParticles.png): `PrismLabRender --scene stress --models Assets/FlightHelmet_1k.glb,Assets/SciFiHelmet_1k.glb --instances 3000 --cull gpu --particles 20000 --env Assets/Courtyard.exr --env-yaw 3 --frames 120 --size 1280x720 --screenshot out.png`.
Numbers and limits are in [Benchmarks/Render.md](../Benchmarks/Render.md), "GPU particles".

## MSDF text

Source files: [UI/MSDFTextRenderer.h](../../Source/Render/UI/MSDFTextRenderer.h), [Shaders/MSDFTextShading.hlsli](../../Source/Render/Shaders/MSDFTextShading.hlsli).

Text from a multi-channel signed distance field atlas ([Source/UI](../../Source/UI), see [its README](UI.md)), one quad per glyph.
Edges stay one screen pixel wide at any zoom, and weight, outline and shadow come from the same small atlas.
`CreateMSDFTextRenderer` uploads the atlas and `DrawMSDFText` draws with a `ui::TextStyle`.
The editor uses the `PSMSDFTextSDL` entry with `--renderer gpu`.
`PrismLabRenderTextGPUTests` compares 0.25x, 1x and 8x with a CPU reference and stored images; `--write` rewrites them.

## Reference

### Source layout

- `prismlab::render_core`: meshes, tables, culling and the frame graph; no SDL and no GPU, so every compiler builds and tests it.
- `prismlab::render_import`: glTF, images, tangents, mesh optimisation, texture compression and IBL.
- `prismlab::render_gpu`: the device, both backends, the renderer and materials; needs SDL3.
- `prismlab::render_ui`: the stats panel; needs ImGui.
- `PrismLabRender`: the command-line tool ([Tools/RenderTool.cpp](../../Source/Render/Tools/RenderTool.cpp)).

### Tests

The tests are in [Source/Render/Tests](../../Source/Render/Tests), and [TESTING.md](../TESTING.md) shows how to run them, for example `ctest --preset msvc -R prismlab_render_`.
Unit test programs need no GPU; the CTest cases with lower-case names need a GPU and compiled shaders and report SKIP (exit 77) without them, except the stress benchmark.

- `PrismLabRenderTests`: culling, frame graph, glTF import, lights, tangents and the other host logic.
- `PrismLabRenderDrawListAllocationTests`: draw list order, and no global heap use on a repeated frame.
- `PrismLabRenderExecutorTests`, `PrismLabRenderUITests`: executor, shader reader and stats panel (apps build).
- `prismlab_render_golden_<backend>`, `prismlab_render_viewer_*golden_<backend>`: pictures against stored images.
- `prismlab_render_material_golden_<backend>`: generated HLSL equals the CPU interpreter at 1024 points for all 13 surface fields.
- `prismlab_render_gpu_cull_<backend>`: GPU culling equals the CPU.
- `prismlab_render_*_vulkan_without_<tier>`: the same results with a tier forced off.
- `prismlab_render_{device_limits,frame_slots,frame_prepare,multisample}_<backend>`: caps and rings, frame slots, prepare jobs, the MSAA resolve.
- `prismlab_render_stress_bench`, `prismlab_render_viewer_bench`: the benchmarks run end to end.

To check by eye, run `PrismLabRender --preview out.png`: a lit orange sphere on a dark background is right.
To refresh a golden after an intended change: `PrismLabRender --golden-check <golden.png> --backend direct3d12 --write`, look at it, commit it.

### Limits

- Without a compiled material or the bindless showcase, the preview and stress path draw opaque colour, metallic and roughness only.
- MSAA covers the forward renderer only.
- GPU culling is opt-in (`Renderer::m_CullMode`), and above `MAX_CULL_ROWS` instance rows (4194240) the CPU culls.
- Memory aliasing exists only on native Vulkan.
- The native Vulkan window and `--renderer gpu` show the picture without a readback; the other editor renderers read it back to the CPU.
- Native Vulkan and SDL GPU share one device file that branches call by call.
- Textures are compressed on the CPU.
- The model viewer stores texture coordinates as half floats: from 32 upwards the step is 1/32 of a repeat or coarser, so widely tiled textures shift.

Android: `render_core` and `render_gpu` compile, `Tools/Android.py render` runs a render-only APK on the x86_64 emulator, and the renderer has run on a Pixel 6 Pro ([PLATFORM_STATUS.md](../PLATFORM_STATUS.md)).
