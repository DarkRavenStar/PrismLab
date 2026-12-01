# Source/Scene (`scene::`)

The editor scene as data tables.
It holds:

- Nodes in a hierarchy with local and world transforms.
- Visibility and selection.
- An undo history.
- Links to glTF nodes and to the renderer's instance table.
- A JSON file, written and read through `Engine/Reflect`.

Target `prismlab::scene` links `prismlab::render_core`, `engine::undo`, `engine::core`, `engine::jobs`, `engine::reflect` and `engine::platform`.
It also links `engine::entities` when `PRISMLAB_WITH_ENTITIES` is on.
It is host-free, so it builds with every preset.
The Android and OpenHarmony presets set `PRISMLAB_BUILD_TESTS=OFF`, so they build no tests.
The editor's Outliner panel ([Source/Editor/OutlinerPanel.h](../Editor/OutlinerPanel.h)) is the user interface on top of it.

| File | What |
|---|---|
| [Transform.h](Transform.h) | `LocalTransformComponent` (translation, rotation quaternion, scale; reflected), `LocalMatrix`, `MultiplyAffine` on `core::Affine` |
| [Scene.h](Scene.h) / [Scene.cpp](Scene.cpp) | `SceneTables` (struct of arrays), handles, structure flush, edits, selection, `UpdateTransforms`, invariant checks |
| [SceneHistory.h](SceneHistory.h) / [SceneHistory.cpp](SceneHistory.cpp) | undo / redo of rename, reparent, local transform, visibility on the undo tree (`SCENE_CHANGES`); groups |
| [ModelScene.h](ModelScene.h) / [ModelScene.cpp](ModelScene.cpp) | fill the scene from a `render::ModelAsset`, push world matrices into the renderer's `InstanceTable`, export them for the model viewer |
| [Entity/EntityScene.h](Entity/EntityScene.h) / [Entity/EntityScene.cpp](Entity/EntityScene.cpp) | `EntityScene`: the same scene on `Engine/Entities` (objects as entities; lights, cameras, probes and meshes as optional components; `SelectedTag` / `HoveredTag` tags; destroy cascade; extraction into the renderer's `InstanceTable`) |
| [Entity/EntityComponents.h](Entity/EntityComponents.h), [Entity/EntitySystems.h](Entity/EntitySystems.h) / [Entity/EntitySystems.cpp](Entity/EntitySystems.cpp) | its components, stages and systems (destroy cascade, hierarchy pass, extraction) |
| [Entity/EntityMirror.h](Entity/EntityMirror.h) / [Entity/EntityMirror.cpp](Entity/EntityMirror.cpp) | `SceneBackend::ENTITIES`: `SceneTables` rows mirrored into an `EntityScene`, propagated by its schedule, written back |
| [SceneJson.h](SceneJson.h) / [SceneJson.cpp](SceneJson.cpp) | save and load through reflection |
| [Tests/SceneTests.cpp](Tests/SceneTests.cpp) | `prismlab_scene_tests` (CTest) |
| [Bench/SceneBench.cpp](Bench/SceneBench.cpp) | `prismlab_scene_propagation_bench` (not a CTest entry); numbers in [BENCHMARKS.md](BENCHMARKS.md) |

## Two backends: DOD tables and entity store

In both cases the tables are the document (file, undo, outliner rows, renderer links). The backend decides how the per-frame work runs.

| | `SceneBackend::DOD` | `SceneBackend::ENTITIES` |
|---|---|---|
| Storage of the frame data | runtime columns of `SceneTables`, rows sorted by depth | one entity per row in an `entities::World` (archetype columns), plus `SourceRowComponent` |
| Propagation | one `ParallelFor` per hierarchy level | one system, the hierarchy pass: a depth-ordered index of the entities, walked band by band, each band serial or split across the same `jobs::JobSystem` |
| Structural edit | counting sort of the rows at the next flush | the same flush, then the mirror is rebuilt |
| Depth limit | `MAX_HIERARCHY_DEPTH` (4096) | the same for `SceneTables` edits; none in a standalone `EntityScene` |

Use the DOD tables when every row has the same shape and the work is one pass per level.
The editor scene is like that today. See [BENCHMARKS.md](BENCHMARKS.md).
Use the entity store form when objects carry optional data and systems select by it.
`EntityScene` keeps lights, cameras, probes and renderable meshes as components and selection and hover as tags. The destroy cascade, the propagation and the extraction are systems, one per schedule stage (`Structure`, `Propagate`, `Extract`).

Choosing:

- CMake:
  - `-DPRISMLAB_SCENE_BACKEND=dod` (the default) or `entities` sets `DEFAULT_SCENE_BACKEND` for every new scene.
  - `-DPRISMLAB_WITH_ENTITIES=OFF` builds without `engine::entities`. Every scene then runs DOD.
- Run time: call `scene::SetSceneBackend(scene, SceneBackend::ENTITIES)`.
  The editor takes `--scene-backend=dod|entities` and logs the backend in use.
- Tests: `prismlab_scene_tests` runs every scene test on DOD, `prismlab_scene_on_entities_tests` the same file with every scene on entity store, `prismlab_scene_entities_tests` the entity store scene on its own, `prismlab_scene_entities_allocation_tests` that a repeated extraction frame takes nothing from the global heap.

```cpp
#include <Scene/Scene.h>
#include <Scene/Entity/EntityScene.h>

scene::SceneTables tables;
scene::SetSceneBackend(tables, scene::SceneBackend::ENTITIES);  // same API, propagation through Engine/Entities
scene::UpdateTransforms(tables, jobs);

scene::EntityScene world(jobs);                               // the entity store scene on its own
const entities::EntityHandle lamp = scene::CreateLight(world, { .m_Local = local }, { .m_Type = scene::LightType::SPOT });
scene::SetSelected(world, lamp, true);                      // a tag: the next flush moves the entity to another archetype
scene::Update(world, deltaSeconds);                         // cascade, propagation, extraction
```

## Hierarchy pass (entity store backend)

The entity store backend propagates transforms with one system, `scene::PropagateHierarchySystem` ([Entity/EntitySystems.cpp](Entity/EntitySystems.cpp)).
It reads one data-oriented index, the `HierarchyOrderSingleton` singleton ([Entity/EntitySystems.h](Entity/EntitySystems.h)):

- `m_Entities` lists every scene object once, sorted by depth, so every parent comes before its children.
- `m_ParentSlot` gives each slot its parent's slot.
- `m_BandStarts` splits the slots into depth bands.
- `m_World`, `m_Changed` and `m_IsShown` hold each slot's result, so a child reads its parent's matrix from a dense array instead of through a handle.
- `m_LocalDirty` holds each slot's dirty flag, so the pass finds a clean slot without reaching its entity.

The index is rebuilt only after a create, a reparent or a destroy: one counting pass over `ParentComponent` and one breadth-first walk from the roots.
A transform edit only marks its slot dirty and records the first band that has work.
The pass then walks the bands in order from that band.
A clean object whose parent did not move keeps its matrix, and its components are touched only to clear the changed flag of the last pass.
Every other object computes parent world times local and writes its `WorldTransformComponent` and `TransformStateComponent`.

Inside one band no slot reads another, so a band can be split across jobs.
`HierarchyPassMode` picks how: `AUTO` (the default) splits bands of `HIERARCHY_PARALLEL_MIN_ROWS` slots or more and runs smaller ones on the calling thread; `SERIAL` and `PARALLEL` force one way, for the benchmark.
The result is the same bit for bit in every mode and at every worker count.

This replaced one tag type and two systems per depth level (`DepthLevel<L>`, 62 function-template systems).
With it went the 32-level depth limit and the archetype move of every object in a reparented subtree.
A reparent now changes one `ParentComponent` value.

How other engines do the same job:

| Engine | How it orders parents before children | Source |
|---|---|---|
| Unity DOTS (Entities) | `ParentSystem` keeps a `Child` buffer on every parent; `LocalToWorldSystem` runs one job per root chunk and recurses down the `Child` buffers, skipping subtrees whose chunks did not change | [ParentSystem.cs](https://github.com/needle-mirror/com.unity.entities/blob/1ae23bf2e5b5388958f4410f4e8daa75a1cad620/Unity.Transforms/ParentSystem.cs), [LocalToWorldSystem.cs#L82-L141](https://github.com/needle-mirror/com.unity.entities/blob/1ae23bf2e5b5388958f4410f4e8daa75a1cad620/Unity.Transforms/LocalToWorldSystem.cs#L82-L141) |
| Bevy | `propagate_parent_transforms` walks from the roots in parallel and hands deep subtrees to a work queue; `mark_dirty_trees` limits it to changed trees | [systems.rs#L109-L120, #L352-L370](https://github.com/bevyengine/bevy/blob/c6ab064c4095c6ecfc563be60e3b98b25299765e/crates/bevy_transform/src/systems.rs#L352-L370) |
| Godot | no pass: `Node3D` marks its subtree dirty and computes the global transform on demand by walking up | [node_3d.cpp#L112-L139, #L640](https://github.com/godotengine/godot/blob/c8256a8ecec068340753869e423dd478c84ef167/scene/3d/node_3d.cpp#L112-L139) |
| Blender | the depsgraph gives every object an evaluation node that depends on its parent's node; a task pool runs nodes whose inputs are done | [object_update.cc#L63](https://github.com/blender/blender/blob/62bb346af911fa00a5e576d0830f6e115e36333c/source/blender/blenkernel/intern/object_update.cc#L63), [deg_eval.cc#L111-L122](https://github.com/blender/blender/blob/62bb346af911fa00a5e576d0830f6e115e36333c/source/blender/depsgraph/intern/eval/deg_eval.cc#L111-L122) |
| PrismLab DOD kernel | rows sorted by depth, one `ParallelFor` per level | [Scene.cpp](Scene.cpp) (`UpdateTransforms`) |

We keep the DOD kernel's layout and put it inside the entity store as one resource.
reference engine and Bevy need child lists on every parent and pointer-chasing recursion; the depth-sorted index needs neither, and a parent read is an array read.
reference engine's lazy walk-up costs a walk per read; Blender's per-object task graph costs a task per object.
Both suit a few hundred objects better than 100 000.

## How the data is laid out

One row per node, columns in separate arrays (`SceneTables`).
Rows are kept in level order.
Every parent row is before its children, and the rows of one depth are contiguous.
`m_Runtime.m_LevelStarts` gives each level's range.
Because of that the parent of a row is a plain row number in a `u32` column, and propagation needs no lookup structure.
The editor keeps handles, which are `NodeHandle` values.
A `NodeHandle` is a `core::Handle` with slot and generation.
It stays valid when rows move and goes stale when the node is destroyed.

Rows move only in `FlushStructure`, which every row reader calls first.
`CreateNode` appends, `SetParent` edits the parent column, and `DestroyNode` marks the subtree.
`DestroyNodes` destroys many nodes with one flush, in the order `DestroyNode` would take them one by one.
The flush then removes dead rows and counting-sorts by depth in O(rows).
A flush with nothing to do costs one flag test.

The saved columns are the reflected part of `SceneTables`.
They are `m_Names`, `m_Parents`, `m_Locals`, `m_IsVisible`, `m_ModelInstances` and `m_SourceNodes`.
Nothing in `SceneRuntime` is saved: world matrices, depths, handle map, dirty flags, selection and render rows.

## Usages

```cpp
#include <Scene/Scene.h>

scene::SceneTables scene;
scene::NodeHandle root = scene::CreateNode(scene, { .m_Name = "root" });
scene::NodeHandle child = scene::CreateNode(scene, { .m_Parent = root, .m_Name = "child", .m_Local = { .m_Position = { 1, 0, 0 } } });

scene::SceneResult r = scene::SetParent(scene, child, {});    // OK, STALE_HANDLE, SELF_PARENT, CYCLE, TOO_DEEP; {} = make a root
scene::DestroyNode(scene, root);                               // the subtree goes; handles are stale at once
scene::SetLocal(scene, child, local);  scene::SetVisible(scene, child, false);  scene::SetName(scene, child, "wheel");

jobs::JobSystem jobs({ .m_WorkerThreadCount = 8 });            // 0 = inline mode
scene::UpdateTransforms(scene, jobs);                          // one ParallelFor per hierarchy level
scene::UpdateTransformsSerial(scene);                          // the same kernel on the calling thread
const core::Affine& world = scene::WorldOf(scene, child);

scene::SetSelected(scene, child, true);  scene::CollectSelection(scene, handles);
scene::SceneCheck check = scene::CheckInvariants(scene);       // after a flush; used by the tests
```

Undo / redo on the undo tree of Engine/Undo (`history.m_Undo`; undoing and then editing keeps the old branch; after nodes are destroyed or loaded, call `scene::ClearHistory(scene, history)`, because older steps hold handles):

```cpp
#include <Scene/SceneHistory.h>
scene::SceneHistory history;
scene::BeginHistoryGroup(history);                             // optional: one undo step for several edits
scene::EditReparent(scene, history, child, newParent);
scene::EditRename(scene, history, child, "Wheel");
scene::EndHistoryGroup(scene, history);
scene::UndoEdit(scene, history);  scene::RedoEdit(scene, history);
scene::JumpToHistoryStep(scene, history, 3);                   // any step of the tree
```

glTF and the renderer.
There are two ways from the scene to the renderer, and the editor uses the second:

- `ExtractToInstances` adds, moves and removes rows of a `render::InstanceTable`.
  Only tests call it, and only tests and the entity store benchmark attach render tables to an `EntityScene` (`AttachRenderTables`), its own extraction.
- `ExportInstanceWorlds` writes one world matrix and one visibility flag per model instance, and `render::ViewerSetInstanceTransforms` hands them to the model viewer.
  The editor does this when the scene's transform version changes ([../Editor/ModelViewerGpu.cpp](../Editor/ModelViewerGpu.cpp)), with either backend.

```cpp
#include <Scene/ModelScene.h>
render::ModelAsset model;  render::ImportGltfFile(path, model, report);
scene::FillSceneFromModel(scene, model);                       // glTF nodes -> scene nodes; mesh instances -> links
scene::UpdateTransforms(scene, jobs);
// An application that owns an InstanceTable:
scene::ModelBinding binding = { .m_Model = &model, .m_PrimitiveMeshes = meshHandles, .m_Materials = materialHandles };
scene::ExtractStats stats = scene::ExtractToInstances(scene, binding, instanceTable, meshTable);   // add / move / remove rows

// The editor's model viewer:
scene::ExportInstanceWorlds(scene, model.m_Instances.size(), worlds, shown);
render::ViewerSetInstanceTransforms(viewer, worlds, shown);    // the model viewer draws from the scene
```

JSON through reflection:

```cpp
#include <Scene/SceneJson.h>
reflect::Registry registry = reflect::MakeRegistry();
scene::RegisterSceneReflection(registry);  /* other modules */  reflect::FinalizeRegistry(registry, &errors);
std::string text = scene::SceneToJson(scene, registry, /*isPretty*/ true);
scene::SceneCheck result = scene::SceneFromJson(scene, text, registry);      // validated aside; the scene is unchanged on failure
scene::SaveSceneFile(scene, registry, "scene.json", &error);  scene::LoadSceneFile(scene, registry, "scene.json", &error);
```

`SaveSceneFile` writes through `platform::WriteFileAtomically`, so a failed save leaves the old file.
`SceneFromJson` builds the incoming scene aside and checks it fully before it touches `scene`.
`error` may be null in both file functions.

## Make your own

- A new saved column:
  - Add a `std::vector<T>` to `SceneTables`. The type must be reflected or a builtin.
  - Append it in `CreateNode`.
  - Permute it in `FlushStructure` (`PermuteColumn`).
  - Clear it in `ClearScene`.
  - Size-check it in `CheckSavedColumns`.
  - Move it in `SceneFromJson` ([SceneJson.cpp](SceneJson.cpp)).
- A new per-row value the propagation job should compute: add it to `SceneRuntime` and to `PropagateColumns`/`PropagateRows` in [Scene.cpp](Scene.cpp).
  Rows of one level are independent, so a row may read its parent's row and write only its own.
- A new undoable edit: a `SceneChangeOp` value (and its name in `SCENE_OP_NAMES`), a case in `ApplySceneChange` and an `Edit...` function in [SceneHistory.cpp](SceneHistory.cpp).

## Run it by hand

```powershell
python -I tools\check.py --compilers msvc          # builds and runs prismlab_scene_tests among the rest
python -I tools\toolchains.py run msvc -- build\msvc\bin\Release\prismlab_scene_propagation_bench.exe --repeat 7
```

The editor side is in [docs/MANUAL_TESTING.md](../../docs/MANUAL_TESTING.md) ("Outliner").
