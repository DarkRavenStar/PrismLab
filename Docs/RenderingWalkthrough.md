# Rendering walkthrough: from mesh and material to the pixel

A glTF file on disk becomes a pixel on the screen in eight stages: import, tables, filling them, culling, the frame graph, the backend, the shaders and the display.
Read this before the module pages if you know C++ and the basics of a GPU but not this renderer.
Timings come from the measurement pages under [Benchmarks](Benchmarks/README.md), and each one names its page.

## Words used on this page

- A **table** is a set of arrays in which one index, the **row**, names one thing.
  A **struct of arrays** keeps one array per field, so a loop that needs two fields reads only those two arrays.
- A **handle** is a slot index plus a **generation** counter, so a handle to a freed and reused slot is detected ([Learn/01-DODTablesAndHandles.md](Learn/01-DODTablesAndHandles.md)).
- A **job** is a piece of work that a worker thread runs.
  `jobs::ParallelFor` splits a range into chunks, shares them between the threads and returns when all are done; with no job system it runs the same chunks in order on the calling thread ([Learn/03-JobSystem.md](Learn/03-JobSystem.md)).
- A **pass** is one step of a frame that draws, computes or copies.
  A **frame graph** is the list of passes of one frame, each declaring what it reads and writes, planned before any GPU command is recorded (stage 5).
- A **pipeline** is the GPU's compiled shader plus its fixed state.
  A **barrier** tells the GPU to finish earlier work on a resource before later work uses it.

## The map

Two renderers sit behind the same `Device` API.

- **Path A, the model viewer.**
  It draws one imported model with textures, lights and shadows.
  The entry points are [`ViewerSetModel`](../Source/Render/ModelViewer.h#L345) (upload) and [`ViewerRender`](../Source/Render/ModelViewer.cpp#L580) (draw one frame).
  The editor's model viewer and the render tool use it.
- **Path B, the instance tables.**
  It draws many instances of shared meshes with a small material, through [`RenderScene`](../Source/Render/Renderer.cpp#L2385).
  [The editor's stress panel](../Source/Editor/StressGPU.cpp#L276), the material preview and the render tool use it.

Both paths record a frame graph, run it on a `Device`, and draw into an offscreen colour texture.
Neither draws into a swapchain image.
Stage 8 says how that texture reaches the screen.

```mermaid
flowchart TD
    file[".gltf / .glb file"] --> import["1. ImportGLTFFile<br/>ModelAsset"]
    import --> viewer["Path A: ViewerSetModel<br/>one draw per primitive instance"]
    import --> tables["2. Path B: MeshTable, MaterialTable,<br/>InstanceTable"]
    scene["3. scene or stress scene<br/>fills the instance table"] --> tables
    tables --> cull["4. cull, sort key, draw stream<br/>(CPU path or GPU path)"]
    viewer --> lists["4. viewer draw lists"]
    cull --> graph["5. frame graph<br/>compile + execute"]
    lists --> graph
    graph --> device["6. Device<br/>native Vulkan or SDL GPU"]
    shaders["7. HLSL shaders<br/>+ generated GPU structs"] --> device
    device --> target["offscreen colour texture"]
    target --> screen["8. panel on the screen<br/>or readback to the CPU"]
```

## 1. Import: glTF file to ModelAsset

**In:** a `.gltf` or `.glb` file, or its bytes.
**Out:** a [`ModelAsset`](../Source/Render/ModelAsset.h#L97) and a [`GLTFReport`](../Source/Render/GLTFImport.h#L82) (one error string, a list of warnings, and the tangent and mesh-optimisation figures).
**Functions:** [`ImportGLTFFile`](../Source/Render/GLTFImport.cpp#L2682) reads the file and calls [`ImportGLTFMemory`](../Source/Render/GLTFImport.cpp#L2574).
The longer story of this stage is in [Learn/06-AssetImport.md](Learn/06-AssetImport.md).

The steps run in this order, cheapest check first:

1. [`cgltf_parse`](../Source/Render/GLTFImport.cpp#L2351) reads the JSON and the binary container.
2. [`FindUnimplementedExtension`](../Source/Render/GLTFImport.cpp#L2466) refuses a file whose `extensionsRequired` lists an extension outside [`IMPLEMENTED_EXTENSIONS`](../Source/Render/GLTFImport.cpp#L36), and the error names it.
3. [`cgltf_load_buffers`](../Source/Render/GLTFImport.cpp#L890) loads the binary data through a reader that refuses a path leaving the model's folder ([`NormalizeURIInsideModelFolder`](../Source/Render/GLTFImport.cpp#L642)).
4. [`ValidateParsedGLTF`](../Source/Render/GLTFImport.cpp#L2535) checks that every accessor range lies inside its buffer ([`IsEveryRangeInside`](../Source/Render/GLTFImport.cpp#L1284)) and aligned to its component size ([`IsEveryAccessorAligned`](../Source/Render/GLTFImport.cpp#L2520)), and then runs `cgltf_validate`.
5. When the file uses `EXT_meshopt_compression`, [`DecodeMeshoptViews`](../Source/Render/GLTFImport.cpp#L2664) decodes the compressed views.
6. [`ImportParsed`](../Source/Render/GLTFImport.cpp#L2361) copies everything into our own data, in this order: samplers, materials, images, the node tree, then the primitives.

Inside `ImportParsed`:

- [`DecodeImages`](../Source/Render/GLTFImport.cpp#L2193) decodes every image with `ParallelFor`, one image per chunk.
- [`ImportScene`](../Source/Render/GLTFImport.cpp#L2257) walks the node tree of the file's scene ([`ImportOneNode`](../Source/Render/GLTFImport.cpp#L1794) per node).
  A **primitive** is one drawable piece of a glTF mesh with one material.
  Each primitive is queued once, and one instance is added for every placement of it, with the node's world transform.
  A transform with a [negative determinant](../Source/Render/GLTFImport.cpp#L1783) sets `m_IsMirrored`, because it turns every triangle's winding around.
- [`ConvertPendingPrimitives`](../Source/Render/GLTFImport.cpp#L1971) then runs [`ImportPrimitive`](../Source/Render/GLTFImport.cpp#L1615) once per queued primitive with `ParallelFor`, one primitive per chunk.
  It reads positions, normals, uvs and indices, computes missing normals, and computes the bounding sphere ([`ComputeBoundingSphere`](../Source/Render/GLTFImport.cpp#L1690)).
- A file with [no triangle mesh](../Source/Render/GLTFImport.cpp#L2294) is an error.
- When the import options ask for it (the default), [`GenerateModelTangents`](../Source/Render/GLTFImport.cpp#L2435) adds tangents to normal-mapped primitives that have none, and [`OptimizeModel`](../Source/Render/GLTFImport.cpp#L2439) reorders triangles and vertices for the GPU (and can build simplified levels of detail).

**Data layout.**
A [`ModelAsset`](../Source/Render/ModelAsset.h#L97) is a set of plain vectors: primitives, materials, images, samplers, nodes, instances and lights.
Records refer to each other by index, not by pointer.
A [`Vertex`](../Source/Render/Mesh.h#L15) is 36 bytes: position, normal, uv and a packed tangent.
A [`ModelPrimitive`](../Source/Render/ModelAsset.h#L58) keeps the second uv set, the tangents and the simplified index ranges in separate arrays beside the vertices.
A [`ModelInstance`](../Source/Render/ModelAsset.h#L84) is one draw of one primitive at one world transform.

**Jobs.**
The caller passes a job system in [`GLTFImportOptions`](../Source/Render/GLTFImport.h#L103), and the model is the same for any worker count.
[The render tool](../Source/Render/Tools/RenderToolViewer.cpp#L308) passes one.
The editor runs the whole import as one background job.
It then prepares the images (compression is covered in [Modules/Render.md](Modules/Render.md#texture-compression)) and only then hands the model to [`ViewerSetModel`](../Source/Render/ModelViewer.h#L345) ([the editor](../Source/Editor/ModelViewerGPU.cpp#L374)).
See [`ModelLoadStage`](../Source/Editor/ModelLoad.h#L16).
Its import call in [`ImportModel`](../Source/Editor/ModelLoad.cpp#L69) passes no job system, so inside that job the images decode one after the other.
It passes a stop flag: closing the editor or choosing another model ends the import before its next image or primitive.

```mermaid
flowchart LR
    bytes["file bytes"] --> parse["cgltf_parse"]
    parse --> ext["required extensions<br/>checked"]
    ext --> buf["buffers loaded<br/>(inside the model folder)"]
    buf --> val["ranges + cgltf_validate"]
    val --> img["images decoded<br/>one chunk each"]
    img --> nodes["nodes flattened to<br/>world transforms"]
    nodes --> prim["primitives converted<br/>one chunk each"]
    prim --> opt["tangents, optimise,<br/>bounds"]
    opt --> asset["ModelAsset"]
```

The extension check comes early because a file that requires an extension the importer cannot read cannot be imported correctly.
Refusing it before any buffer is loaded gives a clear error instead of wrong data.

## 2. Tables: meshes, materials and instances

**In:** meshes, materials and instance descriptions.
**Out:** three CPU tables that are the source of truth for path B: [`MeshTable`](../Source/Render/RenderTables.h#L103), [`MaterialTable`](../Source/Render/RenderTables.h#L170) and [`InstanceTable`](../Source/Render/RenderTables.h#L231).
They live in [RenderTables.h](../Source/Render/RenderTables.h).

- **Meshes.**
  [`AddMesh`](../Source/Render/RenderTables.cpp#L156) copies geometry into shared vertex and index arrays, into the first hole that fits ([`TakeFreeRange`](../Source/Render/RenderTables.cpp#L23), first fit), else at the end.
  A [`MeshRecord`](../Source/Render/RenderTables.h#L75) says which slice of those arrays one mesh owns, its bounding sphere, and up to three simplified levels of detail stored right behind the full mesh.
  A mesh is named by a handle; there are at most [`MAX_MESHES`](../Source/Render/RenderTables.h#L22) (12 bits of the sort key).
  The table logs recent geometry changes (the last [`MAX_GEOMETRY_CHANGES`](../Source/Render/RenderTables.h#L101)), so a renderer that is only a little behind uploads just those ranges; one further behind uploads everything.
- **Materials.**
  A [`MaterialRecord`](../Source/Render/RenderTables.h#L152) holds the base colour, metallic, roughness, emissive factors and five texture numbers.
  There are at most [`MAX_MATERIALS`](../Source/Render/RenderTables.h#L23) (16 bits of the sort key).
  The table has one version number, and the GPU copy is re-uploaded whole when it changes, because materials are few.
- **Instances.**
  The [`InstanceTable`](../Source/Render/RenderTables.h#L231) is a struct of arrays.
  The first four arrays hold the world bounding sphere (x, y, z, radius) and are kept apart because the cull loop reads only those and the pass mask.
  The other arrays hold the pass mask (a bit per [`PassType`](../Source/Render/RenderTables.h#L32); 0 means free or hidden), the 3x4 world transform, the mesh index and generation, and the material index.
  An instance is named by its row number, and the row is the same row in the GPU instance buffer.
  Rows stay put until [`RemoveInstance`](../Source/Render/RenderTables.cpp#L498) frees one for reuse, so a row carries no generation: do not keep a row after removing it.
  [`AddInstance`](../Source/Render/RenderTables.cpp#L459) computes the world sphere from the mesh's sphere and the transform, and [`SetTransforms`](../Source/Render/RenderTables.cpp#L541) does the same for many rows at once, 64 at a time.
  [`HideInstancesOfRemovedMeshes`](../Source/Render/RenderTables.cpp#L577) clears the pass mask of rows whose mesh was removed; [`RenderScene`](../Source/Render/Renderer.cpp#L2385) calls it before culling.

**Dirty blocks.**
[`MarkDirty`](../Source/Render/RenderTables.cpp#L297) marks the block of [`DIRTY_BLOCK_ROWS`](../Source/Render/RenderTables.h#L21) (256) rows that contains a changed row.
Each block holds the table version at which it last changed, and each renderer keeps its own [`DirtyRowsReader`](../Source/Render/RenderTables.h#L204) with the version it has already copied.
[`CollectDirtyRanges`](../Source/Render/RenderTables.cpp#L323) turns the blocks newer than that version into runs of rows, and [`MarkDirtyRowsSeen`](../Source/Render/RenderTables.cpp#L366) moves the reader on after the copy.
Several renderers can therefore mirror one table without hiding each other's changes.
The cost is measured in [Benchmarks/Render.md, "GPU frames"](Benchmarks/Render.md#gpu-frames-offscreen-960-x-540-1--of-the-instances-move-every-frame): moving 1 % of 100,000 rows dirties 5 blocks, so 1,280 rows (80 KiB) are uploaded instead of the 6.4 MB table.

**GPU records.**
The renderer packs rows into plain records that the shaders read: [`InstanceGPU`](../Source/Render/RenderTables.h#L298) (64 bytes: the 3x4 transform and the material id), an opt-in [`InstancePackedGPU`](../Source/Render/RenderTables.h#L315) (32 bytes), [`MaterialGPU`](../Source/Render/RenderTables.h#L329) (80 bytes), [`CullRecordGPU`](../Source/Render/RenderTables.h#L342) (32 bytes, for GPU culling) and [`MeshRecordGPU`](../Source/Render/RenderTables.h#L355) (64 bytes).
[Benchmarks/Render.md, "Memory per instance row"](Benchmarks/Render.md#memory-per-instance-row) gives the bytes per row: 80 bytes per instance on the CPU and 64 on the GPU for the instance record.

```mermaid
flowchart LR
    subgraph meshes["MeshTable"]
        vtx["vertices[ ... ]<br/>indices[ ... ]"]
        rec["MeshRecord per mesh:<br/>slice + sphere + LOD slices"]
    end
    subgraph mats["MaterialTable"]
        mrec["MaterialRecord<br/>(id = pool index)"]
    end
    subgraph inst["InstanceTable, one row per instance"]
        b["bounds x, y, z, radius"]
        m["pass mask"]
        t["world transform"]
        r["mesh, material"]
    end
    inst --> upload["dirty 256-row blocks<br/>packed into InstanceGPU rows"]
    rec --> upload2["geometry change log<br/>-> vertex and index buffers"]
    mrec --> upload3["whole table when its<br/>version changes"]
```

## 3. Filling the instance table

Four callers fill the tables or feed the renderer from a scene:

- The stress scene calls [`AddMesh`](../Source/Render/RenderTables.cpp#L156), [`AddMaterial`](../Source/Render/RenderTables.cpp#L286) and [`AddInstance`](../Source/Render/RenderTables.cpp#L459) for many copies of five procedural shapes ([StressScene.cpp](../Source/Render/StressScene.cpp#L133)); the editor's stress panel and the render tool draw it.
- [`CreateModelShowcase`](../Source/Render/ModelShowcase.cpp#L515) copies a loaded `ModelAsset` into the tables, one mesh per primitive and one instance per model instance, with the material factors and, on native Vulkan with the bindless tier, the textures.
- [the material preview](../Source/Render/MaterialPreview.cpp#L77) adds one instance of a preview shape.
- The editor's scene (a table of nodes with parents, see [Modules/Scene.md](Modules/Scene.md)) feeds the renderer through the model viewer.
  [`FillSceneFromModel`](../Source/Scene/ModelScene.h#L34) turns a model's nodes into scene nodes, and [`UpdateTransforms`](../Source/Scene/Scene.h#L266) computes world matrices level by level with `ParallelFor`.
  Then [`ExportInstanceWorlds`](../Source/Scene/ModelScene.cpp#L189) writes one world matrix and one shown flag per `ModelAsset` instance.
  [The editor's model viewer](../Source/Editor/ModelViewerGPU.cpp#L762) passes them to [`ViewerSetInstanceTransforms`](../Source/Render/ModelViewerModel.cpp#L263), so path A moves with the scene.

## 4. Culling, sort key and draw stream

**Culling** drops the objects the camera cannot see.
The **frustum** is the camera's visible volume, bounded by six planes.
This stage is where path B builds the list of draws; path A has a smaller version at the end.

### The CPU path (the default)

**In:**
the instance and material tables and a [`CullView`](../Source/Render/Cull.h#L19) (frustum, camera position, far distance, pass).
**Out:** a [`DrawList`](../Source/Render/Cull.h#L144): a stream of 32-bit command words plus the instance rows in draw order.
[`PrepareDrawStream`](../Source/Render/Cull.cpp#L412) chains four steps, and each is its own function so it can be timed and tested alone:

1. [`CullInstances`](../Source/Render/Cull.cpp#L159) reads only the four bound arrays and the pass mask, and tests each bounding sphere against the six planes with SIMD ([`core::CullSpheres`](../Source/Render/Cull.cpp#L161), four or eight spheres per step).
   The visible row numbers come out in row order.
2. [`BuildDrawItems`](../Source/Render/Cull.cpp#L222) makes one item (key, row) per visible row.
   The **sort key** is one 64-bit integer, most significant first ([`MakeSortKey`](../Source/Render/Cull.cpp#L80), [the key layout](../Source/Render/Cull.h#L39)): pass (4 bits), pipeline (8), mesh (12), level of detail (2), material (16) and distance to the camera over the far distance (22).
   The level of detail comes from [`SelectInstanceLOD`](../Source/Render/Cull.cpp#L102): the coarsest level whose error, projected to the screen, stays under a limit in pixels.
3. [`SortDrawItems`](../Source/Render/Cull.cpp#L245) is a stable least-significant-digit radix sort:
   11 bits per pass, six passes over the 64 bits, all histograms counted in one scan, and a pass whose digit is the same for every key is skipped.
   Equal keys keep their row order, so the result is deterministic.
4. [`BuildDrawStream`](../Source/Render/Cull.cpp#L323) walks the sorted items and encodes [`DrawOp`](../Source/Render/Cull.h#L113) words: the operation in the top 8 bits, an argument in the low 24.
   A `SET_PIPELINE` or `SET_MESH` word appears only when that state changes.
   Neighbours with the same pass, pipeline, mesh and level become one `DRAW` with an instance count, so different materials of one mesh share one instanced draw.
   `DRAW` carries only the count, because the first instance is the running total of the earlier draws ([`RunDrawList`](../Source/Render/Cull.h#L156) adds it up).

One integer sort is cheaper than a comparison sort with a multi-field comparator.
The field order puts the most expensive state change first, so a sorted list changes pipeline least often, and depth in the lowest bits gives near-to-far order inside one material.

**Jobs.**
The renderer does not call the serial functions directly.
The `Forward` pass's prepare callback ([`PrepareCPUDrawStream`](../Source/Render/Renderer.cpp#L1361)) calls [`PrepareDrawStreamSystem`](../Source/Render/RenderSystems.cpp#L403).
[`CullSystem`](../Source/Render/RenderSystems.cpp#L69) splits the rows into chunks with `ParallelFor`, prefix-sums the per-chunk counts, and gathers in a second `ParallelFor`.
A **prefix sum** turns per-chunk counts into the start position of each chunk's output.
[`DrawItemSystem`](../Source/Render/RenderSystems.cpp#L140) builds the keys in parallel, and [`SortSystem`](../Source/Render/RenderSystems.cpp#L335) counts histograms per chunk, does a serial prefix over digit and chunk, and scatters in parallel.
[`BuildDrawStream`](../Source/Render/Cull.cpp#L323) stays serial.
The header states that the output is [byte-equal](../Source/Render/RenderSystems.h#L8) to the serial version for any worker count.

**Replay.**
[`GPUDrawSink`](../Source/Render/Renderer.cpp#L301) receives the decoded stream from [`RunDrawList`](../Source/Render/Cull.h#L156) and turns each `DRAW` into one `DrawIndexed` call.
Its [SetPipeline](../Source/Render/Renderer.cpp#L307) does nothing, because path B has one pipeline today.

**Measured.**
At 100,000 instances (22,549 visible, 5 draws) the stress scene cost 0.317 ms for the cull, 0.294 ms for keys and sort, 0.017 ms for the stream, and 0.631 ms in total on one thread; the cull figure is from the scalar loop before `CullSpheres` ([Benchmarks/Render.md, "CPU"](Benchmarks/Render.md#cpu)).

```mermaid
flowchart LR
    table["instance table<br/>struct of arrays"] --> cull["CullInstances<br/>SIMD sphere vs 6 planes"]
    cull --> keys["BuildDrawItems<br/>64-bit key + row"]
    keys --> sort["SortDrawItems<br/>stable radix sort"]
    sort --> stream["BuildDrawStream<br/>SET_PIPELINE / SET_MESH / DRAW<br/>+ row list"]
    stream --> replay["RunDrawList<br/>DrawIndexed calls"]
```

### The GPU path

A **compute shader** is a GPU program that only processes data.
Four compute kernels in [Cull.hlsl](../Source/Render/Shaders/Cull.hlsl) do the same work on the GPU, and write **indirect draws**: draw arguments that the GPU reads from a buffer, so the CPU never sees the visible set.

- [`CSReset`](../Source/Render/Shaders/Cull.hlsl#L379) zeroes the counters.
- [`CSCount`](../Source/Render/Shaders/Cull.hlsl#L406) runs one thread per instance row:
  it tests visibility, picks the level of detail, and takes the next position in the row's **bucket**, which is one (level of detail, mesh slot) pair, with one atomic add.
- [`CSOffsets`](../Source/Render/Shaders/Cull.hlsl#L477) runs one group that prefix-sums the bucket counts and writes one indexed indirect draw per non-empty bucket.
- [`CSScatter`](../Source/Render/Shaders/Cull.hlsl#L544) runs one thread per row and writes the row number at its bucket's offset plus its position, with no second visibility test.

The forward pass then draws with one `DrawIndexedIndirectCount`.
The default is the CPU path (`Renderer::m_CullMode` starts as `CPU`).
With [`CullMode`](../Source/Render/GPUCuller.h#L84) `AUTO`, [`ChooseFramePath`](../Source/Render/Renderer.cpp#L465) picks the GPU path when it is ready and the table's row count is inside both limits.
The table may have at most [`MAX_CULL_ROWS`](../Source/Render/GPUCuller.h#L51) rows and needs at least [`GPU_CULL_MIN_INSTANCES`](../Source/Render/GPUCuller.h#L92) rows.
Once a frame took the GPU path, `AUTO` keeps it down to [`GPU_CULL_STAY_MIN_INSTANCES`](../Source/Render/GPUCuller.h#L95) (24,000) rows.
The GPU path gives up the sort by material and depth, and the order of rows inside one bucket is not deterministic; the set of rows is.
At 100,000 instances the frame wall time fell from 1.470 ms to 0.972 ms, and at 1,000,000 from 13.168 ms to 6.503 ms ([Benchmarks/Render.md, "GPU-driven tier"](Benchmarks/Render.md#gpu-driven-tier-compute-culling-and-indirect-draws)).

### Occlusion culling with Hi-Z

**Occlusion culling** also drops objects hidden behind others.
A **Hi-Z pyramid** is a set of smaller and smaller copies of the depth image in which each texel keeps the farthest depth of the 2x2 block below it; [`CSBuildLevels`](../Source/Render/Shaders/Hiz.hlsl#L59) builds up to [`HIZ_MAX_LEVELS`](../Source/Render/Occlusion.h#L45) levels in a few compute dispatches.
It sits on top of the GPU path and is [off by default](../Source/Render/Occlusion.h#L65).
Because a pyramid needs depth and depth needs drawing, the frame runs in two phases:

1. Phase 1 culls with the frustum and keeps only the instances that were drawn last frame (a per-row history); `Forward` draws them and writes depth.
2. The depth is reduced to the pyramid.
3. Phase 2 draws the remaining instances in the frustum that are not hidden by the pyramid ([`IsOccluded`](../Source/Render/Shaders/Cull.hlsl#L274)), in `ForwardPhase2`.
4. [`CSHistory`](../Source/Render/Shaders/Cull.hlsl#L563) re-tests every instance and stores the history for the next frame.

At 1,000,000 instances on the stress scene (Release build, MSVC) the frame wall time fell from 6.673 ms to 2.204 ms because far fewer triangles were drawn ([Benchmarks/Render.md, "Hi-Z occlusion culling"](Benchmarks/Render.md#hi-z-occlusion-culling)).

### Path A: the viewer's draw lists

The model viewer culls and sorts a few hundred draws, not millions of rows, so it does this on the CPU.
[`BuildViewerDrawListsSystem`](../Source/Render/ViewerDrawLists.cpp#L509) skips hidden and empty draws and draws outside the camera ([a sphere-against-frustum test](../Source/Render/ViewerDrawLists.cpp#L548)), then splits the rest into opaque draws (front to back) and blended or transmissive draws (back to front).
[`ChooseDrawRange`](../Source/Render/ModelViewerPasses.cpp#L35) picks a level of detail from the projected error, and the lists are batched so equal draws become one instanced `DrawIndexed`.

## 5. The frame graph

A frame graph is built each frame in three steps: **declare**, **compile**, **execute**.
Every pass is added with [`AddPass`](../Source/Render/FrameGraph/FrameGraph.h#L644): a setup callback that declares what the pass reads and writes, an optional prepare callback for CPU work, and an execute callback that records GPU commands.
The declaration order is the timeline.
[Learn/04-FrameGraphAndBackends.md](Learn/04-FrameGraphAndBackends.md) explains the idea.

[`CompileFrameGraph`](../Source/Render/FrameGraph/FrameGraph.cpp#L1621) runs these steps in order:

1. [`CheckHandles`](../Source/Render/FrameGraph/FrameGraphChecks.cpp#L360):
   every texture and buffer handle a pass uses must be in the graph.
2. [`CullPasses`](../Source/Render/FrameGraph/FrameGraph.cpp#L974):
   a pass is needed when it writes an output, has a side effect or writes an imported buffer, and so is every earlier pass that wrote something a needed pass reads.
3. [`ValidatePassOrder`](../Source/Render/FrameGraph/FrameGraphChecks.cpp#L383):
   read before write, and feedback loops (sampling what the same pass writes).
   A graph with errors is not executed.
4. [`BuildCompiledPasses`](../Source/Render/FrameGraph/FrameGraph.cpp#L1291):
   adjacent render passes with the same attachments merge into one when the later one keeps what the earlier one drew (loads, no clear) and samples none of the attachments.
5. [`ComputeTextureLifetimes`](../Source/Render/FrameGraph/FrameGraph.cpp#L1351), then [`ExtendLifetimesToFrameEnd`](../Source/Render/FrameGraph/FrameGraph.cpp#L1380): each transient texture is alive from its first to its last use; a readback source lives to the end of the frame, because `EndFrame` copies it after the last pass.
6. [`DeriveAttachmentOps`](../Source/Render/FrameGraph/FrameGraph.cpp#L1470):
   a result is stored only when something reads it later or it leaves the graph, otherwise it can stay in tile memory.
7. [`AssignPoolSlots`](../Source/Render/FrameGraph/FrameGraph.cpp#L1572):
   transient textures of equal format and size with disjoint lifetimes share one pool slot.
   On native Vulkan with the aliasing tier the executor also places slots of different size in one memory block ([`PlanAliasing`](../Source/Render/FrameGraph/FrameGraphAliasing.cpp#L66)).
8. [`PlanBarriers`](../Source/Render/FrameGraph/FrameGraphBarriers.cpp#L918), then [`PlanTransitions`](../Source/Render/FrameGraph/FrameGraphBarriers.cpp#L815): the plan records the waits between a write and a later use, and the state and layout each resource needs before each pass.

[`ExecuteFrameGraph`](../Source/Render/FrameGraph/FrameGraphExecutor.cpp#L886) refuses a graph that is not compiled or has errors, creates the pool textures, and then calls [`RunFrameGraphPrepares`](../Source/Render/FrameGraph/FrameGraph.cpp#L329): one job per prepare callback of a surviving pass, run on the job system and waited for (with no job system they run inline, in order).
After that it records on the calling thread with [`RecordCompiledPasses`](../Source/Render/FrameGraph/FrameGraphExecutor.cpp#L854).
For each compiled pass it records the planned transitions.
A copy, compute or transfer pass gets no render pass: its callback records its own work ([`RecordNonRenderGroup`](../Source/Render/FrameGraph/FrameGraphExecutor.cpp#L649)).
Every other pass gets [`BeginRenderPass`](../Source/Render/Device.cpp#L352), the execute callbacks of the passes merged into it, and an end.
Recording stays on one thread because `Device` keeps one command buffer and one set of binding state.
A pool texture that stays unused for more than [`FRAME_GRAPH_POOL_IDLE_FRAMES`](../Source/Render/FrameGraph/FrameGraph.h#L100) frames is released.

**The path B frame.**
[`RenderScene`](../Source/Render/Renderer.cpp#L2385) begins the frame, hides rows of removed meshes, chooses the path ([`ChooseFramePath`](../Source/Render/Renderer.cpp#L464)), syncs the tables to GPU buffers, builds the graph, runs it and ends the frame.
[`SyncTables`](../Source/Render/Renderer.cpp#L866) follows the versions.
[`SyncGeometry`](../Source/Render/Renderer.cpp#L608) uploads the change log (or everything), [`SyncMaterials`](../Source/Render/Renderer.cpp#L667) uploads the whole material table when its version changed, and [`SyncInstances`](../Source/Render/Renderer.cpp#L773) packs only the dirty row ranges straight into the upload ring.
[`AddUploadsPass`](../Source/Render/Renderer.cpp#L1079) adds a transfer pass that flushes the uploads.
On the CPU path it first uploads the row list that the `Forward` prepare job built, which is why a pass that runs after the prepares can use their output.

```mermaid
flowchart TD
    subgraph cpu["CPU culling"]
        c1["Uploads"] --> c2["Particles (optional)"] --> c3["Forward<br/>prepare job: cull, sort, stream"] --> c4["Readback (optional)"]
    end
    subgraph gpu["GPU culling"]
        g1["Uploads"] --> g2["Cull (4 kernels)"] --> g3["Forward<br/>one indirect draw call"] --> g4["Readback (optional)"]
    end
    subgraph occ["GPU culling + Hi-Z"]
        o1["Uploads"] --> o2["CullPhase1"] --> o3["Forward"] --> o4["HizPass0..2"] --> o5["CullPhase2"] --> o6["UpdateHistory"] --> o7["ForwardPhase2"] --> o8["Readback (optional)"]
    end
```

[`AddScenePasses`](../Source/Render/Renderer.cpp#L1811) chooses between the three shapes ([`AddForwardPass`](../Source/Render/Renderer.cpp#L1533), [`AddFrustumCullPasses`](../Source/Render/Renderer.cpp#L1585), [`AddOcclusionCullPasses`](../Source/Render/Renderer.cpp#L1766)).
The forward pass has an imported colour target and a transient 32-bit float depth texture.

**The path A frame.**
[`ViewerRender`](../Source/Render/ModelViewer.cpp#L580) builds the draw lists and then adds [`AddShadowPass`](../Source/Render/ModelViewerPasses.cpp#L192) (only when a light casts a shadow), [`AddViewerPass`](../Source/Render/ModelViewerPasses.cpp#L940), [`AddTransmissionPasses`](../Source/Render/ModelViewerPostPasses.cpp#L366) (only with transmissive draws), [`AddTransparentPass`](../Source/Render/ModelViewerPasses.cpp#L963) (only with blended draws), [`AddBloomPasses`](../Source/Render/ModelViewerPostPasses.cpp#L456), [`AddCompositePasses`](../Source/Render/ModelViewerPostPasses.cpp#L509) and a readback pass when pixels are asked for.
The passes draw in linear HDR light, and the composite pass ([`PSComposite`](../Source/Render/Shaders/Post.hlsl#L142)) writes the 8-bit colour target.
The HDR format is [`VIEWER_HDR_FORMAT`](../Source/Render/ModelViewer.h#L52), or the packed `RG11B10F` that [`ChooseViewerHDRFormat`](../Source/Render/ModelViewer.h#L70) picks on a tile GPU.
[`FinishFrame`](../Source/Render/ModelViewer.cpp#L41) compiles and executes the graph with an empty context, so the viewer runs no prepare jobs.

Store operations matter on a tile-based GPU (common on phones).
There, a depth buffer that nothing samples later never needs to leave the small on-chip tile memory, and the frame graph knows that only because every pass declared its reads.

## 6. The backends

A **backend** is the code that turns `Device` calls into one graphics API.
`render::Device` is one set of free functions that switch on the backend, with the same generational handles on both.

- **Native Vulkan** is our own Vulkan 1.3 backend in [Source/Render/Vulkan](../Source/Render/Vulkan) (recording is in [VulkanCommands.cpp](../Source/Render/Vulkan/VulkanCommands.cpp), start-up in [VulkanDeviceCreate.cpp](../Source/Render/Vulkan/VulkanDeviceCreate.cpp)).
- **SDL GPU** is the graphics layer of the SDL library, which runs on Direct3D 12 or Vulkan.

[`CreateDevice`](../Source/Render/DeviceCreate.cpp#L675) tries native Vulkan first unless another backend is named, and falls back to SDL GPU ([`SDL_CreateGPUDevice`](../Source/Render/DeviceCreate.cpp#L420)).
When `vulkan` is named and native Vulkan fails it [returns false](../Source/Render/DeviceCreate.cpp#L723) instead of falling back.
[`CreateVulkanDevice`](../Source/Render/Vulkan/VulkanDeviceCreate.cpp#L821) needs Vulkan 1.3 with [the required features](../Source/Render/Vulkan/VulkanDeviceSelect.cpp#L524): dynamic rendering, synchronization2, timeline semaphores, maintenance4 and indirect draws with a first instance.
Everything else is an optional capability **tier** with a fallback ([the tier list](../Source/Render/Device.h#L345)), and `--disable-tier` forces the fallback so tests can compare both.

**One frame on each backend.**

| Step | SDL GPU | Native Vulkan |
| --- | --- | --- |
| begin | [`BeginFrame`](../Source/Render/Device.cpp#L194) acquires a command buffer and maps the upload ring | [`BeginVulkanFrame`](../Source/Render/Vulkan/VulkanFrames.cpp#L517) waits for the frame slot's earlier frame and resets its pools and rings |
| upload | [`FlushUploads`](../Source/Render/DeviceTransfers.cpp#L279) records a copy pass ([`SDL_BeginGPUCopyPass`](../Source/Render/DeviceTransfers.cpp#L305)) | [`FlushVulkanUploads`](../Source/Render/Vulkan/VulkanTransfers.cpp#L141) copies from the ring between passes, after a [`FullBarrier`](../Source/Render/Vulkan/VulkanCommandsParts.h#L25) |
| render pass | [`SDL_BeginGPURenderPass`](../Source/Render/Device.cpp#L407) | [`vkCmdBeginRendering`](../Source/Render/Vulkan/VulkanCommands.cpp#L1194) |
| draw | [`SDL_DrawGPUIndexedPrimitives`](../Source/Render/Device.cpp#L659) | [`vkCmdDrawIndexed`](../Source/Render/Vulkan/VulkanCommands.cpp#L1561) |
| end | [`EndFrame`](../Source/Render/Device.cpp#L265) submits and waits | [`EndVulkanFrame`](../Source/Render/Vulkan/VulkanFrames.cpp#L630) records the readbacks, submits and calls [`WaitForGraphics`](../Source/Render/Vulkan/VulkanFrames.cpp#L129) |

Copy commands are not allowed inside a render pass, so uploads are recorded between passes, and the frame graph has an `Uploads` transfer pass first.
One frame slot ([`DEFAULT_FRAME_SLOT_COUNT`](../Source/Render/FrameSlots.h#L15), 1) is the default; `EndFrame` waits for the GPU, so one frame is in flight.

**The upload ring.**
Every upload goes through a ring: a fixed staging buffer of [`UPLOAD_RING_BYTES`](../Source/Render/Device.h#L97) (32 MiB) that is filled from the start again after use.
[`UploadToBuffer`](../Source/Render/DeviceTransfers.cpp#L467) splits large data into chunks, [`BeginUploadToBuffer`](../Source/Render/DeviceTransfers.cpp#L319) hands out space in the ring, and when it is full [`RecycleUploadRing`](../Source/Render/DeviceTransfers.cpp#L25) submits what was recorded and starts over.

**Binding resources.**
Normal pipelines remember the bound handles and fetch a cached descriptor set at draw time ([`FlushGraphicsBindings`](../Source/Render/Vulkan/VulkanCommands.cpp#L610)).
A **descriptor set** tells Vulkan which buffers and textures a shader sees.
**Bindless** pipelines (native Vulkan, the bindless tier) bind [one global heap set](../Source/Render/Vulkan/VulkanCommands.cpp#L1245) once.
That heap holds [`BINDLESS_TEXTURE_CAPACITY`](../Source/Render/Device.h#L85) sampled images, the same number of samplers and of storage buffers, [partially bound and update-after-bind](../Source/Render/Vulkan/VulkanDeviceCreate.cpp#L71).
Every sampled texture and storage buffer gets (while free slots remain) [a heap index from an offset allocator](../Source/Render/Vulkan/VulkanResources.cpp#L185) when it is created.
Per-draw data goes in **push constants**, a few bytes written straight into the command buffer ([`PUSH_CONSTANT_BYTES`](../Source/Render/Device.h#L107) at most, [`vkCmdPushConstants`](../Source/Render/Vulkan/VulkanCommands.cpp#L1531)): the heap indices or, with the buffer-address tier, the GPU addresses of the instance, material and frame tables.
[`PushConstants`](../Source/Render/Device.cpp#L610) works only on native Vulkan with the bindless tier.

**Barriers.**
Planned barriers are on by default ([`m_ShouldUsePlannedBarriers`](../Source/Render/Device.h#L597)); `PRISMLAB_PLANNED_BARRIERS=0` turns them off.
[`RecordVulkanTransitions`](../Source/Render/Vulkan/VulkanPlannedBarriers.cpp#L353) records exactly the transitions the frame graph planned, as `vkCmdPipelineBarrier2` calls batched per pass, and none when nothing is needed.
Without them each render pass starts with [a full barrier](../Source/Render/Vulkan/VulkanCommands.cpp#L1125), a [`FullBarrier`](../Source/Render/Vulkan/VulkanCommandsParts.h#L25) that waits for everything.
SDL GPU places its own barriers.
In [Benchmarks/Render.md, "Planned barriers"](Benchmarks/Render.md#planned-barriers-native-vulkan), frame wall time fell in every scene tried, by 0.3 % to 18.9 %.

**Differences to remember.**
The Vulkan viewport is [flipped](../Source/Render/Vulkan/VulkanCommands.cpp#L1159), so one shader serves both backends.
SDL GPU has [no count buffer](../Source/Render/Device.cpp#L586), so it submits the maximum draw count and the unused indirect draws carry zero instances.
[Benchmarks/Render.md, "Native Vulkan against SDL GPU"](Benchmarks/Render.md#native-vulkan-against-sdl-gpu) found native Vulkan not faster than SDL GPU on Vulkan for that scene.

```mermaid
flowchart LR
    code["render code"] --> device["Device free functions"]
    device -->|"CreateDevice: native first"| vk["native Vulkan 1.3<br/>bindless heap, planned barriers"]
    device -->|"fallback or named"| sdl["SDL GPU"]
    sdl --> d3d["Direct3D 12"]
    sdl --> vk2["Vulkan"]
```

## 7. Shaders and generated GPU structs

A **shader** is a program the GPU runs:
the vertex shader places the corners of triangles and the pixel shader colours pixels.

**In:** `.hlsl` source files under [Source/Render/Shaders](../Source/Render/Shaders).
**Out:** `.spv` (SPIR-V, for Vulkan) and `.dxil` (Direct3D 12) files next to the executable.
[Tools/CompileShaders.py](../Tools/CompileShaders.py#L105) runs the DXC compiler on every entry named by a `// shader: <name> <stage>` comment; an entry marked `vulkan1.3` is SPIR-V only, for native Vulkan.
The DXC processes run in parallel in Python threads ([`PARALLEL_COMPILES`](../Tools/CompileShaders.py#L120)), not in the engine's job system.
[`LoadShaderBlobs`](../Source/Render/Renderer.cpp#L2010) reads the forward shader files at run time, the format the device's backend takes.

| Shader | Used for | Entry to read |
| --- | --- | --- |
| `Forward.hlsl` | path B, fixed shader, both backends | [`VSMain`](../Source/Render/Shaders/Forward.hlsl#L30) |
| `ForwardBindless.hlsl` | path B, bindless native Vulkan | [`VSBindlessHeap`](../Source/Render/Shaders/ForwardBindless.hlsl#L93) |
| `ForwardShading.hlsli` | lighting shared by the forward shaders | [`ShadeForward`](../Source/Render/Shaders/ForwardShading.hlsli#L56) |
| `PBR.hlsl` | path A, the model viewer | [`VSModel`](../Source/Render/Shaders/PBR.hlsl#L203) |
| `Cull.hlsl`, `Hiz.hlsl` | GPU culling and the depth pyramid | [`CSCount`](../Source/Render/Shaders/Cull.hlsl#L406), [`CSBuildLevels`](../Source/Render/Shaders/Hiz.hlsl#L59) |
| `Post.hlsl` | path A bloom and composite | [`PSComposite`](../Source/Render/Shaders/Post.hlsl#L142) |

**One vertex in path B.**
Stream 0 holds the [`Vertex`](../Source/Render/Mesh.h#L15); a second stream holds one instance row number per instance ([two vertex streams](../Source/Render/Renderer.cpp#L1295); [`VertexInput`](../Source/Render/Shaders/ForwardInterface.hlsli#L17) has the `instanceRow` input).
The vertex shader reads [`g_Instances`](../Source/Render/Shaders/Forward.hlsl#L32) at that row, transforms the position and the normal, and passes the material index on.
The pixel shader reads the material record and shades with [`ShadeForward`](../Source/Render/Shaders/ForwardShading.hlsli#L56) and one directional light.
Instance transforms are limited to [rotation and uniform scale](../Source/Render/Shaders/Forward.hlsl#L36), because the normal uses the same matrix.
Path A passes separate normal rows (the inverse transpose) instead.

**Generated structs.**
Five C++ structs in `RenderTables.h` and [`DrawIndexedArguments`](../Source/Render/Device.h#L840) in `Device.h` are tagged `.Hlsl = true`.
**metagen**, our code generator, writes them as HLSL into `GpuStructs.generated.hlsli` ([the build](../Source/Render/CMakeLists.txt#L44)), and the shaders `#include` it instead of keeping their own copy.
[`GpuRecordStructsComeFromTheGeneratedInclude`](../Source/Render/Tests/GPULayoutTests.cpp#L213) checks the sizes, that the generated text declares each struct, and that no shader declares its own copy.
[`BindlessShaderReadsTheTablesAtTheSharedOffsets`](../Source/Render/Tests/GPULayoutTests.cpp#L121) checks that the bindless shaders state no byte offset of their own.
A few uniform blocks are still written twice, once in C++ and once in HLSL, for example [`GPUCullParameters`](../Source/Render/GPUCuller.h#L125) and [`CullParameters`](../Source/Render/Shaders/Cull.hlsl#L70); the C++ side asserts the size, and both sides must change together.

```mermaid
flowchart LR
    hdr["RenderTables.h<br/>structs tagged Hlsl = true"] -->|metagen| gen["GpuStructs.generated.hlsli"]
    gen --> fwd["Forward.hlsl"]
    gen --> cullsh["Cull.hlsl"]
    gen --> part["Particles.hlsl"]
    src["*.hlsl"] -->|"DXC"| blobs[".spv + .dxil"]
    blobs -->|"LoadShaderBlobs"| pipe["CreateShader, pipeline"]
```

## 8. From the colour target to the pixel on the screen

Both paths end with a finished image in an RGBA8 colour texture that the renderer owns.
What happens next depends on who asked for the frame.

- **Readback to the CPU.**
  When the caller passes a pixel vector, [`EndFrame`](../Source/Render/Device.cpp#L265) queues a copy of the target to the CPU after the last pass and fills it with RGBA8 pixels, top row first.
  The render tool's screenshots ([the render tool](../Source/Render/Tools/RenderToolStress.cpp#L699)) and the golden-image tests use this.
- **Editor with the native Vulkan UI host.**
  The editor's Vulkan host shares the instance, device and graphics queue with the renderer's `Device`, so no pixels return to the CPU.
  [`SyncVulkanPanelTexture`](../Source/Editor/VulkanUIHost.cpp#L2084) gets the target's `VkImageView` with [`PrepareVulkanTextureForSampling`](../Source/Render/Vulkan/VulkanPresentation.h#L47) and [registers the view with Dear ImGui](../Source/Editor/VulkanUIHost.cpp#L2138).
  [`RecordImGuiPass`](../Source/Editor/VulkanUIHost.cpp#L1270) records the whole UI, with the panel as an image, into a swapchain image.
  [`PresentVulkanUIFrame`](../Source/Editor/VulkanUIHost.cpp#L1839) then hands that image to the display with [`vkQueuePresentKHR`](../Source/Editor/VulkanUIHost.cpp#L1859).
- **Editor with an SDL renderer.**
  [`RenderViewerPicture`](../Source/Editor/ModelViewerGPU.cpp#L830) and the stress panel wrap the renderer's colour texture as an SDL texture on the shared GPU device ([`WrapSDLGPUTexture`](../Source/Editor/StressGPU.cpp#L302)).
  When the devices differ, they read the pixels back and upload them instead ([`UploadRGBAToSDLTextureDeferringOld`](../Source/Editor/StressGPU.cpp#L390)).
  SDL then draws that texture and presents the window.

## Not covered here

These topics have their own pages:

- Texture compression and the image cache: [Modules/Render.md](Modules/Render.md#texture-compression).
- Text drawn with multi-channel signed distance fields (MSDF): [Modules/UI.md](Modules/UI.md#crisp-text-at-any-zoom-msdf) and [Modules/Render.md](Modules/Render.md#msdf-text).
- Material graphs, from nodes to HLSL: [Modules/Material.md](Modules/Material.md), and how the renderer uses compiled materials in [Modules/Render.md](Modules/Render.md#compiled-materials).
- Direct lights, shadows and image-based lighting: [Modules/Render.md](Modules/Render.md#direct-lights-and-shadows).
- GPU particles: [Modules/Render.md](Modules/Render.md#gpu-particles).
