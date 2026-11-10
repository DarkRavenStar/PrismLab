# Architecture

This document describes how PrismLab is put together: the layers, the dependency rule, who owns what, and how the cross-cutting engine systems (jobs, reflection, profiling, the frame graph) are used by every layer on the CPU and the GPU.
The [status table](#status) at the end says which parts are implemented.

## Principles

- **Data first.** Every concept is a table of plain structs addressed by a generational handle or a stable row index; behaviour is free functions over tables.
- **Layers point down.** A module depends only on modules below it; engine modules know nothing about PrismLab.
- **Explicit ownership, no globals.** The application creates each shared service once and passes it down by reference inside small context structs.
- **One description, many uses.** A type is described once, in its header, and the build generates what other parts need from that description: inspector panels, JSON, undo records, command-line flags, interchange mappings and GPU struct layouts.
- **Shared systems are used, not wrapped.** Every parallel loop goes through the job system, every editable type goes through reflection, every pass goes through the frame graph, every system records profile zones; there is no second, private way to do the same thing.
- **Loose coupling.** Systems exchange tables and handles, not pointers into each other's internals; a system can be tested alone with its inputs built by hand.
- **C-like C++20.** Aggregates with default member values, designated initializers, `std::span`, no inheritance hierarchies, no exceptions in core code, explicit error values.

## Layers

| Layer | Modules | Responsibility |
|---|---|---|
| 0 | `engine/core` | fixed-width types, assertions, logging, arenas and pools, generational handles, string pool, hashing, vector and matrix math |
| 1a | `engine/platform` | what SDL does not cover on Windows, Android and HarmonyOS: thread roles and core placement, system trace markers, thermal state, bundled-asset access, virtual memory |
| 1b | `engine/profile` | zones, frame marks, plots; Chrome-trace output, optional Tracy; forwards zones and plots to `engine/platform` trace markers |
| 2 | `engine/jobs` | work-stealing job system: jobs, counters, `ParallelFor`, help-while-wait, blocking-work lane |
| 3 | `engine/reflect` | generated type tables, attributes, JSON |
| 4 | `engine/graph`, `engine/ui` | typed node graph with commands and undo; immediate-mode node canvas, theme and the reflected inspector |
| 5 | `source/material`, `source/render` (core) | material graph to IR, optimiser, CPU interpreter, HLSL backend, shader service; scene tables, culling, draw streams, frame graph planning, glTF, images, lights |
| 6 | `source/render` (GPU) | GPU device over two backends (native Vulkan 1.3, SDL GPU), frame graph executor, GPU culling, IBL, particles, previews |
| 7 | `source/editor`, `source/cli` | the applications: they create the services, wire the systems together and own the main loop |
| build time | `tools/metagen`, `tools/codeformat` | code generation from tagged headers and `.meta` tables; formatting |

The split of `source/render` into a host-free core and a GPU half is deliberate: everything that can be tested without a GPU (planning, culling, packing, light math) lives in the core library and runs in every compiler's test suite.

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
        graph["graph: typed graph, commands, undo"]
        ui["ui: canvas, theme, reflected inspector"]
    end
    reflect["3 reflect: type tables, attributes, JSON"]
    jobs["2 jobs: job system, blocking lane"]
    platform["1a platform: thread roles, trace markers, thermal, assets, virtual memory"]
    profile["1b profile: zones, frames, plots"]
    core["0 core: types, memory, handles, math"]
    metagen["metagen (build time)"]

    editor --> rgpu
    editor --> ui
    cli --> rgpu
    rgpu --> material
    rgpu --> rcore
    material --> graph
    material --> reflect
    material --> jobs
    rcore --> reflect
    rcore --> jobs
    graph --> jobs
    graph --> reflect
    ui --> reflect
    reflect --> core
    jobs --> profile
    profile --> platform
    platform --> core

    metagen -. "type tables, node catalogue, HLSL structs, CLI tables" .-> reflect
    metagen -. "HLSL structs" .-> rgpu
```

Arrows show direct dependencies; every module may also use the layers below the ones it points at.

### The dependency rule

1. A module may link only to modules in lower layers; modules in the same layer never depend on each other.
2. Engine modules (layers 0 to 4) never include a header from `source/`.
3. Only layer 6 and above include SDL GPU or Vulkan headers (and only `Device.cpp` and `source/render/vulkan` use them); only `engine/ui`, the editor and the render UI panels include Dear ImGui.
4. Generated code depends only on `engine/reflect` and on the header it was generated from.

The rule is checked by a configure-time test that reads each target's link libraries and compares them with the layer table, so a new dependency that points up fails the build instead of a review.

## Ownership and context structs

The application owns one instance of each shared service and destroys them in reverse order of creation:

| Service | Created by | Lifetime |
|---|---|---|
| `jobs::JobSystem` | the application, from a reflected `JobSystemDesc` (worker count from settings or the command line) | the whole process |
| `reflect::Registry` | the application; each module's generated `MetaRegister_<target>` adds its types, then `Finalize` resolves them | the whole process, read-only after start-up |
| `platform::PlatformContext` | the application, after SDL init (asset root, native asset manager on mobile) | the whole process |
| profiler capture | the application (`--trace <file>`) | from start-up to exit |
| `render::Device` | the application, after the window | until shutdown |
| `material::ShaderService` | the application | until shutdown |
| documents | the editor, one per open file | while the file is open |

Services reach systems through context structs that name exactly what a system may use:

```cpp
// Built once by the application; never stored in a global.
struct EngineContext
{
    jobs::JobSystem& m_Jobs;
    const reflect::Registry& m_Registry;
};

// What the renderer's CPU systems need, and nothing else.
struct RenderContext
{
    jobs::JobSystem& m_Jobs;
    const reflect::Registry& m_Registry;
    render::Device& m_Device;
};

void UpdateInstanceSystem(const RenderContext& context, render::InstanceTable& instances, std::span<const render::RowRange> dirtyRanges);
```

Consequences:

- A test builds its own `JobSystem` (inline mode with zero workers for step-by-step debugging, several workers for stress tests) and its own registry, so tests never share hidden state.
- No module calls a function such as `GlobalRegistry()` or keeps a static job system; generated registration functions take the registry as a parameter.
- A system that does not need a service cannot reach it, which keeps the coupling visible in function signatures.

## Data-oriented design throughout

- **Tables.** Scene data (meshes, materials, instances, lights), graph data (nodes, sockets, links) and material IR are struct-of-arrays tables; a row index is stable and, for GPU-visible tables, is also the row in the GPU buffer.
- **Handles.** Rows that can be removed are addressed by 32-bit index plus 32-bit generation (`core::HandlePool`), so a stale handle is detected instead of silently reading a reused row.
- **Free functions.** Systems are free functions over tables, named after what they update (`UpdateInstanceSystem`, `CullSystem`), taking a context struct plus the tables they read and write.
- **Dirty rows.** Tables track changed rows (`DirtyRows`, version counters), and systems process only dirty ranges; the same ranges drive GPU uploads.
- **Derived data is a cache.** Topological order, compiled IR, shaders, packed GPU rows and frame graph plans are rebuilt from their inputs when a version counter changes, never edited in place.

## Jobs

All CPU parallelism goes through the one `jobs::JobSystem`.
No module creates its own threads; a test checks that `std::thread`, `std::async` and `std::jthread` appear only inside `engine/jobs`.
The build-time tools (`metagen`, `codeformat`) are the exception: they are standalone programs with no engine dependency and keep their own small thread pools.

### What runs as jobs

| Work | Layer | Shape |
|---|---|---|
| Frustum culling of instance rows, per view (camera, each shadow view) | render core | `ParallelFor` over rows; each chunk writes its own slice of visible rows, merged in chunk order |
| Packing dirty instance, material and cull rows into upload buffers | render core | `ParallelFor` over dirty ranges; every range writes a disjoint part of the upload buffer |
| Draw-item sort and draw-stream build | render core | per-chunk sort plus merge; one draw stream per pass, built in parallel |
| glTF import: per-primitive processing (bounds, tangents, index conversion) | render core | one job per primitive after the serial parse |
| Image decode and CPU mip generation | render core | one job per image; `ParallelFor` over rows within a large mip |
| IBL bake steps that run on the CPU (SH projection, sky tables) | render | `ParallelFor` over faces or samples |
| Graph evaluation and topological work in large graphs | graph | level-by-level: nodes of one level run in parallel, levels in order |
| Material lowering and optimisation of several materials | material | one job per material |
| CPU interpreter reference images | material | `ParallelFor` over pixel rows |
| Shader compilation (DXC, in process; dxc child process as the fallback) | material | blocking lane, see below |
| File reads and writes, GPU readback waits | all | blocking lane |

### Rules for jobs

- **Disjoint writes.** A chunk writes only its own output slice; reductions use one partial result per chunk, combined in chunk order afterwards, so the result never depends on the worker count or the steal order.
- **No allocation per job.** A job is a 64-byte record with a 40-byte payload; larger state lives in a struct the submitter keeps alive and the job captures a pointer to it.
- **Counters are owned by the caller** and must outlive their jobs; `Wait` runs other jobs while it waits, so nested `ParallelFor` cannot starve the pool.
- **Deterministic results.** Every parallel system has a test that runs it with zero, one and several workers and different steal seeds and compares the outputs byte for byte.
- **Grain sizes are named values** next to the system that uses them, chosen from measurements in that system's benchmark.

### The blocking lane

Worker threads must never block on the operating system: a worker that waits for a child process or a disk read takes one core out of every `ParallelFor`.
Blocking work therefore goes to a separate lane inside the job system: a small, fixed set of threads that only run work submitted as blocking.
A blocking job signals an ordinary `Counter` when it finishes, so the submitter can poll `IsCounterDone` from the frame loop or `Wait` on it (helping with normal jobs meanwhile).
The shader service submits each DXC compile to this lane; asset loading reads files on it and hands the decode to normal jobs.

### Frame task graph and per-system `ParallelFor`

There are two levels of parallelism, and both use the same job system:

- **Inside a system**, `ParallelFor` splits one loop over rows (culling, packing, decoding).
- **Across systems**, the frame is a small task graph: each stage is submitted as a job with a counter, and a stage waits only on the counters of the stages whose tables it reads.
  Independent stages, such as culling the camera view and each shadow view, or packing instances while the material system compiles, run at the same time.

A typical editor frame:

1. Input and tools produce commands; commands apply to the documents (main thread).
2. Dirty caches rebuild: graph topology, material IR, shader requests (jobs; compiles go to the blocking lane).
3. Scene systems update transforms, lights and instance rows (jobs).
4. The frame graph is declared and compiled; the CPU preparation of every pass that survived culling runs as jobs (culling per view, draw streams, upload packing).
5. GPU passes are recorded in plan order on the thread that owns the SDL GPU device, from the data step 4 produced, and submitted.
6. Panels draw; the frame mark closes the profile frame.

### Profile zones per job

Every job carries a name (`Job::m_Name`, a string literal), and the job system opens a profile zone with that name around each job it runs, on the thread that runs it.
A captured trace therefore shows, per worker, which system's chunks ran where, and idle time between jobs; `JobStats` (executed, stolen, steal misses, inline overflows) is reflected and shown in the stats panel.

## Reflection

`tools/metagen` reads tagged headers and `.meta` table files at build time and generates type tables; `engine/reflect` holds them at run time.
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

The designators are fields of plain structs in `reflect/MetaTags.h`, and the generated code compiles each tag against them, so a misspelt designator or a value of the wrong type is a compile error.
Types of the layers below reflection (`core`, `profile`, `jobs`) are tagged in their own headers, but their generated tables are compiled into a separate `<module>_reflect` library, so the lower module itself never links `engine/reflect`.

### What is reflected

| Kind | Examples | Used by |
|---|---|---|
| Settings | render settings, IBL and sky descriptions, particle and stress-scene descriptions, `JobSystemDesc`, shader service and device descriptions | inspector, JSON settings file, command-line flags |
| Scene rows | light records, camera, material parameters | inspector, undo, JSON documents |
| Statistics | frame statistics, frame graph statistics, `JobStats`, shader service and canvas statistics | read-only inspector panels, profile plots |
| Debug views | frame graph plan and debug view | the frame graph panel |
| Documents | graph nodes, sockets, links, frames, node parameters | save and load, undo, MaterialX mapping |
| Catalogues | material node kinds (`.meta` records) | node library, compiler, MaterialX mapping |
| GPU structs | instance, material, cull and mesh rows, light and camera constants | generated HLSL, layout checks |

### Uses

- **Inspector.** One generic inspector walks a `TypeInfo` and draws a widget per field, choosing the widget from the field type and the `Widget`, `Min`, `Max`, `Step`, `Label` and `Tooltip` attributes.
  No panel contains hand-written widgets for a reflected type; statistics panels are the same inspector in read-only mode.
- **JSON documents and settings.** Documents, user settings and scene descriptions are written and read by `reflect::WriteJson` and `ReadJson`; fields are matched by name, unknown fields are skipped and missing fields keep their default, so files survive added and removed fields.
  `Transient` fields are never written.
- **Undo diffs.** An edit to a reflected field is recorded as one command: the type id, the field path, and the old and new bytes of that field.
  Applying or reverting it is a generic function over the type table, so every inspector edit is undoable without per-type command code, and the memory of an edit is the size of the field, not of the document.
- **Command-line flags.** The editor and the CLI derive their flags from reflected option structs: `--render.exposure-ev=1.5`, `--jobs.worker-thread-count=8`; the help text comes from the `Tooltip` attributes and the parser checks types and ranges from the same table.
- **MaterialX mapping.** Each node record in the catalogue carries the MaterialX node name and the mapping of its inputs and outputs, so import and export read one table that cannot drift from the node definitions.
- **HLSL structs for GPU data.** A struct tagged `.Hlsl = true` gets a generated HLSL declaration (`*.gen.hlsli`) that shaders include instead of a hand-copied struct.
  The generator maps `f32` to `float`, `core::Vec4` to `float4`, matrices to `float4x4` (row major, as the C++ side stores them), places members in 16-byte rows so that no member straddles a row, and writes explicit padding members.
  The same pass emits `static_assert(sizeof(...))` and `static_assert(offsetof(...))` lines for the C++ side, so a reordered or resized member fails the build on both sides; a GPU test writes known values through each struct and reads them back from a compute shader.

## Profiling

- Every system function opens a `PROFILE_ZONE` named after the system; every job is a zone (see above); the main loop calls `PROFILE_FRAME`.
- Statistics structs are reflected, and fields tagged for plotting are sent as `PROFILE_PLOT` values each frame by one generic function, so a new counter appears in the trace and in the stats panel without extra code.
- The Chrome-trace back end is always built (`--trace <file>` writes it); Tracy is used when the build enables it.
- SDL's GPU API has no timestamp queries, so the frame graph reports the CPU time to record each pass, and whole-frame GPU time is measured by the time between submissions under a fixed workload.
- Benchmarks (`*_bench` targets) measure each parallel system at several worker counts and record the results next to the system's README.

## Frame graph

The frame graph is the only way GPU work is scheduled.
Each frame, the renderer declares passes and the resources they read and write; compiling the graph culls passes that contribute to no output, validates read-before-write, merges compatible render passes, derives load and store operations, and assigns transient textures to pool slots by lifetime.

- **Pass kinds.** Render passes (colour and depth attachments), compute passes (dispatches that read and write storage buffers and textures, such as GPU culling and the Hi-Z depth pyramid) and transfer passes (uploads and copies).
  Buffers are graph resources with a size, so a compute pass that writes the visible-instance buffer and the render pass that draws from it are ordered by their declared reads and writes, not by call order alone.
- **CPU preparation.** A pass may declare a CPU preparation callback next to its GPU recording callback.
  After compilation, the executor submits the preparation of every surviving pass as a job and waits on their counters before recording; a culled pass costs no CPU time at all.
  Preparation writes only the pass's own outputs (a draw stream, an upload slice), which keeps the jobs independent.
- **Recording.** GPU recording runs in plan order on the thread that owns the device, reading only data that preparation produced.
- **Debug data.** The compiled plan and the debug view are plain reflected data; the frame graph panel shows them through the generic inspector and a timeline view.
- **Testing.** Planning has no GPU dependency and is tested on every compiler; the executor is covered by offscreen golden-image tests.

## Adding a system

A new system fits the layers when it:

1. Lives in the lowest layer that has everything it needs, and passes the dependency check.
2. Keeps its data in tables with handles or stable rows, and exposes free functions that take a context struct.
3. Runs its loops through `ParallelFor` (or the frame task graph), with a test at zero, one and several workers.
4. Tags its settings, statistics and any GPU struct for reflection, so its inspector, settings file entries, flags, plots and HLSL declarations are generated.
5. Opens a profile zone per function and names its jobs.
6. Declares its GPU work as frame graph passes, with CPU preparation where it has any.

## Porting

The renderer talks to the GPU only through `render::Device` (`source/render/Device.h`), a thin layer over SDL GPU.
SDL GPU maps to Direct3D 12 on Windows, Vulkan on Linux and Android, Metal on Apple platforms, and Vulkan on OpenHarmony (SDL's OpenHarmony port provides the native window and the `VK_OHOS_surface` surface).
Shaders are written once in HLSL and compiled by DXC to DXIL and SPIR-V; the device takes the format its backend needs.
No platform code outside SDL is needed for a new target that has Vulkan and an SDL port: the window, input, file access and the GPU device come from SDL.

| Platform | GPU backend through SDL | Status |
|---|---|---|
| Windows | Direct3D 12 (Vulkan also tested) | golden images pass on both |
| Linux | Vulkan | editor runs; GPU renderer not run in CI |
| Android | Vulkan (minSdk 29, Vulkan 1.1) | editor runs on SDL_Renderer; the GPU renderer tool is run by `tools/android.py render` |
| OpenHarmony | Vulkan | build step in `tools/check.py --compilers ohos`; see `docs/PLATFORM_STATUS.md` |

Where SDL GPU stops: it exposes a deliberately small common feature set.
It has no bindless descriptor arrays, no subpasses or tile memory control, no mesh shaders, and no control over memory heaps or queues.
If a platform needs one of these (for example subpass-based deferred shading on a tile-based mobile GPU), the place for it is a second implementation of the `Device` functions that calls Vulkan directly, selected at build time; the renderer, frame graph and shaders above the `Device` boundary stay as they are, because they see only handles and the functions in `Device.h`.
Anything in the frame graph that wants such a feature would first become an optional capability flag in `Capabilities`, with the SDL GPU path as the fallback.

## Status

| Part | State |
|---|---|
| Layers 0 to 6 as libraries with tests | implemented |
| Dependency check | `tools/check_layers.py` (table in `tools/layers.toml`) runs in `tools/check.py` and CTest; fails on a link to a higher layer |
| Context structs instead of the global registry | in place: the editor creates one `JobSystem` and one `Registry` and passes `app::EngineContext`; `GlobalRegistry` is gone and a lint keeps it out. The material node library of the editor still builds its own registry |
| Job system with work stealing, `ParallelFor`, counters, inline mode | implemented; `JobStats` counts `ParallelFor` calls and items; used by the render systems and the material compile system |
| Platform layer (`engine/platform`): thread roles, trace markers, thermal state, bundled assets, virtual memory | written for Windows, Linux, Android and HarmonyOS; desktop paths covered by tests; mobile paths compiled only by the mobile builds and not yet run on a device |
| Fork-join tuning, fiber-based waits | not implemented |
| Blocking-work lane; shader service on it | not implemented |
| Culling, packing, draw streams, decoding and baking as jobs | partial: `CullSystem`, `DrawItemSystem`, `SortSystem` in `source/render/RenderSystems.h` and `CompileMaterials` in `source/material/CompileSystem.h` run on the job system with item-count tests; packing, glTF and image decode, IBL and graph levels are not yet |
| Frame task graph | not implemented |
| Profile zone per job | not implemented (worker idle time is recorded today) |
| Reflection of the material node catalogue and node settings | implemented |
| Comment-tag syntax with compile-time checked designators | partial |
| Generic inspector for all reflected types | partial: `ui::BuildInspectorRows` / `ui::DrawInspector` in `engine/ui` drive the node settings panel; the stats, model viewer and frame graph panels still draw their own widgets |
| JSON documents and settings through reflection | partial: user settings (`editor::UserSettings`) load and save as versioned JSON; documents are not yet |
| Field-level undo through reflection | partial: `ui::FieldEditStack` records inspector edits as bytes; the editor panels do not use it yet |
| Command-line flags from reflected options | in place for the editor (`reflect::ParseCommandLine`, `editor::AppOptions`, old flags as aliases); `prismlab_cli` is not yet |
| MaterialX import and export | partial: node attributes live in the catalogue (`mtlx*` keys in `material_nodes.meta`); some helper nodes of the exported surface network are still written in code |
| HLSL struct generation with layout checks | not implemented (tags parsed today) |
| Frame graph render passes, transient pool, pass merging | implemented |
| Compute and transfer passes, buffer resources | partial |
| CPU preparation callbacks in the frame graph | implemented (the renderer's CPU path; the model viewer has no prepare step and no job system yet) |
