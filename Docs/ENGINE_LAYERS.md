# Engine layers

This page gives a tour of the engine layers for someone new to the code.
Each layer gets a few lines: what it is for, the smallest useful example, and where its full documentation is.
Lower layers come first; a module may use only modules in its own or a lower layer ([ARCHITECTURE.md](ARCHITECTURE.md#layers)).
Engine modules generally live under `Source/<Module>` and expose headers as `#include <Module/File.h>`; target names and namespaces vary by module.

## Contents

The layers, lowest first, with the page of each:

- Layer 0: [core](#core), [platform](#platform), [profile](#profile). Pages: [Core](Modules/Core.md), [Platform](Modules/Platform.md), [Profile](Modules/Profile.md).
- Layer 2: [jobs](#jobs). Pages: [Source/Jobs](Modules/Jobs.md).
- Layer 3: [reflect and metagen](#reflect-and-metagen), [undo](#undo), [compress](#compress). Pages: [Source/Reflect](Modules/Reflect.md), [Tools/Metagen](Metagen/README.md), [Source/Undo](Modules/Undo.md), [Source/Compression](Modules/Compress.md).
- Layer 4: [graph](#graph), [ui](#ui). Pages: [Source/Graph](Modules/Graph.md), [Source/UI](Modules/UI.md).
- Layer 5 and 6: [render: device, Vulkan, frame graph](#render-device-vulkan-and-frame-graph), [material](#material), [scene](#scene). Pages: [Source/Render](Modules/Render.md), [Source/Material](Modules/Material.md), [Source/Scene](Modules/Scene.md).
- Layer 7: [the applications](#the-applications). Pages: [Source/Editor](../Source/Editor), [Source/CLI](../Source/CLI).

The rules every layer follows: data in public structs, behaviour in free functions, generational handles instead of pointers between systems, no exceptions in core code, explicit error values, and no globals: the application creates each service once and passes it down.

## core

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

## platform

What SDL does not cover on Windows, Linux, Android and HarmonyOS: thread roles and core placement, system trace markers, thermal state, bundled assets, virtual memory, atomic file writes, file-change notification for hot reload, and crash files.

```cpp
#include <Platform/PlatformContext.h>

platform::PlatformContext platformContext;      // not copyable; keep it at one address
platform::PlatformDesc desc;
desc.m_AssetRootDirectory = SDL_GetBasePath();  // desktop: folder with the bundled data
platform::CreatePlatformContext(desc, platformContext);
// ... run ...
platform::DestroyPlatformContext(platformContext);
```

Crash files from Linux, Android and HarmonyOS are turned into function names by `python -I Tools/symbolize_crash.py`.
Read: [Platform module page](Modules/Platform.md).

## profile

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

## jobs

A work-stealing job system: per-thread deques, counters owned by the caller, a `Wait` that runs other jobs while it waits, a lane for blocking work (shader compiles), and an inline mode with zero workers for debugging.

```cpp
#include <Jobs/JobSystem.h>

jobs::JobSystem system(8);                         // 8 workers + the calling thread; 0 = inline mode
jobs::Counter done;                                // yours; it must outlive the jobs
jobs::Submit(system, "Load", &done, [&]() { LoadMesh(); });
jobs::Wait(system, done);                                 // helps with other jobs meanwhile

jobs::ParallelFor(system, "Integrate", count, 512, [&](u32 begin, u32 end, u32 chunk) { /* rows begin..end */ });
```

One job system per application, created in `main` and passed down; every parallel loop in the code goes through it, and `Tools/check_integration.py` fails the check run when other code starts a thread of its own.
Each job is a profiler zone named after the job.
Read: [Jobs module page](Modules/Jobs.md); the measurements behind every default: [Docs/Benchmarks/Jobs.md](Benchmarks/Jobs.md).

## reflect and metagen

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

Cross builds run a `metagen` built for the build machine (see the Android section of [BUILDING.md](BUILDING.md)).
Read: [Reflect module page](Modules/Reflect.md) (every usage, how the tables are made and looked up, JSON and binary formats, the cache-line report), [Docs/Metagen/README.md](Metagen/README.md) (tags, command line), [Docs/Metagen/HOW_IT_WORKS.md](Metagen/HOW_IT_WORKS.md).

## undo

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

## compress

Block-parallel zstd: the blocks run on the job system and the zstd contexts use the caller's allocator.

```cpp
std::vector<u8> packed;
compress::Compress(blob.data(), blob.size(), { .m_Level = 3, .m_Jobs = &jobSystem }, packed);
```

Read: [Compress module page](Modules/Compress.md).

## graph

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

## ui

Theme, semantic colours, fonts, the zoomable node canvas on Dear ImGui, the reflected inspector, and MSDF text that stays sharp at every zoom.
Read: [UI module page](Modules/UI.md).

## render: device, Vulkan and frame graph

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

## material

The node graph becomes an IR, an optimiser folds constants and removes common subexpressions and dead code, and a backend writes HLSL; a CPU interpreter runs the same IR to check the GPU result.
A shader service compiles in the background on the job system's blocking lane and keeps the last good shader while you edit.
MaterialX 1.39 import and export is here too.
Read: [Material module page](Modules/Material.md).

## scene

The editor scene as data-oriented tables: nodes in rows, a hierarchy kept sorted by depth so transforms update level by level on the job system, and edits recorded in the undo tree.
Read: [Scene module page](Modules/Scene.md), [Docs/Benchmarks/Scene.md](Benchmarks/Scene.md).

## The applications

`Source/Editor` creates the services (one job system and one reflection registry), passes them down in an `app::EngineContext` (`Source/App`, layer 0), and owns the main loop; `Source/CLI` is a one-shot tool that builds only a reflection registry.
Nothing below them knows about them.
[ARCHITECTURE.md](ARCHITECTURE.md#adding-a-system) explains how to add a system that fits this structure, and its [map of the main systems](ARCHITECTURE.md#map-of-the-main-systems) says in a paragraph each how jobs, reflection, undo, the frame graph, barriers, culling, bindless, material compile, the canvas, MSDF text and texture compression work.
