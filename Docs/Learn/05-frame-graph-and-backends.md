# The frame graph and the render backends

A frame is not a list of draw calls recorded in the order someone wrote them.
It is a small graph of passes, planned first and executed second, on one of two GPU backends behind a single `Device` API.

## The problem

A frame has a depth pass, a main colour pass, maybe a Hi-Z build for occlusion culling, maybe a readback for a thumbnail.
Hand-written, this has the usual problems:

- A pass that nobody uses still costs GPU time, and nobody dares delete it.
- Reading a texture before any pass wrote it is a silent bug.
- Temporary textures (a depth buffer, an intermediate colour) are allocated per pass, even when two of them are never alive at the same time.
- On tile-based mobile GPUs a render target that is written and never read later should never leave tile memory, but only the code that knows the whole frame can say so.
- The same frame must run on Direct3D 12 through SDL GPU on Windows and on native Vulkan 1.3, without two copies of the renderer.

## The idea

1. **Declare.** Each pass says, in a setup callback, which textures and buffers it writes (colour or depth attachments, storage writes) and reads (sampled, storage).
   Nothing is recorded yet.
2. **Compile.** From those declarations the graph is analysed as plain data: passes that do not contribute to an output are culled, a read before any write is an error, adjacent passes on the same attachments are merged into one render pass, load and store operations are derived, transient textures get pool slots by lifetime, and barriers between passes are computed.
3. **Execute.** The executor creates the GPU textures the plan asks for and records the surviving passes in plan order through the `Device`.

The plan is data (`FrameGraph`, `FrameGraphDebugView`), so tests check it without a GPU and the editor can draw it.

```mermaid
flowchart LR
    decl["declare<br/>AddPass(setup, execute)<br/>per pass, every frame"] --> comp["CompileFrameGraph<br/>cull, validate, merge,<br/>load/store ops, pool slots, barriers"]
    comp --> prep["RunFrameGraphPrepares<br/>one job per surviving prepare<br/>(CPU work: culling, draw streams)"]
    prep --> exec["ExecuteFrameGraph<br/>create GPU textures,<br/>record passes in plan order"]
    exec --> dev["render::Device"]
    dev -->|"m_Backend"| vk["native Vulkan 1.3<br/>Source/Render/Vulkan"]
    dev -->|"m_Backend"| sdl["SDL GPU<br/>Direct3D 12 or Vulkan"]
```

## A small example

The header comment of the frame graph shows the whole API in one frame ([FrameGraph.h](../../Source/Render/FrameGraph/FrameGraph.h#L17)), shortened:

```cpp
render::ResetFrameGraph(graph);
const render::FrameGraphTexture target = render::ImportTexture(graph, { .m_DebugName = "Preview", .m_Width = 256, .m_Height = 256 }, ...);
render::MarkOutput(graph, target);
render::AddPass(graph, "Forward",
    [&](render::FrameGraphPassBuilder& b)                    // setup: declare, do not record
    {
        render::WriteColorAttachment(b, target, { .m_HasClear = true });
        const render::FrameGraphTexture depth = render::CreateTransientTexture(b, { .m_DebugName = "Depth", ... .m_Format = render::TextureFormat::D32F });
        render::WriteDepthAttachment(b, depth, { .m_HasClear = true, .m_ClearValue = { { 1.0f } } });
    },
    [&](const render::FrameGraphPassContext& c) { /* record the draws */ });
render::CompileFrameGraph(graph, pool, frameAllocator);
```

Because `Depth` is written in the pass and never read afterwards, the plan never stores it: on a tile GPU it stays in tile memory.
If no pass wrote `target`, or nothing marked an output, the pass would be culled.

## The real code

### Declaring

- [`FrameGraph`](../../Source/Render/FrameGraph/FrameGraph.h#L455) is plain vectors: textures, buffers, passes, barriers, compiled passes, diagnostics.
- [`AddPass`](../../Source/Render/FrameGraph/FrameGraph.h#L587) takes a setup callback and an execute callback; a second overload adds a *prepare* callback for CPU work.
- [`FrameGraphPassBuilder`](../../Source/Render/FrameGraph/FrameGraph.h#L487) is the only way a pass declares what it touches: `WriteColorAttachment`, `WriteDepthAttachment`, `SampleTexture`, `ReadStorageTexture`, `WriteStorageTexture`, `ReadBuffer`, `WriteBuffer`, `ReadbackTexture`.
- [`FrameGraphPassType`](../../Source/Render/FrameGraph/FrameGraph.h#L120) is render, copy (readback), compute or transfer.
  Compute and transfer passes get no render pass; they record their own work between the render passes.

### Compiling

[`CompileFrameGraph`](../../Source/Render/FrameGraph/FrameGraph.cpp#L3443) works in numbered steps, one helper function per step, called in this order:

1. [culling](../../Source/Render/FrameGraph/FrameGraph.cpp) (`CullPasses`): a pass is needed when it writes an output or has a side effect, and so is every earlier writer of what it reads;
2. [validation](../../Source/Render/FrameGraph/FrameGraph.cpp) (`ValidatePassOrder`): read before write, and feedback loops;
3. [render pass groups](../../Source/Render/FrameGraph/FrameGraph.cpp) (`BuildCompiledPasses`): adjacent passes with the same attachments become one render pass;
4. [lifetimes](../../Source/Render/FrameGraph/FrameGraph.cpp) (`ComputeTextureLifetimes`) of each texture, in groups;
5. [load and store operations](../../Source/Render/FrameGraph/FrameGraph.cpp) (`DeriveAttachmentOps`): a store is only needed when the result is used afterwards or leaves the frame;
6. [pool slots](../../Source/Render/FrameGraph/FrameGraph.cpp) (`AssignPoolSlots`) for transient textures, reusable once the previous user's last group has passed;
7. [barriers](../../Source/Render/FrameGraph/FrameGraph.cpp) (`PlanBarriers`) between passes, from the last writer and the readers since.
8. [planned transitions](../../Source/Render/FrameGraph/FrameGraph.cpp) (`PlanTransitions`): the state every resource is in before each pass, and the transitions the next use needs.

It reports problems as [`FrameGraphDiagnostic`](../../Source/Render/FrameGraph/FrameGraph.h#L243) values (a read of something nobody wrote, an out-of-memory), never as an exception.
Textures with equal format and size and disjoint lifetimes share a pool slot ([`FrameGraphPool`](../../Source/Render/FrameGraph/FrameGraph.h#L419)); a slot unused for more than `FRAME_GRAPH_POOL_IDLE_FRAMES` (8) frames is released.
The tests that pin each rule have no GPU: [FrameGraphTests.cpp](../../Source/Render/Tests/FrameGraphTests.cpp#L211) builds the material-preview graph and checks culling, merging, load/store ops and pool reuse.

### Memory and barriers: what the plan buys

Two things in the plan are easy to skip over and are the reason to have a plan at all.

**Memory reuse has two levels.**
The first is the pool slot above, on every backend: two textures of equal format and size that are never alive at the same time share one GPU texture.
The second is memory aliasing, native Vulkan only (the `aliasing` tier).
[`PlanAliasing`](../../Source/Render/FrameGraph/FrameGraph.cpp#L298) takes the pool slots with their byte sizes and lifetimes and places them in one memory block.
It sorts the slots by size, largest first, and puts each at the lowest aligned offset that overlaps no already placed slot that is alive at the same time.
So a depth buffer and a Hi-Z level that are never alive together can share the same bytes, even though their formats differ.
When bytes are reused, a hand-off barrier is recorded so the GPU finishes the old user before the new one starts.
The executor rebuilds the block only when the placement changes, so a steady frame allocates nothing.

**Barriers come from the plan, not from habit.**
A GPU must be told when one piece of work waits for another and in which layout a texture's memory must be for its next use.
The safe default is a full barrier at every pass boundary.
The plan knows every use of every resource, so [`PlanTransitions`](../../Source/Render/FrameGraph/FrameGraph.cpp#L1927) records, per pass, only the transitions that are needed: the resource, its state before (stages, access, layout) and after.
A second read at a stage that already saw the last write records nothing.
On native Vulkan the executor batches each pass's rows into `vkCmdPipelineBarrier2` calls: none when the pass needs no barrier, and a separate earlier call for aliasing barriers.
That is on by default (`DeviceDesc::m_ShouldUsePlannedBarriers`, [Device.h](../../Source/Render/Device.h#L491)); the environment variable `PRISMLAB_PLANNED_BARRIERS=0` turns it off and brings back the full barrier.
SDL GPU places its own barriers and ignores the switch.
Measured on native Vulkan in [Benchmarks/Render.md](../Benchmarks/Render.md) ("Planned barriers"): frame wall time fell in every scene tried, by 0.3 % to 18.9 %, and GPU time by 2.8 % to 22.5 %.
[Docs/Modules/Render.md](../Modules/Render.md) has the step-by-step version of both, with diagrams.

### Preparing: where the job system comes in

[`RunFrameGraphPrepares`](../../Source/Render/FrameGraph/FrameGraph.cpp#L1026) walks the surviving passes and submits one job per prepare callback on the application's job system ([guide 4](04-job-system.md)).
A culled pass costs nothing: its prepare is never submitted.
A prepare reads only what its pass declared, writes only what its own execute reads, and makes no GPU call, so prepares of one frame may overlap safely.

### Executing

[`ExecuteFrameGraph`](../../Source/Render/FrameGraph/FrameGraphExecutor.cpp#L719) creates and recreates the GPU textures of the pool slots ([`FrameGraphGPUPool`](../../Source/Render/FrameGraph/FrameGraphExecutor.h#L47)), turns each compiled render pass into one device render pass with the planned load and store operations, and calls the execute callbacks of the passes merged into it.
Recording happens on the calling thread, because the device has one open command buffer with one set of binding state at a time.
Real graphs are built in [`RenderScene`](../../Source/Render/Renderer.cpp#L2126) and [`ViewerRender`](../../Source/Render/ModelViewer.cpp#L3192).

### One `Device`, two backends

[`DeviceBackend`](../../Source/Render/Device.h#L312) is `SDL_GPU` or `VULKAN`.
[`Device`](../../Source/Render/Device.h#L446) holds the backend tag, pointers to both backend states (only one is set) and the resources as handle pools ([guide 1](01-dod-tables-and-handles.md)): `m_Buffers`, `m_Textures`, `m_Shaders` and more.
Callers never see an SDL or Vulkan header; a `TextureHandle` is a generation-checked index, not a native object.

[`CreateDevice`](../../Source/Render/Device.cpp#L856) tries native Vulkan first: [`CreateVulkanDevice`](../../Source/Render/Vulkan/VulkanDevice.h) probes the features and, if they are all there, the backend is `VULKAN`; otherwise it fills a fallback reason and SDL GPU is used (Direct3D 12 on Windows).
Each API function then dispatches on the tag.
[`BindGraphicsPipeline`](../../Source/Render/Device.cpp#L2967) is the typical shape: `if (IsVulkan(device)) { vulkan::BindVulkanGraphicsPipeline(...); return; }`, else the SDL call.
Features above the Vulkan 1.3 baseline (bindless, aliasing, transient attachments) are *tiers*, probed per device, each with a fallback path ([`DeviceFeature`](../../Source/Render/Device.h#L321)).

The frame graph never touches a backend directly, so the same plan runs on both.
The golden-image tests render a scene on each backend and compare the pictures.

## Try it

- Run the tests: `python -I Tools/Check.py --fast` (the frame graph cases need no GPU), then read the `FrameGraphTests` names; each is one rule of the planner.
- Call `render::DescribeFrameGraph(graph)` after compiling to print the plan as text: culled passes, merged passes, pool slots.
- Set `DeviceDesc::m_Backend` to `"vulkan"`, `"sdlgpu"`, `"direct3d12"` or `"sdlgpu-vulkan"` and compare the logged `render: native Vulkan on ...` or `render: GPU device on ...` line.

## Without the VS Code extension

The extension only makes the links in this guide and the `// Guide:` comments in the code clickable.
Everything works without it.

- On GitHub, a link ending in `#L1183` opens the file at that line.
- In VS Code, open the file with `Ctrl+P` and the path from the link, then jump with `Ctrl+G` and the line number.
- From a terminal, run `code -g Source/Render/FrameGraph/FrameGraph.cpp:1183` from the repository root.
- A header line `// Guide: Docs/Learn/05-frame-graph-and-backends.md` is a plain path: copy it into `Ctrl+P`.
- `python -I Tools/CheckDocLinks.py` checks that every link in the guides still points at the code it names.

## Where next

[The undo tree](06-undo-tree.md) is the other data-oriented system every editor edit goes through.
