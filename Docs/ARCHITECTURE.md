# Architecture

This page explains how PrismLab is put together, for anyone who reads, changes or adds code.
PrismLab is built from layers with one dependency rule.
The page covers the layers, who owns what, and how the shared engine systems (jobs, reflection, profiling, the frame graph) are used on the CPU and the GPU.
The [map of the main systems](#map-of-the-main-systems) says in a few lines how each one works and where its page is.
The [status list](#status) at the end says which parts are implemented.
For a short tour of each layer with code, read [A tour of the layers](#a-tour-of-the-layers); for the modules you can reuse on their own, [The reusable engine modules](#the-reusable-engine-modules).

## Principles

- **Data first.** Every concept is a table of plain structs addressed by a generational handle or a stable row index.
  Behaviour is free functions over tables.
- **Layers point down.** A module depends only on modules below it.
  Engine modules know nothing about PrismLab.
- **Explicit ownership, no globals.** The application creates each shared service once and passes it down by reference inside small context structs.
- **One description, many uses.** A type is described once, in its header.
  The build generates what other parts need from that description: inspector panels, JSON, undo records, command-line flags, interchange mappings and GPU struct layouts.
- **Shared systems are used, not wrapped.** Every parallel loop goes through the job system.
  Every editable type goes through reflection, and every scene pass goes through the frame graph.
  Every system records profile zones.
  There is no second, private way to do the same thing.
- **Loose coupling.** Systems exchange tables and handles, not pointers into each other's internals.
  A system can be tested alone with its inputs built by hand.
- **C-like C++20.** Aggregates with default member values, designated initializers, `std::span`, no inheritance hierarchies, no exceptions in core code, explicit error values.

## Layers

| Layer | Modules | Responsibility |
|---|---|---|
| 0 | `Source/Core` | fixed-width types, assertions, logging, arenas and pools, generational handles, hashing, vector and matrix math |
| 0 | `Source/Platform` | what SDL does not cover on Windows, Linux, Android and HarmonyOS: thread roles and core placement, system trace markers, thermal state, bundled-asset access, atomic file writes and crash files (virtual memory and file watching are written but only tests use them) |
| 0 | `Source/Profile` | zones, frame marks, plots through Tracy (default); in-process zone statistics for tests and benchmarks; forwards zones and plots to `Source/Platform` trace markers |
| 0 | `Source/App` | `app::EngineContext` (non-owning pointers to the services the application hands down) and the version string; only the editor and the CLI include it |
| 2 | `Source/Jobs` | work-stealing job system: jobs, counters, `ParallelFor`, help-while-wait, blocking-work lane |
| 3a | `Source/Reflect` | generated type tables, attributes, JSON and binary files, command-line flags, cache-line report |
| 3b | `Source/Undo` | the undo tree: steps, changes and a payload arena as plain tables, branch navigation, reflected field changes |
| 3c | `Source/Compression` | block-parallel zstd compression on top of the job system |
| 4 | `Source/Graph`, `Source/UI` | typed node graph recording its edits in the undo tree; immediate-mode node canvas, theme and the reflected inspector |
| 5 | `Source/Material`, `Source/Render` (core) | material graph to IR, optimiser, CPU interpreter, HLSL backend, shader service; scene tables, culling, draw streams, frame graph planning, glTF, images, lights |
| 6 | `Source/Render` (GPU), `Source/Scene` | the editor scene as data-oriented tables; GPU device over two backends (native Vulkan 1.3, SDL GPU), frame graph executor, GPU culling, IBL, particles, previews |
| 7 | `Source/Editor`, `Source/CLI` | the applications: they create the services, wire the systems together and own the main loop |
| build time | `Tools/Metagen`, `Tools/CodeFormat` | code generation from tagged headers and `.meta` tables; formatting |

`Source/Render` is split into a host-free core and a GPU half.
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
    compress["3c compress: block-parallel zstd"]
    scene["6 scene: editor scene as data-oriented tables"]
    reflect["3a reflect: type tables, attributes, JSON"]
    jobs["2 jobs: job system, blocking lane"]
    platform["0 platform: thread roles, trace markers, thermal, assets, file writes"]
    profile["0 profile: zones, frames, plots"]
    core["0 core: types, memory, handles, math"]
    app["0 app: EngineContext, version"]
    metagen["metagen (build time)"]

    editor --> rgpu
    editor --> ui
    editor --> app
    cli --> app
    cli --> material
    rgpu --> material
    rgpu --> rcore
    material --> graph
    material --> reflect
    material --> jobs
    rcore --> reflect
    scene --> rcore
    scene --> reflect
    rcore --> jobs
    graph --> jobs
    compress --> jobs
    graph --> undo
    undo --> reflect
    ui --> reflect
    reflect --> core
    reflect --> profile
    jobs --> profile
    profile --> platform
    platform --> core
    app --> core

    metagen -. "type tables, node catalogue, HLSL structs, CLI tables" .-> reflect
    metagen -. "HLSL structs" .-> rgpu
```

Arrows show direct dependencies.
Every module may also use the layers below the ones it points at.

### The dependency rule

1. A module may link only to modules in the same or a lower layer (`Tools/layers.toml`). Links inside one layer exist (`Source/Undo` uses `Source/Reflect`) and must not form a cycle.
2. Engine modules (`Source/Core`, `Source/Jobs`, `Source/Reflect`, `Source/UI`, ...) never include a header from the application modules (`Source/App`, `Source/Editor`, `Source/CLI`, `Source/Material`, `Source/Render`, `Source/Scene`) in their library code (one UI test includes an editor header).
3. Only layer 6 and above include SDL GPU or Vulkan headers; calls occur in `Device.cpp`, `MaterialProgram.cpp`, `Source/Render/Vulkan` and editor rendering files including `MSDFTextHost.cpp`, `VulkanUIHost.cpp`, `VulkanCanvas.cpp`, `VulkanImGuiPipeline.cpp`, `MSDFTextVulkan.cpp` and `VulkanPreRotation.cpp`. Only `Source/UI`, the editor and the render UI panels include Dear ImGui.
4. Generated code depends only on `Source/Reflect` and on the header it was generated from.

`Tools/CheckLayers.py` inspects CMake files and compares recognized library links with the layer table; `Tools/Check.py` and CTest run it.
It also reports libraries missing from the table and its unlayered list; its text-based analysis does not recognize every possible way to construct a link.
It reads CMake links only, so rules 2 to 4 (what a file includes) are kept by review.
`Tools/CheckIntegration.py` enforces some related rules by pattern: no threads outside `Source/Jobs`, no `GlobalRegistry`, no hand-parsed flags, and no direct calls of the serial culling and sorting functions that tests and benchmarks use as references (`Tools/IntegrationRules`).

## The reusable engine modules

Each reusable module is one folder, named after its subsystem, with its headers and sources side by side (`#include <Module/File.h>`), a namespace of the same name, and a CMake target `engine::<module>`.
There is no project-wide prefix: the module name is the namespace.
Two modules differ: the folder `Compression` has the namespace `compress::`, and the folder `Test` has `engine::test` (for example `engine::test::EXIT_SKIPPED`).

| Target | Folder | Namespace | What |
|---|---|---|---|
| `engine::core` | [Core](Modules/Core.md) | `core::` | types, assert, log, the Allocator interface, Arena (virtual arenas, frame and scratch memory), the mimalloc and binned heaps, Array, FlatMap, HandlePool on SlotTable (generational handles), StringID, SIMD math, FNV-1a (names), XXH3 (byte ranges); `engine::core_study` holds the stack and block allocators, Pool and StringPool (tests and benchmarks only) |
| `engine::doctest` | [Test](TESTING.md#writing-tests) | doctest | `TEST_CASE`, `CHECK`, `REQUIRE` and one shared `main` ([doctest](https://github.com/doctest/doctest)); every test executable uses it through `engine_add_tests`; exit code 0, 1, or 77 when a test marked itself skipped |
| `engine::platform` | [Platform](Modules/Platform.md) | `platform::` | thread roles and core placement, system trace markers, thermal state, frame limiter and idle redraw gate, bundled assets, atomic file writing, crash files (Windows, Linux, Android, HarmonyOS); `engine::platform_study` holds virtual memory and file change notification (tests only) |
| `engine::profile` | [Profile](Modules/Profile.md) | `profile::` | zones, frame marks, plots through Tracy; in-process zone statistics |
| `engine::compress` | [Compress](Modules/Compress.md) | `compress::` | block-parallel compression on zstd (job system for the blocks, allocator for the contexts) |
| `engine::jobs` | [Jobs](Modules/Jobs.md) | `jobs::` | work-stealing job system: jobs, counters, `ParallelFor` (lazy binary splitting), help-while-wait, blocking and background lanes, isolation scopes, fiber waits |
| `engine::undo` | [Undo](Modules/Undo.md) | `undo::` | the undo tree: steps, changes and their bytes as plain tables, branches, reflected field changes |
| `engine::graph` | [Graph](Modules/Graph.md) | `graph::` | generic typed node graph with commands and undo |
| `engine::reflect` | [Reflect](Modules/Reflect.md) | `reflect::` | runtime type tables generated by metagen, attributes, JSON |
| `engine::ui`, `engine::ui_text` | [UI](Modules/UI.md) | `ui::` | theme, colours, fonts, the zoomable node canvas on Dear ImGui, sharp text at every zoom |

### Which module links which

An arrow means "links" in CMake (`target_link_libraries` in each module's `CMakeLists.txt`).
A dashed arrow is a private link: the caller's headers do not expose that module.

```mermaid
flowchart TD
    graph_m["graph"] --> jobs
    graph_m --> undo
    graph_m --> profile
    graph_m --> core
    undo --> reflect
    undo --> core
    reflect --> core
    reflect --> profile
    ui --> ui_text["ui_text"]
    ui --> reflect
    ui --> profile
    ui --> core
    ui_text --> reflect
    ui_text --> core
    ui_text -.-> jobs
    ui_text -.-> platform
    compress --> jobs
    compress --> core
    jobs --> core
    jobs -.-> platform
    jobs -.-> profile
    profile -.-> platform
    platform --> core
    platform --> trace["trace (platform trace markers)"]
    profile --> trace
```

`core` links none of the other modules (only the system log library and, when built, mimalloc), so every module can use it.
`profile` links `trace` and the Tracy client publicly and `platform` privately (`WriteZoneSummary` writes through `platform::WriteFileAtomically`); its header includes `Core/BasicTypes.h` and `Platform/Trace.h` through the shared include path.
The job system reaches `platform` and `profile` only inside its `.cpp`, which keeps `Jobs/JobSystem.h` free of both.

### Names

The `u8 .. f64` aliases stay global.
Everything else lives in its module namespace.
Macros carry the module: `CORE_ASSERT`, `CORE_LOG_INFO`, `PROFILE_ZONE`, `PROFILE_FRAME`; tests use doctest (`TEST_CASE`, `CHECK`).

### Build and test the engine modules (Windows)

```
cmake --preset msvc          # also: window, clang-cl, linux-gcc; msvc and clang-cl need the MSVC environment (Tools/vsdev.cmd)
cmake --build --preset msvc
ctest --preset msvc
```

Options:

- `ENGINE_BUILD_TESTS`: follows `PRISMLAB_BUILD_TESTS`.
- `ENGINE_WARNINGS_AS_ERRORS`: default ON.
- `ENGINE_PROFILER`: `tracy` (default, the Tracy client vendored in `ThirdParty/tracy`), `native` (system tracer and zone statistics only; what HarmonyOS builds) or `off` (profiler macros compile to nothing); see [Profile.md](Modules/Profile.md).
- `ENGINE_TRACY_DIR`: the Tracy folder, default `ThirdParty/tracy`.
- `ENGINE_CHECK_NO_EXCEPTIONS`: default ON when tests are built.

The engine libraries use no exceptions.
The target `engine_no_exceptions_check` ([NoExceptionsCheck](../Tests/NoExceptionsCheck/CMakeLists.txt)) compiles their sources and headers once more with exceptions off, so a `throw`, `try` or `catch` added to them fails the build.
`Core/VulkanAllocationCallbacks.h` is not among the headers: it compiles only after the Vulkan headers, which the library does not depend on.
A `std` container that cannot allocate therefore ends the program; code that needs a status uses `core::Array` and its allocator.
To run it by hand: `cmake --build --preset <preset> --target engine_no_exceptions_check`.
GCC accepts a `throw` in a template that nothing instantiates; the clang presets (`clang`, `clang-cl`, `zig`) reject it.

`Cmake/EngineUtil.cmake` gives consumers `engine_target_warnings`, `engine_embed_manifest` (Windows `asInvoker` manifest) and `engine_add_tests`.
Style: [Docs/Style/README.md](Style/README.md).

## A tour of the layers

For someone new to the code: each layer gets a few lines on what it is for, the smallest useful example and where its full documentation is.
Lower layers come first.
Source folders: [Source/Editor](../Source/Editor) and [Source/CLI](../Source/CLI) are the applications; the other layers have a module page, linked below.

### core (layer 0)

Types (`u8` to `f64`), assertions, logging, allocators that the caller passes down, arenas and pools, generational handles, hashing, and vector and matrix math with SIMD.

```cpp
#include <Core/Assert.h>
#include <Core/Log.h>

CORE_ASSERT(index < count);
CORE_ASSERT_MESSAGE(ptr != nullptr, "texture must be loaded");
CORE_LOG_INFO("loaded %u meshes", meshCount);
```

Allocators are values passed into every function that allocates, so a frame arena or a mimalloc heap can be swapped in without touching the callee.
Read: [Core module page](Modules/Core.md) (every container and allocator with an example), [Docs/Benchmarks/Core.md](Benchmarks/Core.md).

### platform (layer 0)

What SDL does not cover on Windows, Linux, Android and HarmonyOS: thread roles and core placement, system trace markers, thermal state, bundled assets, atomic file writes and crash files; virtual memory and a file watcher for hot reload are written but only tests use them.

```cpp
#include <Platform/PlatformContext.h>

platform::PlatformContext platformContext;      // not copyable; keep it at one address
platform::PlatformDesc desc;
desc.m_AssetRootDirectory = SDL_GetBasePath();  // desktop: folder with the bundled data
platform::CreatePlatformContext(desc, platformContext);
// ... run ...
platform::DestroyPlatformContext(platformContext);
```

Crash files from Linux, Android and HarmonyOS are turned into function names by `python -I Tools/SymbolizeCrash.py`.
Read: [Platform module page](Modules/Platform.md).

### profile (layer 0)

Three macros say what to time; behind them sits Tracy (default), the system tracer, or nothing.

```cpp
#include <Profile/Profile.h>

void Update()
{
    PROFILE_ZONE("Update");              // times the rest of the scope
    PROFILE_PLOT("Nodes", nodeCount);    // a numeric series
}
// once per frame, in the main loop:
PROFILE_FRAME();
```

`profile::ProfilerLifetime profiler(shouldStart);` starts Tracy; declare it before the job system so worker threads are named.
Run the editor with `--profile` and connect Tracy, or with `--zone-summary FILE` for a table without Tracy (see [RUNNING.md](RUNNING.md)).
Read: [Profile module page](Modules/Profile.md).

### jobs (layer 2)

A work-stealing job system: per-thread deques, counters owned by the caller, a `Wait` that runs other jobs while it waits, a lane for blocking work (shader compiles), and an inline mode with zero workers for debugging.

```cpp
#include <Jobs/JobSystem.h>

jobs::JobSystem system(8);                         // 8 workers + the calling thread; 0 = inline mode
jobs::Counter done;                                // yours; it must outlive the jobs
jobs::Submit(system, "Load", &done, [&]() { LoadMesh(); });
jobs::Wait(system, done);                                 // helps with other jobs meanwhile

jobs::ParallelFor(system, "Integrate", count, 512, [&](u32 begin, u32 end, u32 chunk) { /* rows begin..end */ });
```

One job system per application, created in `main` and passed down; every parallel loop in the code goes through it, and `Tools/CheckIntegration.py` fails the check run when other code starts a thread of its own.
Each job is a profiler zone named after the job.
Read: [Jobs module page](Modules/Jobs.md); the measurements behind every default: [Docs/Benchmarks/Jobs.md](Benchmarks/Jobs.md).

### reflect and metagen (layer 3a)

A type is described once, in its header; the build generates its runtime tables.
They drive the inspector, JSON and binary documents, undo of single fields, command-line flags and MaterialX mappings.

```cpp
// Transform.h: tags that metagen reads
META_STRUCT()
struct Transform
{
    META_PROPERTY(min = 0.0f, tooltip = "Uniform scale")
    f32 m_Scale = 1.0f;
};
```

```cmake
metagen_target(my_target HEADERS Transform.h)    # runs metagen at build time
```

```cpp
#include <Reflect/Registry.h>
#include <Reflect/JSON.h>

REFLECT_DECLARE_MODULE(my_target);              // declares MetaRegister_my_target

reflect::Registry registry = reflect::MakeRegistry();   // the application owns one and passes it down
MetaRegister_my_target(registry);
std::string errors;
if (!reflect::FinalizeRegistry(registry, &errors)) { /* one line per problem */ }

std::string text;
reflect::WriteJSON(text, &transform, *reflect::TypeOf<Transform>(registry));
```

The example uses the macro tags; the comment tags of [Tags](#tags) work too, and both forms can sit in one file ([Metagen README](Metagen/README.md)).
Cross builds run a `metagen` built for the build machine (see the Android section of [BUILDING.md](BUILDING.md)).
Read: [Reflect module page](Modules/Reflect.md) (every usage, how the tables are made and looked up, JSON and binary formats, the cache-line report), [Docs/Metagen/README.md](Metagen/README.md) (tags, command line), [Docs/Metagen/HOW_IT_WORKS.md](Metagen/HOW_IT_WORKS.md).

### undo (layer 3b)

Undo and redo for any data, as plain tables of steps, changes and bytes.
Undoing and then editing keeps the old branch, so every state ever reached can be visited again (an undo tree).

```cpp
undo::BeginStep(history, "Move", coalesceKey);   // nests: the outermost Begin / End pair is one step
undo::RecordChange(history, desc, oldBytes, newBytes);
undo::EndStep(history);                          // an empty step is dropped
```

`undo::RecordReflectedDiff` compares two reflected values and records one change per changed field, so a new field in a reflected struct is undoable with no new code.
The editor's History panel draws the tree.
Read: [Undo module page](Modules/Undo.md) (how the tree is stored and walked, domains, limits).

### compress (layer 3c)

Block-parallel zstd: the blocks run on the job system and the zstd contexts use the caller's allocator.

```cpp
std::vector<u8> packed;
compress::Compress(blob.data(), blob.size(), { .m_Level = 3, .m_Jobs = &jobSystem }, packed);
```

Read: [Compress module page](Modules/Compress.md).

### graph (layer 4)

A generic typed node graph: sockets with types and conversion rules, links, topological order, validation, and edits recorded in the undo tree.
The material editor is built on it.

```cpp
#include <Graph/Graph.h>

constexpr graph::SocketTypeID FLOAT = 0;
constexpr graph::SocketTypeID VEC3 = 1;
constexpr graph::SocketTypeID COLOR = 2;

graph::TypeRules rules = graph::MakeTypeRules(3);           // 3 socket types, each accepts only itself
graph::AllowTypeConversion(rules, FLOAT, VEC3);             // a float output may feed a vec3 input
graph::Graph g = graph::CreateGraph({ .m_NodeCapacity = 256, .m_TypeRules = rules });
// add nodes, sockets and links ...
graph::DestroyGraph(g);
```

Read: [Graph module page](Modules/Graph.md).

### ui (layer 4)

Theme, semantic colours, fonts, the zoomable node canvas on Dear ImGui, the reflected inspector, and MSDF text that stays sharp at every zoom.
Read: [UI module page](Modules/UI.md).

### render: device, Vulkan and frame graph (layers 5 and 6)

`Source/Render` has a core library that needs no GPU (scene tables, culling, sort keys, draw streams, frame graph planning, glTF, lights) and a GPU half.
The GPU half is one device API over two backends: native Vulkan 1.3 and SDL GPU (Direct3D 12 or Vulkan).

```cpp
render::Device device;
render::CreateDevice(device, {});                        // native Vulkan when its probe passes, else SDL GPU
render::ShaderBlobs blobs;
render::LoadShaderBlobs("<program folder>/shaders", render::UsesSPIRVShaders(device), blobs);
render::MaterialPreview preview;
render::RenderContext renderContext{ .m_Jobs = &jobSystem };   // the application's job system
render::CreateMaterialPreview(preview, device, blobs, 256, renderContext);
render::SetMaterial(preview.m_Materials, preview.m_Material, { .m_BaseColor = { 0.8f, 0.3f, 0.2f }, .m_Metallic = 0.0f, .m_Roughness = 0.4f });
std::vector<u8> rgba;
render::RenderPreview(preview, rgba);                    // 256 x 256 x 4
```

**Vulkan.** The native backend is in `Source/Render/Vulkan`.
Optional features are tiers (`bindless`, `indirect-count`, transient aliasing and others), each with a fallback; `prismlab_render --caps` prints them and `--disable-tier` forces a fallback.
`PRISMLAB_VULKAN_VALIDATION=1` loads the validation layer.

**Frame graph.** Passes declare what they read and write; `CompileFrameGraph` culls unused passes, checks read-before-write, derives barriers and load/store ops, merges passes that share attachments (the tile-GPU rule) and assigns transient textures to pool slots by lifetime.

```cpp
#include <Render/FrameGraph/FrameGraph.h>
using namespace render;

FrameGraph graph;
FrameGraphPool pool;
ResetFrameGraph(graph);
const FrameGraphTexture target = ImportTexture(graph, targetDesc, false, 0);
MarkOutput(graph, target);
AddPass
(
    graph,
    "Main",
    [&](FrameGraphPassBuilder& builder) { WriteColorAttachment(builder, target, { .m_HasClear = true }); },
    [](const FrameGraphPassContext& context) { /* record draws */ }
);
CompileFrameGraph(graph, pool);
std::string plan = DescribeFrameGraph(graph);           // prismlab_render --frame-graph prints the same
```

A pass may add a CPU prepare callback; the executor runs every surviving pass's prepare as a job, then records in plan order.
The editor's Frame Graph panel (`--open framegraph`) shows the plan.
Read: [Render module page](Modules/Render.md) (frame graph, GPU culling, Hi-Z occlusion, glTF, IBL, tiers), [Docs/Benchmarks/Render.md](Benchmarks/Render.md).

### material (layer 5)

The node graph becomes an IR, an optimiser folds constants and removes common subexpressions and dead code, and a backend writes HLSL; a CPU interpreter runs the same IR to check the GPU result.
A shader service compiles in the background on the job system's blocking lane and keeps the last good shader while you edit.
MaterialX 1.39 import and export is here too.
Read: [Material module page](Modules/Material.md).

### scene (layer 6)

The editor scene as data-oriented tables: nodes in rows, a hierarchy kept sorted by depth so transforms update level by level on the job system, and edits recorded in the undo tree.
Read: [Scene module page](Modules/Scene.md), [Docs/Benchmarks/Scene.md](Benchmarks/Scene.md).

### The applications (layer 7)

`Source/Editor` creates the services (one job system and one reflection registry), passes them down in an `app::EngineContext` (`Source/App`, layer 0), and owns the main loop; `Source/CLI` is a one-shot tool that builds only a reflection registry.
Nothing below them knows about them.
[Adding a system](#adding-a-system) explains how to add a system that fits this structure, and its [map of the main systems](#map-of-the-main-systems) says in a paragraph each how jobs, reflection, undo, the frame graph, barriers, culling, bindless, material compile, the canvas, MSDF text and texture compression work.

## Map of the main systems

One short paragraph per system: what it does, how, and the page that has the detail.
Numbers come from [Benchmarks/README.md](Benchmarks/README.md) unless a page is named; they were measured at the commit that page names and are not repeated per commit.
Source: `jobs_bench` (`Source/Jobs/Bench/JobsBench.cpp`), `prismlab_material_bench`, `prismlab_material_dxc_bench` and `prismlab_material_allocator_bench` (`Source/Material/Bench`), measured at commit `dbf49e77` as that page records; the numbers entered this page with commit `b9b7c1b0`.

- **Jobs** ([page](Modules/Jobs.md)).
  One work-stealing job system for all CPU parallelism.
  A job is a fixed 64-byte record with a 40-byte payload, so a submit allocates nothing while the thread's queue (4096 jobs) has room.
  A caller owns a `Counter`, and `Wait` runs other jobs meanwhile, so nested `ParallelFor` cannot starve the pool.
  Blocking work (a compiler child process) goes to a separate lane of two threads by default.
  With 7 workers a tiny job cost 162.6 ns and one `ParallelFor` chunk 17.3 ns (measured at an earlier commit; not re-run at this release; [Job System](Benchmarks/README.md#job-system)).
  Details: [Jobs](#jobs) below.
- **Reflection and metagen** ([page](Modules/Reflect.md#how-it-works-from-a-tagged-header-to-a-lookup), [metagen](Metagen/HOW_IT_WORKS.md)).
  A type is described once, in its header.
  At build time metagen scans the tagged headers and `.meta` tables and writes plain C++ tables (field name hash, offset, size, element type, flags, attributes).
  At start-up each module adds them to one `reflect::Registry`, and `FinalizeRegistry` resolves the field types.
  The inspector, JSON, binary files, undo, command-line flags, profile plots and the cache-line report are all loops over these tables.
  Details: [Reflection](#reflection) below.
- **Undo** ([page](Modules/Undo.md#how-the-tree-is-stored-and-walked)).
  One history for every kind of editor data, stored as three tables: step rows linked by row number into a tree, change rows, and a byte arena of old and new values.
  Undoing and then editing keeps the old branch (Vim's model).
  A change is applied by its domain, a static table of function pointers that the caller binds to its data for each call, so the history stores no pointer to the data.
  An edit costs the bytes of the changed field, not of the document.
- **Frame graph** ([page](Modules/Render.md#frame-graph)).
  Passes declare what they read and write; `CompileFrameGraph` culls unused passes, validates the order, merges passes that share attachments, derives load and store operations, shares pool slots (on native Vulkan also memory) between textures that are not alive together, and plans the barriers.
  The compiled plan is plain data, planning needs no GPU and is tested on every compiler.
  Details: [Frame graph](#frame-graph) below.
- **Barriers** ([page](Modules/Render.md#planned-transitions)).
  Every use of a resource maps to a stage, an access and a texture layout.
  The compile step walks the passes in order and records a transition only where a pass writes, changes the layout or reads at a stage no earlier transition covered.
  Native Vulkan batches each pass's rows into `vkCmdPipelineBarrier2` calls (none when the pass needs no barrier, and a separate earlier call for aliasing barriers); this is the default ([Device.h](../Source/Render/Device.h#L524), `PRISMLAB_PLANNED_BARRIERS=0` turns it off).
  SDL GPU places its own barriers.
- **Culling** ([CPU](Modules/Render.md#cpu-frustum-culling), [GPU](Modules/Render.md#gpu-driven-culling-compute-and-indirect-draws), [Hi-Z occlusion](Modules/Render.md#hi-z-occlusion-culling-off-by-default)).
  The default path tests each instance's bounding sphere against six frustum planes in a `ParallelFor`, then builds sorted draw streams.
  The GPU path does the same test in four compute kernels that count the visible instances per mesh, prefix-sum the counts into one indirect draw per mesh slot and scatter the visible rows into that layout; one indirect call then draws everything, so the CPU never sees the visible set.
  `CullMode::AUTO` takes the GPU path from `GPU_CULL_MIN_INSTANCES` (30,000) instances ([GPUCuller.h](../Source/Render/GPUCuller.h#L82)); the editor and `prismlab_render` choose their path with `ChooseCullMode` (`--cull auto` by default).
  Occlusion culling is off by default: phase 1 draws what was visible last frame, a depth pyramid is built from that depth, and phase 2 tests the rest against it.
- **Bindless** ([page](Modules/Render.md#capability-tiers-of-the-native-backend)).
  With the `bindless` tier on native Vulkan every sampled texture and storage buffer gets an index (while free slots remain) into one global descriptor heap when it is created (4096 of each, [Device.h](../Source/Render/Device.h#L61)), and a draw names its tables in push constants instead of binding descriptor sets.
  Without the tier (and on SDL GPU, which has none) the renderer binds cached per-stage descriptor sets, and the model showcase, whose textures need the heap, is not drawn.
- **Material compile** ([page](Modules/Material.md)).
  A node graph is lowered to an SSA intermediate representation stored as tables, optimised (constant folding, common-subexpression elimination, dead-code removal) and written out as HLSL; a CPU interpreter evaluates the same IR as the reference.
  In editor mode every unlinked input is a slot in one constant buffer, so editing a number needs no recompile.
  `ShaderService` compiles with DXC on the blocking lane and keeps the last good shader while you edit.
  A 200-node graph lowers, optimises and emits in 0.135 ms in total (measured at an earlier commit); a batch of 16 DXC compiles on 4 workers took 94.1 ms in process (5.88 ms per compile on average) against 298.4 ms with child processes (18.65 ms per compile), DXIL ([Material Compiler](Benchmarks/README.md#material-compiler--shader-service)).
- **UI canvas** ([page](Modules/UI.md)).
  The node canvas on Dear ImGui draws titles, sockets, values and previews at every zoom down to 10 percent and skips off-screen nodes and links.
  The inspector is generated from the reflection tables.
- **MSDF text** ([page](Modules/UI.md#crisp-text-at-any-zoom-msdf)).
  Each glyph is converted once, at 32 pixels per em, into a three-channel signed distance field.
  The fragment shader takes the median of the channels and turns the distance into coverage with a ramp one screen pixel wide, so edges stay sharp from 0.25x to 8x without baking a size.
  The atlas is generated with `ParallelFor` and cached on disk.
- **Texture compression** ([page](Modules/Render.md#texture-compression)).
  glTF images are compressed when they are uploaded: BC7, BC5 and BC4 on desktop, ASTC 4x4 on Android and HarmonyOS, RGBA8 where the device reports no compressed format or the size is not a multiple of 4.
  Mip chains are built on the CPU, each level is compressed on its own with the blocks in parallel, and the result is cached as a `.ktx2` file named by a 64-bit hash of the pixels and settings.

## Ownership and context structs

The application owns one instance of each shared service and destroys them in reverse order of creation.
Each line names the service, who creates it and how long it lives:

- `jobs::JobSystem`: created by the application, from a `JobSystemDesc` (worker count from settings or the command line). It lives for the whole process.
- `reflect::Registry`: created by the application; each module's generated `MetaRegister_<target>` adds its types, then `FinalizeRegistry` resolves them. It lives for the whole process and is read-only after start-up.
- `platform::PlatformContext`: created by the application, after SDL init (asset root). It lives for the whole process.
- Tracy client: created by the application (`--profile`), before the job system. It lives from start-up to exit and outlives the job system.
- zone statistics: created by the application (`--zone-summary <file>`). It lives from start-up to exit.
- `render::Device`: created by the application, after the window. It lives until shutdown.
- `material::ShaderService`: created by the application. It lives until shutdown.
- documents: created by the editor, one per open file. It lives while the file is open.

Services reach systems through context structs that name exactly what a system may use:

```cpp
// Built once by the application; never stored in a global.
struct EngineContext
{
    jobs::JobSystem* m_Jobs = nullptr;
    const reflect::Registry* m_Registry = nullptr;  // null when the caller has no registry (some tests)
    const core::MemoryContext* m_Memory = nullptr;  // persistent heap and scratch arenas; null = heap only
};

// What the renderer's CPU systems need, and nothing else.
struct RenderContext
{
    jobs::JobSystem* m_Jobs = nullptr;
    core::Allocator m_Allocator = core::HeapAllocator();  // for the scene tables
};

void SortSystem(const RenderContext& context, std::vector<DrawItem>& items, FrameScratch& scratch);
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
  They are named after what they update (`CullSystem`, `SortSystem`).
  They take a context struct plus the tables they read and write.
- **Dirty rows.** Tables track changed rows (`DirtyRows`, version counters), and systems process only dirty ranges.
  The same ranges drive GPU uploads.
- **Derived data is a cache.** Topological order, compiled IR, shaders, packed GPU rows and frame graph plans are rebuilt from their inputs.
  The rebuild happens when a version counter changes.
  They are never edited in place.

## Jobs

All CPU parallelism goes through the one `jobs::JobSystem`.
No module creates its own threads, and a test checks that `std::thread`, `std::async` and `std::jthread` appear only inside `Source/Jobs`, apart from the exceptions in `Tools/integration_allowlist.toml` (such as the crash handler and tests).
The build-time tools (`metagen`, `codeformat`) are the exception.
They are standalone programs with no engine dependency and keep their own worker threads.

### What runs as jobs

Each item names the work, the layer it lives in, how it is split into jobs, and its state.

- **Frustum culling of instance rows, for the camera view** (render core layer): `ParallelFor` over rows; each chunk writes its own slice of visible rows, merged in chunk order. State: implemented: `CullSystem` ("render.cull") in [RenderSystems.cpp](../Source/Render/RenderSystems.cpp).
- **Packing dirty instance, material and cull rows into upload buffers** (render core layer): `ParallelFor` over dirty ranges; every range writes a disjoint part of the upload buffer. State: planned.
- **Draw-item build, sort and draw-stream build** (render core layer): per-chunk work plus merge; one draw stream per pass, built in parallel. State: implemented for items and the radix sort (`DrawItemSystem`, `SortSystem`); one stream per pass in parallel is planned.
- **glTF import: per-primitive processing, tangents, mesh optimisation** (render core layer): one job range per primitive or mesh after the serial parse. State: implemented: [GLTFImport.cpp](../Source/Render/GLTFImport.cpp), [Tangents.cpp](../Source/Render/Tangents.cpp), [MeshOptimize.cpp](../Source/Render/MeshOptimize.cpp).
- **Image decode, CPU mip generation, texture compression** (render core layer): one job per image; `ParallelFor` over rows or block rows within a large mip. State: implemented: image decode in `GLTFImport.cpp`, mip chains in [ModelAsset.cpp](../Source/Render/ModelAsset.cpp), block rows in [TextureCompression.cpp](../Source/Render/TextureCompression.cpp).
- **Hi-Z reduction for occlusion culling** (render core layer): `ParallelFor` over the rows of each level. State: implemented: [Occlusion.cpp](../Source/Render/Occlusion.cpp).
- **IBL bake steps that run on the CPU** (render layer): `ParallelFor` over faces or rows. State: implemented for source mips, prefiltering, SH projection and the BRDF table in [IBL.cpp](../Source/Render/IBL.cpp).
- **Graph evaluation and topological work in large graphs** (graph layer): level-by-level: nodes of one level run in parallel, levels in order. State: implemented as a library (`Source/Graph/GraphJobs.h`, tested in `LevelTests.cpp`); no application calls it yet.
- **Material lowering and optimisation of several materials** (material layer): one job per material. State: implemented as a library (`CompileMaterials` in [CompileSystem.h](../Source/Material/CompileSystem.h), covered by tests); no application calls it yet, and the editor lowers its one material on the calling thread.
- **CPU interpreter reference images** (material layer): `ParallelFor` over pixel rows. State: implemented: "material.interpret" in [CompileSystem.cpp](../Source/Material/CompileSystem.cpp).
- **MaterialX import and export of several documents** (material layer): `ParallelFor` over documents. State: implemented as a library (`ImportMaterialXBatch` and `ExportMaterialXBatch` in [MaterialXBatch.cpp](../Source/Material/MaterialXBatch.cpp), covered by tests); no application calls it yet.
- **MSDF glyph atlas generation** (ui layer): `ParallelFor` over glyph cells. State: implemented: [MSDFAtlas.cpp](../Source/UI/MSDFAtlas.cpp).
- **Scene world transforms** (scene layer): the hierarchy is kept sorted by depth; `ParallelFor` runs inside each level that has enough rows, and levels run in order. State: implemented: `UpdateTransforms` in [Scene.cpp](../Source/Scene/Scene.cpp#L906); the measurements are in [Benchmarks/Scene.md](Benchmarks/Scene.md).
- **Shader compilation (DXC, in process; dxc child process as the fallback)** (material layer): blocking lane, see below. State: implemented: `ShaderService` submits with `SubmitBlocking`.
- **File reads and writes, GPU readback waits** (any layer): blocking lane. State: planned: file reads do not use the lane yet.

### Rules for jobs

- **Disjoint writes.** A chunk writes only its own output slice.
  Reductions use one partial result per chunk, combined in chunk order afterwards, so the result never depends on the worker count or the steal order.
- **No allocation per job.** A job is a 64-byte record with a 40-byte payload.
  Larger state lives in a struct the submitter keeps alive, and the job captures a pointer to it.
- **Counters are owned by the caller** and must outlive their jobs.
  `Wait` runs other jobs while it waits, so nested `ParallelFor` cannot starve the pool.
- **Deterministic results.** The render systems have tests that run them with zero, one and several workers and several steal seeds and compare the outputs byte for byte; the other parallel systems are tested with at least one worker count.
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
  In that plan each stage is submitted as a job with a counter.
  A stage waits only on the counters of the stages whose tables it reads.
  Independent stages, such as culling the camera view and each shadow view, or packing instances while the material system compiles, would run at the same time.

A typical editor frame:

1. Input and tools produce commands.
   Commands apply to the documents on the main thread.
2. Dirty caches rebuild: graph topology, material IR and shader requests.
   The editor lowers its material on the calling thread; node thumbnails run as jobs, and shader compiles go to the blocking lane.
3. The scene updates world transforms (jobs for large hierarchy levels); the instance matrices and the panel's lights then go to the renderer.
4. The frame graph is declared and compiled.
   A pass that has a CPU preparation callback and survives culling runs it as a job, such as the renderer's culling and draw streams (the model viewer has no prepare step yet).
5. GPU passes are recorded in plan order on the thread that owns the render device, from the data step 4 produced, and submitted.
6. Panels draw.
   The frame mark closes the profile frame.

### Profile zones per job

Every job carries a name (`Job::m_Name`, a string literal).
The job system opens a profile zone with that name around each job it runs, on the thread that runs it.
A captured trace therefore shows, per worker, which system's chunks ran where, and idle time between jobs.
`JobStats` (executed, stolen, steal misses, overflow-queued jobs, `ParallelFor` calls and items) is a plain struct, read with `jobs::GetJobStats`.

## Reflection

`Tools/Metagen` reads tagged headers and `.meta` table files at build time and generates type tables.
`Source/Reflect` holds them at run time.
What metagen writes, what start-up does with it, what a lookup costs and why the tables are generated rather than queried at run time: [Reflect module page](Modules/Reflect.md#how-it-works-from-a-tagged-header-to-a-lookup).
Every type a user can see, edit, save, pass on the command line, exchange with another tool or upload to the GPU is reflected.

### Tags

Types are tagged with comment tags, one designator list per line.
The struct below is an illustration, not a type in the repository:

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

The designators are fields of plain structs in `Reflect/MetaTags.h`, and the generated code compiles each tag against them.
A misspelt designator or a value of the wrong type is therefore a compile error.
Types of the layers below reflection (`core`, `profile`, `jobs`) are not tagged yet.
Tagging a lower type is planned to put its generated table in a separate library so that the lower module never links `Source/Reflect`; no such `<module>_reflect` target exists yet (`Tools/reflected_types_allow.toml` lists the types that are deliberately not reflected, among them `JobSystemDesc` and `JobStats`).

### What is reflected

- **Settings** (for example light, shadow and occlusion settings, IBL and sky descriptions, particle and stress-scene descriptions, shader service description, editor settings and options): used by inspector, JSON settings file (editor settings), command-line flags (editor and CLI options).
- **Scene rows** (for example light records, scene nodes, material parameters): used by inspector, undo, JSON documents.
- **Statistics** (for example frame statistics, frame graph statistics, shader service and canvas statistics): used by read-only inspector panels, profile plots.
- **Debug views** (for example frame graph statistics): used by the frame graph panel.
- **Documents** (for example document nodes, links, input values, node settings): used by save and load, undo, MaterialX mapping.
- **Catalogues** (for example material node kinds (`.meta` records)): used by node library, compiler, MaterialX mapping.
- **GPU structs** (for example instance, material, cull and mesh rows, indirect draw arguments): used by generated HLSL, layout checks.

### Uses

- **Inspector.** One generic inspector walks a `TypeInfo` and draws a widget per field.
  It chooses the widget from the field type and the `Min`, `Max`, `Step` and `Tooltip` attributes.
  The stats, model viewer and frame graph panels still draw their own widgets (see the status table).
- **JSON documents and settings.** Documents, user settings and scene descriptions are written and read by `reflect::WriteJSON` and `ReadJSON`.
  Fields are matched by name, unknown fields are skipped and missing fields keep their default, so files survive added and removed fields.
  `Transient` fields are never written.
- **Binary files.** `reflect::WriteBinary` and `ReadBinary` store a reflected value for large scenes and caches: a schema (field name hashes, kinds, enum value names) comes first, then the values with no tags.
  Added, removed and reordered fields still read ([Reflect module page](Modules/Reflect.md#binary-format)).
  No application file uses it yet; the tests and the benchmark do.
- **Cache-line report.** `prismlab_cli --cache-lines` computes from the type tables how the rows of a struct fall on cache lines ([Reflect module page](Modules/Reflect.md#cache-line-report)).
- **Undo diffs.** `undo::RecordReflectedDiff` and `undo::RecordFieldChange` record an edit to a reflected field as one change in the undo tree ([Source/Undo](Modules/Undo.md)).
  The change points at the field's type and field info, holds the field path, and the old and new bytes of that field.
  Applying or reverting it is a generic function over the type table, so a reflected struct is undoable without per-type command code, and an edit takes the memory of the field, not of the document.
  The editor's node settings do not call these helpers yet: they record the same kind of byte patch at the field's offset through the document's own domain ([DocumentTables.cpp](../Source/Editor/DocumentTables.cpp#L1268)).
- **Command-line flags.** The editor and the CLI derive their flags from reflected option structs: `--app.worker-thread-count=4`, `--app.screenshot-path=out.png` (the editor's group is `app`, `Source/Editor/AppOptions.h`).
  The help text comes from the `Tooltip` attributes, and the parser checks types and ranges from the same table.
- **MaterialX mapping.** Each node record in the catalogue carries the MaterialX node name and the mapping of its inputs and outputs.
  Import and export read one table that cannot drift from the node definitions.
- **HLSL structs for GPU data.** A struct tagged `.Hlsl = true` gets a generated HLSL declaration in `GpuStructs.generated.hlsli`, which shaders include instead of a hand-copied struct.
  The generator maps `f32` to `float`, `core::Vec4` to `float4` and `Mat4` to `float4x4`.
  It lays members out in constant-buffer rows, or tightly with `.HlslStructured = true`.
  The same pass emits `static_assert` lines for size and offsets, so a reordered or resized member fails the build.
  A host test (`GPULayoutTests.cpp`) checks that the shaders include the file.

## Profiling

- The system functions open a `PROFILE_ZONE` named after the system (the model viewer's two draw-list builders are timed only as part of `render::ViewerRender`).
  Every job is a zone (see above).
  The main loop calls `PROFILE_FRAME`.
- Statistics structs are reflected.
  One generic function sends the fields tagged for plotting as `PROFILE_PLOT` values each frame.
  A new tagged counter in `FrameStats` therefore appears in the trace without extra code.
- Tracy is the profiler, compiled in by default (CMake `ENGINE_PROFILER=tracy`).
  `--profile` starts it; connect the Tracy viewer to 127.0.0.1 ([Profile module page](Modules/Profile.md)).
  `--zone-summary <file>` writes a per-zone timing table at exit, with no viewer needed.
- GPU timestamps exist only on the native Vulkan backend (the `DEVICE_TIER_TIMESTAMPS` tier in `Device.h`); SDL GPU has no timestamp queries.
  The frame graph reports the CPU time to record each pass, and on SDL GPU whole-frame GPU time is the time between submissions under a fixed workload.
- Benchmarks (`*_bench` targets) measure the parallel systems at several worker counts; the results are in [Benchmarks](Benchmarks/README.md).

## Frame graph

The scene renderer and the model viewer schedule their passes through the frame graph.
Each frame, the renderer declares passes and the resources they read and write.
Compiling the graph does the following, in this order ([FrameGraph.cpp](../Source/Render/FrameGraph/FrameGraph.cpp#L3669)):

- It culls passes that contribute to no output or side effect.
- It validates read-before-write and feedback loops; a graph with errors is not executed.
- It merges adjacent render passes that share attachments when the later one loads what the earlier drew (the tile-GPU rule).
- It derives load and store operations; a store happens only when the result is read later or leaves the graph.
- It assigns transient textures to pool slots by lifetime: equal format and size with disjoint lifetimes share a slot.
  On native Vulkan with the `aliasing` tier, slots that are not alive together also share memory.
- It plans the barriers between compiled passes and the texture transitions each pass needs ([Planned transitions](Modules/Render.md#planned-transitions)).

```mermaid
flowchart LR
    D["declare passes: attachments, reads, writes, callbacks"] --> C["CompileFrameGraph: cull, validate, merge, ops, slots, barriers, transitions"]
    C --> P["RunFrameGraphPrepares: one job per surviving pass"]
    P --> R["record passes in plan order on the device thread"]
    R --> S["EndFrame: submit and wait"]
```

The compile cost grows with the declarations: a test builds 500 passes over 1,000 resources and holds the operation count under a ceiling ([Render module page](Modules/Render.md#frame-graph)), and compiling 64 passes took 0.008 ms with a frame arena ([Allocators and Frame Graph](Benchmarks/README.md#allocators--frame-graph); Unverified: [Core.md](Benchmarks/Core.md) records 0.031 ms for the same compile).
Declaring everything first and recording afterwards is what lets culling, memory sharing and barriers see every use of every resource before the first command is recorded.

The graph has these parts:

- **Pass kinds.** There are four.
  Render passes have colour and depth attachments.
  Compute passes are dispatches that read and write storage buffers and textures, such as GPU culling and the Hi-Z depth pyramid.
  Transfer passes are uploads; copy passes read a texture back to the CPU.
  Buffers are graph resources with a size.
  A compute pass writes the visible-instance buffer, and a render pass draws from it.
  Their declared reads and writes order them, not call order alone.
- **CPU preparation.** A pass may declare a CPU preparation callback next to its GPU recording callback.
  After compilation, `RunFrameGraphPrepares` submits the preparation of every surviving pass as a job and waits on their counters before recording.
  A culled pass costs no CPU time at all.
  Preparation writes only the pass's own outputs (a draw stream, an upload slice), so the jobs stay independent.
- **Recording.** GPU recording runs in plan order on the thread that owns the device, reading only data that preparation produced.
- **Debug data.** The compiled plan and the debug view are plain data; `FrameGraphStats` is reflected.
  The frame graph panel draws them with its own views.
- **Testing.** Planning has no GPU dependency and is tested on every compiler.
  Offscreen golden-image tests cover the executor.

## Rendering tiers, frame pacing and viewport display

### Two-tier capability design

The two scene paths ask different things of the device.

- **`Renderer`** ([Renderer.cpp](../Source/Render/Renderer.cpp), the stress and showcase scenes) has the GPU-driven path.
  Its full form needs the native Vulkan 1.3 backend.
  - Bindless forward pipeline: used when the device has `DEVICE_TIER_BINDLESS` and the bindless shaders are present; otherwise the slot-bound pipeline draws.
  - GPU frustum culling and two-phase Hi-Z occlusion culling: opt-in (`EnableGPUCulling`, then `CullMode::GPU` or `AUTO`).
    The default is `CullMode::CPU`, and `AUTO` stays on the CPU below `GPU_CULL_MIN_INSTANCES` (30,000 rows; once on the GPU path it stays there down to 24,000).
    `prismlab_render` picks with `ChooseCullMode` from the probe: `--cull auto` (its default) takes `GPU` on mobile, `AUTO` on desktop, `CPU` where the probe does not recommend the GPU path.
    The tests, `prismlab_render` and the editor (`--cull`, `auto` by default) enable it.
  - Indirect draws: `vkCmdDrawIndexedIndirectCount` with `DEVICE_TIER_INDIRECT_COUNT`, otherwise `vkCmdDrawIndexedIndirect`.
    On SDL GPU, which has no count buffer, the maximum draw count is issued and unused commands carry zero instances.
  - CPU path: `CullSystem` and `RunDrawList`, used when GPU culling is not enabled or not available, or when the instance rows exceed one dispatch.
- **`ModelViewer`** ([ModelViewer.cpp](../Source/Render/ModelViewer.cpp), the glTF and material viewport) stays on the portable feature set, the same on native Vulkan and SDL GPU.
  It draws instanced batches (`BuildViewerDrawBatchesSystem` in [ViewerDrawLists.cpp](../Source/Render/ViewerDrawLists.cpp)).
  [PBR.hlsl](../Source/Render/Shaders/PBR.hlsl) reads a `StructuredBuffer<DrawConstantsVertex>`, indexed by a per-instance `UINT1` vertex stream.
  For 100 spheres in 25 materials with shadows this takes 27 draw calls instead of 201 (7.44x fewer; measured, see [Docs/Benchmarks/README.md](Benchmarks/README.md)).
  A GPU test checks the 27 calls and that no pixel differs from the unbatched picture by more than 2 channel levels.

Planned, not implemented: a Vulkan 1.3 bindless and multi-draw-indirect path for `ModelViewer`, with the same capability tiers as `Renderer`.
The instanced path would remain for SDL GPU and mobile.

### Synchronous `EndFrame`

`EndFrame` ([Device.cpp](../Source/Render/Device.cpp)) submits and then waits for the GPU before it returns, so at most one frame is in flight.
SDL GPU waits on the frame's fence (`SDL_WaitForGPUFences`); native Vulkan waits on its graphics queue's timeline semaphore (`vkWaitSemaphores`).

- Gained: no queued frames adding latency to interactive editing, readback data ready on return (the golden tests rely on it), and no overlap between frames to synchronise.
- Given up: CPU and GPU do not overlap across frames, which costs throughput.

A device can keep one or two frame slots (`DeviceDesc::m_FrameSlotCount`; `prismlab_render --frame-slots`; the environment variable `PRISMLAB_FRAME_SLOTS` overrides both; default one) so that per-frame rings and pools do not overlap, but `EndFrame` waits with any slot count ([FrameSlots.h](../Source/Render/FrameSlots.h), [Render module page](Modules/Render.md#frames)).
Letting the CPU start the next frame before the GPU finishes the last one is deferred until profiling shows that this serialisation limits the interactive frame budget.

### Viewport display without readback

With `--renderer gpu`, `EditorGPU` ([EditorGPU.cpp](../Source/Editor/EditorGPU.cpp)) adopts the SDL renderer's `SDL_GPUDevice` when a panel first needs a device (`DeviceDesc::m_ExternalSDLGPUDevice`, not owned).
The model viewer and the material preview then wrap their colour target in an `SDL_Texture` (`WrapSDLGPUTexture` in [SDLTextureUpload.cpp](../Source/Render/UI/SDLTextureUpload.cpp), using `SDL_PROP_TEXTURE_CREATE_GPU_TEXTURE_POINTER`).
No pixels travel to the CPU and back.

| Target size | Readback and upload | Zero readback | Speed-up |
|---|---|---|---|
| 512x512 | 1.883 ms/frame | 0.660 ms/frame | 2.85x |
| 1024x1024 | 2.725 ms/frame | 0.673 ms/frame | 4.05x |

Measured on an RTX 4070 at an earlier commit (20 frames per size, `--renderer gpu`); the numbers come from [Docs/Benchmarks/README.md](Benchmarks/README.md), and entered this page with commit `65ede3d6e`.
That page does not name the executable that measured them, so the method is Unverified.

Other SDL renderers (such as `software` for headless screenshots and the self-test), or a renderer on a different device, use readback and `UploadRGBAToSDLTexture`.
If the SDL device cannot be adopted, the editor creates its own.
The stress panel takes the same path: it wraps its colour target and reads back only when the devices differ or the wrap fails.

The model viewer and material preview render at the panel's size ([PanelRenderSize.h](../Source/Render/PanelRenderSize.h)).
Each side is clamped to 64-3840 px and aligned to 8 px.
A resize needs a change of at least 32 px on one side that holds for 4 frames.

### Editor renderer selection

A window draws with native Vulkan by default (`--renderer auto`): the native Vulkan UI host uses a Vulkan 1.3 device and swapchain for the editor UI.
When native Vulkan cannot start (no Vulkan 1.3, or no usable driver) the window is made again without Vulkan and draws through an SDL renderer: `gpu` on Android (SDL's default if `gpu` cannot be created), SDL's own default on desktop.
`--renderer vulkan-native` never falls back, and `--renderer gpu` or `software` selects an SDL renderer directly.
Headless runs default to SDL's software renderer.
`Docs/RUNNING.md` lists the flag.

## Adding a system

A new system fits the layers when it does the following:

1. Lives in the lowest layer that has everything it needs, and passes the dependency check.
2. Keeps its data in tables with handles or stable rows, and exposes free functions that take a context struct.
3. Runs its loops through `ParallelFor` (or the frame task graph), with a test at zero, one and several workers.
4. Tags its settings, statistics and any GPU struct for reflection, so its inspector, settings file entries, flags, plots and HLSL declarations are generated.
5. Opens a profile zone per function and names its jobs.
6. Declares its GPU work as frame graph passes, with CPU preparation where it has any.

## Porting

The renderer talks to the GPU only through `render::Device` (`Source/Render/Device.h`), a thin layer over two backends: native Vulkan 1.3 and SDL GPU (`DeviceDesc::m_Backend` picks one at run time; the default probes native Vulkan and falls back to SDL GPU).
SDL GPU maps to these drivers:

- Direct3D 12 on Windows
- Vulkan on Linux and Android
- Vulkan on OpenHarmony (built for arm64, run only offscreen in an x86_64 emulator; never run on a device)

Shaders are written once in HLSL and compiled by DXC to DXIL and SPIR-V.
The device takes the format its backend needs.
A new target that has Vulkan and an SDL port needs no platform code outside SDL.
The window, input and file access come from SDL; the GPU device is SDL GPU's or the native Vulkan backend's.

The state per platform:


- **Windows**: Direct3D 12 (Vulkan also tested); status: the golden-image tests passed on both at earlier commits; they have not been re-run at this release.
- **Linux**: Vulkan; status: unit tests and headless scene screenshots passed under WSL (GCC and clang) at an earlier commit; no GPU window run.
- **Android**: Vulkan (minSdk 29); status: the editor drew with native Vulkan on a Pixel 6 Pro (Vulkan 1.3) at an earlier commit and through an SDL renderer in an emulator; this release has not run on the phone yet; the GPU renderer tool is run by `Tools/Android.py render`.
- **OpenHarmony**: Vulkan; status: build step in `Tools/Check.py --compilers ohos`; see `Docs/PLATFORM_STATUS.md`.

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

- **Layers 0 to 6 as libraries with tests, plus `Source/Compression` and `Source/Scene`**: implemented.
- **Dependency check**: `Tools/CheckLayers.py` (table in `Tools/layers.toml`) runs in `Tools/Check.py` and CTest; fails on a link to a higher layer.
- **Context structs instead of the global registry**: in place: the editor creates one `JobSystem` and one `Registry` and passes `app::EngineContext`; `GlobalRegistry` is gone and a lint keeps it out. The material node library of the editor still builds its own registry.
- **Job system with work stealing, `ParallelFor`, counters, inline mode**: implemented; `JobStats` counts `ParallelFor` calls and items; used by the render systems, the scene, glTF import, the node thumbnails and, on the blocking lane, the shader service.
- **Platform layer (`Source/Platform`): thread roles, trace markers, thermal state, bundled assets, atomic file writes**: written for Windows, Linux, Android and HarmonyOS (virtual memory and file watching are written but only tests use them); desktop paths covered by tests; Android paths ran on a Pixel 6 Pro at an earlier commit (2026-12-19) and have not been re-run at this release; HarmonyOS paths are only compiled and have never run on a device.
- **Fork-join tuning, fiber-based waits**: implemented: three `ParallelForType` strategies and `JobWaitType::SUSPEND_FIBER` (benchmark set only, `ENGINE_JOBS_ENABLE_VARIANTS`); costs in `Docs/Benchmarks/Jobs.md`.
- **Blocking-work lane; shader service on it**: implemented: `SubmitBlocking` (two threads by default); the shader service submits its compiles to it. File reads do not use it yet.
- **Culling, packing, draw streams, decoding and baking as jobs**: partial: see the State notes in [What runs as jobs](#what-runs-as-jobs); packing, per-pass draw streams and file reads are planned.
- **Frame task graph**: not implemented.
- **Profile zone per job**: implemented: each job records a zone named after `Job::m_Name` while a capture runs (`m_ShouldRecordJobZones`, on by default).
- **Reflection of the material node catalogue and node settings**: implemented.
- **Comment-tag syntax with compile-time checked designators**: partial.
- **Generic inspector for all reflected types**: partial: `ui::BuildInspectorRows` / `ui::DrawInspector` in `Source/UI` drive the node settings panel; the stats, model viewer and frame graph panels still draw their own widgets.
- **Binary files and the cache-line report through reflection**: implemented ([Source/Reflect](Modules/Reflect.md)); no application file uses the binary format yet.
- **JSON documents and settings through reflection**: partial: user settings (`editor::UserSettings`) load and save as versioned JSON; documents and the scene go through `reflect::WriteJSON` / `ReadJSON` (`DocumentFile.cpp`, `SceneJSON.cpp`).
- **Field-level undo through reflection**: implemented in `Source/Undo`, not called by the editor yet (node settings use `NodeFieldEdit.cpp`, scene edits `SceneHistory.cpp`): `undo::RecordReflectedDiff` and `undo::RecordFieldChange` record any reflected field into the undo tree ([Source/Undo](Modules/Undo.md)).
- **Command-line flags from reflected options**: in place for the editor (`reflect::ParseCommandLine`, `editor::AppOptions`, old flags as aliases); `prismlab_cli` uses `reflect::ParseCommandLine` too (`--cli.import-mtlx` has a CTest).
- **MaterialX import and export**: partial: node attributes live in the catalogue (`mtlx*` keys in `material_nodes.meta`); some helper nodes of the exported surface network are still written in code.
- **HLSL struct generation with layout checks**: implemented: `GpuStructs.generated.hlsli` with `static_assert` layout checks.
- **Frame graph render passes, transient pool, pass merging**: implemented, with planned barriers on native Vulkan (on by default) and memory aliasing under the `aliasing` tier.
- **Instanced material batches in the model viewer**: implemented ([Rendering tiers](#rendering-tiers-frame-pacing-and-viewport-display)).
- **Panel-sized render targets for the model viewer and material preview**: implemented.
- **Zero-readback viewport display**: implemented for the model viewer, the material preview and the stress panel on `--renderer gpu`; they read back only when the devices differ or the wrap fails.
- **Bindless / multi-draw-indirect path for the model viewer**: planned.
- **Two or more frames in flight**: deferred: `EndFrame` waits for the GPU.
- **Compute and transfer passes, buffer resources**: partial.
- **CPU preparation callbacks in the frame graph**: implemented (the renderer's CPU path; the model viewer has no prepare step and no job system yet).
