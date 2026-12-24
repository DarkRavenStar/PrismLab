# Source/Render (`render::`)

This page is for people who build the renderer, change it or call it from the editor.
It says what the renderer does and how to run it, follows one frame from start to finish, describes the two backends and what each lacks, and ends with reference material (source layout, tests, limits, planned work).
Measured numbers are in [Benchmarks/Render.md](../Benchmarks/Render.md).

The renderer draws a scene of instances, a material preview and glTF models.
It has two GPU backends:

- Native Vulkan 1.3, written for this project.
- SDL GPU, which runs on Vulkan or Direct3D 12 drivers.

By default it tries native Vulkan first and falls back to SDL GPU with SDL's choice of driver.
Choose a backend with `--backend`:

- `--backend vulkan`: native Vulkan only.
- `--backend sdlgpu-vulkan`: SDL GPU on Vulkan.
- `--backend direct3d12`: SDL GPU on Direct3D 12.
- `--backend sdlgpu`: SDL GPU, with SDL choosing its driver.

Besides drawing, it has a material preview, a golden test (a stored picture the output must match), instance tables, CPU culling, sort keys, a draw stream and statistics.

## Use it

Material preview from the editor (no window needed, the editor uploads the pixels into its own texture):

```cpp
render::Device device;
render::CreateDevice(device, {});                       // native Vulkan when the probe passes, else SDL GPU
render::ShaderBlobs blobs;
// Tools/CompileShaders.py writes the blobs into this folder, next to the executable.
render::LoadShaderBlobs("<exe folder>/shaders", render::UsesSPIRVShaders(device), blobs);
render::MaterialPreview preview;
render::CreateMaterialPreview(preview, device, blobs, 256, { .m_Jobs = &jobSystem });
render::SetPreviewShape(preview, render::MeshShape::SPHERE);
render::SetMaterial(preview.m_Materials, preview.m_Material, { .m_BaseColor = { 0.8f, 0.3f, 0.2f }, .m_Metallic = 0.0f, .m_Roughness = 0.4f });
std::vector<u8> rgba;                                    // 256 x 256 x 4, top row first
render::RenderPreview(preview, rgba);
```

For your own scene, fill a `MeshTable`, a `MaterialTable` and an `InstanceTable` with `AddMesh`, `AddMaterial` and `AddInstance`.
Make a `CullView` with `MakeCullView(viewProj, cameraPosition, farDistance, pass)` and call `RenderScene` with a `Renderer`.
Only dirty rows of the instance table go to the GPU, and `SetTransform` marks them.
Several renderers can mirror one instance table: `SetTransform` stamps the changed 256-row block with the table's version, and each renderer keeps its own `DirtyRowsReader`, so one renderer's upload does not hide the change from the others.
An experiment, off by default: `renderer.m_UsesPackedInstances = true` (`prismlab_render --packed-instances on`) uploads the 32-byte `InstancePackedGPU` (translation in floats, the 3x3 linear part in halves, a 16-bit material id) instead of the 64-byte `InstanceGPU`; only the fixed-shader pipeline reads it, so the bindless pipeline and compiled materials keep the 64-byte record.
After `RemoveMesh`, `RenderScene` hides the rows that still use that mesh; code that culls without it calls `HideInstancesOfRemovedMeshes` first.
In Visual Studio and VS Code (`cppvsdbg`), [rendertables.natvis](../../Source/Render/rendertables.natvis) shows an `InstanceTable` as one line per instance.
Tests and tools can run without a host: `PrepareDrawStream` gives the `DrawList`, and `RunDrawList(stream, sink)` decodes it into `SetPipeline / SetMesh / Draw` calls.

Command line, with no window and no input.
Windows needs the Vulkan SDK for DXC when the shaders are built:

```
prismlab_render --caps [--backend vulkan|sdlgpu|direct3d12|sdlgpu-vulkan] [--disable-tier bindless,...]
prismlab_render --preview out.png --shape sphere|plane|cube|torus|cylinder --size 256 --color 0.8,0.3,0.2 --metallic 0 --roughness 0.4
prismlab_render --golden-check Source/Render/Tests/Golden/preview_sphere.png --backend vulkan      # exit 77 = skipped
prismlab_render --scene stress --bench --instances 100000 --frames 200                             # CPU
prismlab_render --scene stress --instances 10000 --frames 60 --animate 1 --screenshot out.png      # GPU
prismlab_render --scene stress --instances 100000 --frames 100 --cull gpu --occlusion on        # GPU culling with Hi-Z occlusion
```

Use `--meshes N` with the stress scene to register N mesh slots (up to 4096) while keeping each instance's shape geometry.
For example, `--meshes 64` creates 64 draws when all of them are visible.
Values from 0 through the primitive shape count keep the default of one mesh per shape.
This option cannot be combined with `--models`.

## One frame, start to finish

The renderer builds each frame as a frame graph (see the next section) and runs it in this order:

1. **Uploads.**
   Only the changed rows of the instance table go to the GPU (a transfer pass).
2. **Particles**, when a particle system is attached: a compute pass simulates them.
3. **Culling.**
   The CPU path culls in the `Forward` prepare job: frustum test, sort, draw stream.
   The GPU path runs four compute kernels instead and draws with one indirect call.
   Both pick a level of detail for each instance.
4. **Forward.**
   The instances are drawn with back-face culling set in the pipeline.
5. **Occlusion, when it is on (off by default).**
   A Hi-Z pyramid is built from the depth, a second culling phase tests the rest of the instances against it, the visibility history is updated, and `ForwardPhase2` draws what survived.
6. **Readback**, when the pixels are wanted: `EndFrame` copies the picture to the CPU.

The sections below follow this order.
Culling, level of detail and back-face culling each have their own section.
On the GPU path with occlusion the passes are `Uploads` -> `Particles` -> `CullPhase1` -> `Forward` -> `HizPass0..2` -> `CullPhase2` -> `UpdateHistory` -> `ForwardPhase2` -> `Readback`.
`HizPass0..2` are compute passes that build up to four pyramid levels each (see "Hi-Z occlusion culling").
`prismlab_render --scene stress --cull gpu --occlusion on --frame-graph` prints it.
The Frame Graph panel of the editor draws the plan of the material preview (compute passes blue, buffers as circle sockets), not that of the stress picture or the Model Viewer; the preview runs without occlusion.

## Frame graph

Source files: [FrameGraph/FrameGraph.h](../../Source/Render/FrameGraph/FrameGraph.h).

A typed frame graph in the declare / compile / execute style, where declaration order is the timeline.
It is generic and has what tile GPUs need.
Passes declare what they touch:

- Colour and depth attachments, with a clear value or "load what is there".
- Sampled reads, a readback, and the transient textures they create.
- For compute and transfer passes: imported buffers, with `ImportBuffer`, `ReadBuffer` and `WriteBuffer`.
- For compute and transfer passes: storage textures, with `ReadStorageTexture` and `WriteStorageTexture`.

`CompileFrameGraph` then does the following:

- Culls passes that do not contribute to an output or a side effect, together with the producers only they needed.
- Validates read-before-write for textures and buffers, and feedback loops.
  Errors name the pass and the resource, and a graph with errors is not executed.
- Derives the barriers the declaration order owes, in `FrameGraph::m_Barriers`.
  They cover read after write, write after read and write after write between different compiled passes.
  SDL GPU inserts the native transitions itself.
  So the list is the plan's own record, used for validation, the debug view and any backend that does insert them.
- Merges adjacent passes with the same attachments into one render pass when the later one loads what the earlier drew.
  This is the mobile rule.
- Plans the transitions every compiled pass needs, in `FrameGraph::m_Transitions` (see "Planned transitions" below).
- Derives each attachment's load op (`LOAD` / `CLEAR` / `DONT_CARE`) and store op.
  `STORE` is chosen only when the result is read later or leaves the graph, so a transient nobody reads again never leaves tile memory.
- Assigns transient textures to pool slots by lifetime.
  Equal format and size with disjoint lifetimes share one slot.
  This is pool reuse, and it works on every backend.
  On native Vulkan the executor also places the slots in one memory block.
  There, slots whose lifetimes do not overlap share bytes (`PlanAliasing`, the `aliasing` tier below).
  The pool persists across frames and releases slots idle for more than 8 frames (`FRAME_GRAPH_POOL_IDLE_FRAMES`, `TrimPool`; [FrameGraph.h](../../Source/Render/FrameGraph/FrameGraph.h#L70)).

`FrameGraphStats` records passes, culled, merged, render passes, copies, attachment bytes (loads plus stores), transient and pool bytes.
It also records `m_CompileOperationCount`, the rows and pool slots compile looked at.
Compile finds writers and readers through one table per resource and keeps free pool slots in lists, so this count grows with the declarations; a test builds 500 passes over 1,000 resources and holds it under a ceiling.
`BuildDebugView(graph)` returns plain data for the editor to draw.
It holds the passes with culled and merged flags.
It holds the resources with their lifetimes and shared slots.
It holds the render passes with each attachment's ops and bytes.
`DescribeFrameGraph(graph)` prints the same as text (`prismlab_render --preview out.png --frame-graph`).
[FrameGraph/FrameGraphExecutor.h](../../Source/Render/FrameGraph/FrameGraphExecutor.h) executes a compiled graph on the Device.
Pool slots become GPU textures.
Each compiled render pass is one device render pass with the planned ops, and the merged passes record their draws in it.
CPU work a pass needs before recording goes in an optional prepare callback: `AddPass(graph, name, setup, prepare, execute)`.
`ExecuteFrameGraph(..., context)` runs the prepare of every surviving pass as one job on `context.m_Jobs` (`RunFrameGraphPrepares`).
It waits for them, then records in plan order on the calling thread.
A culled pass's prepare is never submitted.
Prepares may overlap, so each one writes only what its own recording reads and makes no GPU call.
With no job system they run on the caller in plan order, with the same result.
On the renderer's CPU path the `Forward` prepare does cull, sort and stream, and the `Uploads` pass then copies the row list it built.
The renderer builds its CPU-path frame this way: `Uploads`, `Forward`, plus `Readback` when the pixels are wanted.
`Forward` has an imported colour target and a transient depth.
The preview is exactly one render pass whose only attachment traffic is storing the colour.
`prismlab_render --golden-check` asserts it: 1 pass, width x height x 4 bytes.
Pass kinds are `RENDER`, `COPY` (readback), `COMPUTE` and `TRANSFER`, set with `SetPassType`.
A readback pass records its own copy to a staging buffer at its place in the plan, so it captures the texture as it is at that pass.
The executor then runs the pass's callback and lists the copy in `FrameGraphExecuteResult::m_ReadbackRequests`.
`QueueFrameGraphReadbacks(device, result, pixels)` between `ExecuteFrameGraph` and `EndFrame` attaches a destination to each copy: `pixels[i]` holds the texture as readback `i` saw it (a device-level `QueueTextureReadback` copies any texture at the end of the frame).
A caller that reads one texture may still pass `m_ReadbackTexture` (the last) to `EndFrame`.
A compute or transfer pass is never merged.
The executor opens no render pass for it (`BeginRenderPass` is called only for render passes, [FrameGraphExecutor.cpp](../../Source/Render/FrameGraph/FrameGraphExecutor.cpp#L806)).
A compute callback records its own compute passes (`BeginComputePass`), and the `Uploads` transfer pass runs `FlushUploads`.
`ResolveGraphTexture` / `ResolveGraphBuffer` ([FrameGraph/FrameGraphExecutor.h](../../Source/Render/FrameGraph/FrameGraphExecutor.h)) turn a graph handle into the GPU object inside a callback.
A pass that writes an imported buffer is never culled, because the data outlives the frame.
Buffers are imported only, and there is no transient buffer pool yet.
`R32F` is a texture format for compute-written storage textures, used by the Hi-Z levels.
Not in the graph yet is the material surface-dump pass.
The golden test records the surface dump on its own.
The particle simulation pass writes the particle, live-index, counter and draw-argument buffers (imported), and the forward pass reads them; the quad indices are not listed.
The frame order on the GPU path with occlusion is in the overview above.

### Lifetimes, pool slots and aliasing

A transient texture (made inside the graph, not imported) is alive from the first compiled pass that touches it to the last one ([`ComputeTextureLifetimes`](../../Source/Render/FrameGraph/FrameGraph.cpp#L3141)).
Compiled passes are the merged groups, not the declared passes, so two merged passes count as one position on the timeline.
A readback source is stretched to the end of the frame, so no later user of its memory takes over the slot while the frame still refers to it ([`ExtendLifetimesToFrameEnd`](../../Source/Render/FrameGraph/FrameGraph.cpp#L3170)).

There are two reuse levels, and only the second needs a Vulkan feature.

1. **Pool slots (every backend).**
   `AssignPoolSlots` ([FrameGraph.cpp](../../Source/Render/FrameGraph/FrameGraph.cpp#L3361)) sorts the transients by first use and walks them in that order.
   For each one it first releases the slots whose last user has finished, then takes a free slot of equal description (format and size), or opens a new slot.
   The free slots sit in lists grouped by description, so a lookup does not scan the pool; `m_CompileOperationCount` counts the rows touched and a test holds it under a ceiling for 500 passes over 1,000 resources.
   The pool lives across frames, so a steady frame creates no GPU texture.
2. **Memory aliasing (native Vulkan, `aliasing` tier).**
   Slots of different size cannot share a pool slot, but their lifetimes may still not overlap.
   `PlanAliasing` ([FrameGraph.cpp](../../Source/Render/FrameGraph/FrameGraph.cpp#L323)) places every slot that needs real memory into one block, so that slots alive at the same time never share bytes and the others may.
   The steps:
   - A slot's lifetime is the union of the lifetimes of the textures assigned to it this frame.
   - Slots are sorted by byte size, largest first (ties by slot index), and placed one at a time.
   - Candidate offsets for a slot are 0 and the end of every already placed slot whose lifetime overlaps it; the first candidate, rounded up to the texture's alignment, that overlaps no such slot wins.
   - The block size is the highest end offset (`m_TotalBytes`); the sum of all slot sizes is kept as `m_UnaliasedBytes`, so the saving is one subtraction.
   A slot whose texture is lazily allocated (the `transient` tier) takes no real memory and is left out.
   The executor rebuilds the block and its textures only when the placement changes; a steady frame reuses them ([`PlaceAliasedSlots`](../../Source/Render/FrameGraph/FrameGraphExecutor.cpp#L310)).

When a slot reuses bytes another slot's texture used earlier, the old contents are garbage and the GPU must finish the old user before the new one starts.
`PlanAliasingBarriers` records one hand-off barrier for it at the first pass that uses the new texture: the union of the old users' stages and accesses before, the new use after.
These barriers exist only with planned barriers on (next section).

```mermaid
flowchart LR
    life["lifetimes<br/>first..last compiled pass<br/>per texture"] --> slots["AssignPoolSlots<br/>equal format and size,<br/>disjoint lifetimes share a slot"]
    slots --> alias["PlanAliasing (Vulkan)<br/>largest slot first,<br/>first offset that overlaps<br/>no slot alive at the same time"]
    alias --> block["one memory block<br/>CreateAliasedTexture per slot"]
    alias --> hand["PlanAliasingBarriers<br/>hand-off barrier where bytes are reused"]
```

Cost:
`AssignPoolSlots` is one pass over the transients with list lookups, so it grows with the number of declarations.
`PlanAliasing` compares each slot with the slots placed before it, and finds each offset with one sort and one sweep over the overlapping ones, so it is polynomial in the number of pool slots (not in instances or pixels); the scratch arrays are kept beside the plan and reused, so a warm frame is not expected to allocate (not tested).
Why this and not one texture per use: without it a depth buffer and a Hi-Z level that are never alive together would still each hold memory for the whole frame.
No measurement of the bytes saved is recorded in [Benchmarks/Render.md](../Benchmarks/Render.md); `FrameGraphAliasingPlan` holds both numbers, so a run can print them.

### Planned transitions

A GPU needs to be told when one piece of work must wait for another and how a texture's memory is arranged for its next use.
Without a plan, the safe answer is a full barrier at every pass boundary: wait for everything, flush everything.
The plan can do better, because it knows every use of every resource.

Each use maps to one row of one table, `GetUsageState(FrameGraphUsage)` in [FrameGraph/FrameGraph.cpp](../../Source/Render/FrameGraph/FrameGraph.cpp).
A row is a `ResourceState` ([ResourceState.h](../../Source/Render/ResourceState.h)): the pipeline stages that touch the resource, the access, and the texture layout.
The values follow Vulkan's synchronization2 names, cut down to what the renderer uses.

- depth attachment.
  - Stages: early and late fragment tests.
  - Access: depth read and write.
  - Layout: depth attachment.
- sampled in compute.
  - Stages: compute shader.
  - Access: sampled read.
  - Layout: shader read.
- storage write.
  - Stages: compute shader.
  - Access: storage write.
  - Layout: storage.
- buffer read in render.
  - Stages: draw indirect, vertex input, vertex and fragment shaders.
  - Access: indirect, index, vertex, uniform and storage reads.
  - Layout: none.

Compile step 8 (`PlanTransitions`) walks the compiled passes in order.
For each resource it keeps the union of every use since the last write, and which read stages have already seen that write.
Before a pass it records a `FrameGraphTransition` (resource, before state, after state) when the pass writes, changes the layout, or reads at a stage no earlier transition covered.
A second read at a covered stage records nothing.
Each compiled pass owns a range of rows (`m_FirstTransition`, `m_TransitionCount`); after the last pass, exit rows return imported textures to their outside layout (`TextureLayout::EXTERNAL`).

Example:
the depth prepass writes the depth, then the first Hi-Z level samples it in a compute shader.

```text
transition group 1 texture Depth: depth attachment (stages 0x30, access 0x600) -> shader read (stages 0x80, access 0x10)
```

The rows are plain structs, so the debugger shows them as a table; [FrameGraph/framegraph.natvis](../../Source/Render/FrameGraph/framegraph.natvis) adds a one-line summary per row in Visual Studio and VS Code.
`DescribeFrameGraph` prints them as above.

On native Vulkan the executor records them when `DeviceDesc::m_ShouldUsePlannedBarriers` is set (the default; `PRISMLAB_PLANNED_BARRIERS=0` turns it off): one `vkCmdPipelineBarrier2` per pass for the image and buffer barriers (plus one for the alias memory barriers when slots share bytes), with exact stages, accesses and layouts.
Inside that bracket the device no longer places its own full barrier at a pass boundary, and attachments stay in their attachment layout until the plan moves them.
The switch is on by default; the `*_vulkan_planned` tests run the goldens, the GPU culling test and the occlusion test with it set explicitly, and the `*_vulkan_full_barrier` tests run the goldens with `PRISMLAB_PLANNED_BARRIERS=0` so the full-barrier path keeps matching the stored pictures.
If a planned layout ever disagrees with the layout the backend tracked, the backend keeps its own, counts it (`Device::m_PlannedLayoutMismatchCount`) and those tests fail.
SDL GPU places its own barriers and ignores the switch.

Cost and why.
Planning is one walk over the compiled passes and their resource uses, so it grows with the number of uses and runs at compile time.
At run time the plan replaces a full barrier at every pass boundary (wait for everything, flush everything) and a layout round trip per attachment ([Device.h](../../Source/Render/Device.h#L560)) with `vkCmdPipelineBarrier2` calls per pass (batched by barrier type, none when nothing is needed) that name only the stages and accesses that matter.
Measured on native Vulkan (RTX 4070, 960 x 540, median of 9 runs per side, 2026-12-02, [Benchmarks/Render.md](../Benchmarks/Render.md), "Planned barriers"): frame wall time fell in every scene tried, by 0.3 % to 18.9 %, and GPU time by 2.8 % to 22.5 %.
The largest gain is the scene with GPU culling and occlusion at 20,000 instances (frame wall 0.370 ms with the full barrier, 0.300 ms planned), which has the most pass boundaries.

## Frame preparation on the job system

Source files: [RenderSystems.h](../../Source/Render/RenderSystems.h).

The application owns one `jobs::JobSystem` and hands it down in a `render::RenderContext { .m_Jobs = &jobSystem }`.
No render code starts a thread.
`CullSystem`, `DrawItemSystem`, `SortSystem` and `PrepareDrawStreamSystem` take the context and tables and run their rows with `ParallelFor`.
Their result is identical to the serial functions in [Cull.h](../../Source/Render/Cull.h) for any worker count and steal seed.
`CreateRenderer`, `CreateMaterialPreview` and the editor previews take the same context.
glTF import converts its primitives one job each and decodes images one job each, on the job system passed in `GLTFImportOptions`.
The model is the same for every worker count.
Native Vulkan reports frame-data ring statistics in `FrameStats` and the renderer stats panel.
Each slot shows the peak occupied offset (including alignment), current capacity, and successful rollovers for the latest frame using that slot.
Lifetime peaks cover occupied offset, capacity, and rollovers in a single frame; rollover counts include those across intermediate submits.
Other backends report no frame-data slots.
The viewer benchmark prints the same snapshot, including warm-up and any screenshot frame in its lifetime peaks.

The statistics structs (`FrameStats`, `FrameGraphStats`, `StressDesc`) are reflected:
[UI/StatsPanel.h](../../Source/Render/UI/StatsPanel.h) lists `FrameStats` from the registry, and the editor plots the tagged fields in its trace.
The GPU record structs in [RenderTables.h](../../Source/Render/RenderTables.h) carry the HLSL layout tag.
metagen checks their offsets and sizes at compile time.
`Tests/GPULayoutTests.cpp` checks that the tags exist and that each shader includes the generated structs instead of declaring its own copy.

## CPU frustum culling

Source files: [Cull.h](../../Source/Render/Cull.h), [RenderSystems.h](../../Source/Render/RenderSystems.h).

The CPU path is the default.
`MakeCullView(viewProj, cameraPosition, farDistance, pass)` makes a `CullView`, and `CullInstances(table, view, visibleRows)` tests each instance's bounding sphere against the six frustum planes.
`CullSystem`, `DrawItemSystem`, `SortSystem` and `PrepareDrawStreamSystem` run the same work on the job system and give the same result for any worker count.
The sort key has `KEY_BITS_LOD` (2) bits for the level of detail, so draws of the same mesh and level end up together.
A scene with more than `MAX_CULL_ROWS` instance rows (4194240) is always culled on the CPU, because the GPU path cannot take it.

How the CPU path turns the instance table into draws, in four steps ([Cull.cpp](../../Source/Render/Cull.cpp)):

1. **Cull.**
   The table is a struct of arrays ([RenderTables.h](../../Source/Render/RenderTables.h)).
   `CullInstances` reads only five of them: sphere centre x, y, z, radius and the pass mask, 20 bytes per row ([Cull.cpp](../../Source/Render/Cull.cpp#L156-L160)).
   `core::CullSpheres` tests four or eight spheres per step with SIMD against the six planes and writes the surviving row numbers in row order.
2. **Keys.** `BuildDrawItems` makes one 64-bit key per visible row.
   From the most significant bit down it holds: pass (4 bits), pipeline (8), mesh (12), level of detail (2), material (16) and distance to the camera over the far distance (22 bits, [Cull.h](../../Source/Render/Cull.h#L38)).
   The level of detail comes from `SelectInstanceLOD`.
3. **Sort.** `SortDrawItems` is a stable least-significant-digit radix sort:
   11 bits per pass, 6 passes over the 64 bits, with all six histograms counted in one scan ([Cull.cpp](../../Source/Render/Cull.cpp#L249)).
   Equal keys keep their row order, so the result is deterministic for any worker count.
4. **Stream.** `BuildDrawStream` walks the sorted items.
   Neighbours with the same pipeline, mesh and level (the key without its material and depth bits) become one `DRAW` with an instance count.
   `SET_PIPELINE` and `SET_MESH` words appear only when the state changes, and the first instance is implied by the running total (delta encoding), so a draw is one 32-bit word: operation in the top byte, argument in the low 24 bits ([Cull.h](../../Source/Render/Cull.h#L107-L110)).
   The visible row numbers go out in draw order as the per-draw instance list, 4 bytes per visible instance.

```mermaid
flowchart LR
    table["instance table<br/>struct of arrays"] --> cull["CullInstances<br/>SIMD sphere vs 6 planes<br/>visible rows"]
    cull --> keys["BuildDrawItems<br/>64-bit key + row"]
    keys --> sort["SortDrawItems<br/>radix, 6 passes of 11 bits"]
    sort --> stream["BuildDrawStream<br/>pipeline / mesh / draw words<br/>+ instance row list"]
    stream --> gpu["upload and draw"]
```

Why a key and a radix sort:
one integer sort is cheaper than a comparison sort with a multi-field comparator, and the field order puts the most expensive state change first, so a sorted list changes pipeline least often ([Cull.cpp](../../Source/Render/Cull.cpp#L75-L79)).
Depth sits in the lowest bits, so inside one material the draws come out near to far, which helps early depth rejection.
Cost: the cull is one pass over the table, building keys is one pass over the visible rows, and the sort is 6 passes over them plus six 2,048-entry histograms, so the whole path is linear in the number of instances.
Measured on the stress scene at 100,000 instances (22,549 visible, 5 draws; Intel Core i7-14700KF, 2026-11-01): cull 0.317 ms, keys and sort 0.294 ms, stream 0.017 ms, 0.631 ms CPU in total ([Benchmarks/Render.md](../Benchmarks/Render.md), "CPU"; the cull figure comes from the scalar loop that `CullSpheres` replaced).
The GPU path below skips the keys and the sort.

## GPU-driven culling (compute and indirect draws)

Source files: [GPUCuller.h](../../Source/Render/GPUCuller.h), [Shaders/Cull.hlsl](../../Source/Render/Shaders/Cull.hlsl).

Four compute kernels cull the instance table on the GPU.
They test a sphere against six planes, the same test as `CullInstances`.
They count the visible instances per mesh.
They prefix-sum the counts into one indexed indirect draw per mesh slot.
They scatter the visible rows into that layout.
The visibility test runs once per row and phase: the count kernel keeps each visible row's position in its mesh's bucket (two words per row, bucket and position: 8 bytes, `BUCKET_POSITION_WORDS_PER_ROW` in [GPUCuller.cpp](../../Source/Render/GPUCuller.cpp#L774)), and the scatter kernel only places the row there.
The forward pass then issues all draws with one `DrawIndexedIndirectCount` (`vkCmdDrawIndexedIndirectCount` on native Vulkan with the `indirect-count` tier, `SDL_DrawGPUIndexedPrimitivesIndirect` on SDL GPU).
The CPU never sees the visible set, and only a few hundred bytes of counters come back for the statistics.

Kernel by kernel ([Shaders/Cull.hlsl](../../Source/Render/Shaders/Cull.hlsl#L1-L35)).
A bucket is one (level of detail, mesh slot) pair: `bucket = level * meshSlotCount + mesh slot`, so there are `meshSlotCount * 4` buckets.
One storage buffer holds the state: a count per bucket, an offset per bucket, then the total, the frustum count, the not-occluded count and the draw count.

1. `CSReset` zeroes the counters.
2. `CSCount` runs one thread per instance row, 64 threads per group.
   It runs the visibility test of the current mode (frustum only; occlusion phase 1; occlusion phase 2), picks the level of detail, and takes the next position in the row's bucket with one atomic add.
   It stores bucket and position for the row.
   With the `wave-ops` tier `CSCountWave` does one atomic per distinct bucket and wave: the lanes of a bucket take a consecutive range.
3. `CSOffsets` runs one group of 256 threads.
   Each thread sums a run of consecutive buckets.
   A Hillis-Steele scan in group-shared memory (8 steps for 256 threads) turns the sums into exclusive prefix sums of rows and of non-empty draws.
   Each thread then writes the offset of its buckets and, for every non-empty bucket of a valid mesh, one indexed indirect draw: the index range of that level, the bucket's count as instance count, and the bucket's offset as first instance.
   Draws are compacted in bucket order, the tail gets zero-instance draws, and the draw count is written for `vkCmdDrawIndexedIndirectCount`.
4. `CSScatter` runs one thread per row, with no second visibility test: it writes the row number at `offset[bucket] + position`.

```mermaid
flowchart LR
    rec["cull records<br/>sphere, mesh, pass mask"] --> count["CSCount<br/>visible? level? atomic position<br/>per row: bucket + position"]
    count --> offs["CSOffsets (1 group)<br/>prefix sum of bucket counts<br/>compact indirect draws + draw count"]
    count --> scat["CSScatter<br/>row to offset + position"]
    offs --> scat
    offs --> draw["DrawIndexedIndirectCount"]
    scat --> draw
```

The order of rows inside a bucket is not deterministic (atomics), the set of rows per mesh is, and the tests compare the sets.
Cost: `CSCount` and `CSScatter` are one thread per instance, and each visible row costs one atomic add (or one per bucket and wave).
`CSOffsets` works on `meshSlotCount * 4` buckets in one group, so it depends on the number of meshes, not of instances.
Why a count, scan and scatter instead of appending rows to a list: the scan gives each mesh a contiguous range of the row list and one indirect draw per mesh, so the CPU issues one call and the vertex shader finds its instances by `first instance`.
Measured at 100,000 instances (RTX 4070, Vulkan, 2026-11-01): the CPU spends 0.017 ms per frame on the GPU path against 0.636 ms on the CPU path, and the frame wall time is 0.972 ms against 1.470 ms; at 1,000,000 instances 13.168 ms against 6.503 ms ([Benchmarks/Render.md](../Benchmarks/Render.md), "GPU-driven tier").
It is a capability tier, and the CPU path is the default:

```cpp
render::EnableGPUCulling(renderer, shaderDir);               // creates the compute pipelines; false = not available
renderer.m_CullMode = render::CullMode::AUTO;                // CPU (default), GPU, or AUTO: GPU from 30000 instances (it stays on the GPU down to 24000), when `EnableGPUCulling` succeeded
const render::GPUCullingProbe probe = render::ProbeGPUCulling(device, shaderDir);   // supported / recommended / reason
```

`prismlab_render --scene stress --cull cpu|gpu|auto` runs either path.
`auto`, the default, follows the probe (`ChooseCullMode`): the GPU path on mobile, `CullMode::AUTO` on desktop, the CPU path where it is not recommended.
`prismlab_render_gpu_cull_gpu_tests` checks that the GPU visible set equals the CPU one, also for the two occlusion phases when the depth test hides nothing.
[Benchmarks/Render.md](../Benchmarks/Render.md) covers what SDL GPU can and cannot express.
It also has the numbers at 10k to 1M instances and the instance count at which the GPU path pays.
The probe recommends the GPU path wherever the compute pipelines are created and the device has indirect draw, mobile platforms included; the only mobile measurement is one Pixel 6 Pro (ARM Mali GPU) at 10,000 instances (2026-12-13, older commit), where it was 3.6x faster in wall time than the CPU path ([Benchmarks/Render.md](../Benchmarks/Render.md)); other mobile GPUs are untested.

## Hi-Z occlusion culling (off by default)

Source files: [Occlusion.h](../../Source/Render/Occlusion.h), [Shaders/Hiz.hlsl](../../Source/Render/Shaders/Hiz.hlsl), [Shaders/Cull.hlsl](../../Source/Render/Shaders/Cull.hlsl).

Two-phase occlusion on top of the GPU-driven tier (`renderer.m_Occlusion.m_IsEnabled = true`, `prismlab_render --scene stress --cull gpu --occlusion on`):

1. **Phase 1** culls with the frustum and keeps only the instances that were drawn last frame, using a per-row visibility history buffer.
   The forward pass draws them and writes the depth.
2. The depth is reduced to a pyramid by `HizPass0`, `HizPass1` and `HizPass2`, each a compute dispatch that writes up to four levels (`HIZ_LEVELS_PER_PASS`; 12 levels at most, `HIZ_MAX_LEVELS`).
   Each texel holds the farthest depth of a 2x2 block of the level below; level 0 reads the depth buffer with one gather.
   Level 0 is half the depth resolution, and the pyramid stops at 1x1 or after 12 levels.
   A dispatch follows the single-pass downsampling scheme: one 8x8-thread group reduces a 32x32 tile of its first level to 4x4 texels of its fourth, the first three levels in registers and the last through group-shared memory, so no barrier or atomic sits between the levels ([Shaders/Hiz.hlsl](../../Source/Render/Shaders/Hiz.hlsl#L1-L16)).
   Each pass reads the depth buffer (pass 0) or the last level of the pass before.
   Sizes that are not a power of two are handled, and the edge block is smaller.
   The levels are separate `R32F` transient textures of the frame graph.
   SDL GPU cannot bind one mip of a texture as a sampler while another is a storage target.
3. **Phase 2** tests every other instance inside the frustum against the pyramid.
   The eight corners of the box around the bounding sphere are projected.
   The level is the finest one that covers the rectangle with at most 2x2 texels.
   When the pyramid is cut short ("Most pyramid levels"), a large sphere would read every texel under it; past `HIZ_MAX_SAMPLES_PER_AXIS` (4) texels per axis it counts as visible instead, which bounds the work per thread.
   The sphere is hidden when its nearest depth is behind the farthest stored depth plus `HIZ_DEPTH_BIAS`.
   A second forward pass loads colour and depth and draws what survived.
4. `UpdateHistory` re-tests every instance with the final pyramid and stores the result for the next frame.
   It also counts frustum-visible and hidden instances for the statistics.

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

Cost:
two culling phases, the history update, three pyramid dispatches and a second forward pass.
The second forward pass loads colour and depth again and the depth is stored once for the pyramid; the frame graph plans both, and `--frame-graph` prints the attachment bytes.
Measured on the stress scene at 1280 x 720 (RTX 4070, 2026-11-07, [Benchmarks/Render.md](../Benchmarks/Render.md), "Hi-Z occlusion culling"): at 1,000,000 instances the GPU frame fell from 6.463 ms to 2.274 ms because 16.3 M triangles were drawn instead of 63.9 M; at 100,000 instances the gain was 14 % (0.977 to 0.842 ms).
That table predates the three-dispatch pyramid build: it counts 14 compute passes (eleven pyramid levels, two culling phases and the history update), so its pass column is older than the code, while the triangle and time columns are what it measures.
Why two phases and a history: a depth pyramid needs depth, and depth needs drawing.
Drawing last frame's visible set first gives this frame's own depth to test against, and the second phase draws only what that depth does not hide.

Why it is conservative:
an instance is dropped only when it is behind depth that this frame's phase 1 drew.
So a camera that moved or an object that appeared cannot make it disappear wrongly.
The history decides only how much work phase 1 and phase 2 share.
The first frame has an empty history.
Phase 1 draws nothing and there is no depth to hide anything behind, so phase 2 draws everything in the frustum.
The next frame draws that set in phase 1 and already hides what its depth covers.
From the third frame of a static view on, the history holds only visible instances.
An instance drawn in phase 1 that is hidden by this frame's depth is still drawn once, and leaves the history.
Limits:

- The occlusion test is for opaque geometry.
  No alpha-tested or transparent occluders exist yet.
- The bounding sphere is conservative but loose, so the culled share is below the ideal.
- A box that reaches the camera plane is never culled.
- Instances drawn in phase 1 that turn out hidden are still drawn once.
  They leave the history for the next frame.
- Two forward passes cost a depth store and two attachment loads.
  The frame graph plans them: see the attachment bytes in `--frame-graph`.

`prismlab_render_occlusion_gpu_tests` runs on every backend.
It draws a wall of cubes over a field of spheres while the camera turns, with and without occlusion.
The test requires:

- Every pyramid level the compute kernel builds equals the CPU's byte for byte, at odd and even depth sizes.
- The pictures match, so nothing visible was culled.
- Frame 0 draws everything in the frustum.
- Repeated frames from the third of a static view satisfy drawn + occluded = frustum-visible.
- Every later frame has occluded instances.

[Tests/OcclusionTests.cpp](../../Source/Render/Tests/OcclusionTests.cpp) tests the maths host-free.
It covers pyramid sizes and texels on odd sizes, level choice and projection.
A randomised check shows that "hidden" means behind every depth pixel of the rectangle.
Numbers: [Benchmarks/Render.md](../Benchmarks/Render.md).

## Level of detail

Source files: [Shaders/Cull.hlsl](../../Source/Render/Shaders/Cull.hlsl), [GPUCuller.h](../../Source/Render/GPUCuller.h), [Cull.h](../../Source/Render/Cull.h), [MeshOptimize.h](../../Source/Render/MeshOptimize.h).

A mesh can carry up to three simplified index ranges behind the full mesh (`MAX_GPU_LOD_COUNT` is 4, the full mesh included).
The importer makes them when asked (`--lods N`, `MeshOptimizeOptions::m_LodCount`; the model showcase asks for three), see "Mesh optimisation" below.
By default a model has the full mesh only.
Each instance takes the coarsest level whose error, projected to the screen, stays under a limit in pixels.
A limit of 0 means always the full mesh.
The CPU path chooses the level in `SelectInstanceLOD`, with the limit `Renderer::m_CpuLodMaxErrorPixels`.
The GPU path chooses it in the count kernel (`SelectLevel` in `Shaders/Cull.hlsl`), with the limit `m_GpuCuller.m_LodMaxErrorPixels`.
Both default to `LOD_MAX_ERROR_PIXELS` (1 pixel), and the editor scales both with its thermal policy.
On the GPU every mesh slot has one bucket per level (`GPUCullBucketCount`), and each bucket with instances becomes one indirect draw.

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

`render::Device` is one API over two backends.
Every command is a free function that switches on `Device::m_Backend`.
The commands include `BeginRenderPass`, `BindGraphicsPipeline`, `PushVertexUniforms`, `DrawIndexed`, `DrawIndexedIndirectCount`, `BeginComputePass`, `Dispatch` and others.
Resources are named by the same generational handles on both.
The native objects of a resource live in arrays indexed by its pool slot.

- **Native Vulkan** (`--backend vulkan`): our own Vulkan 1.3 backend ([Vulkan/VulkanDevice.cpp](../../Source/Render/Vulkan/VulkanDevice.cpp), [Vulkan/VulkanCommands.cpp](../../Source/Render/Vulkan/VulkanCommands.cpp)).
  Entry points are loaded at run time through SDL's Vulkan loader, and memory comes from VulkanMemoryAllocator.
- **SDL GPU** (`--backend sdlgpu`, `direct3d12` or `sdlgpu-vulkan`):
  SDL3's GPU API, with Direct3D 12 on Windows and Vulkan elsewhere.

What each one lacks:

- SDL GPU has one frame slot.
- SDL GPU has only pool reuse of frame-graph textures, not placed-resource aliasing.
- SDL GPU places its own barriers, so it ignores the planned barriers.
- SDL GPU draws every mesh slot with its indirect call (empty ones have zero instances), where native Vulkan compacts the draws with `indirect-count`.
- SDL GPU updates the particle live counter with one atomic add per live particle, where native Vulkan can add once per wave (`wave-ops`).
- SDL GPU has no bindless tables, so the model showcase, whose textures need them, is not drawn there.
- SDL GPU cannot bind one mip of a texture as a sampler while another is a storage target, so the Hi-Z levels are separate textures.
- Native Vulkan needs a device with the features listed under "Choice at start-up".
  Without one, the automatic choice falls back to SDL GPU, and a run that names native Vulkan fails.
- Native Vulkan does not use `local-read` yet: the tier is probed and reported only.
- Native Vulkan keeps its resource tables in `std` containers on the global heap, outside the passed-down allocator.

### Choice at start-up

With no `--backend` and `CreateDevice(device, {})`, native Vulkan is used when the probe finds a Vulkan 1.3 device with these features:

- dynamic rendering
- synchronization2
- timeline semaphores
- maintenance4
- indirect draws with a first instance (`drawIndirectFirstInstance`)

Otherwise SDL GPU is used, and `--caps` prints why.
SDL stays in charge of the window, input and the Vulkan loader on every platform.

### Frames

A device counts its frames and keeps one or two frame slots ([FrameSlots.h](../../Source/Render/FrameSlots.h)).
`DeviceDesc::m_FrameSlotCount` (`--frame-slots`) asks for the count, and one is the default.
`PRISMLAB_FRAME_SLOTS` overrides the count for every device.
SDL GPU keeps one slot.
`EndFrame` waits for the GPU with any slot count, so one frame is in flight.
On native Vulkan each slot has its own command pools, per-frame descriptor pools and range of timestamp queries, and `BeginFrame` starts over only those of its slot.
Each slot also has its own upload ring and frame-data ring, with its own uniform sets over the latter, so a frame does not write into the rings that another slot's frame reads.
Each further slot adds an upload ring (`UPLOAD_RING_BYTES`) and a frame-data ring (`FRAME_DATA_RING_BYTES`, 8 MiB until it grows).
The first command buffer of every frame begins with a full memory barrier, so the GPU finishes the earlier frames' accesses first.

### Binding

Both backends use SDL GPU's slot convention, so one SPIR-V blob runs on both.

- Vertex shader: textures and storage buffers in set 0, uniforms in set 1.
- Fragment shader: sets 2 and 3.
- Compute:
  sampled textures and read-only buffers in set 0, read-write storage textures and buffers in set 1, uniforms in set 2.

#### The bindless heap (native Vulkan, `bindless` tier)

With the tier, the backend makes one descriptor set at start-up and never writes a descriptor set per draw.
The set is set 0 of the bindless pipeline layout and holds three runtime arrays ([VulkanDevice.cpp](../../Source/Render/Vulkan/VulkanDevice.cpp#L524-L562), [Shaders/BindlessCommon.hlsli](../../Source/Render/Shaders/BindlessCommon.hlsli#L30-L32)):

- binding 0: sampled images, `BINDLESS_TEXTURE_CAPACITY` (4096) entries
- binding 1: samplers, 4096 entries
- binding 2: storage buffers, `BINDLESS_BUFFER_CAPACITY` (4096) entries

The bindings are `PARTIALLY_BOUND` (unused entries stay empty) and `UPDATE_AFTER_BIND` (an entry can be written while earlier frames still use the set), and are visible to every shader stage.

How a resource gets in:
when a texture or storage buffer is created, a heap index comes from `OffsetAllocator`, a vendored allocator with O(1) allocate and free ([VulkanDevice.h](../../Source/Render/Vulkan/VulkanDevice.h#L381-L384)), and the descriptor is written at that index.
The shader samples texture `i` with sampler `i`.
The index goes back only after the frame's wait (see "Resource caps and lifetimes").

How a draw uses it: the heap is bound once per pipeline.
The per-draw information is at most 128 bytes of push constants (`PUSH_CONSTANT_BYTES`, [Device.h](../../Source/Render/Device.h#L83)): the heap indices of the instance, material and frame tables, or with the `buffer-address` tier their 64-bit addresses, plus the material count, the environment's heap indices and the frame's view-projection matrix (`BindlessPushConstants`, 112 bytes).
The vertex shader reads the instance row it is given and loads its transform and material id from the instance table; the pixel shader loads the material, whose texture indices select entries of the heap, with `NonUniformResourceIndex` because neighbouring pixels may use different materials.

```mermaid
flowchart LR
    create["CreateTexture / CreateBuffer"] --> idx["OffsetAllocator<br/>heap index"]
    idx --> heap["heap set 0<br/>images[4096] samplers[4096]<br/>buffers[4096]"]
    push["push constants<br/>(128 bytes max)<br/>table indices or addresses"] --> vs["vertex shader<br/>instance row, transform,<br/>material id"]
    heap --> vs
    vs --> ps["pixel shader<br/>material, textures by index"]
    heap --> ps
```

Cost and why:
a draw binds no descriptor set and writes none, so recording is a push-constant write plus the draw, and a GPU-driven indirect draw can use any material's textures with one pipeline.
The price is a fixed capacity: a texture created while the heap is full is logged once and gets no index (`m_TexturesWithoutBindlessIndex`), and the feature set needed is descriptor indexing with runtime arrays, partially bound, non-uniform sampled-image indexing and update-after-bind, 64-bit integers, 128 bytes of push constants, and descriptor limits that hold 4096 images, 4096 samplers and 4096 buffers (the probe of the tier).
Without the tier the backend uses the cached per-stage sets below, and SDL GPU has no bindless tables at all.

#### Descriptor sets and uniform data (native Vulkan)

The native backend writes a descriptor set once per tuple of resources, such as textures with their samplers, and reuses it every frame.
The sets are kept in a table of fixed capacity ([DescriptorSetCache.h](../../Source/Render/DescriptorSetCache.h), `CACHED_DESCRIPTOR_SETS`); when it or its pool is full, the set unused longest is freed.
A destroyed buffer, texture or sampler is only listed; one sweep over the table, before the next lookup or at `BeginFrame`, removes the sets of all of them.
A set the recording frame has bound is never freed or rewritten before the GPU has finished that frame: when one frame binds more distinct sets than the cache holds, the rest come from the per-frame pools of its frame slot, which the slot's next `BeginFrame` resets.
`Device::m_DescriptorSetCacheHitsThisFrame` and `m_DescriptorSetCacheMissesThisFrame` count the lookups.
It binds a stage's resource set again only when a bound handle or the pipeline changes, a bound resource is destroyed, or a new pass or command buffer begins.
A uniform push is a copy into the frame-data ring of the frame's slot plus a dynamic offset.
When a frame's pushes do not fit, the ring grows ([FrameDataRing.h](../../Source/Render/FrameDataRing.h): doubled up to `MAX_FRAME_DATA_RING_BYTES`) and stays that large: the uniform slots keep their offsets and data, the sets over the ring are written anew, and the old ring goes after the frame's wait.
Only the ring of the frame's slot is replaced.
If it cannot grow, it is replaced by a fresh ring of the same size with every stage's uniform slot data packed at its start.
Between two waits it does that at most `MAX_FRAME_DATA_ROLLOVERS` times; a pass that begins after a rollover submits the recorded work and waits, which frees the replaced rings and restarts the count.
Only when that fails too is the push logged, the draws and dispatches that would read the slot skipped, and `EndFrame` false.
Compute storage textures rest in the `GENERAL` layout on native Vulkan.
These are the textures with `TextureDesc::m_IsComputeWritable`, such as the Hi-Z levels.
Compute writes them and later passes sample them without a transition.
Sampled depth (shadow maps, the Hi-Z source) rests in `SHADER_READ_ONLY_OPTIMAL` between its depth passes.
Textures sampled with another filter or wrap than their own bind an explicit `SamplerHandle`.
This is the case for glTF samplers in the model viewer.
The calls are `CreateSampler` and `BindFragmentTextures` with samplers.
CPU memory of the native backend comes from `DeviceDesc::m_Allocator`.
The driver and VMA get it through `VkAllocationCallbacks`.
The bindless slot allocators (OffsetAllocator, a documented local patch) and the backend state use it directly; the resource tables are `std` containers on the global heap.

### Resource caps and lifetimes

Resource caps ([Device.h](../../Source/Render/Device.h)):
textures and buffers are capped by the bindless heap (`BINDLESS_TEXTURE_CAPACITY`, `BINDLESS_BUFFER_CAPACITY`, 4096 each), graphics pipelines at 256 (one per compiled material, plus the renderer's own) and compute pipelines at 64.
The caps size CPU arrays only (under 1 MiB per device, estimated from the struct sizes; not measured); GPU memory is used only by resources that exist.

Lifetimes:
a destroyed image, buffer or pipeline is queued and freed after the frame's wait (`DeferredDestroy`), and its bindless heap slot goes back with it.
A slot freed at once could be taken by a texture created later in the same frame, which would rewrite a descriptor that recorded commands still read.
A submission moves its queue's timeline value on only once `vkQueueSubmit2` accepted it, so no wait is left on a value nobody signals.
When a wait for the GPU fails (device lost), the device is treated as lost: the deferred destroys stay queued, no new frame begins, and `DestroyDevice` frees them after `vkDeviceWaitIdle`.
GPU timer queries are read with their availability; a scope whose end was never written (cut by an async-compute section, or nested too deep) is left out instead of blocking the read.

### Capability tiers of the native backend

The native backend probes its tiers per device.
Each has a fallback.
`--disable-tier <name>[,...]` (or `all`) forces the fallback, so the tests can compare both paths:

- `bindless`.
  - Probe:
    descriptor indexing (runtime arrays, partially bound, non-uniform sampled-image indexing, update-after-bind), 64-bit integers, 128 bytes of push constants and the descriptor limits above.
  - With the tier:
    one global descriptor heap of sampled images, samplers and storage buffers; every texture and storage buffer gets its heap index once at creation; the stress scene's forward pass binds no per-draw sets and names its tables in push constants ([Shaders/ForwardBindless.hlsl](../../Source/Render/Shaders/ForwardBindless.hlsl)).
    While no material of the table has a normal map, the forward pass binds the `*NoTangent` entries of the same file instead: a vertex layout without the tangent attribute and no tangent interpolant (`Renderer::m_HasNormalMaps`, recomputed whenever the material table is uploaded).
    The environment pipeline always keeps the tangent.
  - Fallback: per-stage descriptor sets (cached).
- `buffer-address`.
  - Probe:
    buffer device address + 64-bit integers in shaders, and the bindless tier.
  - With the tier:
    the bindless forward pass reads the instance, material and frame tables through GPU addresses.
  - Fallback: heap indices.
- `indirect-count`.
  - Probe: `drawIndirectCount`.
  - With the tier:
    GPU culling compacts the non-empty draws and writes the draw count; `vkCmdDrawIndexedIndirectCount` draws exactly that many.
  - Fallback:
    every mesh slot is drawn; the empty ones have zero instances (as on SDL GPU).
- `local-read`.
  - Probe: `VK_KHR_dynamic_rendering_local_read`.
  - With the tier: probed and reported; the frame graph does not use it yet.
  - Fallback: separate render passes.
- `transient`.
  - Probe: a lazily allocated memory type.
  - With the tier:
    frame-graph attachments that are never loaded, stored, sampled or read back get transient usage and lazily allocated memory (on a tile GPU they can stay on chip).
  - Fallback:
    ordinary device memory (desktop GPUs have no lazy memory type).
- `aliasing`.
  - Probe: always (a tier so it can be turned off).
  - With the tier:
    frame-graph pool slots that need memory are placed in one memory block; slots whose lifetimes do not overlap share bytes ([FrameGraph/FrameGraph.h](../../Source/Render/FrameGraph/FrameGraph.h) `PlanAliasing`).
  - Fallback: one allocation per pool slot.
- `async-compute`.
  - Probe: a compute-only queue family.
  - With the tier:
    the GPU culling phases that read no depth pyramid of this frame (frustum only, occlusion phase 1) are submitted on the compute queue; timeline semaphores order them between the uploads and the draws.
    Phase 2, the history and the Hi-Z levels stay on the graphics queue, which has just written the depth they read.
  - Fallback: the frame's command buffer.
- `timestamps`.
  - Probe: timestamp support on graphics and compute.
  - With the tier:
    GPU time of every frame in `Device::m_LastFrameGpuMilliseconds` (named scopes in `Device::m_LastFrameGpuTimings`), the profiler plot "gpu frame ms" and the `--scene stress` GPU run.
  - Fallback: CPU wall time only.
- `pipeline-cache`.
  - Probe: always.
  - With the tier:
    `VkPipelineCache` loaded from and saved to the user's preference folder (checked against the device's cache UUID).
  - Fallback: no cache file.
- `debug-labels`.
  - Probe: `VK_EXT_debug_utils`.
  - With the tier:
    object names and pass labels for RenderDoc and the validation layer.
  - Fallback: none.
- `wave-ops`.
  - Probe: basic and ballot subgroup operations in compute shaders.
  - With the tier:
    the particle simulation adds to its live counter once per wave.
  - Fallback: one atomic add per live particle (as on SDL GPU).

Set `PRISMLAB_VULKAN_VALIDATION=1` to load the Khronos validation layer when it is installed.
Messages go to the log and are counted; `GetValidationMessageCount(device)` reads the count, so a test can fail on it.
At device creation the log names the layer and its version; `IsValidationActive(device)` says the layer is loaded with its message callback. `prismlab_render_validation_probe_vulkan` records a buffer of size 0 and an unsynchronized write-after-write and expects the layer to report both, and to report nothing for the same writes with a barrier, so a count of 0 elsewhere means nothing was reported by a layer that was running.

## Shaders

[Tools/CompileShaders.py](../../Tools/CompileShaders.py) compiles every `Shaders/*.hlsl` with DXC into `.dxil` and `.spv` (Vulkan 1.1 target; the entries marked `vulkan1.3` (the bindless, buffer-address, wave-operation, particle, canvas, pre-rotation and MSDF text shaders) are SPIR-V only) beside the executable.
Unless `--dxc` or `PRISMLAB_DXC` names one, it looks for DXC in the Vulkan SDK first, because only that build emits SPIR-V.
On Windows it signs DXIL with the `dxil.dll` beside DXC, else the one of the Windows SDK; other hosts keep the DXIL as DXC writes it.
When DXC is missing the build passes `--allow-missing`, so it prints SKIP and exits 0 (unless `PRISMLAB_REQUIRE_DXC` is ON); a machine without the SDK still builds and the GPU tests report SKIP.
With `PRISMLAB_REQUIRE_DXC` the device limit and frame prepare programs also fail a section that finds no shader blob; without it they exit with the skip code.
Entry points are declared in the HLSL header as `// shader: VSMain vs`.
GPU record structs are never copied into a shader: the C++ structs tagged `.Hlsl = true` (`InstanceGPU`, `InstancePackedGPU`, `MaterialGPU`, `CullRecordGPU`, `MeshRecordGPU` in [RenderTables.h](../../Source/Render/RenderTables.h), `DrawIndexedArguments` in [Device.h](../../Source/Render/Device.h)) are written by metagen to `GpuStructs.generated.hlsli` in the build folder, and `Forward.hlsl`, `ForwardPacked.hlsl`, `ForwardEnvironment.hlsl`, `Cull.hlsl` and `Particles.hlsl` `#include` it (the build passes that folder with `CompileShaders.py --include-dir`).
Shader members keep the C++ names (`instance.m_Row0`).
One reader, [ShaderBlobs.h](../../Source/Render/ShaderBlobs.h) (`ReadShaderBlob`, `ReadShaderBlobForBackend`), loads every compiled blob for the renderer, culler, particles, model viewer and text.
Each of them reads only the format the device's backend takes (`UsesSPIRVShaders`); the forward renderer passes that to `LoadShaderBlobs`.
`Forward.hlsl` is the fixed shader, used when no compiled material is bound.

### Two tiers: precompiled shaders and graphs compiled on the device

#### Tier 1: fixed shaders, precompiled

The fixed renderer, viewer and preview shaders (`Source/Render/Shaders/*.hlsl`) are compiled to SPIR-V by DXC on the build machine and packaged with the app.
The device does not compile them at startup.

- Android: in `Assets/shaders/` of the APK.
  When `--shaders` is omitted, `Tools/Android.py build` runs the native build, then `Tools/CompileShaders.py --spirv-only`.
  Without DXC it warns, then stops with an error because the PreRotation blobs are missing (an APK without them shows a black screen in landscape).
  With `--shaders`, it copies that folder.
- OpenHarmony: in `resources/rawfile/shaders/` of the HAP.
  `Tools/OHOS.py app` requires `--shaders`, the shader folder of a desktop build of the same commit.

#### Tier 2: material graphs, compiled on the device

An edited MaterialX graph lowers to HLSL, which the vendored `glslang` compiles in process to SPIR-V on Android and OpenHarmony (and on desktop when DXC is absent).
A package may also carry shaders precompiled on the desktop (`preview_cache`), which the editor looks up through `ReadPackagedPreviewShader`.
`Tools/OHOS.py app` generates that cache; `Tools/Android.py` does so only with `--shaders`.

### Vulkan binding attributes (`[[vk::binding(0, 2)]]`)

Example, from [Cull.hlsl](../../Source/Render/Shaders/Cull.hlsl): `[[vk::binding(0, 2)]] ConstantBuffer<CullParameters> g_CullParameters : register(b0, space2);`.
The `register(b0, space2)` part is the Direct3D 12 address: register 0 of class b (constant buffer) in register space 2.
The `[[vk::binding(0, 2)]]` part is the Vulkan address: binding 0 of descriptor set 2.
Only DXC reads the attribute, and only when it writes SPIR-V.
For DXIL it is ignored.

SDL GPU fixes the Vulkan descriptor set layout, so the shader must put every resource in the set and binding SDL will bind it to:

| Stage | Set 0 | Set 1 | Set 2 | Set 3 |
|---|---|---|---|---|
| Vertex | sampled textures, then storage textures, then storage buffers | uniform buffers | | |
| Fragment | | | sampled textures, then storage textures, then storage buffers | uniform buffers |
| Compute | sampled textures, read-only storage textures, read-only storage buffers | read-write storage textures, read-write storage buffers | uniform buffers | |

Source: SDL documentation, `SDL_CreateGPUShader` and `SDL_CreateGPUComputePipeline`.
Bindings inside a set count up in the order of the row.

Without the attribute, DXC with `-spirv` maps the register space to the descriptor set and the register number to the binding.
So `register(b0, space2)` becomes set 2, binding 0 by itself.
The collision case is two register classes sharing one space and number, for example `t0` and `u0` in `space0`, or `b0` and `t0`.
SPIR-V has one binding number per set, so they collide.
DXC's `-fvk-b-shift`, `-fvk-t-shift`, `-fvk-s-shift` and `-fvk-u-shift` options add a per-class offset to the binding to separate them.
Our shaders avoid the collision by using the register spaces SDL uses for HLSL, so the numbers are already right.

A comparison showed that compiling `CSCount` and `CSScatter` of `Cull.hlsl`, and `VSMain` and `PSMain` of `Forward.hlsl`, with and without the `[[vk::binding]]` attributes gave byte-identical SPIR-V.
The DXC options are the same.
So in the shaders that SDL GPU binds the attributes only document the mapping.
They would matter there only where one space holds two register classes with the same number, or where SDL's order differs from the register numbers; no such shader has that case.
The SPIR-V-only bindless shaders ([BindlessCommon.hlsli](../../Source/Render/Shaders/BindlessCommon.hlsli)) have no `register`, so for them the attributes are the only mapping.
The generated material wrapper in `MaterialProgram.cpp` also uses `[[vk::combinedImageSampler]]`, a different attribute that merges a texture and its sampler into one SPIR-V combined image sampler.

SDL GPU takes SPIR-V on Vulkan, so Android uses the same blob as desktop.
The target is Vulkan 1.1 (`-fspv-target-env=vulkan1.1`), again except the `vulkan1.3` entries, which only the native Vulkan backend loads.

## Multisample anti-aliasing

Source files: [SampleCount.h](../../Source/Render/SampleCount.h).

`CreateRenderer(..., requestedSampleCount)` asks for MSAA.
`ChooseSampleCount` takes the largest count the device supports that is not above the request (`Capabilities::m_AttachmentSampleCounts`, colour and depth targets alike), so a device without MSAA gets one sample.
The renderer keeps its count for its life (`Renderer::m_SampleCount`): every pipeline it draws with is made for that count, the pipeline of a compiled material (`MaterialProgram::m_SampleCount`) and the particles (`CreateParticles(..., sampleCount)`) included.
Libraries default to one sample, so tests and golden images stay exact.
The views a person looks at ask for `DEFAULT_VIEW_SAMPLE_COUNT` (4, which every Vulkan device supports for colour and depth): the editor's stress view and material preview.
`prismlab_render --preview` and `--scene stress` draw one sample unless `--msaa 1|2|4|8` asks for more, so their benchmarks and pictures stay comparable with runs measured before MSAA.

With more than one sample the forward pass draws into a multisampled colour and depth of the frame graph (`FrameGraphTextureDesc::m_SampleCount`), and the colour is resolved into the renderer's single-sample target when the render pass ends (`FrameGraphAttachmentDesc::m_ResolveTarget`):

- Native Vulkan resolves through the resolve attachment of dynamic rendering (average of the samples); SDL GPU through the `RESOLVE` store op.
- The samples are not stored:
  colour and depth are transient attachments, so on native Vulkan with the `transient` tier they get lazily allocated memory and a tile GPU keeps them in tile memory.
  Only the resolved picture is written; `--frame-graph` shows the counts (`samples 4`) and the attachment bytes.
- The frame graph refuses (`SAMPLE_COUNT_MISMATCH`) the attachments of one pass with different counts, a resolve that is not from multisampled into single-sample of the same format and size, and a multisampled texture that a pass samples, reads as storage or reads back.
  Pool slots are shared only between textures of the same count.
- Hi-Z occlusion culling reads a single-sample depth.
  Under MSAA on native Vulkan, the first forward pass of the two-phase path resolves its multisampled depth with `ResolveMode::MAX` into a single-sample depth (`FrameGraphAttachmentDesc::m_ResolveMode` on the depth attachment), and the pyramid is built from that.
  Depth is forward Z (0 near, 1 far), so MAX keeps the farthest sample of each pixel and the pyramid stays conservative; `SAMPLE_ZERO` or `MIN` would cull objects that show through the other samples.
  The second phase loads the multisampled depth, so with occlusion its samples are stored between the phases.
- MAX is optional in Vulkan (only `SAMPLE_ZERO` is required of `supportedDepthResolveModes`); `Capabilities::m_SupportsDepthResolveMax` says whether the device has it, and the Vulkan device logs the modes at start-up.
  SDL GPU can neither sample nor resolve a multisampled depth.
  There, and on a Vulkan device without MAX, a multisampled renderer culls with the frustum only and logs that once.
- Without occlusion the depth is not resolved, and its samples stay in tile memory like the colour's.

The model viewer draws with one sample.
Golden images are drawn with one sample: where an edge pixel lands depends on the device's sample positions.

## Compiled materials

Source files: [MaterialProgram.h](../../Source/Render/MaterialProgram.h).

A material graph becomes pixels in four steps:

1. `material::Lower` + `Optimize` give the IR.
2. `EmitHLSL` gives the material text.
3. [MaterialProgram.cpp](../../Source/Render/MaterialProgram.cpp) adds the renderer's wrapper: vertex shader, lighting and a surface-dump entry.
4. `material::ShaderService` compiles it with DXC into DXIL or SPIR-V (glslang makes the SPIR-V when DXC is absent).
   DXIL is for Direct3D 12 and is signed.
   SPIR-V is for Vulkan 1.1.
   Compilation is asynchronous and cached, and the last known good result is kept.

Steps 3 and 4 end in one compile step, [MaterialCompile.h](../../Source/Render/MaterialCompile.h), which the model viewer's graph material uses too.
It submits one request per shader, polls without copying, offers new blobs once, remembers a build that failed and keeps the parameter block of the shaders in use apart from the block of the newest submit.
The caller creates the pipelines beside the ones in use and swaps them only when all of them exist.

```cpp
material::ShaderService* service = material::ShaderServiceCreate({}, &jobSystem);
render::MaterialProgram program;
render::SubmitMaterial(program, device, *service, materialId, ir, /*withDump*/ false);   // returns at once
while (render::PollMaterial(program) == render::MaterialProgramState::COMPILING) { /* the preview keeps its last good pipeline */ }
render::SetPreviewProgram(preview, &program);                                           // the sphere now shows the graph
render::SetMaterialParameter(program, slot, { 0.5f });                                      // value edit: no recompile
```

Bindings, from SDL main of 2026-10-25 (dedb925) on Direct3D 12 and Vulkan:

- Fragment uniform slot 0 is `cbuffer MaterialParams : register(b0, space3)`.
- Fragment uniform slot 1 is the renderer's frame constants (`b1, space3`).
- Vertex uniform slot 0 is the frame constants.
- Vertex storage slot 0 is the instance records.
Texture slots are four `Texture2D` + `SamplerState` pairs in fragment set 2 (`t0..t3`, `s0..s3`, `space2`, combined image samplers in SPIR-V).

- `prism_texture(slot, uv)` is declared ahead of the generated text.
- Empty slots read a 1 x 1 white texture.
- Textures are RGBA8 with a linear / repeat sampler (`CreateTexture`, `UploadToTexture`, `SetMaterialTexture`).
`ImageTexture` samples these slots.
It compiles to Op::TEXTURE with the slot fixed at compile time, and the CPU side is `material::SampleTexture`.
The golden test binds a 4 x 4 image to slot 0 and compares the interpreter with the GPU.
The tolerance for texture fixtures is 6e-3 absolute, because the GPU filters with fixed-point weights.
`CheckerTexture` is the procedural checker node.

### Editor feed ([EditorPreview.h](../../Source/Render/EditorPreview.h))

`render::EditorPreview` is everything the editor's Viewport panel needs.
It holds the preview scene, the compiled program and the `SDL_Texture` the ImGui SDL_Renderer backend draws.
It draws on a device and compiles through a shader service that the caller gives it (`CreateEditorPreview`); a preview that was given none creates its own on the first update.
The editor has one device and one shader service for the material preview, the model viewer and the stress picture ([EditorGPU.h](../../Source/Editor/EditorGPU.h)): they are created when the first of those panels asks, each panel records its own frames on the device, and at exit the panels are destroyed first, then the shader service, then the device.
Once per frame the host passes what `editor::MaterialResult` publishes (version, HLSL, parameter block):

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

It behaves as follows:

- A new version recompiles in the background while the old pipeline keeps drawing, with its own parameter layout.
- The same version with other values rewrites the parameter block only.
- A broken text fails and the last good picture stays.
- Nothing is rendered when nothing changed.
`SyncMaterial` ([MaterialProgram.h](../../Source/Render/MaterialProgram.h)) is the same logic without the texture, for other hosts.
The editor reaches it through `editor::UpdateEditorPreviewGPU`, which calls `UpdateEditorPreview`.

## glTF import and test assets

Source files: [GLTFImport.h](../../Source/Render/GLTFImport.h), [ModelAsset.h](../../Source/Render/ModelAsset.h).

`ImportGLTFFile` / `ImportGLTFMemory` turn a `.gltf` or `.glb` into a host-free `ModelAsset`.
It holds primitives, metallic-roughness materials, decoded images and flattened instances.
The importer uses cgltf and stb_image, vendored as [ThirdParty/cgltf](../../ThirdParty/cgltf/README.md) and [ThirdParty/stb](../../ThirdParty/stb/README.md).
What is not imported is listed in the header and reported as warnings.
A primitive without a material is drawn as a light grey, half rough dielectric (base colour 0.8, metallic 0, roughness 0.5), not as glTF's default, which is white, fully metallic and fully rough.
Images decode in parallel when the caller passes its job system.
`ImportGLTFFile(path, model, report, { .m_Jobs = &jobSystem })` runs one task per image.
The importer starts no threads and reads no globals.
Without a job system the images decode one after the other, with the same result.

A model file can come from anywhere, so the importer treats it as untrusted input:

- A file that requires an extension the importer does not implement (`extensionsRequired`, for example `KHR_draco_mesh_compression`) is refused, and the error names the extension.
  Importing it anyway would give invisible or garbled geometry, because its vertices sit in a compressed stream.
- `EXT_meshopt_compression` (what `gltfpack -c` writes) is decoded with the meshoptimizer decoders ([GLTFMeshopt.h](../../Source/Render/GLTFMeshopt.h)), one job per compressed view.
  A view whose buffer holds the uncompressed fallback bytes is read from those.
  The compressed views of one file may decode to at most `MAX_MESHOPT_DECODED_BYTES` (1 GiB), and damaged streams, ranges that do not fit and out-of-range sparse indices are errors.
  `GLTFImportOptions::m_AreMeshoptViewsDecoded = false` switches the decoding off, and a file that requires the extension is then refused.
- A primitive whose vertex or index data cannot be read in full is skipped with a warning.
- External buffers and images are read only from the model's folder and below.
  `textures/wood.png` and `sub/../wood.png` are read; `../secret.png`, `C:/x.png` and `//host/share/x.png` are not.
- An image larger than `MAX_DECODED_IMAGE_PIXELS` ([ImageDecode.h](../../Source/Render/ImageDecode.h)) is refused from its header, before any pixel memory is allocated.
- The decoder itself is not hardened:
  stb_image 2.27 (PNG, JPEG and HDR) has no fuzz test here, and the checks above are PrismLab's own.
  Open images, and models that embed them, only from sources you trust.
  A hardened decoder is later work.
- A node with a mirroring transform (for example `scale: [-1, 1, 1]`) gives instances with `m_IsMirrored`, because mirroring reverses the winding of every triangle.

The tests in [Tests/GLTFImportTests.cpp](../../Source/Render/Tests/GLTFImportTests.cpp) and [Tests/GLTFMeshoptTests.cpp](../../Source/Render/Tests/GLTFMeshoptTests.cpp) cover these cases with small files made in the test; the drive-letter and network-path forms are refused in the code but have no test of their own.

Four small CC0 showcase models are committed in `Assets/` (the glass test uses ToyCar and FlightHelmet_1k).
Other real models are never committed.
`PRISMLAB_GLTF_SAMPLES` names the `Models` folder of a local clone of Khronos glTF-Sample-Assets.
Without it the sample test prints a note and passes.
`Tools/Check.py` sets it from the row `gltf_samples<TAB><folder>` of the untracked `deps.local.tsv` and says in its note column whether the sample models were exercised.
The models the tests use and their licences, taken from each model's own README (2026-11-02):

| Model | Licence |
|---|---|
| Box, MetalRoughSpheres | CC BY 4.0 (Cesium; Analytical Graphics) |
| BoxTextured | CC BY 4.0 with trademark limitations (Cesium) |
| Avocado, BoomBox, WaterBottle, FlightHelmet | CC0 1.0 |
| DamagedHelmet | excluded: the README credits an earlier version under CC BY-NC 4.0 |

## PBR model viewer

Source files: [ModelViewer.h](../../Source/Render/ModelViewer.h), [IBL.h](../../Source/Render/IBL.h), [Shaders/PBR.hlsl](../../Source/Render/Shaders/PBR.hlsl).

A `ModelAsset` (glTF or the built-in material grid) drawn with metallic-roughness PBR and image based lighting, orbit camera, offscreen.
`IBL.h` builds the lighting on the CPU, deterministically, so D3D12 and Vulkan get the same bytes.
It makes 9 spherical-harmonics coefficients for diffuse, a GGX-prefiltered specular cube with one roughness per mip and importance sampling, and the split-sum BRDF table.
The importance sampling is filtered (GPU Gems 3, chapter 20): each sample reads a box-filtered level of the source cube chosen from its pdf, so a bright window or sun texel cannot leave single-sample fireflies in the rough mips.
`BuildIBL` takes an optional `jobs::JobSystem`: the SH projection runs a job per face, the specular mips by cube lines and the BRDF table by rows.
The bytes are the same for any thread count (each value is written by one job, the SH partial sums are added in face order), which `--ibl-bench` and `BakingOnTheJobSystemGivesTheSameBytesAsOnOneThread` check.
`IBLDesc` defaults to a 128 texel specular cube with 8 mips; `MakeShowcaseIBLDesc()` is 256 texels, 9 mips and 128 samples for pictures that are looked at closely.
Release build, studio environment, 8 threads (`prismlab_render --ibl-bench`), measured:

| Bake | One thread (ms) | Job system (ms) | Speed-up (x) |
|---|---|---|---|
| `IBLDesc` default: 128 texels, 8 mips, 96 samples | 225 | 38 | 6.0 |
| Showcase: 256 texels, 9 mips, 128 samples | 1070 | 145 to 163 | 6.6 to 7.4 |

The viewer uploads the cube as RG11B10F (red, green and blue, no sign, negative values become 0) and the table as RG16F, 4 bytes per texel each (`PackRg11B10`, `FloatToHalf`).
The environment is the procedural sky, an equirectangular Radiance `.hdr` image or an OpenEXR file (`LoadEnvironmentCube` picks the decoder from the bytes).
OpenEXR files load through tinyexr ([ThirdParty/tinyexr](../../ThirdParty/tinyexr/README.md), `DecodeEXRImage`), but only with the compressions tinyexr knows: none, RLE, ZIPS, ZIP and PIZ.
An EXR with more than `MAX_DECODED_IMAGE_PIXELS` pixels is refused from its header, and a DWAA, DWAB, B44 or PXR24 file is refused with a message that names its compression.
The default showcase lighting is the CC0 studio environment (`FindStudioEnvironment`): `Assets/studio.exr`, the CC0 "studio" HDRI from Blender's studio lights (1024 x 512, equirectangular, linear Rec.709, brightest texel about 118), stored with ZIP compression and half floats (1.5 MB), which tinyexr reads.
The original is DWAB compressed (98 KB), which tinyexr cannot read; DWAB decodes to half floats, so the ZIP conversion is lossless, and [Environments/ConvertEXR.py](../../Source/Render/Environments/ConvertEXR.py) re-encodes a file and checks that no texel changed.
`prismlab_render --env studio` (the default of `--viewer`) uses it and falls back to the procedural sky, with a message, when no file is found.
The test `TheStudioEnvironmentLoadsAsHdrLight` ([Tests/IBLTests.cpp](../../Source/Render/Tests/IBLTests.cpp)) loads it, so the ZIP path is covered.
`PBR.hlsl` reads base colour, metal-rough, normal, occlusion and emissive textures.
The colour ones use sRGB formats, and the mip chains are made on the CPU.
It builds the tangent frame from the vertex tangents when it can (see Tangents), else from screen-space derivatives, and writes linear light.
The forward passes draw into a transient HDR target of the frame graph: `RGBA16F` (`VIEWER_HDR_FORMAT`), or `RG11B10F` (`VIEWER_PACKED_HDR_FORMAT`) on tile GPUs by default (`--hdr-format auto|rgba16f|rg11b10f`); [Shaders/Post.hlsl](../../Source/Render/Shaders/Post.hlsl) makes the picture in the passes after them.
`BloomBright` (13-tap downsample of the scene, exposure, soft-knee threshold), `BloomDown` for each further level, `BloomUp` (3 x 3 tent of the coarser level plus the level's own light) and `Composite`, which adds the bloom, applies exposure, the ACES filmic fit and the sRGB transfer function, and writes the RGBA8 `ModelViewer::m_ColorTarget`.
That target is what the editor shows and what the readback copies.
`ViewerSetBloom` turns the bloom off or shapes it (`ViewerBloomSettings`: threshold, knee, intensity, scatter, level count; the settings are in `HashViewerPicture`); with it off the composite is the only post pass.
`m_FrameCost.m_PostPasses` counts the post draws.
The viewer pushes the frame constants once per pipeline bind, and a material's constants and textures only when a draw has another material than the draw before (pushes and bindings last until the render pass ends, [Device.h](../../Source/Render/Device.h)).
The vertex constants are one block: the camera (128 bytes, vertex uniform slot 0), pushed once per pass.
The instance transforms are 96-byte rows of an instance buffer (vertex storage slot 0) that a per-instance index stream selects, so no draw pushes them.
`ModelViewer::m_FrameCost` counts the draws, the pushes and the bytes of the last `ViewerRender`.
Not done:

- KHR_materials_iridescence, anisotropy, diffuse transmission, dispersion, variants and unlit.
  The importer warns about them.
- Two textures that share a shader slot (sheen colour + roughness, transmission + thickness) with different UV sets, transforms or samplers: the importer packs their images into one, read with the first texture's mapping (warned).
- Transmissive surfaces seen through other transmissive surfaces:
  the refracted picture holds the opaque and the blended surfaces (a glass behind a glass is not in it).
- Order-independent transparency.
  Blended surfaces are sorted per instance, not per triangle.
- Skins and animation.
- The copies of a mesh in EXT_mesh_gpu_instancing: it is drawn once, and the importer warns.
- Cascaded shadow maps, and shadows from point and spot lights.
  There is one shadow map, for the first shadow-casting directional light.
- Area lights.

```
prismlab_render --viewer grid|lit-grid|model.glb [--env studio|sky|file.hdr|file.exr] [--bloom on|off] [--bloom-intensity F] [--exposure F] [--distance-scale F] [--ibl-size N] [--yaw R] [--pitch R] [--size 512x512] [--light model|none|sun|point|spot[,...]] [--shadow on|off] [--shadow-size N] --screenshot out.png
prismlab_render --viewer-golden Source/Render/Tests/Golden/viewer_material_grid.png [--write] [--backend direct3d12|vulkan]
prismlab_render --viewer-lights-golden Source/Render/Tests/Golden/viewer_lit_grid.png [--write] [--backend direct3d12|vulkan]
prismlab_render --viewer-alpha-golden Source/Render/Tests/Golden/viewer_alpha_blend.png [--write] [--backend direct3d12|vulkan]
prismlab_render --viewer-coat-golden Source/Render/Tests/Golden/viewer_clearcoat_transform.png [--write] [--backend direct3d12|vulkan]
prismlab_render --viewer-studio-golden Source/Render/Tests/Golden/viewer_studio_bloom.png [--write] [--backend direct3d12|vulkan]
prismlab_render --ibl-bench [--env studio|sky|file]
```

The golden is a 7 x 5 grid of spheres in the procedural sky, with roughness along the columns and metallic down the rows.
CTest `prismlab_render_viewer_golden_<backend>` checks every backend against one stored image within a tolerance.
The earlier goldens run with the bloom off and their small bake (they check the lighting and the tone curve); `--viewer-studio-golden` is the same grid in the studio environment with the bloom on and the showcase bake.
Hero captures with the courtyard environment and bloom (`--exposure 2`): [FlightHelmet](../Screenshots/render_hero_flighthelmet_studio.png), [ToyCar](../Screenshots/render_hero_toycar_studio.png), [ClearCoatCarPaint](../Screenshots/render_hero_clearcoat_studio.png).
The environment angle of these captures was not recorded; this command renders the same models and lighting: `prismlab_render --viewer Assets/<model>.glb --env Assets/courtyard.exr --exposure 2 --env-yaw 1 --background-peak 1 --size 1280x1280 --screenshot out.png`.
Screenshots of real models: [WaterBottle](../Screenshots/render_viewer_waterbottle.png), [FlightHelmet](../Screenshots/render_viewer_flighthelmet.png), the grid [render_viewer_material_grid.png](../Screenshots/render_viewer_material_grid.png).
They are 512x512 pictures of `prismlab_render --viewer model.glb|grid --screenshot out.png`; WaterBottle is not among the bundled `Assets/`.

Benchmark of the viewer (offscreen, no window; use a Release build for numbers):

```
prismlab_render --viewer grid|lit-grid|model.glb --bench [--frames 200] [--instances 5000] [--size 512x512] [--backend vulkan|direct3d12] [--screenshot out.png]
```

It prints the median and the 95th percentile, in milliseconds, of the CPU time of each stage of `ViewerRender` over `--frames` frames (default 60) of an orbiting camera, after 3 warm-up frames.
The stages are setup, begin frame, draw lists, frame graph, recording, and submit with the wait for the GPU; the last row is the whole call.
It also prints the draw calls, uniform pushes and uniform bytes of the last frame (`ModelViewer::m_FrameCost`).
`--instances` repeats the model's instances on a lattice ([RepeatModelInstances](../../Source/Render/ModelAsset.h)); without it the model is drawn as loaded.

The viewer can show a material graph.
`ViewerSetGraphMaterial(viewer, service, key, materialHlsl, params, parameterPlaces)` compiles the generated surface from `material::EmitHLSL` together with [Shaders/PBRLighting.hlsli](../../Source/Render/Shaders/PBRLighting.hlsli).
The result is one pixel shader, `PSGraph`, built on the shader service's threads.
`ViewerUseGraphMaterial` switches the draw to it, and `ViewerForgetGraphMaterial` lets go of it when another document is opened.
It replaces the look of every surface, not its shape: a double-sided part of the model is still drawn on both sides.
An edit builds its pipelines beside the ones in use and swaps only when all of them exist ([GraphMaterialPipelines.h](../../Source/Render/GraphMaterialPipelines.h)).
A failed build leaves the last good material on screen, and the compile step ([MaterialCompile.h](../../Source/Render/MaterialCompile.h)) does not offer the failed shader again.
`SetMaterialCompileParameter` on the viewer's `m_GraphCompile` edits values without a recompile.
`ViewerSetGraphTexture` fills the `prism_texture` slots.
`HashViewerPicture` is a number over everything the picture depends on ([ModelViewer.h](../../Source/Render/ModelViewer.h) lists the inputs).
The editor renders, reads back and uploads the viewer's picture only when that number changes.
The graph's base colour, metalness, roughness, index of refraction, emission and normal go through the same `ShadePbr` as glTF materials.
The index of refraction becomes the dielectric reflectance.
So graph and glTF look the same under one environment.
`CompileShaders.py` copies the `.hlsli` next to the blobs, because the pixel shader text is assembled at run time.
Test: `RunViewerGraph` in `prismlab_render_material_gpu_tests` (every backend).
GPU details: `TextureType::TEXTURE_CUBE`, mip levels and sampled-only textures are in `Device.h`.
`UploadToTextureLevel` uploads one face of one mip.

### Uploads and buffer growth ([TextureUploadRegions.h](../../Source/Render/TextureUploadRegions.h), [BufferGrowth.h](../../Source/Core/BufferGrowth.h), [GrowBuffer](../../Source/Render/BufferGrowth.h))

Every upload goes through a CPU-visible ring of `UPLOAD_RING_BYTES` (32 MiB):
one per device on SDL GPU, one per frame slot on native Vulkan.
A texture level larger than the ring is split into bands of whole block rows (`PlanTextureUploadRegions`), and the ring is recycled between bands.
For example, a 4096x4096 RGBA8 level is 64 MiB and goes in two bands of 2048 rows.
On native Vulkan a recycle submits the frame so far, waits for it, and resets the command pool, so a frame may recycle any number of times.
Copies are tightly packed (`bufferRowLength = 0`), which block-compressed mips such as 10x6 need.
Uploads and recycles happen outside render and compute passes, on the graphics queue; asserts catch the other cases.

`BytesPerPixel` and `TextureLevelBytes` size uploads and readbacks on both backends, so an RGBA16F readback is 8 bytes per pixel everywhere.
Sizes are 64-bit: a 16384x16384 RGBA32F level is 4 GiB.

Tables that grow (vertices, materials, instance rows, cull records) grow their buffers with `GrowBuffer`.
The new capacity is the request plus half, in integers.
When the device cannot create the bigger buffer, `GrowBuffer` returns `FAILED`, the old buffer stays, and the renderer ends that frame without drawing.
Tests: `prismlab_render_tests` (bands, sizes, growth) and `prismlab_render_upload_gpu_tests` per backend (4096x4096 mip chain, 20 recycles in one frame (4 on the SDL GPU backends), RGBA16F and BC7 readback, destroyed destinations).

## glTF materials

Source files: [ModelMaterial.h](../../Source/Render/ModelMaterial.h), [PBRConstants.h](../../Source/Render/PBRConstants.h), [Shaders/PBR.hlsl](../../Source/Render/Shaders/PBR.hlsl).

`ModelMaterial` carries the metallic-roughness core plus the extensions the renderer draws.
Its structs (`ModelMaterial`, `ModelTextureSlot`, `ModelSampler` and their enums) have metagen tags, so the inspector and JSON read them.
`prismlab_render_core` registers them next to the light structs.

- Alpha `MASK`.
  - Import: `alphaMode`, `alphaCutoff`.
  - Rendering:
    the pixel shader discards below the cutoff (base colour alpha x factor); masked materials cast alpha-tested shadows (`VSShadowMask` / `PSShadowMask`).
    Only `PSModelMasked` (the opaque pass, batches with `ViewerDrawBatch::m_IsMasked`) and `PSModelTransmission` contain the discard; `PSModel`, used by every other opaque draw and by blended ones, has none, so tile GPUs (Mali) keep early depth testing for them (the device has no specialisation constants, so the split is by entry point).
- Alpha `BLEND`.
  - Import: `alphaMode`.
  - Rendering:
    a second frame graph pass, `Transparent`, draws these instances after the opaque ones: source-alpha blending, depth test on, depth write off, back to front by the distance from the eye to the instance's bounding sphere centre (`SortBackToFront`).
    The pass loads the colour and depth of `Viewer`, so the compiler merges both into one render pass.
    Blended surfaces cast no shadow.
    Blending happens in linear light in the HDR target (the tone curve and the sRGB encoding come after, in the post pass), and sorting is per instance, so intersecting or self-overlapping geometry can still sort wrongly.
- `KHR_materials_transmission`.
  - Import: factor, texture (red).
  - Rendering:
    the third pass kind, `Transmission`, between `Viewer` and `Transparent`: transmissive instances (`ViewerMaterial::m_IsTransmissive`, their own back-to-front list `m_TransmissionDraws`, no shadow) are drawn by `PSModelTransmission` with no blending.
    Before it the viewer copies the opaque HDR picture into the scene colour atlas (see below).
    When a blended surface may lie behind the glass, the atlas is made from a copy with those surfaces drawn in: the `GlassDepth` pass writes the depth of the nearest glass (`PSGlassDepth`, without the backs and holes that the glass does not show), and `PSModelBehindGlass` drops each pixel that lies in front of it, because the transparent pass draws that one over the glass. The pipelines of both are made when the first model with glass and blended surfaces is loaded.
    The shader lights the surface with the diffuse weight `1 - transmission` (`ShadePbrSurfaceWeighted`) and adds the refracted scene times `transmission x (1 - metallic) x (1 - specular albedo)`, tinted by the base colour and dimmed by what a sheen and a clear coat on top reflect (`LayersPassedShare`); the reflection of the specular layer is the usual specular term.
- `KHR_materials_volume`.
  - Import:
    thickness factor and texture (green, in the transmission slot: two different images are packed into one at import), attenuation distance and colour.
  - Rendering:
    the ray leaves the surface along `refract(-view, normal, 1 / ior)` for `thickness x instance scale`; the point it reaches is projected into the opaque picture (screen-space refraction), and the light is dimmed by Beer-Lambert `exp(ln(attenuationColor) / attenuationDistance x ray length)`.
    Thickness 0 is a thin surface: no offset.
    Roughness picks a blurrier level of the atlas, `roughness x clamp(2 ior - 2, 0, 1)` of the way down the chain, that is that factor times (level count - 1) levels in; roughness 0 shows the picture as it is.
- `KHR_texture_transform`.
  - Import: offset, rotation, scale and `texCoord` per texture slot.
  - Rendering:
    `SlotUv` applies the 2 x 3 matrix of `TextureTransformMatrix` after choosing UV set 0 or 1 (`TEXCOORD_1` is part of the packed vertex; zero for a primitive without it).
- Samplers.
  - Import:
    - `ModelSampler`:
      wrap per axis, min / mag / mip filter, `m_UsesMips` false for glTF `NEAREST` / `LINEAR` minification.
  - Rendering:
    one `SamplerHandle` per glTF sampler, chosen per texture slot (a texture without one gets repeat / linear / mips); mip chains are always built.
- `KHR_materials_emissive_strength`.
  - Import: factor.
  - Rendering: multiplies the emissive factor on the CPU (`PackPBRMaterial`).
- `KHR_materials_ior`.
  - Import: `m_Ior`.
  - Rendering: `DielectricF0FromIor`: reflectance `((ior - 1) / (ior + 1))^2` replaces the fixed 0.04.
- `KHR_materials_specular`.
  - Import: factor, colour, two textures.
  - Rendering:
    dielectric `F0 = min(f0(ior) x specularColor, 1) x specular`, `F90 = specular`; the metal blend and the direct and image based specular use both.
- `KHR_materials_clearcoat`.
  - Import: factor, roughness, three textures.
  - Rendering:
    `ShadePbrSurface` in [Shaders/PBRLighting.hlsli](../../Source/Render/Shaders/PBRLighting.hlsli): a second specular lobe (index of refraction 1.5, its own roughness and normal) from the image based lighting and every direct light; the layers below are dimmed by `1 - coat x Fresnel(coat normal . view)`.
- `KHR_materials_sheen`.
  - Import:
    colour, roughness, one texture (rgb colour, alpha roughness; two different images are packed into one at import).
  - Rendering:
    a fibre layer over the base in [Shaders/PBRLighting.hlsli](../../Source/Render/Shaders/PBRLighting.hlsli): the "Charlie" distribution with Estevez and Kulla's visibility for every direct light, the environment blurred to the sheen roughness for the image based part; its directional albedo `E` (a 16 x 16 table from [Tools/SheenAlbedoTable.py](../../Tools/SheenAlbedoTable.py)) weights that part and dims the layers below by `1 - max(sheen colour) x E`.

The `Viewer` pass draws the opaque and masked instances front to back (`SortFrontToBack`), so the depth test can reject hidden pixels before they are shaded.
All single-sided instances come before the double-sided ones, because the two have their own pipelines.
Both orders come from `BuildViewerDrawListsSystem` ([ViewerDrawLists.h](../../Source/Render/ViewerDrawLists.h)).

The shared lighting include also serves the material graph pixel shader: `ShadePbr` keeps its signature and calls `ShadePbrSurface` without a coat.
`PBRMaterialConstants` ([PBRConstants.h](../../Source/Render/PBRConstants.h)) is the one C++ definition of the fragment material block.
`struct MaterialConstants` in `PBR.hlsl` lists the same members, and `static_assert`s pin every offset and the size.
Texture registers of the model pixel shader:

- `t0..t4`: base colour, metal-rough, normal, occlusion, emissive.
- `t5..t7`: environment (specular cube, BRDF table, shadow map).
- `t8..t12`:
  specular, specular colour, clearcoat, clearcoat roughness, clearcoat normal.
- `t13`: transmission (red) and thickness (green), one image.
- `t14`: sheen, in both pixel shaders.
- `t15`: the transmission pass's scene colour.

That makes 15 samplers for `PSModel` and `PSModelMasked` and 16 for `PSModelTransmission` and `PSModelBehindGlass` (`PBRRegisterOfSlot`), the most SDL GPU allows in one shader stage.

Not every material needs every part of the shader.
`PackPBRMaterial` writes feature bits (`PBR_FEATURE_*`) into the fourth component of `m_Dielectric`: a normal map, the specular textures, a clearcoat, a clearcoat normal map, a transmission (with its texture's transmission and thickness), a sheen (with its texture's colour and roughness), and a double-sided surface.
Without a bit `PSModel` skips the samples of that part, and for the two normal maps also the tangent frame; the surface then takes its geometric normal.
The bits are the same for every pixel of a draw, so the branches do not diverge and the samples inside them keep their derivatives.
All textures stay bound, and the model pipelines are the same for every combination.
Loading: `ViewerSetModel(viewer, model, &jobSystem)` prepares the images one after the other, each right before its upload (`PrepareModelImage`, [TextureCache.h](../../Source/Render/TextureCache.h)), so it holds the prepared pixels of one image at a time.
An image the device takes in a block format is loaded from the cache or compressed, with the blocks in parallel.
Only an image that stays RGBA8 (compression off, no codec, not whole blocks, or a failed compression) gets an RGBA8 mip chain (`BuildImageMipChain`), with the rows of each level in parallel.
That chain is made by the same texel filter as the compressor's chain (`FilterMipTexel`, [MipFilter.h](../../Source/Render/MipFilter.h)), so both give the same bytes for the same role.
GPU uploads stay serial because they record into the device's copy pass.

Vertex format ([PackedVertex.h](../../Source/Render/PackedVertex.h)):
the viewer packs every vertex into 28 bytes of one stream (`PackModelVertices`).
The position stays 32-bit float.
The normal and the tangent are octahedral codes of two signed 16-bit values each, decoded in the vertex shader to within 0.01 degrees.
The lowest bit of the tangent's second value is the bitangent sign, and one code means that the vertex has no tangent.
Both UV sets are half floats, so their step grows with their size: 1/2048 just below 1, 1/32 between 32 and 64.
All primitives share one vertex buffer, and each draw names its first vertex as the base vertex.

Scene colour atlas ([SceneColorAtlas.h](../../Source/Render/SceneColorAtlas.h)):
when a frame has transmissive instances, the `SceneDown` passes make a chain of blurred copies of the opaque HDR picture (13-tap downsample, each level half the size of the one before, at most 7 levels and never under 8 texels on the short side) and `SceneAtlas` packs them into one RGBA16F texture: level 0 on the left, levels 1 and up stacked to its right.
The atlas, not a mipped texture, because the device draws into whole textures only and the shader has no sampler to spare (the transmission shader reads 16: the model's 15 and the atlas).
`SampleSceneColor` in [Shaders/PBR.hlsl](../../Source/Render/Shaders/PBR.hlsl) blends the two nearest levels and keeps reads half a texel inside their level.
The chain and the atlas are frame graph transients of the picture's size, so a resize needs no extra code; a frame without transmissive instances adds no pass.

Not drawn:
the iridescence / anisotropy / diffuse transmission / unlit extensions are reported by the importer and ignored.

## Mesh optimisation

Source files: [MeshOptimize.h](../../Source/Render/MeshOptimize.h).

The importer reorders every primitive with meshoptimizer 1.2 ([ThirdParty/meshoptimizer](../../ThirdParty/meshoptimizer/README.md), MIT) unless `GLTFImportOptions::m_IsMeshOptimized` is false:

- **Vertex cache:** `meshopt_optimizeVertexCache` reorders the triangles for the GPU post-transform cache.
- **Vertex fetch:**
  `meshopt_optimizeVertexFetchRemap` puts the vertices in the order the triangles first use them, and drops unused vertices.
  The second UV stream of the primitive follows the same remap.
- **LOD:**
  `MeshOptimizeOptions::m_LodCount` (command line `--lods N`) adds simplified levels with `meshopt_simplifyWithAttributes` (the error of a step counts normal and UV as well as position; `m_IsLodAttributeAware = false` gives the position-only `meshopt_simplify`).
  Normal and UV weigh little against the position: the same error picks the level on the screen, and a level must not look worse to it than it is.
  Borders are locked, each level keeps `m_LodIndexRatio` of the one before, and the error stays within `m_LodTargetError` of the mesh extent.
  The levels live in `ModelPrimitive::m_Lods` / `m_LodIndices` and index the same vertex array.
  The viewer appends them to its shared index buffer.
  Per instance it draws the coarsest level whose error stays under one pixel at the instance's distance (`SelectLODByErrors`, `ModelViewer::m_UsesLods`).
  The shadow pass always draws the full mesh.

The two reorderings keep every triangle, so they do not change the picture; the simplified levels of detail can.
`GLTFReport::m_MeshOptimization` has the figures before and after: index-weighted ACMR with a 16-entry cache, and fetch overfetch.
`prismlab_render --viewer model.glb` prints them.

How it keeps to the engine rules: `OptimizeModel(model, options, &jobSystem)` runs one task per primitive on the caller's job system.
Without one it runs in order, with the same result.
meshoptimizer starts no threads.
The library has no per-call allocator.
It has only a process-wide `meshopt_setAllocator`, which the wrapper never calls.
So its scratch memory is internal and short-lived, and every buffer that stays is a caller-owned `std::vector` filled through the library's destination pointers.
`MeshOptimizeOptions` is metagen-reflected (inspector and JSON).

## Tangents

Source files: [Tangents.h](../../Source/Render/Tangents.h).

glTF says a normal map is authored against the MikkTSpace tangent basis ([ThirdParty/mikktspace](../../ThirdParty/mikktspace/README.md), the reference code, zlib licence).
The importer reads a `TANGENT` attribute (VEC4) when the file has one.
A primitive whose material has a normal texture and no tangents gets MikkTSpace tangents.
A primitive whose positions are not all finite, or all lie on one point, gets none.
They are made from its normals and the UV set the normal texture reads.
The switch is `GLTFImportOptions::m_AreTangentsGenerated`, and `GenerateModelTangents` runs one task per primitive on the caller's job system.
Mikkelsen's algorithm gives one tangent per triangle corner.
So vertices are split where the frame differs, at UV seams and mirrored islands.
Equal corners are merged again with `meshopt_generateVertexRemapMulti`, and the triangles stay the same.
The texture coordinate `v` is flipped on the way into MikkTSpace.
glTF's origin is the top left of the image, and the normal map's green points up.
So the returned sign is the one glTF defines: `bitangent = cross(normal, tangent.xyz) * tangent.w`.

`ModelPrimitive::m_Tangents` holds four floats per vertex.
The viewer packs it into the vertex ([PackedVertex.h](../../Source/Render/PackedVertex.h)), attribute `TEXCOORD4`, and marks a vertex that has none.
`PBR.hlsl` builds the world-space frame from it for the normal map when the normal texture reads UV set 0 without a rotation or scale (`CanUseVertexTangent`).
It flips the frame on back faces of double-sided surfaces.
Otherwise it keeps the frame from screen-space derivatives of the transformed UV.
That frame is also used for the clearcoat normal map and for primitives without tangents.
MikkTSpace uses the C heap for scratch arrays during one call and has no allocator hook.
Nothing it allocates outlives the call.

`prismlab_render --viewer normal-map` draws a sphere with a built-in bump normal map, a grid of domes made by [MakeNormalMapModel](../../Source/Render/ModelAsset.h).
`--tangents on|off` switches between the vertex tangents and the derivative frame.
`prismlab_render --viewer-normal-golden Source/Render/Tests/Golden/viewer_normal_map.png` renders it both ways.
It fails when the two frames differ by more than 3 of 255 on average.
Like every stored golden of `prismlab_render`, it samples its textures as RGBA8 on every GPU: compressed, the normal map would decode from BC5 on desktop GPUs and from ASTC 4x4 on ARM Mali GPUs, and the bumps would differ by codec.
A flipped tangent or bitangent turns the domes into dents.
Then it compares the vertex-tangent picture with [Tests/Golden/viewer_normal_map.png](../../Source/Render/Tests/Golden/viewer_normal_map.png) (CTest `prismlab_render_viewer_normal_golden_<backend>`).

## Direct lights and shadows

Source files: [Lights.h](../../Source/Render/Lights.h), [Shaders/PBRLighting.hlsli](../../Source/Render/Shaders/PBRLighting.hlsli).

The image based lighting is the ambient term.
Lights add to it in the shared lighting include.
So glTF materials, which use `PBR.hlsl`, get the same result as compiled material graphs, which use `PSGraph`.

- **Light table.** `LightTable` is a handle pool of `LightRecord`.
  A record is directional, point or spot, and holds linear RGBA colour, intensity, range, cone angles, position, direction and a shadow flag.
  `AddLight` / `RemoveLight` / `FindLight` detect stale handles.
  Units follow glTF: lux for directional lights, candela for point and spot lights.
  The lights of a glTF file (`KHR_lights_punctual`) keep the place and direction that the file gives them:
  moving, hiding or deleting their node in the Outliner changes only the drawn parts of the model.
- **Light math** is host-free and tested in `Tests/LightTests.cpp`.
  - `PunctualAttenuation` is the KHR_lights_punctual inverse square with the smooth range window `clamp(1 - (d / range)^4, 0, 1)`.
  - `SpotConeAttenuation` is the reference squared ramp between the inner and the outer cone.
  - `MakeSunLight` makes a directional light that matches a disc of sky radiance, with illuminance = radiance x solid angle.
- **Shading.**
  Per light: GGX distribution, height-correlated Smith visibility and Schlick Fresnel for the specular, and Lambert `albedo / pi` for the diffuse, times the share of the light that the specular layer does not reflect.
  The diffuse is the same one the image based term uses, since its SH coefficients are irradiance / pi.
  Both are multiplied by `N.L`, attenuation and shadow.
  Up to 8 enabled lights (`MAX_SHADER_LIGHTS`, table order) are packed by `PackLights` into the fragment constants.
  The sky's sun stays in the image based lighting.
  `--light sun` adds a directional light of the same direction and illuminance on top, for sharp shading and shadows.
- **Shadows.**
  The first enabled directional light with `m_CastsShadow` renders a depth-only `Shadow` frame graph pass.
  Its target is an imported D16 texture of `ShadowSettings::m_Resolution`, 2048 by default, and the `Viewer` pass samples it.
  `FitDirectionalShadow` fits an orthographic box to the model's bounding sphere, one texel wider than the sphere, and snaps its centre to whole texels.
  So the map does not shimmer when the camera or the model moves.
  The pixel shader moves the receiver along its normal, less where the surface faces the light.
  It subtracts a constant depth bias and averages the comparisons with a `(2r+1)^2` box of texels (PCF).
  The shadow map is bound with a comparison sampler (`SamplerDesc::m_IsComparison`), and `GatherCmpRed` compares a 2 x 2 block per call, so the box costs `(r+1)^2` gathers.
  `ShadowSettings` exposes the resolution, both biases, the filter radius and an on/off switch.
  The biases are in texels, so they survive a resolution change.
  A nonzero depth bias also includes one D16 depth step to account for quantization.
  The editor panel has the switch, both biases and the filter radius; the resolution is set in code, and `prismlab_render` has `--shadow-size` for it.
- **Reflection and layout.** `LightRecord`, `LightType` and `ShadowSettings` carry metagen tags (`META_STRUCT(inspect)`, tooltips and ranges).
  So `prismlab_render_core` registers them with `REFLECT_DECLARE_MODULE(prismlab_render_core)`, and they serialise to JSON (tested).
  The position and direction of a light stay out of the tables because `core::Vec3` is not a reflected type yet.
  The editor panel's light controls are still hand-written ImGui.
  The fragment constants are one C++ struct, `FrameConstantsFragment` in `EnvironmentLighting.h`, mirrored by one HLSL struct.
  `static_assert` checks every member offset and the size.
  Nothing here is parallelised, because the loops are over at most 8 lights.
- **glTF.** `KHR_lights_punctual` lights become `ModelAsset::m_Lights` (world space, directional lights cast shadows) and `ViewerSetModel` adds them to the table.
- **Editor.**
  The Model Viewer panel has a Lights section.
  It has the model's lights on/off, four editable lights and the shadow settings.
  A light has type, colour, intensity, azimuth, elevation, distance, cone and shadow flag.
- **Test.**
  CTest `prismlab_render_viewer_lights_golden_<backend>` renders `lit-grid`: the material grid above a ground plane with a cube in front.
  It uses the sun and compares every backend with [Tests/Golden/viewer_lit_grid.png](../../Source/Render/Tests/Golden/viewer_lit_grid.png).
  [Docs/Screenshots/render_viewer_lit_grid.png](../Screenshots/render_viewer_lit_grid.png) is the same scene larger, with five times the matching sun (`--sun-scale 5`).
  [render_viewer_point_spot.png](../Screenshots/render_viewer_point_spot.png) shows a point and a spot light without the sun (`--light none,point,spot`).

## Texture compression

Source files: [TextureCompression.h](../../Source/Render/TextureCompression.h), [TextureCache.h](../../Source/Render/TextureCache.h), [TextureUpload.h](../../Source/Render/TextureUpload.h).

Model images (glTF) are compressed when they are uploaded, so they take a quarter to an eighth of the GPU memory and bandwidth of RGBA8.
The format depends on what the image is used for and what the device samples:

| Image role (from the materials that use it) | Desktop (Direct3D 12, Vulkan on Windows) | Devices that sample ASTC 4x4 (the Android and OpenHarmony targets; OpenHarmony has only run in an emulator) | Neither |
|---|---|---|---|
| base colour, emissive, specular colour, sheen (`COLOR`, sRGB) | BC7 sRGB, 8 bits per texel | ASTC 4x4 sRGB, 8 bits per texel | RGBA8 sRGB |
| metallic-roughness, other data (`DATA`) | BC7 | ASTC 4x4 | RGBA8 |
| normal map used only as a normal (`NORMAL`) | BC5 (red and green; `PBR.hlsl` reads `.xy`) | ASTC 4x4, blue and alpha constant and not counted by the encoder | RGBA8 |
| occlusion map no other slot shares (`SINGLE_CHANNEL`) | BC4 (red) | ASTC 4x4, red copied to rgb | RGBA8 |

Images whose width or height is not a multiple of 4 stay RGBA8, because block codecs need whole blocks.
So does everything when the device probe reports no compressed format.
Every texture has a full mip chain built on the CPU with a box filter.
A level made from an odd width or height reads three texels along that side, weighted by area, so the last row and column count too.
sRGB colour is averaged in linear light, and normals are renormalised.
The base colour of a masked or blended material is weighted by alpha where alpha differs (transparent texels add no colour); other colour images (`TextureRole::OPAQUE_COLOR`) are not, since their alpha is ignored or means something else.
Each level is compressed on its own.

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

How an image gets from the file to the GPU:

```mermaid
flowchart LR
    img["decoded RGBA8 image<br/>+ role from its materials"] --> choose["ChooseTextureFormat<br/>role, sRGB, size, device support"]
    choose --> key["cache key<br/>hash of pixels, size, role,<br/>format, quality"]
    key -->|hit| ktx["KTX2 file read<br/>(libktx)"]
    key -->|miss| mips["mip chain, box filter<br/>linear light, normals renormalised"]
    mips --> enc["encode every level<br/>BC7/BC5/BC4 or ASTC 4x4<br/>parallel chunks of 32 block rows"]
    enc --> write["write KTX2 cache file"]
    ktx --> up["CreateTextureFromCompressed<br/>queue every level for upload"]
    write --> up
```

The choice is made in one place, `ChooseTextureFormat` ([TextureCompression.cpp](../../Source/Render/TextureCompression.cpp#L202)): an image whose size is not a multiple of 4 is RGBA8; a normal map takes BC5, else ASTC, else BC7, else RGBA8; a single-channel map takes BC4, else ASTC, else BC7, else RGBA8; colour and data images take BC7, else ASTC, else RGBA8.
The block size is fixed at 4x4 texels for every codec here (`TEXTURE_BLOCK_DIMENSION`), so BC7 and ASTC 4x4 are 8 bits per texel against 32 for RGBA8, and BC4 is 4.
That is a quarter of the memory of RGBA8 for BC7 and ASTC 4x4, and an eighth for BC4.
Compression time is paid once per image and settings, because the cache is keyed on both; no encode time per format is recorded in [Benchmarks/Render.md](../Benchmarks/Render.md).

Libraries, all vendored (see [Docs/THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md)):

- [bc7enc_rdo](../../ThirdParty/bc7enc_rdo) for BC7, BC4 and BC5 (MIT or public domain).
- [astcenc](../../ThirdParty/astcenc) 5.3.0 for ASTC 4x4 (Apache-2.0).
- [libktx](../../ThirdParty/libktx) 4.4.2 with zstd 1.5.7 for the KTX2 cache container (Apache-2.0 and BSD-3-Clause).

astcenc uses NEON on 64-bit Arm, SSE4.1 on x86-64, and scalar code on other targets. It is optimized in Debug builds too.
It is the slowest of the encoders, which the cache hides after the first load.
All encoding goes through [TextureEncoders.cpp](../../Source/Render/TextureEncoders.cpp), so replacing an encoder touches one file.

The cache is one `.ktx2` file per image and settings.
Its name is a 64-bit hash of the pixels, size, role, format, quality, the cache version and an encoder revision that is bumped by hand when an encoder or its settings change.
So a changed image or setting is a different file.
The file is a standard KTX2 container read by libktx and written by `TextureKTX2Writer.cpp`, so a texture viewer opens it.
The image role and the cache key are stored as key/value entries (see [TextureCache.h](../../Source/Render/TextureCache.h)).
A truncated or inconsistent file is rejected and the image is compressed again.
The device probe is `Capabilities::m_SupportsBC7 / BC5 / BC4 / Astc4x4`, filled in `CreateDevice` by both backends (SDL GPU asks `SDL_GPUTextureSupportsFormat`).
`QueryTextureCodecSupport` turns them into `TextureCodecSupport`.

## Mouse camera control

Source files: [CameraControls.h](../../Source/Render/CameraControls.h).

The material preview and the model viewer keep a camera of a few plain values, changed by free functions from drag pixels and wheel notches.
In the editor a left drag on the preview turns the shape and tilts the view, the wheel zooms and a middle-button drag pans.
A left drag on the Model Viewer picture orbits the camera and the wheel zooms.
A double click on either picture goes back to its first view.
Both cameras stop short of a vertical view and keep the distance inside named limits, and the preview pan has a limit too; without input the preview shows its resting view, and the Model Viewer turns around its own while Orbit is on (the default).

## Model showcase

Source files: [ModelShowcase.h](../../Source/Render/ModelShowcase.h).

`prismlab_render --scene stress --models a.glb,b.glb,grid --instances 20000 --cull gpu --screenshot out.png` fills the stress lattice with copies of real models.
Each is normalised to about one unit and tinted by a pattern of 8 tints over `StressDesc::m_MaterialVariantCount` variants (32 by default, `--material-variants N`; `--no-tint` gives 1).
They are drawn through the same CPU or GPU-driven path as the primitives.
A copy has one instance row per glTF node; `StressScene::m_PlacementFirstRow` and `m_RowFromPlacement` record which rows a placement owns and their transform below it.
So `--animate P` moves a copy's rows together and keeps the node transforms (ToyCar's 0.0001 node scale included).
[Docs/Screenshots/render_showcase_models_20000.png](../Screenshots/render_showcase_models_20000.png): 20,000 copies of FlightHelmet and SciFiHelmet from `Assets/` under `courtyard.exr`, with GPU culling.
The environment angle of this capture was not recorded; this command renders the same scene: `prismlab_render --scene stress --models Assets/FlightHelmet_1k.glb,Assets/SciFiHelmet_1k.glb --instances 20000 --cull gpu --env Assets/courtyard.exr --size 1600x900 --screenshot out.png`.
The tool picks its default backend: native Vulkan when the machine has it, else SDL GPU.
Material parameters are per instance in both paths, with the material id in the instance record and the factors in a storage buffer.
`prismlab_render_gpu_cull_gpu_tests` renders a 20,000-instance scene with 32 variants through the CPU path and the GPU path.
The two pictures are equal within the test's tolerance (mean difference under 1.5, under 1 % of pixels off by more than 24).
Textures per instance are the limit.
SDL GPU has no bindless tables, so the tables carry colour, metallic and roughness only.
A texture array indexed by material is possible if needed.
The viewer draws textured models, one draw per instance.

On native Vulkan with the bindless tier the showcase draws the models' real materials:
base colour, metallic-roughness, normal, occlusion and emissive textures times their factors, as glTF 2.0 defines them.
It draws them solid and single-sided: alpha modes, back faces, transmission, clear coat, sheen, specular, the index of refraction, texture transforms, the second UV set, the shading of unevenly scaled nodes and the glTF samplers are for the model viewer, and `--models` prints a warning for each that a model uses, samplers excepted.
[Shaders/BindlessCommon.hlsli](../../Source/Render/Shaders/BindlessCommon.hlsli) reads the material once (`EvaluateBindlessSurface`); [ForwardBindless.hlsl](../../Source/Render/Shaders/ForwardBindless.hlsl) lights it with one directional light and [ForwardEnvironmentBindless.hlsl](../../Source/Render/Shaders/ForwardEnvironmentBindless.hlsl) with the image based lighting of `--env`.
`--models` uses the studio environment (`Assets/studio.exr`) when it is found; `--no-env` keeps the directional light, `--env sky|file` names another environment, and `--no-tint` keeps every copy's own colours.
Without the bindless tier the showcase is not drawn (the textures need it).
Normal maps use the mesh's tangent (`Vertex::m_Tangent`, glTF `TANGENT`: xyz and the bitangent sign) when the model has one, and a frame derived per pixel from the UV derivatives when it has none; the map's blue channel is read, so the showcase stores normal maps with all channels (BC7) and not as BC5.
The vertex is 36 bytes (position, normal, UV, and a four-byte SNORM tangent).
`prismlab_render_showcase_environment_gpu_tests` draws a checkerboard sphere through both shaders and fails when the model's pixels are black or vary no more than the same model with factors only.

## GPU particles

Source files: [ParticleSystem.h](../../Source/Render/ParticleSystem.h), [Shaders/Particles.hlsl](../../Source/Render/Shaders/Particles.hlsl).

A pool of particles is simulated by three compute kernels:
reset, simulate plus compaction of the live ones, and indirect-draw arguments.
With the `wave-ops` tier the simulate kernel is `CSSimulateWave`, the same step with one atomic add per wave instead of one per live particle.
One indirect indexed draw of camera-facing quads draws them.
The CPU only supplies the time step.
`renderer.m_Particles = &system` makes `RenderScene` record the simulation before the forward pass and draw inside it.
The camera axes come from `ViewParameters`.
`prismlab_render --scene stress --models Assets/FlightHelmet_1k.glb,Assets/SciFiHelmet_1k.glb --instances 3000 --cull gpu --particles 20000 --env Assets/courtyard.exr --env-yaw 3 --frames 120 --size 1280x720 --screenshot out.png`: [Docs/Screenshots/render_showcase_particles.png](../Screenshots/render_showcase_particles.png) (a fountain among thousands of glTF models).
Numbers and limits are in [Benchmarks/Render.md](../Benchmarks/Render.md), "GPU particles".

## MSDF text

Source files: [UI/MSDFTextRenderer.h](../../Source/Render/UI/MSDFTextRenderer.h), [Shaders/MSDFText.hlsl](../../Source/Render/Shaders/MSDFText.hlsl).

Text from a multi-channel signed distance field atlas (`Source/UI`, see [its README](UI.md)).
It uses one textured quad per glyph and one pipeline with straight alpha blending.
A vertex carries its colour as four bytes, red in the low byte, which the vertex input reads as 0 to 1.
Edges are exactly one screen pixel wide at any zoom.

How the pixel shader decides ([Shaders/MSDFTextShading.hlsli](../../Source/Render/Shaders/MSDFTextShading.hlsli#L16-L46)):

1. It reads the atlas and takes the median of the three channels, `max(min(r, g), min(max(r, g), b))`; the median keeps corners sharp where one channel alone would round them.
2. It measures how many screen pixels the field's range spans from the derivatives of the uv (`fwidth`), never below 1, so the antialiasing ramp is one screen pixel wide at any zoom with the same atlas.
3. `EdgeCoverage` turns the signed distance into alpha with a ramp centred on the edge; the weight setting moves the edge.
4. The outline is the same distance shifted by the outline width, composited under the fill; the shadow is a second atlas read at an offset uv, composited under both.
5. The result is converted back to straight alpha, which the pipeline's blend state expects.

Cost:
one atlas sample per pixel, two with a shadow, and no per-size atlas, so one atlas serves every size.
Why a distance field instead of a bitmap font: one small atlas serves every size, and the shader can add weight, outline and shadow by changing a threshold.
No timing of the text pass is recorded in [Benchmarks/Render.md](../Benchmarks/Render.md).
`CreateMSDFTextRenderer` uploads the atlas and builds the pipeline.
`DrawMSDFText` records one pass (clear, then the quads) with weight, outline and shadow from a `ui::TextStyle`.
The shader has a second fragment entry, `PSMSDFTextSDL`, for SDL's GPU renderer (`SDL_GPURenderState`).
The editor uses it with `--renderer gpu`.
`prismlab_render_text_gpu_tests` renders the text at 0.25x, 1x and 8x on each backend.
It compares the result with the CPU reference and with `Tests/Golden/msdf_text_zoom_*.png`.
`--write` rewrites them from the CPU reference.

## Reference

The rest of this page is reference:
the source layout, the tests and what each proves, the limits and the planned work.

### Source layout

- `prismlab::render_core`.
  - Files: [Mesh.h](../../Source/Render/Mesh.h), [RenderTables.h](../../Source/Render/RenderTables.h), [Cull.h](../../Source/Render/Cull.h), [StressScene.h](../../Source/Render/StressScene.h), [CameraControls.h](../../Source/Render/CameraControls.h), [FrameGraph/FrameGraph.h](../../Source/Render/FrameGraph/FrameGraph.h), [RenderFormat.h](../../Source/Render/RenderFormat.h).
  - Needs:
    no SDL and no GPU; it needs only the engine libraries (core, jobs, profile, reflect, platform), which carry their own vendored allocator: builds and tests with every compiler.
- `prismlab::render_import`.
  - Files: [GLTFImport.h](../../Source/Render/GLTFImport.h), [ImageDecode.h](../../Source/Render/ImageDecode.h), [Tangents.h](../../Source/Render/Tangents.h), [MeshOptimize.h](../../Source/Render/MeshOptimize.h), [TextureCompression.h](../../Source/Render/TextureCompression.h), [TextureCache.h](../../Source/Render/TextureCache.h), [IBL.h](../../Source/Render/IBL.h).
  - Needs:
    `render_core` and the vendored cgltf, stb, miniz, bc7enc, astcenc, libktx, meshoptimizer, MikkTSpace: editor-time asset work.
- `prismlab::render_gpu`.
  - Files: [Device.h](../../Source/Render/Device.h), [Vulkan/VulkanDevice.h](../../Source/Render/Vulkan/VulkanDevice.h), [Renderer.h](../../Source/Render/Renderer.h), [MaterialPreview.h](../../Source/Render/MaterialPreview.h), [MaterialProgram.h](../../Source/Render/MaterialProgram.h), [MaterialCompile.h](../../Source/Render/MaterialCompile.h), [Shaders/Forward.hlsl](../../Source/Render/Shaders/Forward.hlsl).
  - Needs:
    SDL3, `prismlab::material`, vendored Vulkan headers and VulkanMemoryAllocator (apps build).
- `prismlab::render_ui`.
  - Files: [UI/StatsPanel.h](../../Source/Render/UI/StatsPanel.h).
  - Needs: ImGui.
- `prismlab_render`.
  Files: [Tools/RenderTool.cpp](../../Source/Render/Tools/RenderTool.cpp).
  It is the command-line tool.

### Tests

- `prismlab_render_tests`.
  What it proves: meshes well formed and wound outwards, frustum, cull equals brute force, radix sort stable, stream grouping and delta encoding, dirty ranges, handle checks.
  Where: host-free, every compiler.
- `prismlab_render_tests` (lights).
  What it proves: attenuation and range window, spot cone ramp, light table handles, shader packing (disabled lights skipped, one shadow caster), shadow fit contains the bounding sphere and snaps to whole texels, orthographic projection, glTF `KHR_lights_punctual` import.
  Where: host-free, every compiler.
- `prismlab_render_tests` (camera controls).
  What it proves: [Tests/CameraControlsTests.cpp](../../Source/Render/Tests/CameraControlsTests.cpp): the mouse cameras of the material preview and the model viewer ([CameraControls.h](../../Source/Render/CameraControls.h)): no input keeps the resting view bit for bit, a pan moves eye and target together, the pan, the elevation and the distance stay in their ranges, and the placement matches values worked out by hand.
  Where: host-free, every compiler.
- `prismlab_render_tests` (tangents).
  What it proves: [Tests/TangentTests.cpp](../../Source/Render/Tests/TangentTests.cpp): the tangent follows the UV direction and the bitangent points up the image, a mirrored island flips the sign not the bitangent, unit tangents orthogonal to the normals with split seams on a sphere, UV set 1, only normal-mapped primitives without tangents are processed (serial equals parallel), the importer generates tangents or keeps the file's.
  Where: host-free, every compiler.
- `prismlab_render_draw_list_allocation_tests`.
  What it proves: [Tests/ViewerDrawListAllocationTests.cpp](../../Source/Render/Tests/ViewerDrawListAllocationTests.cpp): the model viewer's draw lists ([ViewerDrawLists.h](../../Source/Render/ViewerDrawLists.h)) sort opaque draws front to back (single-sided before double-sided) and blended draws back to front, with ties in model order; a repeated frame takes nothing from the global heap.
  Where: host-free, every compiler.
- `engine_core_tests` (pending slots; the code lives in Core).
  What it proves: [Tests/PendingSlotsTests.cpp](../../Source/Core/Tests/PendingSlotsTests.cpp): the list of textures that await their first layout ([PendingSlots.h](../../Source/Core/PendingSlots.h)) stays ascending with each slot once, removed slots leave no rows, and it keeps its reserved storage.
  Where: host-free, every compiler.
- `prismlab_render_tests` (descriptor-set cache).
  What it proves: [Tests/DescriptorSetCacheTests.cpp](../../Source/Render/Tests/DescriptorSetCacheTests.cpp): the table ([DescriptorSetCache.h](../../Source/Render/DescriptorSetCache.h)) stays at its capacity over 10,000 distinct sets without new storage, gives up the set unused longest but none of the open frame, tells layouts and resource counts apart, agrees with a plain list through adds and removals, drops every set of the destroyed resources in one sweep so none is found again, and asks for a sweep when its list of them is full.
  Where: host-free, every compiler.
- `prismlab_render_tests` (frame-data ring).
  What it proves: [Tests/FrameDataRingTests.cpp](../../Source/Render/Tests/FrameDataRingTests.cpp): where a uniform push starts, how far the ring ([FrameDataRing.h](../../Source/Render/FrameDataRing.h)) grows for a push that does not fit, and when no ring can hold it.
  Where: host-free, every compiler.
- `prismlab_render_viewer_normal_golden_direct3d12`, `_sdlgpu-vulkan`, `_vulkan`.
  What it proves: the bump sphere with vertex tangents equals the same scene with the derivative frame (mean difference under 3 of 255) and the stored image.
  Where: needs a GPU and compiled shaders, else SKIP (77).
- `prismlab_render_tests` (mesh optimisation).
  What it proves: [Tests/MeshOptimizeTests.cpp](../../Source/Render/Tests/MeshOptimizeTests.cpp): a shuffled sphere keeps its triangle set and loses more than half its ACMR (figures printed), the second UV stream follows the vertex remap, LOD levels shrink with growing error and valid indices, `SelectLOD` picks the coarsest level under the pixel limit, serial and job-system runs give the same primitives, the importer optimises unless told not to.
  Where: host-free, every compiler.
- `prismlab_render_tests` (materials).
  What it proves: hand-written `.gltf` files in [Tests/MaterialTests.cpp](../../Source/Render/Tests/MaterialTests.cpp): alpha modes and cutoff, texture transform and its UV set override, sampler wrap and filter mapping, `TEXCOORD_1`, emissive strength / IOR / specular / clearcoat values and defaults, transmission and volume imported without a warning, the packed GPU constants and texture registers, the packed vertex (direction error, bitangent sign, missing attributes), `TextureTransformMatrix` against the specification, back-to-front sorting, mip chains with and without a job system, parallel decoding equal to serial, reflected material structs round-trip through JSON.
  Where: host-free, every compiler.
- `prismlab_render_viewer_alpha_golden_direct3d12`, `_sdlgpu-vulkan`, `_vulkan`.
  What it proves: three blended panes (the nearest is added first, so the order is the sort's), opaque spheres behind them and a masked card with a cut-out shadow match [Tests/Golden/viewer_alpha_blend.png](../../Source/Render/Tests/Golden/viewer_alpha_blend.png).
  Where: needs a GPU and compiled shaders, else SKIP (77).
- `prismlab_render_viewer_coat_golden_direct3d12`, `_sdlgpu-vulkan`, `_vulkan`.
  What it proves: five texture transforms (identity, scale, rotation, offset with a mirrored / clamped sampler, UV set 1) over five clearcoat weights match [Tests/Golden/viewer_clearcoat_transform.png](../../Source/Render/Tests/Golden/viewer_clearcoat_transform.png).
  Where: needs a GPU and compiled shaders, else SKIP (77).
- `prismlab_render_viewer_lights_golden_direct3d12`, `_sdlgpu-vulkan`, `_vulkan`.
  What it proves: the lit grid with a shadow-casting sun matches one stored image on every backend.
  Where: needs a GPU and compiled shaders, else SKIP (77).
- `prismlab_render_tests` (textures).
  What it proves: format choice for desktop, mobile, both and neither capability sets, unaligned sizes fall back; block and mip sizes; image roles from material use; mip filter (linear-light sRGB, renormalised normals); round trip PSNR above a floor for BC7 (sRGB and linear), BC5, BC4 and ASTC (colour, two-channel, one-channel); parallel compression equals serial; cache file (KTX2) round trip, damaged files rejected, cache hit on the second load.
  Where: host-free, every compiler.
- `prismlab_render_ui_tests`.
  What it proves: the stats panel draws a headless ImGui frame.
  Where: apps build.
- `prismlab_render_golden_direct3d12`, `_sdlgpu-vulkan`, `_vulkan`.
  What it proves: the preview image matches the stored PNG within tolerance, and the frame graph plan of that frame is asserted (1 render pass, 262144 attachment bytes).
  Where: needs a GPU and compiled shaders, else SKIP (exit 77).
- `prismlab_render_material_golden_direct3d12`, `_sdlgpu-vulkan`, `_vulkan`.
  What it proves: per fixture (orange metal, checker + Fresnel, the full node set, an image texture; parameters and baked), the generated HLSL on the GPU equals the CPU interpreter (`material::Interpret`) at 1024 points, all 13 surface fields; a parameter edit without recompile follows; a negative control proves the comparison can fail; the lit preview draws; texture slot 0 returns the CPU bilinear sample; the editor feed (`SyncMaterial`: recompile on a new version, values only without a compile, a broken text keeps the last good pipeline) and `EditorPreview` (one texture, renders only on change).
  Where: needs metagen (host builds), DXC, a GPU, else SKIP (77).
- `prismlab_render_gpu_cull_direct3d12`, `_sdlgpu-vulkan`, `_vulkan`.
  What it proves: GPU culling equals the CPU: visible count, per-mesh counts and row sets, offsets, indirect arguments, the GPU-written draw count; the row sets of both occlusion phases with a depth test that hides nothing; empty cases.
  Where: needs a GPU and the compute culling shaders, else SKIP (77).
- `prismlab_render_tests` (frame graph prepare).
  What it proves: a culled pass's prepare never runs; two prepares must overlap on two threads (fails if the work runs on the caller's own loop); one job per surviving prepare, also for passes merged into one render pass; no job system runs them in plan order.
  Where: host-free, every compiler.
- `prismlab_render_frame_prepare_direct3d12`, `_sdlgpu-vulkan`, `_vulkan`.
  What it proves: through `ExecuteFrameGraph`: job count, culled pass costs nothing, prepares finish before the first command, recording in plan order on the device thread; `RenderScene`'s CPU path builds its draw stream in the `Forward` prepare job.
  Where: needs a GPU and compiled shaders, else SKIP (77).
- `prismlab_render_golden_vulkan_without_<tier>`, `prismlab_render_gpu_cull_vulkan_without_<tier>`, `prismlab_render_occlusion_vulkan_without_<tier>`, `prismlab_render_viewer_{lights,alpha,coat}_golden_vulkan_without_all`.
  What it proves: native Vulkan with one tier (or all) forced off gives the same image, the same culling result and the same occlusion result.
  Where: needs a Vulkan 1.3 GPU, else SKIP (77).
- `prismlab_render_caps_vulkan`.
  What it proves: the capability report of the native backend prints.
  Where: needs a Vulkan 1.3 GPU, else SKIP (77).
- `prismlab_render_executor_tests`.
  What it proves: [Tests/FrameGraphExecutorTests.cpp](../../Source/Render/Tests/FrameGraphExecutorTests.cpp): two readback passes both run their callbacks in plan order and both copies are reported; [Tests/ViewerPictureHashTests.cpp](../../Source/Render/Tests/ViewerPictureHashTests.cpp): the model viewer's picture hash stays the same while nothing changes and follows the camera, scene, light, shadow and material graph inputs; [Tests/ShaderBlobTests.cpp](../../Source/Render/Tests/ShaderBlobTests.cpp): the shader blob reader opens only the file of the backend's format.
  Where: host-free, apps build.
- `prismlab_render_device_limits_direct3d12`, `_sdlgpu-vulkan`, `_vulkan`, `_vulkan_validation`, `_vulkan_two_slots`.
  What it proves: [Tests/DeviceLimitsGPUTest.cpp](../../Source/Render/Tests/DeviceLimitsGPUTest.cpp): 200 textures and 200 storage buffers at once; on native Vulkan a heap slot freed inside a frame is not reused in that frame, and a frame that pushes more uniform data than the ring holds grows it, then rolls over at the same size when needed, keeps every stage slot and makes an earlier dispatch read its constants; a push that cannot fit after rollover is logged, its draws and dispatches are skipped, and `EndFrame` returns false; with two frame slots (`_vulkan_two_slots`) a frame in each slot grows its own ring and leaves the other's; on a device with two slots, a frame submitted only after the next one was recorded still reads its own pushed constants and uploaded bytes; a particle capacity past one dispatch is refused; on native Vulkan a failed particle step is not drawn and a bind of a dead buffer stops the draws that would read the one before; the validation layer (loaded in the `_vulkan_validation` and `_vulkan_two_slots` runs when installed) reports nothing.
  Where: needs a GPU and compiled shaders, else SKIP (77).
- `prismlab_render_frame_slots_direct3d12`, `_sdlgpu-vulkan`, `_vulkan`.
  What it proves: [Tests/FrameSlotsGPUTest.cpp](../../Source/Render/Tests/FrameSlotsGPUTest.cpp): slot selection and the completed frame number (SDL GPU keeps one slot); on native Vulkan a destroy inside a frame waits for that frame, and with two slots each has its own command pools, descriptor pools and timestamp queries, which the other slot's frame leaves as they are; drops `PRISMLAB_FRAME_SLOTS` from its own environment, so the variable does not change the result (a separate CTest case runs it with the variable set).
  Where: needs a GPU, else SKIP (77).
- `prismlab_render_tests` (MSAA).
  What it proves: [Tests/SampleCountTests.cpp](../../Source/Render/Tests/SampleCountTests.cpp): the count a view gets from the device's counts and the values of `--msaa`; [Tests/FrameGraphMultisampleTests.cpp](../../Source/Render/Tests/FrameGraphMultisampleTests.cpp): the resolve plan (samples never stored, only the resolved bytes counted, the resolve target's transition), a resolve target read after its pass, the `SAMPLE_COUNT_MISMATCH` cases and pool slots per count.
  Where: host-free, every compiler.
- `prismlab_render_multisample_direct3d12`, `_sdlgpu-vulkan`, `_vulkan`, `_vulkan_sync_validation`.
  What it proves: [Tests/MultisampleGPUTest.cpp](../../Source/Render/Tests/MultisampleGPUTest.cpp): a 4-sample clear resolved into a single-sample texture holds the clear colour in every pixel, a multisampled texture is never read back, and the material preview at 4 samples has partly covered edge pixels that the 1-sample picture lacks while the two agree elsewhere; the validation layer reports nothing.
  Where: needs a GPU and compiled shaders, else SKIP (77).
- `prismlab_render_stress_bench`.
  What it proves: the stress path runs end to end.
  Where: any machine.
- `prismlab_render_viewer_bench`.
  What it proves: the viewer benchmark runs end to end (the material grid, 100 instances).
  Where: needs a GPU and compiled shaders, else SKIP (77).

Manual test: run `prismlab_render --preview out.png` on each backend and look at the image.
A lit orange sphere on a dark background is right.
To refresh the golden after an intended shading change: `prismlab_render --golden-check <golden.png> --backend direct3d12 --write`, look at it, commit it.

### Limits

The renderer has these limits:

- The preview and the stress path use one opaque pipeline with colour, metallic and roughness.
  The model viewer draws glTF materials (see above).
- MSAA covers the forward renderer (the stress scene and the material preview); the model viewer draws with one sample, and Hi-Z occlusion under MSAA needs native Vulkan with a MAX depth resolve (otherwise frustum only).
- GPU-driven culling is opt-in (`Renderer::m_CullMode`), not the default.
  A scene with more than `MAX_CULL_ROWS` instance rows (4194240) is culled on the CPU.
- Placed-resource aliasing exists only on native Vulkan.
  SDL GPU has pool reuse.
- Native Vulkan uses planned transitions by default; the full barrier path can be selected with `PRISMLAB_PLANNED_BARRIERS=0`.
- The editor draws the model viewer, the stress view and the material preview one after another on its one GPU device, each in frames of its own, and shows their pictures by reading them back to the CPU, except with the SDL GPU renderer (`--renderer gpu`), where the colour target is shown without a readback.
- Native Vulkan and SDL GPU share one device file that branches on the backend call by call.
- Textures are compressed on the CPU.
- A rollover of the frame-data ring does not submit the recorded work at once:
  the next pass that begins submits it, waits and frees the replaced rings.
  One pass that needs more than four rollovers (`MAX_FRAME_DATA_ROLLOVERS`) loses its later uniform pushes, and `EndFrame` returns false.
- The model viewer stores texture coordinates as half floats:
  from 32 upwards the step is 1/32 of a texture repeat or coarser, so widely tiled textures shift.
- The model viewer draws opaque surfaces front to back, single-sided before double-sided; what the extra material binds of that order cost is not measured.

Android: `render_core` and `render_gpu` compile.
`Tools/Android.py render` runs `prismlab_render` and its shaders as a render-only APK; it has run on the Android x86_64 emulator, not yet on a phone (see [PLATFORM_STATUS.md](../PLATFORM_STATUS.md)).

### Planned work

These are not built yet:

- One draw path: the model viewer as passes of the shared renderer.
- One backend function table in place of the per-call Vulkan and SDL GPU branches.
- Texture encoders on GPU compute, if measurements show a need.
- A frame-data ring rollover that submits, waits and reuses the ring.
- Full-precision texture coordinates for models whose coordinates are large.
- The opaque draw order measured against grouping by material.
- Cluster (meshlet) culling:
  test small groups of triangles against the frustum and the depth pyramid, not only whole instances.
- Cone culling:
  skip a cluster whose triangles all face away from the camera.
- Small-triangle culling:
  drop triangles that cover no sample before they reach the rasteriser.
