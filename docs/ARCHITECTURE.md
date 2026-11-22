# Architecture

PrismLab is built from layers with one dependency rule.
This page covers the layers and who owns what.
It also shows how the shared engine systems (jobs, reflection, profiling, the frame graph) are used on the CPU and the GPU.
The [status table](#status) at the end says which parts are implemented.

## Principles

- **Data first.** Every concept is a table of plain structs addressed by a generational handle or a stable row index.
  Behaviour is free functions over tables.
- **Layers point down.** A module depends only on modules below it.
  Engine modules know nothing about PrismLab.
- **Explicit ownership, no globals.** The application creates each shared service once and passes it down by reference inside small context structs.
- **One description, many uses.** A type is described once, in its header.
  The build generates what other parts need from that description: inspector panels, JSON, undo records, command-line flags, interchange mappings and GPU struct layouts.
- **Shared systems are used, not wrapped.** Every parallel loop goes through the job system.
  Every editable type goes through reflection, and every pass goes through the frame graph.
  Every system records profile zones.
  There is no second, private way to do the same thing.
- **Loose coupling.** Systems exchange tables and handles, not pointers into each other's internals.
  A system can be tested alone with its inputs built by hand.
- **C-like C++20.** Aggregates with default member values, designated initializers, `std::span`, no inheritance hierarchies, no exceptions in core code, explicit error values.

## Layers

| Layer | Modules | Responsibility |
|---|---|---|
| 0 | `engine/core` | fixed-width types, assertions, logging, arenas and pools, generational handles, string pool, hashing, vector and matrix math |
| 1a | `engine/platform` | what SDL does not cover on Windows, Android and HarmonyOS: thread roles and core placement, system trace markers, thermal state, bundled-asset access, virtual memory |
| 1b | `engine/profile` | zones, frame marks, plots through Tracy (default); in-process zone statistics for tests and benchmarks; forwards zones and plots to `engine/platform` trace markers |
| 2 | `engine/jobs` | work-stealing job system: jobs, counters, `ParallelFor`, help-while-wait, blocking-work lane |
| 3a | `engine/reflect` | generated type tables, attributes, JSON |
| 3b | `engine/undo` | the undo tree: steps, changes and a payload arena as plain tables, branch navigation, reflected field changes |
| 3c | `engine/compress`, `engine/entities` | block-parallel zstd compression on top of the job system; archetype entity store with access-derived scheduling |
| 4 | `engine/graph`, `engine/ui` | typed node graph recording its edits in the undo tree; immediate-mode node canvas, theme and the reflected inspector |
| 5 | `source/material`, `source/render` (core) | material graph to IR, optimiser, CPU interpreter, HLSL backend, shader service; scene tables, culling, draw streams, frame graph planning, glTF, images, lights |
| 6 | `source/render` (GPU), `source/scene` | the editor scene as DOD tables or as an entity store world; GPU device over two backends (native Vulkan 1.3, SDL GPU), frame graph executor, GPU culling, IBL, particles, previews |
| 7 | `source/editor`, `source/cli` | the applications: they create the services, wire the systems together and own the main loop |
| build time | `tools/metagen`, `tools/codeformat` | code generation from tagged headers and `.meta` tables; formatting |

`source/render` is split into a host-free core and a GPU half.
Everything that can be tested without a GPU (planning, culling, packing, light math) lives in the core library and runs in every compiler's test suite.

```mermaid
flowchart TD
    subgraph apps["7 applications"]
        editor["editor"]
        cli["cli"]
    end
    subgraph gpu["6 GPU back end"]
        rgpu["render GPU: device, frame graph executor, GPU culling, IBL, particles"]
    end
    subgraph domain["5 domain"]
        material["material: IR, optimiser, interpreter, HLSL, shader service"]
        rcore["render core: scene tables, culling, draw streams, frame graph plan, glTF, images, lights"]
    end
    subgraph services["4 engine services"]
        graph["graph: typed graph, edits recorded in the undo tree"]
        ui["ui: canvas, theme, reflected inspector"]
    end
    undo["3b undo: undo tree, reflected field changes"]
    entities["3c entities: archetypes, queries, scheduler"]
    compress["3c compress: block-parallel zstd"]
    scene["6 scene: editor scene as tables or entity store"]
    reflect["3a reflect: type tables, attributes, JSON"]
    jobs["2 jobs: job system, blocking lane"]
    platform["1a platform: thread roles, trace markers, thermal, assets, virtual memory"]
    profile["1b profile: zones, frames, plots"]
    core["0 core: types, memory, handles, math"]
    metagen["metagen (build time)"]

    editor --> rgpu
    editor --> ui
    cli --> material
    rgpu --> material
    rgpu --> rcore
    material --> graph
    material --> reflect
    material --> jobs
    rcore --> reflect
    scene --> rcore
    scene --> entities
    scene --> reflect
    rcore --> jobs
    graph --> jobs
    entities --> jobs
    compress --> jobs
    graph --> undo
    undo --> reflect
    ui --> reflect
    reflect --> core
    jobs --> profile
    profile --> platform
    platform --> core

    metagen -. "type tables, node catalogue, HLSL structs, CLI tables" .-> reflect
    metagen -. "HLSL structs" .-> rgpu
```

Arrows show direct dependencies.
Every module may also use the layers below the ones it points at.

### The dependency rule

1. A module may link only to modules in the same or a lower layer (`tools/layers.toml`). Links inside one layer exist (`source/scene` uses `render_core` and `engine/entities`) and must not form a cycle.
2. Engine modules (`engine/`) never include a header from `source/`.
3. Only layer 6 and above include SDL GPU or Vulkan headers, and only `Device.cpp`, `MaterialProgram.cpp` and `source/render/vulkan` use them. Only `engine/ui`, the editor and the render UI panels include Dear ImGui.
4. Generated code depends only on `engine/reflect` and on the header it was generated from.

`tools/check_layers.py` reads the `target_link_libraries` calls of every `CMakeLists.txt` and compares them with the layer table; `tools/check.py` and CTest run it, so a new dependency that points up fails the check.

## Ownership and context structs

The application owns one instance of each shared service and destroys them in reverse order of creation:

| Service | Created by | Lifetime |
|---|---|---|
| `jobs::JobSystem` | the application, from a `JobSystemDesc` (worker count from settings or the command line) | the whole process |
| `reflect::Registry` | the application; each module's generated `MetaRegister_<target>` adds its types, then `Finalize` resolves them | the whole process, read-only after start-up |
| `platform::PlatformContext` | the application, after SDL init (asset root, native asset manager on mobile) | the whole process |
| Tracy client | the application (`--profile`), before the job system | from start-up to exit, after the job system |
| zone statistics | the application (`--zone-summary <file>`) | from start-up to exit |
| `render::Device` | the application, after the window | until shutdown |
| `material::ShaderService` | the application | until shutdown |
| documents | the editor, one per open file | while the file is open |

Services reach systems through context structs that name exactly what a system may use:

```cpp
// Built once by the application; never stored in a global.
struct EngineContext
{
    jobs::JobSystem* m_Jobs = nullptr;
    const reflect::Registry* m_Registry = nullptr;  // null when reflection is not built in
};

// What the renderer's CPU systems need, and nothing else.
struct RenderContext
{
    jobs::JobSystem* m_Jobs = nullptr;
};

void UpdateInstanceSystem(const RenderContext& context, render::InstanceTable& instances, std::span<const render::RowRange> dirtyRanges);
```

Consequences:

- A test builds its own `JobSystem` and its own registry, so tests never share hidden state.
  Zero workers (inline mode) allows step-by-step debugging, and several workers serve stress tests.
- No module calls a function such as `GlobalRegistry()` or keeps a static job system.
  Generated registration functions take the registry as a parameter.
- A system that does not need a service cannot reach it, so the coupling shows in function signatures.

## Data-oriented design throughout

- **Tables.** Scene data, graph data and material IR are struct-of-arrays tables.
  Scene data means meshes, materials, instances and lights.
  Graph data means nodes, sockets and links.
  A row index is stable and, for GPU-visible tables, is also the row in the GPU buffer.
- **Handles.** Rows that can be removed are addressed by 32-bit index plus 32-bit generation (`core::HandlePool`).
  A stale handle is detected instead of silently reading a reused row.
- **Free functions.** Systems are free functions over tables.
  They are named after what they update (`UpdateInstanceSystem`, `CullSystem`).
  They take a context struct plus the tables they read and write.
- **Dirty rows.** Tables track changed rows (`DirtyRows`, version counters), and systems process only dirty ranges.
  The same ranges drive GPU uploads.
- **Derived data is a cache.** Topological order, compiled IR, shaders, packed GPU rows and frame graph plans are rebuilt from their inputs.
  The rebuild happens when a version counter changes.
  They are never edited in place.

## Jobs

All CPU parallelism goes through the one `jobs::JobSystem`.
No module creates its own threads. A test checks that `std::thread`, `std::async` and `std::jthread` appear only inside `engine/jobs`.
The build-time tools (`metagen`, `codeformat`) are the exception.
They are standalone programs with no engine dependency and keep their own small thread pools.

### What runs as jobs

| Work | Layer | Shape | State |
|---|---|---|---|
| Frustum culling of instance rows, per view (camera, each shadow view) | render core | `ParallelFor` over rows; each chunk writes its own slice of visible rows, merged in chunk order | implemented: `CullSystem` ("render.cull") in [RenderSystems.cpp](../source/render/RenderSystems.cpp) |
| Packing dirty instance, material and cull rows into upload buffers | render core | `ParallelFor` over dirty ranges; every range writes a disjoint part of the upload buffer | planned |
| Draw-item build, sort and draw-stream build | render core | per-chunk work plus merge; one draw stream per pass, built in parallel | implemented for items and the radix sort (`DrawItemSystem`, `SortSystem`); one stream per pass in parallel is planned |
| glTF import: per-primitive processing, tangents, mesh optimisation | render core | one job range per primitive or mesh after the serial parse | implemented: [GltfImport.cpp](../source/render/GltfImport.cpp), [Tangents.cpp](../source/render/Tangents.cpp), [MeshOptimize.cpp](../source/render/MeshOptimize.cpp) |
| Image decode, CPU mip generation, texture compression | render core | one job per image; `ParallelFor` over rows or block rows within a large mip | implemented: image decode in `GltfImport.cpp`, mip chains in [ModelAsset.cpp](../source/render/ModelAsset.cpp), block rows in [TextureCompression.cpp](../source/render/TextureCompression.cpp) |
| Hi-Z reduction for occlusion culling | render core | `ParallelFor` over the rows of each level | implemented: [Occlusion.cpp](../source/render/Occlusion.cpp) |
| IBL bake steps that run on the CPU (SH projection, sky tables) | render | `ParallelFor` over faces or samples | planned: [Ibl.cpp](../source/render/Ibl.cpp) runs on the calling thread |
| Graph evaluation and topological work in large graphs | graph | level-by-level: nodes of one level run in parallel, levels in order | implemented as a library (`engine/graph/GraphJobs.h`, tested in `LevelTests.cpp`); no application calls it yet |
| Material lowering and optimisation of several materials | material | one job per material | implemented: `CompileMaterials` in [CompileSystem.h](../source/material/CompileSystem.h) |
| CPU interpreter reference images | material | `ParallelFor` over pixel rows | implemented: "material.interpret" in [CompileSystem.cpp](../source/material/CompileSystem.cpp) |
| MaterialX import and export of several documents | material | `ParallelFor` over documents | implemented: [MaterialXBatch.cpp](../source/material/MaterialXBatch.cpp) |
| MSDF glyph atlas generation | ui | `ParallelFor` over glyph cells | implemented: [MsdfAtlas.cpp](../engine/ui/MsdfAtlas.cpp) |
| Shader compilation (DXC, in process; dxc child process as the fallback) | material | blocking lane, see below | implemented: `ShaderService` submits with `SubmitBlocking` |
| File reads and writes, GPU readback waits | all | blocking lane | planned: file reads do not use the lane yet |

### Rules for jobs

- **Disjoint writes.** A chunk writes only its own output slice.
  Reductions use one partial result per chunk, combined in chunk order afterwards, so the result never depends on the worker count or the steal order.
- **No allocation per job.** A job is a 64-byte record with a 40-byte payload.
  Larger state lives in a struct the submitter keeps alive, and the job captures a pointer to it.
- **Counters are owned by the caller** and must outlive their jobs.
  `Wait` runs other jobs while it waits, so nested `ParallelFor` cannot starve the pool.
- **Deterministic results.** Every parallel system has a test that runs it with zero, one and several workers.
  The test also varies the steal seeds and compares the outputs byte for byte.
- **Minimum items per job are named values** next to the system that uses them, taken from that system's benchmark.

### The blocking lane

Worker threads must never block on the operating system.
A worker that waits for a child process or a disk read takes one core out of every `ParallelFor`.
Blocking work therefore goes to a separate lane inside the job system.
The lane is a small, fixed set of threads that only run work submitted as blocking.
A blocking job signals an ordinary `Counter` when it finishes.
The submitter can poll `IsCounterDone` from the frame loop.
It can also `Wait` on the counter, helping with normal jobs meanwhile.
The shader service submits each DXC compile to this lane.
Asset loading is meant to read files on it and hand the decode to normal jobs. It does not do so yet.

### Frame task graph and per-system `ParallelFor`

There are two levels of parallelism, and both use the same job system:

- **Inside a system**, `ParallelFor` splits one loop over rows (culling, packing, decoding).
- **Across systems**, the frame is planned as a small task graph. It is not built yet (see the status table).
  Each stage is submitted as a job with a counter.
  A stage waits only on the counters of the stages whose tables it reads.
  Independent stages, such as culling the camera view and each shadow view, or packing instances while the material system compiles, run at the same time.

A typical editor frame:

1. Input and tools produce commands.
   Commands apply to the documents on the main thread.
2. Dirty caches rebuild: graph topology, material IR and shader requests.
   These run as jobs, and compiles go to the blocking lane.
3. Scene systems update transforms, lights and instance rows (jobs).
4. The frame graph is declared and compiled.
   The CPU preparation of every pass that survived culling runs as jobs: culling per view, draw streams and upload packing.
5. GPU passes are recorded in plan order on the thread that owns the SDL GPU device, from the data step 4 produced, and submitted.
6. Panels draw.
   The frame mark closes the profile frame.

### Profile zones per job

Every job carries a name (`Job::m_Name`, a string literal).
The job system opens a profile zone with that name around each job it runs, on the thread that runs it.
A captured trace therefore shows, per worker, which system's chunks ran where, and idle time between jobs.
`JobStats` (executed, stolen, steal misses, inline overflows) is a plain struct; the stats panel reads it.

## Reflection

`tools/metagen` reads tagged headers and `.meta` table files at build time and generates type tables.
`engine/reflect` holds them at run time.
Every type a user can see, edit, save, pass on the command line, exchange with another tool or upload to the GPU is reflected.

### Tags

Types are tagged with comment tags, one designator list per line:

```cpp
//[[meta::struct[.Inspect = true]]]
struct RenderSettings
{
    //[[meta::property[.Label = "Exposure", .Widget = "slider", .Min = -8.0f, .Max = 8.0f, .Step = 0.1f]]]
    f32 m_ExposureEv = 0.0f;
    //[[meta::property[.Tooltip = "Draw instances that failed the occlusion test in red"]]]
    bool m_ShowOccluded = false;
    //[[meta::property[.Transient = true]]]
    u32 m_FrameCounter = 0;
};
```

The designators are fields of plain structs in `reflect/MetaTags.h`, and the generated code compiles each tag against them.
A misspelt designator or a value of the wrong type is therefore a compile error.
Types of the layers below reflection (`core`, `profile`, `jobs`) are tagged in their own headers.
Tagging a lower type is planned to put its generated table in a separate library so that the lower module never links `engine/reflect`; no such `<module>_reflect` target exists yet (`tools/reflected_types_allow.toml` lists the lower types that are not reflected).

### What is reflected

| Type | Examples | Used by |
|---|---|---|
| Settings | render settings, IBL and sky descriptions, particle and stress-scene descriptions, `JobSystemDesc`, shader service and device descriptions | inspector, JSON settings file, command-line flags |
| Scene rows | light records, camera, material parameters | inspector, undo, JSON documents |
| Statistics | frame statistics, frame graph statistics, `JobStats`, shader service and canvas statistics | read-only inspector panels, profile plots |
| Debug views | frame graph plan and debug view | the frame graph panel |
| Documents | graph nodes, sockets, links, frames, node parameters | save and load, undo, MaterialX mapping |
| Catalogues | material node kinds (`.meta` records) | node library, compiler, MaterialX mapping |
| GPU structs | instance, material, cull and mesh rows, light and camera constants | generated HLSL, layout checks |

### Uses

- **Inspector.** One generic inspector walks a `TypeInfo` and draws a widget per field.
  It chooses the widget from the field type and the `Widget`, `Min`, `Max`, `Step`, `Label` and `Tooltip` attributes.
  No panel contains hand-written widgets for a reflected type.
  Statistics panels are the same inspector in read-only mode.
- **JSON documents and settings.** Documents, user settings and scene descriptions are written and read by `reflect::WriteJson` and `ReadJson`.
  Fields are matched by name, unknown fields are skipped and missing fields keep their default, so files survive added and removed fields.
  `Transient` fields are never written.
- **Undo diffs.** An edit to a reflected field is recorded as one change in the undo tree ([engine/undo](../engine/undo/README.md)).
  The change points at the field's type and field info, holds the field path, and the old and new bytes of that field.
  Applying or reverting it is a generic function over the type table.
  Every inspector edit is therefore undoable without per-type command code, and an edit takes the memory of the field, not of the document.
- **Command-line flags.** The editor and the CLI derive their flags from reflected option structs: `--app.worker-thread-count=4`, `--app.screenshot-path=out.png` (the editor's group is `app`, `source/editor/AppOptions.h`).
  The help text comes from the `Tooltip` attributes, and the parser checks types and ranges from the same table.
- **MaterialX mapping.** Each node record in the catalogue carries the MaterialX node name and the mapping of its inputs and outputs.
  Import and export read one table that cannot drift from the node definitions.
- **HLSL structs for GPU data (not implemented yet; tags are parsed today).** A struct tagged `.Hlsl = true` is meant to get a generated HLSL declaration (`*.gen.hlsli`) that shaders include instead of a hand-copied struct.
  The planned generator maps `f32` to `float`, `core::Vec4` to `float4`, and matrices to `float4x4` (row major, as the C++ side stores them).
  It would place members in 16-byte rows so that no member straddles a row.
  It writes explicit padding members.
  The same pass emits `static_assert(sizeof(...))` and `static_assert(offsetof(...))` lines for the C++ side, so a reordered or resized member fails the build on both sides.
  A GPU test writes known values through each struct and reads them back from a compute shader.

## Profiling

- Every system function opens a `PROFILE_ZONE` named after the system.
  Every job is a zone (see above).
  The main loop calls `PROFILE_FRAME`.
- Statistics structs are reflected.
  One generic function sends the fields tagged for plotting as `PROFILE_PLOT` values each frame.
  A new counter therefore appears in the trace and in the stats panel without extra code.
- Tracy is the profiler, compiled in by default (CMake `ENGINE_PROFILER=tracy`).
  `--profile` starts it; connect the Tracy viewer to 127.0.0.1 ([engine/profile/README.md](../engine/profile/README.md)).
  `--zone-summary <file>` writes a per-zone timing table at exit, with no viewer needed.
- GPU timestamps exist only on the native Vulkan backend (the `DEVICE_TIER_TIMESTAMPS` tier in `Device.h`); SDL GPU has no timestamp queries.
  The frame graph reports the CPU time to record each pass, and on SDL GPU whole-frame GPU time is the time between submissions under a fixed workload.
- Benchmarks (`*_bench` targets) measure each parallel system at several worker counts and record the results next to the system's README.

## Frame graph

The frame graph is the only way GPU work is scheduled.
Each frame, the renderer declares passes and the resources they read and write.
Compiling the graph does the following:
- It culls passes that contribute to no output.
- It validates read-before-write.
- It merges compatible render passes.
- It derives load and store operations.
- It assigns transient textures to pool slots by lifetime.

- **Pass kinds.** There are three.
  Render passes have colour and depth attachments.
  Compute passes are dispatches that read and write storage buffers and textures, such as GPU culling and the Hi-Z depth pyramid.
  Transfer passes are uploads and copies.
  Buffers are graph resources with a size.
  A compute pass writes the visible-instance buffer, and a render pass draws from it.
  Their declared reads and writes order them, not call order alone.
- **CPU preparation.** A pass may declare a CPU preparation callback next to its GPU recording callback.
  After compilation, the executor submits the preparation of every surviving pass as a job and waits on their counters before recording.
  A culled pass costs no CPU time at all.
  Preparation writes only the pass's own outputs (a draw stream, an upload slice), so the jobs stay independent.
- **Recording.** GPU recording runs in plan order on the thread that owns the device, reading only data that preparation produced.
- **Debug data.** The compiled plan and the debug view are plain reflected data.
  The frame graph panel shows them through the generic inspector and a timeline view.
- **Testing.** Planning has no GPU dependency and is tested on every compiler.
  Offscreen golden-image tests cover the executor.

## Adding a system

A new system fits the layers when it does the following:

1. Lives in the lowest layer that has everything it needs, and passes the dependency check.
2. Keeps its data in tables with handles or stable rows, and exposes free functions that take a context struct.
3. Runs its loops through `ParallelFor` (or the frame task graph), with a test at zero, one and several workers.
4. Tags its settings, statistics and any GPU struct for reflection, so its inspector, settings file entries, flags, plots and HLSL declarations are generated.
5. Opens a profile zone per function and names its jobs.
6. Declares its GPU work as frame graph passes, with CPU preparation where it has any.

## Porting

The renderer talks to the GPU only through `render::Device` (`source/render/Device.h`), a thin layer over two backends: native Vulkan 1.3 and SDL GPU (`DeviceDesc::m_Backend` picks one at run time; the default probes native Vulkan and falls back to SDL GPU).
SDL GPU maps to these drivers:
- Direct3D 12 on Windows
- Vulkan on Linux and Android
- Vulkan on OpenHarmony, where SDL's port provides the native window and the `VK_OHOS_surface` surface
Shaders are written once in HLSL and compiled by DXC to DXIL and SPIR-V.
The device takes the format its backend needs.
A new target that has Vulkan and an SDL port needs no platform code outside SDL.
The window, input, file access and the GPU device come from SDL.

| Platform | GPU backend through SDL | Status |
|---|---|---|
| Windows | Direct3D 12 (Vulkan also tested) | golden images pass on both |
| Linux | Vulkan | editor runs; GPU renderer not run |
| Android | Vulkan (minSdk 29, Vulkan 1.1) | editor runs on SDL_Renderer; the GPU renderer tool is run by `tools/android.py render` |
| OpenHarmony | Vulkan | build step in `tools/check.py --compilers ohos`; see `docs/PLATFORM_STATUS.md` |

SDL GPU exposes a small common feature set.
It has no bindless descriptor arrays, no subpasses or tile memory control, no mesh shaders, and no control over memory heaps or queues.
If a platform needs one of these, the place for it is a second implementation of the `Device` functions that calls Vulkan directly.
An example is subpass-based deferred shading on a tile-based mobile GPU.
The native Vulkan backend is that second implementation; it is selected at run time.
The renderer, frame graph and shaders above the `Device` boundary stay as they are, because they see only handles and the functions in `Device.h`.
A frame graph feature that needs such a capability would first become an optional capability flag in `Capabilities`.
The SDL GPU path is the fallback.
Metal on Apple platforms is not built and not run (there is no preset for it).

## Status

| Part | State |
|---|---|
| Layers 0 to 6 as libraries with tests, plus `engine/entities`, `engine/compress` and `source/scene` | implemented |
| Dependency check | `tools/check_layers.py` (table in `tools/layers.toml`) runs in `tools/check.py` and CTest; fails on a link to a higher layer |
| Context structs instead of the global registry | in place: the editor creates one `JobSystem` and one `Registry` and passes `app::EngineContext`; `GlobalRegistry` is gone and a lint keeps it out. The material node library of the editor still builds its own registry |
| Job system with work stealing, `ParallelFor`, counters, inline mode | implemented; `JobStats` counts `ParallelFor` calls and items; used by the render systems and the material compile system |
| Platform layer (`engine/platform`): thread roles, trace markers, thermal state, bundled assets, virtual memory | written for Windows, Linux, Android and HarmonyOS; desktop paths covered by tests; mobile paths compiled only by the mobile builds and not yet run on a device |
| Fork-join tuning, fiber-based waits | implemented: three `ParallelForType` strategies and `JobWaitType::SUSPEND_FIBER` (benchmark set only, `ENGINE_JOBS_ENABLE_VARIANTS`); costs in `engine/jobs/BENCHMARKS.md` |
| Blocking-work lane; shader service on it | implemented: `SubmitBlocking` (two threads by default); the shader service submits its compiles to it. File reads do not use it yet |
| Culling, packing, draw streams, decoding and baking as jobs | partial: see the State column of "What runs as jobs"; packing, per-pass draw streams, the CPU IBL bake and file reads are planned |
| Frame task graph | not implemented |
| Profile zone per job | implemented: each job records a zone named after `Job::m_Name` while a capture runs (`m_ShouldRecordJobZones`, on by default) |
| Reflection of the material node catalogue and node settings | implemented |
| Comment-tag syntax with compile-time checked designators | partial |
| Generic inspector for all reflected types | partial: `ui::BuildInspectorRows` / `ui::DrawInspector` in `engine/ui` drive the node settings panel; the stats, model viewer and frame graph panels still draw their own widgets |
| JSON documents and settings through reflection | partial: user settings (`editor::UserSettings`) load and save as versioned JSON; documents and the scene go through `reflect::WriteJson` / `ReadJson` (`DocumentFile.cpp`, `SceneJson.cpp`) |
| Field-level undo through reflection | done: `undo::RecordReflectedDiff` and `undo::RecordFieldChange` record any reflected field into the undo tree ([engine/undo](../engine/undo/README.md)) |
| Command-line flags from reflected options | in place for the editor (`reflect::ParseCommandLine`, `editor::AppOptions`, old flags as aliases); `prismlab_cli` uses `reflect::ParseCommandLine` too (`--cli.import-mtlx` has a CTest) |
| MaterialX import and export | partial: node attributes live in the catalogue (`mtlx*` keys in `material_nodes.meta`); some helper nodes of the exported surface network are still written in code |
| HLSL struct generation with layout checks | not implemented (tags parsed today) |
| Frame graph render passes, transient pool, pass merging | implemented |
| Compute and transfer passes, buffer resources | partial |
| CPU preparation callbacks in the frame graph | implemented (the renderer's CPU path; the model viewer has no prepare step and no job system yet) |
