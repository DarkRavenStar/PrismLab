# Engine layers

Each layer in a few lines: what it is for, the smallest useful example, and where its full documentation is.
Lower layers come first; a module may use only modules in its own or a lower layer ([ARCHITECTURE.md](ARCHITECTURE.md#layers)).
Every engine module is a CMake target `engine::<module>`, a folder `Engine/<Module>`, a namespace `<module>::`, and headers included as `#include <Module/File.h>`.

## Contents

| Layer | Module | Page |
|---|---|---|
| 0 | [core](#core), [platform](#platform) | [Engine/Core](../Engine/Core/README.md), [Engine/Platform](../Engine/Platform/README.md) |
| 1 | [profile](#profile) | [Engine/Profile](../Engine/Profile/README.md) |
| 2 | [jobs](#jobs) | [Engine/Jobs](../Engine/Jobs/README.md) |
| 3 | [reflect and metagen](#reflect-and-metagen), [undo](#undo), [entities](#entities), [compress](#compress) | [Engine/Reflect](../Engine/Reflect/README.md), [tools/metagen](../tools/metagen/README.md), [Engine/Undo](../Engine/Undo/README.md), [Engine/Entities](../Engine/Entities/README.md), [Engine/Compress](../Engine/Compress/README.md) |
| 4 | [graph](#graph), [ui](#ui) | [Engine/Graph](../Engine/Graph/README.md), [Engine/Ui](../Engine/Ui/README.md) |
| 5 and 6 | [render: device, Vulkan, frame graph](#render-device-vulkan-and-frame-graph), [material](#material), [scene](#scene) | [Source/Render](../Source/Render/README.md), [Source/Material](../Source/Material/README.md), [Source/Scene](../Source/Scene/README.md) |
| 7 | [the applications](#the-applications) | [Source/Editor](../Source/Editor), [Source/Cli](../Source/Cli) |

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
Read: [Engine/Core/README.md](../Engine/Core/README.md) (every container and allocator with an example), [Engine/Core/BENCHMARKS.md](../Engine/Core/BENCHMARKS.md).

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

Crash files from Linux, Android and HarmonyOS are turned into function names by `python -I tools/symbolize_crash.py`.
Read: [Engine/Platform/README.md](../Engine/Platform/README.md).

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
Run the editor with `--profile` and connect Tracy, or with `--zone-summary FILE` for a table without Tracy ([RUNNING.md](RUNNING.md#profiling)).
Read: [Engine/Profile/README.md](../Engine/Profile/README.md).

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

One job system per application, created in `main` and passed down; every parallel loop in the code goes through it, and `tools/check_integration.py` fails the check run when other code starts a thread of its own.
Each job is a profiler zone named after the job.
Read: [Engine/Jobs/README.md](../Engine/Jobs/README.md); the measurements behind every default: [Engine/Jobs/BENCHMARKS.md](../Engine/Jobs/BENCHMARKS.md).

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
#include <Reflect/Json.h>

REFLECT_DECLARE_MODULE(my_target);              // declares MetaRegister_my_target

reflect::Registry registry = reflect::MakeRegistry();   // the application owns one and passes it down
MetaRegister_my_target(registry);
std::string errors;
if (!reflect::FinalizeRegistry(registry, &errors)) { /* one line per problem */ }

std::string text;
reflect::WriteJson(text, &transform, *reflect::TypeOf<Transform>(registry));
```

Cross builds run a `metagen` built for the build machine ([BUILDING.md](BUILDING.md#android)).
Read: [Engine/Reflect/README.md](../Engine/Reflect/README.md) (every usage, JSON and binary formats), [tools/metagen/README.md](../tools/metagen/README.md) (tags, command line), [tools/metagen/HOW_IT_WORKS.md](../tools/metagen/HOW_IT_WORKS.md).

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
Read: [Engine/Undo/README.md](../Engine/Undo/README.md).

## entities

An archetype entity store.
Systems declare their access in their parameter types; the schedule, its parallelism and its conflict checks are derived from those declarations, and the result does not depend on the thread count.

```cpp
void Integrate(entities::Entity<entities::Access<entities::Write<PositionComponent>, entities::Read<VelocityComponent>, entities::Without<FrozenTag>>> e,
               const FixedTimeSingleton& time)
{
    e.Get<PositionComponent>().x += e.Get<VelocityComponent>().x * time.m_Delta;
}

jobs::JobSystem jobs(8);
entities::World world(jobs);
entities::PutSingleton(world, FixedTimeSingleton{ .m_Delta = 1.0f / 60.0f });
entities::Schedule& schedule = entities::GetSchedule(world);
schedule.SetStages({ { "Simulate", true } });   // a stage that ends in a sync point
entities::AddSystem<&Integrate>(schedule, { .m_Stage = "Simulate" });   // the template path, as in the tests
entities::RunFrame(world);
```

Application systems are usually tagged instead (`//[[meta::system[.Stage = "Simulate"]]]` above `Integrate`): metagen generates the registration, which compiles in about 1.6 ms per system against about 45 ms for `AddSystem<&fn>` ([Engine/Entities/README.md](../Engine/Entities/README.md), "Registering and scheduling").
`RunFrame` returns false and runs nothing while the schedule has build errors (a missing resource, an unknown stage, a cycle).

`schedule.DescribeSchedule()` prints which systems may overlap and why each edge exists.
PrismLab keeps both a DOD-table and an entity store version of the editor scene ([Source/Scene](../Source/Scene/README.md)) to compare the two.
Read: [Engine/Entities/README.md](../Engine/Entities/README.md), [Engine/Entities/BENCHMARKS.md](../Engine/Entities/BENCHMARKS.md).

## compress

Block-parallel zstd: the blocks run on the job system and the zstd contexts use the caller's allocator.

```cpp
std::vector<u8> packed;
compress::Compress(blob.data(), blob.size(), { .m_Level = 3, .m_Jobs = &jobSystem }, packed);
```

Read: [Engine/Compress/README.md](../Engine/Compress/README.md).

## graph

A generic typed node graph: sockets with types and conversion rules, links, topological order, validation, and edits recorded in the undo tree.
The material editor is built on it.

```cpp
#include <Graph/Graph.h>

constexpr graph::SocketTypeId FLOAT = 0;
constexpr graph::SocketTypeId VEC3 = 1;
constexpr graph::SocketTypeId COLOR = 2;

graph::TypeRules rules = graph::MakeTypeRules(3);           // 3 socket types, each accepts only itself
graph::AllowTypeConversion(rules, FLOAT, VEC3);             // a float output may feed a vec3 input
graph::Graph g = graph::CreateGraph({ .m_NodeCapacity = 256, .m_TypeRules = rules });
// add nodes, sockets and links ...
graph::DestroyGraph(g);
```

Read: [Engine/Graph/README.md](../Engine/Graph/README.md).

## ui

Theme, semantic colours, fonts, the zoomable node canvas on Dear ImGui, the reflected inspector, and MSDF text that stays sharp at every zoom.
Read: [Engine/Ui/README.md](../Engine/Ui/README.md).

## render: device, Vulkan and frame graph

`Source/Render` has a core library that needs no GPU (scene tables, culling, sort keys, draw streams, frame graph planning, glTF, lights) and a GPU half.
The GPU half is one device API over two backends: native Vulkan 1.3 and SDL GPU (Direct3D 12 or Vulkan).

```cpp
render::Device device;
render::CreateDevice(device, {});                        // native Vulkan when its probe passes, else SDL GPU
render::ShaderBlobs blobs;
render::LoadShaderBlobs("<program folder>/shaders", render::UsesSpirvShaders(device), blobs);
render::MaterialPreview preview;
render::RenderContext renderContext{ .m_Jobs = &jobSystem };   // the application's job system
render::CreateMaterialPreview(preview, device, blobs, 256, renderContext);
render::SetPreviewMaterial(preview, { .m_BaseColor = { 0.8f, 0.3f, 0.2f }, .m_Metallic = 0.0f, .m_Roughness = 0.4f });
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
Read: [Source/Render/README.md](../Source/Render/README.md) (frame graph, GPU culling, Hi-Z occlusion, glTF, IBL, tiers), [Source/Render/BENCHMARKS.md](../Source/Render/BENCHMARKS.md).

## material

The node graph becomes an IR, an optimiser folds constants and removes common subexpressions and dead code, and a backend writes HLSL; a CPU interpreter runs the same IR to check the GPU result.
A shader service compiles in the background on the job system's blocking lane and keeps the last good shader while you edit.
MaterialX 1.39 import and export is here too.
Read: [Source/Material/README.md](../Source/Material/README.md).

## scene

The editor scene (a node hierarchy with local and world transforms, visibility, selection, links to glTF nodes and to the renderer's instances) as DOD tables or as an entity store world behind one API; `--scene-backend dod|entities` switches at start.
Read: [Source/Scene/README.md](../Source/Scene/README.md), [Source/Scene/BENCHMARKS.md](../Source/Scene/BENCHMARKS.md).

## The applications

`Source/Editor` creates the services (one job system and one reflection registry), passes them down in an `app::EngineContext`, and owns the main loop; `Source/Cli` is a one-shot tool that builds only a reflection registry.
Nothing below them knows about them.
[ARCHITECTURE.md](ARCHITECTURE.md#adding-a-system) explains how to add a system that fits this structure.
