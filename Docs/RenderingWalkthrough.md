# Rendering walkthrough: from mesh and material to the pixel

This page follows one picture through the PrismLab renderer, from a glTF file on disk to the pixel on the screen.
It is for a programmer who knows C++ and the basics of a GPU, and wants one connected story before reading the module pages.
Each stage says what goes in, what comes out, which functions do the work, and where the code is.
Numbers on this page come only from the measurement pages under [Benchmarks](Benchmarks/README.md); each one names its page.
Anything not measured has no number.

## Words used on this page

- A **table** is a set of arrays in which one index, the **row**, names one thing.
  A **struct of arrays** keeps one array per field, so a loop that needs two fields reads only those two arrays.
- A **handle** is a slot index plus a **generation** counter, so a handle to a freed and reused slot is detected ([Learn/01-dod-tables-and-handles.md](Learn/01-dod-tables-and-handles.md)).
- A **job** is a piece of work that a worker thread runs.
  `jobs::ParallelFor` splits a range into chunks, runs them as jobs and returns when all are done; with no job system it runs the same chunks in order on the calling thread ([Learn/04-job-system.md](Learn/04-job-system.md)).
- A **pass** is one step of a frame that draws, computes or copies.
  A **frame graph** is the list of passes of one frame, each declaring what it reads and writes, planned before any GPU command is recorded (stage 5).
- A **pipeline** is the GPU's compiled shader plus its fixed state.
  A **barrier** tells the GPU to finish earlier work on a resource before later work uses it.

## The map

There are two renderers behind the same `Device` API, and it helps to know which one you are reading.

- **Path A, the model viewer.**
  It draws one imported model with textures, lights and shadows.
  The entry points are [`ViewerSetModel`](../Source/Render/ModelViewer.h#L319) (upload) and [`ViewerRender`](../Source/Render/ModelViewer.cpp#L3365) (draw one frame).
  The editor's model viewer and the render tool use it.
- **Path B, the instance tables.**
  It draws many instances of shared meshes with a small material, through [`RenderScene`](../Source/Render/Renderer.cpp#L2228).
  The editor's stress panel ([the editor's stress panel](../Source/Editor/StressGPU.cpp#L184)), the material preview and the render tool use it.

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
**Out:** a [`ModelAsset`](../Source/Render/ModelAsset.h#L81) and a [`GLTFReport`](../Source/Render/GLTFImport.h#L56) (one error string, a list of warnings, and the tangent and mesh-optimisation figures).
**Functions:** [`ImportGLTFFile`](../Source/Render/GLTFImport.cpp#L1755) reads the file and calls [`ImportGLTFMemory`](../Source/Render/GLTFImport.cpp#L1649).
The longer story of this stage is in [Learn/07-asset-import.md](Learn/07-asset-import.md).

The order is the safety order, cheapest check first:

1. [`cgltf_parse`](../Source/Render/GLTFImport.cpp#L1675) reads the JSON and the binary container.
2. [`FindUnimplementedExtension`](../Source/Render/GLTFImport.cpp#L1606) refuses a file whose `extensionsRequired` lists an extension outside [`IMPLEMENTED_EXTENSIONS`](../Source/Render/GLTFImport.cpp#L33), and the error names it.
3. [`cgltf_load_buffers`](../Source/Render/GLTFImport.cpp#L1721) loads the binary data through a reader that refuses a path leaving the model's folder ([`NormalizeURIInsideModelFolder`](../Source/Render/GLTFImport.cpp#L507)).
4. [`ValidateParsedGLTF`](../Source/Render/GLTFImport.cpp#L1632) checks that every accessor range lies inside its buffer ([`IsEveryRangeInside`](../Source/Render/GLTFImport.cpp#L864)) and then runs `cgltf_validate`.
5. When the file uses `EXT_meshopt_compression`, [`DecodeMeshoptViews`](../Source/Render/GLTFImport.cpp#L1735) decodes the compressed views.
6. [`ImportParsed`](../Source/Render/GLTFImport.cpp#L1549) copies everything into our own data, in this order: samplers, materials, images, the node tree, then the primitives.

Inside `ImportParsed`:

- [`DecodeImages`](../Source/Render/GLTFImport.cpp#L1494) decodes every image, one job per image.
- [`ImportScene`](../Source/Render/GLTFImport.cpp#L1521) walks the node tree of the file's scene ([`ImportOneNode`](../Source/Render/GLTFImport.cpp#L1239) per node).
  A **primitive** is one drawable piece of a glTF mesh with one material.
  Each primitive is queued once, and one instance is added for every placement of it, with the node's world transform.
  A transform with a [negative determinant](../Source/Render/GLTFImport.cpp#L1302) sets `m_IsMirrored`, because it turns every triangle's winding around.
- [`ConvertPendingPrimitives`](../Source/Render/GLTFImport.cpp#L1347) then runs [`ImportPrimitive`](../Source/Render/GLTFImport.cpp#L1097) once per queued primitive, one job each: it reads positions, normals, uvs and indices, computes missing normals, and computes the bounding sphere ([`ComputeBoundingSphere`](../Source/Render/GLTFImport.cpp#L1167)).
- A file with [no triangle mesh](../Source/Render/GLTFImport.cpp#L1584) is an error.
- [`GenerateModelTangents`](../Source/Render/GLTFImport.cpp#L1592) adds tangents to normal-mapped primitives that have none, and [`OptimizeModel`](../Source/Render/GLTFImport.cpp#L1597) reorders triangles and vertices for the GPU (and can build simplified levels of detail).

**Data layout.**
A [`ModelAsset`](../Source/Render/ModelAsset.h#L81) is a set of plain vectors: primitives, materials, images, samplers, nodes, instances and lights.
Records refer to each other by index, not by pointer.
A [`Vertex`](../Source/Render/Mesh.h#L15) is 36 bytes: position, normal, uv and a packed tangent.
A [`ModelPrimitive`](../Source/Render/ModelAsset.h#L42) keeps the second uv set, the tangents and the simplified index ranges in separate arrays beside the vertices.
A [`ModelInstance`](../Source/Render/ModelAsset.h#L68) is one draw of one primitive at one world transform.

**Jobs.**
The caller passes a job system in [`GLTFImportOptions`](../Source/Render/GLTFImport.h#L66), and the model is the same for any worker count.
[The render tool](../Source/Render/Tools/RenderTool.cpp#L1611) passes one.
The editor runs the whole import as one background job and then prepares the images (compression is covered in [Modules/Render.md](Modules/Render.md#texture-compression)) before it hands the model to [`ViewerSetModel`](../Source/Render/ModelViewer.h#L319) ([the editor](../Source/Editor/ModelViewerGPU.cpp#L210)); see [`ModelLoadStage`](../Source/Editor/ModelLoad.h#L16).
Its import call uses [`ImportWithDefaultOptions`](../Source/Editor/ModelLoad.cpp#L7), which passes no job system, so inside that job the images decode one after the other.

```mermaid
flowchart LR
    bytes["file bytes"] --> parse["cgltf_parse"]
    parse --> ext["required extensions<br/>checked"]
    ext --> buf["buffers loaded<br/>(inside the model folder)"]
    buf --> val["ranges + cgltf_validate"]
    val --> img["images decoded<br/>one job each"]
    img --> nodes["nodes flattened to<br/>world transforms"]
    nodes --> prim["primitives converted<br/>one job each"]
    prim --> opt["tangents, optimise,<br/>bounds"]
    opt --> asset["ModelAsset"]
```

Why the extension check is early: a file that requires an extension the importer cannot read (for example compressed geometry) cannot be imported correctly, so refusing it before any buffer is loaded gives a clear error instead of wrong data.

## 2. Tables: meshes, materials and instances

**In:** meshes, materials and instance descriptions.
**Out:** three CPU tables that are the source of truth for path B: [`MeshTable`](../Source/Render/RenderTables.h#L104), [`MaterialTable`](../Source/Render/RenderTables.h#L171) and [`InstanceTable`](../Source/Render/RenderTables.h#L232).
They live in [RenderTables.h](../Source/Render/RenderTables.h).

- **Meshes.**
  [`AddMesh`](../Source/Render/RenderTables.cpp#L150) copies geometry into shared vertex and index arrays, into the first hole that fits ([`TakeFreeRange`](../Source/Render/RenderTables.cpp#L23), first fit), else at the end.
  A [`MeshRecord`](../Source/Render/RenderTables.h#L76) says which slice of those arrays one mesh owns, its bounding sphere, and up to three simplified levels of detail stored right behind the full mesh.
  A mesh is named by a handle; there are at most [`MAX_MESHES`](../Source/Render/RenderTables.h#L23) (12 bits of the sort key).
  The table logs recent geometry changes (the last [`MAX_GEOMETRY_CHANGES`](../Source/Render/RenderTables.h#L102)), so a renderer that is only a little behind uploads just those ranges; one further behind uploads everything.
- **Materials.**
  A [`MaterialRecord`](../Source/Render/RenderTables.h#L153) holds the base colour, metallic, roughness, emissive factors and five texture numbers.
  There are at most [`MAX_MATERIALS`](../Source/Render/RenderTables.h#L24) (16 bits of the sort key).
  The table has one version number, and the GPU copy is re-uploaded whole when it changes, because materials are few.
- **Instances.**
  The [`InstanceTable`](../Source/Render/RenderTables.h#L232) is a struct of arrays.
  The first four arrays hold the world bounding sphere (x, y, z, radius) and are kept apart because the cull loop reads only those and the pass mask.
  The other arrays hold the pass mask (a bit per [`PassType`](../Source/Render/RenderTables.h#L33); 0 means free or hidden), the 3x4 world transform, the mesh index and generation, and the material index.
  An instance is named by its row number, and the row is the same row in the GPU instance buffer.
  Rows stay put until [`RemoveInstance`](../Source/Render/RenderTables.cpp#L441) frees one for reuse, so a row carries no generation: do not keep a row after removing it.
  [`AddInstance`](../Source/Render/RenderTables.cpp#L402) computes the world sphere from the mesh's sphere and the transform, and [`SetTransforms`](../Source/Render/RenderTables.cpp#L479) does the same for many rows at once, 64 at a time.
  [`HideInstancesOfRemovedMeshes`](../Source/Render/RenderTables.cpp#L536) clears the pass mask of rows whose mesh was removed; [`RenderScene`](../Source/Render/Renderer.cpp#L2228) calls it before culling.

**Dirty blocks.**
[`MarkDirty`](../Source/Render/RenderTables.cpp#L293) marks the block of [`DIRTY_BLOCK_ROWS`](../Source/Render/RenderTables.h#L21) (256) rows that contains a changed row.
A block does not hold a "dirty" bit.
It holds the table version at which it last changed, and each renderer keeps its own [`DirtyRowsReader`](../Source/Render/RenderTables.h#L205) with the version it has already copied.
[`CollectDirtyRanges`](../Source/Render/RenderTables.cpp#L313) turns the blocks newer than that version into runs of rows, and [`MarkDirtyRowsSeen`](../Source/Render/RenderTables.cpp#L355) moves the reader on after the copy.
Several renderers can therefore mirror one table without hiding each other's changes.
The cost is measured in [Benchmarks/Render.md, "GPU frames"](Benchmarks/Render.md#gpu-frames-offscreen-960-x-540-1--of-the-instances-move-every-frame): moving 1 % of 100,000 rows dirties 5 blocks, so 1,280 rows (80 KiB) are uploaded instead of the 6.4 MB table.

**GPU records.**
The renderer packs rows into plain records that the shaders read: [`InstanceGPU`](../Source/Render/RenderTables.h#L299) (64 bytes: the 3x4 transform and the material id), an opt-in [`InstancePackedGPU`](../Source/Render/RenderTables.h#L316) (32 bytes), [`MaterialGPU`](../Source/Render/RenderTables.h#L330) (80 bytes), [`CullRecordGPU`](../Source/Render/RenderTables.h#L343) (32 bytes, for GPU culling) and [`MeshRecordGPU`](../Source/Render/RenderTables.h#L356) (64 bytes).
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

Why the instance row doubles as the GPU row: a stable id lets the CPU, the GPU culler and the shaders all name an instance by one number, and a moved instance rewrites its row in place.

## 3. Filling the instance table

The tables do not fill themselves.
These callers do it today:

- The stress scene calls [`AddMesh`](../Source/Render/RenderTables.cpp#L150), [`AddMaterial`](../Source/Render/RenderTables.cpp#L276) and [`AddInstance`](../Source/Render/RenderTables.cpp#L402) for many copies of five procedural shapes ([StressScene.cpp](../Source/Render/StressScene.cpp#L130)); the editor's stress panel and the render tool draw it.
- [`CreateModelShowcase`](../Source/Render/ModelShowcase.cpp#L263) copies a loaded `ModelAsset` into the tables, one mesh per primitive and one instance per model instance, with the material factors and, on native Vulkan with the bindless tier, the textures.
- [the material preview](../Source/Render/MaterialPreview.cpp#L72) adds one instance of a preview shape.
- The editor's scene (a table of nodes with parents, see [Modules/Scene.md](Modules/Scene.md)) has two routes to the renderer.
  [`FillSceneFromModel`](../Source/Scene/ModelScene.h#L47) turns a model's nodes into scene nodes, and [`UpdateTransforms`](../Source/Scene/Scene.h#L236) computes world matrices level by level with `ParallelFor`.
  Then:
  - [`ExtractToInstances`](../Source/Scene/ModelScene.cpp#L202) adds, moves and removes `InstanceTable` rows: a shown node with no row gets [`AddInstance`](../Source/Render/RenderTables.cpp#L402), a node whose world matrix changed is collected and written in one [`SetTransforms`](../Source/Render/RenderTables.cpp#L479) batch after the walk, and a node that was hidden or destroyed gives its row back with [`RemoveInstance`](../Source/Render/RenderTables.cpp#L441).
    Each scene node remembers its render row.
    In this tree only the scene tests and the scene benchmark call it.
  - [`ExportInstanceWorlds`](../Source/Scene/ModelScene.cpp#L303) instead writes one world matrix and one shown flag per `ModelAsset` instance, and [the editor's model viewer](../Source/Editor/ModelViewerGPU.cpp#L490) passes them to [`ViewerSetInstanceTransforms`](../Source/Render/ModelViewer.cpp#L1063), so path A moves with the scene.

## 4. Culling, sort key and draw stream

**Culling** drops the objects the camera cannot see.
The **frustum** is the camera's visible volume, bounded by six planes.
This stage is where path B builds the list of draws; path A has a smaller version at the end.

### The CPU path (the default)

**In:** the instance and material tables and a [`CullView`](../Source/Render/Cull.h#L19) (frustum, camera position, far distance, pass).
**Out:** a [`DrawList`](../Source/Render/Cull.h#L142): a stream of 32-bit command words plus the instance rows in draw order.
[`PrepareDrawStream`](../Source/Render/Cull.cpp#L382) chains four steps, and each is its own function so it can be timed and tested alone:

1. [`CullInstances`](../Source/Render/Cull.cpp#L160) reads only the four bound arrays and the pass mask, and tests each bounding sphere against the six planes with SIMD ([`core::CullSpheres`](../Source/Render/Cull.cpp#L163), four or eight spheres per step).
   The visible row numbers come out in row order.
2. [`BuildDrawItems`](../Source/Render/Cull.cpp#L220) makes one item (key, row) per visible row.
   The **sort key** is one 64-bit integer, most significant first ([`MakeSortKey`](../Source/Render/Cull.cpp#L80), [the key layout](../Source/Render/Cull.h#L39)): pass (4 bits), pipeline (8), mesh (12), level of detail (2), material (16) and distance to the camera over the far distance (22).
   The level of detail comes from [`SelectInstanceLOD`](../Source/Render/Cull.cpp#L102): the coarsest level whose error, projected to the screen, stays under a limit in pixels.
3. [`SortDrawItems`](../Source/Render/Cull.cpp#L243) is a stable least-significant-digit radix sort: 11 bits per pass, six passes over the 64 bits, all histograms counted in one scan, and a pass whose digit is the same for every key is skipped.
   Equal keys keep their row order, so the result is deterministic.
4. [`BuildDrawStream`](../Source/Render/Cull.cpp#L319) walks the sorted items and encodes [`DrawOp`](../Source/Render/Cull.h#L111) words: the operation in the top 8 bits, an argument in the low 24.
   A `SET_PIPELINE` or `SET_MESH` word appears only when that state changes.
   Neighbours with the same pass, pipeline, mesh and level become one `DRAW` with an instance count, so different materials of one mesh share one instanced draw.
   `DRAW` carries only the count, because the first instance is the running total of the earlier draws ([`RunDrawList`](../Source/Render/Cull.h#L154) adds it up).

Why a key and a radix sort: one integer sort is cheaper than a comparison sort with a multi-field comparator.
The field order puts the most expensive state change first, so a sorted list changes pipeline least often, and depth in the lowest bits gives near-to-far order inside one material.

**Jobs.**
The renderer does not call the serial functions directly.
The `Forward` pass's prepare callback ([`PrepareCPUDrawStream`](../Source/Render/Renderer.cpp#L1285)) calls [`PrepareDrawStreamSystem`](../Source/Render/RenderSystems.cpp#L396).
[`CullSystem`](../Source/Render/RenderSystems.cpp#L69) splits the rows into chunks with `ParallelFor`, prefix-sums the per-chunk counts, and gathers in a second `ParallelFor`.
A **prefix sum** turns per-chunk counts into the start position of each chunk's output.
[`DrawItemSystem`](../Source/Render/RenderSystems.cpp#L139) builds the keys in parallel, and [`SortSystem`](../Source/Render/RenderSystems.cpp#L328) counts histograms per chunk, does a serial prefix over digit and chunk, and scatters in parallel.
[`BuildDrawStream`](../Source/Render/Cull.cpp#L319) stays serial.
The header states that the output is [byte-equal](../Source/Render/RenderSystems.h#L8) to the serial version for any worker count.

**Replay.**
[`GPUDrawSink`](../Source/Render/Renderer.cpp#L272) receives the decoded stream from [`RunDrawList`](../Source/Render/Cull.h#L154) and turns each `DRAW` into one `DrawIndexed` call.
Its [SetPipeline](../Source/Render/Renderer.cpp#L279) does nothing, because path B has one pipeline today.

**Measured.**
At 100,000 instances (22,549 visible, 5 draws) the stress scene costs 0.317 ms for the cull, 0.294 ms for keys and sort, 0.017 ms for the stream, and 0.631 ms in total on one thread ([Benchmarks/Render.md, "CPU"](Benchmarks/Render.md#cpu); that page notes the cull figure comes from the scalar loop that `CullSpheres` replaced).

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

- [`CSReset`](../Source/Render/Shaders/Cull.hlsl#L352) zeroes the counters.
- [`CSCount`](../Source/Render/Shaders/Cull.hlsl#L379) runs one thread per instance row: it tests visibility, picks the level of detail, and takes the next position in the row's **bucket**, which is one (level of detail, mesh slot) pair, with one atomic add.
- [`CSOffsets`](../Source/Render/Shaders/Cull.hlsl#L450) runs one group that prefix-sums the bucket counts and writes one indexed indirect draw per non-empty bucket.
- [`CSScatter`](../Source/Render/Shaders/Cull.hlsl#L517) runs one thread per row and writes the row number at its bucket's offset plus its position, with no second visibility test.

The forward pass then draws with one `DrawIndexedIndirectCount`.
The default is the CPU path (`Renderer::m_CullMode` starts as `CPU`).
With [`CullMode`](../Source/Render/GPUCuller.h#L74) `AUTO`, [`ChooseFramePath`](../Source/Render/Renderer.cpp#L424) picks the GPU path when it is ready, the table has at most [`MAX_CULL_ROWS`](../Source/Render/GPUCuller.h#L41) rows, and the table has at least [`GPU_CULL_MIN_INSTANCES`](../Source/Render/GPUCuller.h#L82) rows; once a frame took the GPU path, `AUTO` keeps it down to [`GPU_CULL_STAY_MIN_INSTANCES`](../Source/Render/GPUCuller.h#L85) (24,000) rows.
The GPU path gives up the sort by material and depth, and the order of rows inside one bucket is not deterministic; the set of rows is.
At 100,000 instances the frame wall time fell from 1.470 ms to 0.972 ms, and at 1,000,000 from 13.168 ms to 6.503 ms ([Benchmarks/Render.md, "GPU-driven tier"](Benchmarks/Render.md#gpu-driven-tier-compute-culling-and-indirect-draws)).

### Occlusion culling with Hi-Z

**Occlusion culling** also drops objects hidden behind others.
A **Hi-Z pyramid** is a set of smaller and smaller copies of the depth image in which each texel keeps the farthest depth of the 2x2 block below it; [`CSBuildLevels`](../Source/Render/Shaders/Hiz.hlsl#L48) builds up to [`HIZ_MAX_LEVELS`](../Source/Render/Occlusion.h#L37) levels in a few compute dispatches.
It sits on top of the GPU path and is [off by default](../Source/Render/Occlusion.h#L57).
Because a pyramid needs depth and depth needs drawing, the frame runs in two phases:

1. Phase 1 culls with the frustum and keeps only the instances that were drawn last frame (a per-row history); `Forward` draws them and writes depth.
2. The depth is reduced to the pyramid.
3. Phase 2 draws the remaining instances in the frustum that are not hidden by the pyramid ([`IsOccluded`](../Source/Render/Shaders/Cull.hlsl#L247)), in `ForwardPhase2`.
4. [`CSHistory`](../Source/Render/Shaders/Cull.hlsl#L536) re-tests every instance and stores the history for the next frame.

At 1,000,000 instances on the stress scene the frame wall time fell from 6.463 ms to 2.274 ms because far fewer triangles were drawn ([Benchmarks/Render.md, "Hi-Z occlusion culling"](Benchmarks/Render.md#hi-z-occlusion-culling)).

### Path A: the viewer's draw lists

The model viewer culls and sorts a few hundred draws, not millions of rows, so it does it simply on the CPU.
[`BuildViewerDrawListsSystem`](../Source/Render/ViewerDrawLists.cpp#L469) skips hidden and empty draws and draws outside the camera ([a sphere-against-frustum test](../Source/Render/ViewerDrawLists.cpp#L502)), then splits the rest into opaque draws (front to back) and blended or transmissive draws (back to front).
[`ChooseDrawRange`](../Source/Render/ModelViewer.cpp#L553) picks a level of detail from the projected error, and the lists are batched so equal draws become one instanced `DrawIndexed`.

## 5. The frame graph

A frame graph is built each frame in three steps: **declare**, **compile**, **execute**.
Every pass is added with [`AddPass`](../Source/Render/FrameGraph/FrameGraph.h#L591): a setup callback that declares what the pass reads and writes, an optional prepare callback for CPU work, and an execute callback that records GPU commands.
The declaration order is the timeline.
[Learn/05-frame-graph-and-backends.md](Learn/05-frame-graph-and-backends.md) explains the idea; here is what the code does.

[`CompileFrameGraph`](../Source/Render/FrameGraph/FrameGraph.cpp#L3443) runs these steps in order:

1. [`CheckHandles`](../Source/Render/FrameGraph/FrameGraph.cpp#L2399): every texture and buffer handle a pass uses must be in the graph.
2. [`CullPasses`](../Source/Render/FrameGraph/FrameGraph.cpp#L2427): a pass is needed when it writes an output, has a side effect or writes an imported buffer, and so is every earlier pass that wrote something a needed pass reads.
3. [`ValidatePassOrder`](../Source/Render/FrameGraph/FrameGraph.cpp#L2570): read before write, and feedback loops (sampling what the same pass writes).
   A graph with errors is not executed.
4. [`BuildCompiledPasses`](../Source/Render/FrameGraph/FrameGraph.cpp#L2852): adjacent render passes with the same attachments merge into one when the later one keeps what the earlier one drew (loads, no clear) and samples none of the attachments.
5. [`ComputeTextureLifetimes`](../Source/Render/FrameGraph/FrameGraph.cpp#L2904), then [`ExtendLifetimesToFrameEnd`](../Source/Render/FrameGraph/FrameGraph.cpp#L2937): each transient texture is alive from its first to its last use; a readback source lives to the end of the frame, because `EndFrame` copies it after the last pass.
6. [`DeriveAttachmentOps`](../Source/Render/FrameGraph/FrameGraph.cpp#L3018): a result is stored only when something reads it later or it leaves the graph, otherwise it can stay in tile memory.
7. [`AssignPoolSlots`](../Source/Render/FrameGraph/FrameGraph.cpp#L3120): transient textures of equal format and size with disjoint lifetimes share one pool slot.
   On native Vulkan with the aliasing tier the executor also places slots of different size in one memory block ([`PlanAliasing`](../Source/Render/FrameGraph/FrameGraph.cpp#L298)).
8. [`PlanBarriers`](../Source/Render/FrameGraph/FrameGraph.cpp#L3400), then [`PlanTransitions`](../Source/Render/FrameGraph/FrameGraph.cpp#L1927): the plan records the waits between a write and a later use, and the state and layout each resource needs before each pass.

[`ExecuteFrameGraph`](../Source/Render/FrameGraph/FrameGraphExecutor.cpp#L721) refuses a graph that is not compiled or has errors, creates the pool textures, and then calls [`RunFrameGraphPrepares`](../Source/Render/FrameGraph/FrameGraph.cpp#L1026): one job per prepare callback of a surviving pass, run on the job system and waited for (with no job system they run inline, in order).
After that it records on the calling thread with [`RecordCompiledPasses`](../Source/Render/FrameGraph/FrameGraphExecutor.cpp#L649).
For each compiled pass it records the planned transitions; a copy, compute or transfer pass gets no render pass ([`RecordNonRenderGroup`](../Source/Render/FrameGraph/FrameGraphExecutor.cpp#L525), its callback records its own work); every other pass gets [`BeginRenderPass`](../Source/Render/Device.cpp#L2872), the execute callbacks of the passes merged into it, and an end.
Recording stays on one thread because `Device` keeps one command buffer and one set of binding state.
A pool texture that stays unused for more than [`FRAME_GRAPH_POOL_IDLE_FRAMES`](../Source/Render/FrameGraph/FrameGraph.h#L70) frames is released.

**The path B frame.**
[`RenderScene`](../Source/Render/Renderer.cpp#L2228) begins the frame, hides rows of removed meshes, chooses the path ([`ChooseFramePath`](../Source/Render/Renderer.cpp#L424)), syncs the tables to GPU buffers, builds the graph, runs it and ends the frame.
[`SyncTables`](../Source/Render/Renderer.cpp#L795) follows the versions: [`SyncGeometry`](../Source/Render/Renderer.cpp#L561) uploads the change log (or everything), [`SyncMaterials`](../Source/Render/Renderer.cpp#L617) uploads the whole material table when its version changed, and [`SyncInstances`](../Source/Render/Renderer.cpp#L713) packs only the dirty row ranges straight into the upload ring.
[`AddUploadsPass`](../Source/Render/Renderer.cpp#L1002) adds a transfer pass that flushes the uploads.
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

[`AddScenePasses`](../Source/Render/Renderer.cpp#L1718) chooses between the three shapes ([`AddForwardPass`](../Source/Render/Renderer.cpp#L1440), [`AddFrustumCullPasses`](../Source/Render/Renderer.cpp#L1492), [`AddOcclusionCullPasses`](../Source/Render/Renderer.cpp#L1673)).
The forward pass has an imported colour target and a transient 32-bit float depth texture.

**The path A frame.**
[`ViewerRender`](../Source/Render/ModelViewer.cpp#L3365) builds the draw lists and then adds [`AddShadowPass`](../Source/Render/ModelViewer.cpp#L2325) (only when a light casts a shadow), [`AddViewerPass`](../Source/Render/ModelViewer.cpp#L2873), [`AddTransmissionPasses`](../Source/Render/ModelViewer.cpp#L3024) (only with transmissive draws), [`AddTransparentPass`](../Source/Render/ModelViewer.cpp#L3090) (only with blended draws), [`AddBloomPasses`](../Source/Render/ModelViewer.cpp#L3213), [`AddCompositePasses`](../Source/Render/ModelViewer.cpp#L3266) and a readback pass when pixels are asked for.
The passes draw in linear HDR light ([`VIEWER_HDR_FORMAT`](../Source/Render/ModelViewer.h#L52)), and the composite pass ([`PSComposite`](../Source/Render/Shaders/Post.hlsl#L133)) writes the 8-bit colour target.
[`FinishFrame`](../Source/Render/ModelViewer.cpp#L3318) compiles and executes the graph with an empty context, so the viewer runs no prepare jobs.

Why store operations matter: on a tile-based GPU (common on phones), a depth buffer that nothing samples later never needs to leave the small on-chip tile memory, and the frame graph knows that only because every pass declared its reads.

## 6. The backends

A **backend** is the code that turns `Device` calls into one graphics API.
`render::Device` is one set of free functions that switch on the backend, with the same generational handles on both.

- **Native Vulkan** is our own Vulkan 1.3 backend ([VulkanCommands.cpp](../Source/Render/Vulkan/VulkanCommands.cpp), [VulkanDevice.cpp](../Source/Render/Vulkan/VulkanDevice.cpp)).
- **SDL GPU** is the graphics layer of the SDL library, which runs on Direct3D 12 or Vulkan.

[`CreateDevice`](../Source/Render/Device.cpp#L856) tries native Vulkan first unless another backend is named, and falls back to SDL GPU ([`SDL_CreateGPUDevice`](../Source/Render/Device.cpp#L642)).
When `vulkan` is named and native Vulkan fails it [returns false](../Source/Render/Device.cpp#L904) instead of falling back.
[`CreateVulkanDevice`](../Source/Render/Vulkan/VulkanDevice.cpp#L2047) needs Vulkan 1.3 with [the required features](../Source/Render/Vulkan/VulkanDevice.cpp#L1343): dynamic rendering, synchronization2, timeline semaphores, maintenance4 and indirect draws with a first instance.
Everything else is an optional capability **tier** with a fallback ([tiers](../Source/Render/Device.h#L319) and the tiers after it), and `--disable-tier` forces the fallback so tests can compare both.

**One frame on each backend.**

| Step | SDL GPU | Native Vulkan |
| --- | --- | --- |
| begin | [`BeginFrame`](../Source/Render/Device.cpp#L2119) acquires a command buffer and maps the upload ring | [`BeginVulkanFrame`](../Source/Render/Vulkan/VulkanCommands.cpp#L1736) waits for the frame slot's earlier frame and resets its pools and rings |
| upload | [`FlushUploads`](../Source/Render/Device.cpp#L2169) records a copy pass ([`SDL_BeginGPUCopyPass`](../Source/Render/Device.cpp#L2188)) | [`FlushVulkanUploads`](../Source/Render/Vulkan/VulkanCommands.cpp#L1829) copies from the ring between passes, after a [`FullBarrier`](../Source/Render/Vulkan/VulkanCommands.cpp#L31) |
| render pass | [`SDL_BeginGPURenderPass`](../Source/Render/Device.cpp#L2929) | [`vkCmdBeginRendering`](../Source/Render/Vulkan/VulkanCommands.cpp#L2401) |
| draw | [`SDL_DrawGPUIndexedPrimitives`](../Source/Render/Device.cpp#L3177) | [`vkCmdDrawIndexed`](../Source/Render/Vulkan/VulkanCommands.cpp#L2750) |
| end | [`EndFrame`](../Source/Render/Device.cpp#L2730) submits and waits | [`EndVulkanFrame`](../Source/Render/Vulkan/VulkanCommands.cpp#L2136) records the readbacks, submits and calls [`WaitForGraphics`](../Source/Render/Vulkan/VulkanCommands.cpp#L516) |

Copy commands are not allowed inside a render pass, so uploads are recorded between passes: that is why the frame graph has an `Uploads` transfer pass first.
One frame slot ([`DEFAULT_FRAME_SLOT_COUNT`](../Source/Render/FrameSlots.h#L15), 1) is the default; `EndFrame` waits for the GPU, so one frame is in flight.

**The upload ring.**
Every upload goes through a ring: a fixed staging buffer of [`UPLOAD_RING_BYTES`](../Source/Render/Device.h#L73) (32 MiB) that is filled from the start again after use.
[`UploadToBuffer`](../Source/Render/Device.cpp#L2465) splits large data into chunks, [`BeginUploadToBuffer`](../Source/Render/Device.cpp#L2310) hands out space in the ring, and when it is full [`RecycleUploadRing`](../Source/Render/Device.cpp#L2259) submits what was recorded and starts over.

**Binding resources.**
Normal pipelines remember the bound handles and fetch a cached descriptor set at draw time ([`FlushGraphicsBindings`](../Source/Render/Vulkan/VulkanCommands.cpp#L1026)).
A **descriptor set** tells Vulkan which buffers and textures a shader sees.
**Bindless** pipelines (native Vulkan, the bindless tier) bind [one global heap set](../Source/Render/Vulkan/VulkanCommands.cpp#L2483) once.
That heap holds [`BINDLESS_TEXTURE_CAPACITY`](../Source/Render/Device.h#L60) sampled images, the same number of samplers and of storage buffers, [partially bound and update-after-bind](../Source/Render/Vulkan/VulkanDevice.cpp#L516).
Every sampled texture and storage buffer gets (while free slots remain) [a heap index from an offset allocator](../Source/Render/Vulkan/VulkanDevice.cpp#L1023) when it is created.
Per-draw data goes in **push constants**, a few bytes written straight into the command buffer ([`PUSH_CONSTANT_BYTES`](../Source/Render/Device.h#L83) at most, [`vkCmdPushConstants`](../Source/Render/Vulkan/VulkanCommands.cpp#L2721)): the heap indices or, with the buffer-address tier, the GPU addresses of the instance, material and frame tables.
[`PushConstants`](../Source/Render/Device.cpp#L3130) works only on native Vulkan with that tier.

**Barriers.**
Planned barriers are on by default ([`m_ShouldUsePlannedBarriers`](../Source/Render/Device.h#L524); set `PRISMLAB_PLANNED_BARRIERS=0` to turn them off): [`RecordVulkanTransitions`](../Source/Render/Vulkan/VulkanCommands.cpp#L3281) records exactly the transitions the frame graph planned, `vkCmdPipelineBarrier2` calls batched per pass (none when nothing is needed).
Without them each render pass starts with [a full barrier](../Source/Render/Vulkan/VulkanCommands.cpp#L2368) (a [`FullBarrier`](../Source/Render/Vulkan/VulkanCommands.cpp#L31) that waits for everything).
SDL GPU places its own barriers.
In [Benchmarks/Render.md, "Planned barriers"](Benchmarks/Render.md#planned-barriers-native-vulkan), frame wall time fell in every scene tried, by 0.3 % to 18.9 %.

**Differences to remember.**
The Vulkan viewport is [flipped](../Source/Render/Vulkan/VulkanCommands.cpp#L2402), so one shader serves both backends.
SDL GPU has [no count buffer](../Source/Render/Device.cpp#L3238), so it submits the maximum draw count and the unused indirect draws carry zero instances.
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

A **shader** is a program the GPU runs: the vertex shader places the corners of triangles and the pixel shader colours pixels.

**In:** `.hlsl` source files under `Source/Render/Shaders`.
**Out:** `.spv` (SPIR-V, for Vulkan) and `.dxil` (Direct3D 12) files next to the executable.
[Tools/CompileShaders.py](../Tools/CompileShaders.py#L51) runs the DXC compiler on every entry named by a `// shader: <name> <stage>` comment; an entry marked `vulkan1.3` is SPIR-V only, for native Vulkan.
The DXC processes run in parallel in Python threads ([`PARALLEL_COMPILES`](../Tools/CompileShaders.py#L63)), not in the engine's job system.
[`LoadShaderBlobs`](../Source/Render/Renderer.cpp#L1897) reads the forward shader files at run time, the format the device's backend takes.

| Shader | Used for | Entry to read |
| --- | --- | --- |
| `Forward.hlsl` | path B, fixed shader, both backends | [`VSMain`](../Source/Render/Shaders/Forward.hlsl#L25) |
| `ForwardBindless.hlsl` | path B, bindless native Vulkan | [`VSBindlessHeap`](../Source/Render/Shaders/ForwardBindless.hlsl#L84) |
| `ForwardShading.hlsli` | lighting shared by the forward shaders | [`ShadeForward`](../Source/Render/Shaders/ForwardShading.hlsli#L55) |
| `PBR.hlsl` | path A, the model viewer | [`VSModel`](../Source/Render/Shaders/PBR.hlsl#L190) |
| `Cull.hlsl`, `Hiz.hlsl` | GPU culling and the depth pyramid | [`CSCount`](../Source/Render/Shaders/Cull.hlsl#L379), [`CSBuildLevels`](../Source/Render/Shaders/Hiz.hlsl#L48) |
| `Post.hlsl` | path A bloom and composite | [`PSComposite`](../Source/Render/Shaders/Post.hlsl#L133) |

**One vertex in path B.**
Stream 0 holds the [`Vertex`](../Source/Render/Mesh.h#L15); a second stream holds one instance row number per instance ([two vertex streams](../Source/Render/Renderer.cpp#L1219); [`VertexInput`](../Source/Render/Shaders/ForwardInterface.hlsli#L17) has the `instanceRow` input).
The vertex shader reads [`g_Instances`](../Source/Render/Shaders/Forward.hlsl#L27) at that row, transforms the position and the normal, and passes the material index on.
The pixel shader reads the material record and shades with [`ShadeForward`](../Source/Render/Shaders/ForwardShading.hlsli#L55) and one directional light.
Instance transforms are limited to [rotation and uniform scale](../Source/Render/Shaders/Forward.hlsl#L31), because the normal uses the same matrix.
Path A passes separate normal rows (the inverse transpose) instead.

**Generated structs.**
Five C++ structs in `RenderTables.h` and [`DrawIndexedArguments`](../Source/Render/Device.h#L711) in `Device.h` are tagged `.Hlsl = true`.
**metagen**, our code generator, writes them as HLSL into `GpuStructs.generated.hlsli` ([the build](../Source/Render/CMakeLists.txt#L36)), and the shaders `#include` it instead of keeping their own copy.
[`GpuRecordStructsComeFromTheGeneratedInclude`](../Source/Render/Tests/GPULayoutTests.cpp#L205) checks the sizes, that the generated text declares each struct, and that no shader declares its own copy.
[`BindlessShaderReadsTheTablesAtTheSharedOffsets`](../Source/Render/Tests/GPULayoutTests.cpp#L113) checks that the bindless shaders state no byte offset of their own.
A few uniform blocks are still written twice, once in C++ and once in HLSL, for example [`GPUCullParameters`](../Source/Render/GPUCuller.h#L115) and [`CullParameters`](../Source/Render/Shaders/Cull.hlsl#L43); the C++ side asserts the size, and both sides must change together.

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
  When the caller passes a pixel vector, [`EndFrame`](../Source/Render/Device.cpp#L2730) queues a copy of the target to the CPU after the last pass and fills it with RGBA8 pixels, top row first.
  The render tool's screenshots ([the render tool](../Source/Render/Tools/RenderTool.cpp#L2876)) and the golden-image tests use this.
- **Editor with the native Vulkan UI host.**
  The editor's Vulkan host shares the instance, device and graphics queue with the renderer's `Device`, so no pixels return to the CPU.
  [`SyncVulkanPanelTexture`](../Source/Editor/VulkanUIHost.cpp#L1866) takes the target's `VkImageView` ([`GetVulkanTextureView`](../Source/Render/Vulkan/VulkanPresentation.h#L38)) and [registers the view with Dear ImGui](../Source/Editor/VulkanUIHost.cpp#L1917).
  Dear ImGui then draws the panel as an image while [`RecordImGuiPass`](../Source/Editor/VulkanUIHost.cpp#L1165) records the whole UI into a swapchain image, and [`PresentVulkanUIFrame`](../Source/Editor/VulkanUIHost.cpp#L1655) hands that image to the display with [`vkQueuePresentKHR`](../Source/Editor/VulkanUIHost.cpp#L1675).
- **Editor with an SDL renderer.**
  [`RenderViewerPicture`](../Source/Editor/ModelViewerGPU.cpp#L545) and the stress panel either wrap the renderer's colour texture as an SDL texture on the shared GPU device ([`WrapSDLGPUTexture`](../Source/Editor/StressGPU.cpp#L203)), or, when the devices differ, read the pixels back and upload them ([`UploadRGBAToSDLTextureDeferringOld`](../Source/Editor/StressGPU.cpp#L282)).
  SDL then draws that texture and presents the window.

## Not covered here

These topics have their own pages:

- Texture compression and the image cache: [Modules/Render.md](Modules/Render.md#texture-compression).
- Text drawn with multi-channel signed distance fields (MSDF): [Modules/UI.md](Modules/UI.md#crisp-text-at-any-zoom-msdf) and [Modules/Render.md](Modules/Render.md#msdf-text).
- Material graphs, from nodes to HLSL: [Modules/Material.md](Modules/Material.md), and how the renderer uses compiled materials in [Modules/Render.md](Modules/Render.md#compiled-materials).
- Direct lights, shadows and image-based lighting: [Modules/Render.md](Modules/Render.md#direct-lights-and-shadows).
- GPU particles: [Modules/Render.md](Modules/Render.md#gpu-particles).
