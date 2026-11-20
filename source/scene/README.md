# source/scene (`scene::`)

The editor scene as data tables.
It holds:

- Nodes in a hierarchy with local and world transforms.
- Visibility and selection.
- An undo history.
- Links to glTF nodes and to the renderer's instance table.
- A JSON file, written and read through `engine/reflect`.

Target `prismlab::scene` links `prismlab::render_core`, `engine::core`, `engine::jobs`, `engine::reflect` and `engine::platform`.
It also links `engine::entities` when `PRISMLAB_WITH_ENTITIES` is on.
It is host-free, so it builds and tests with every preset.
The editor's Outliner panel ([source/editor/OutlinerPanel.h](../editor/OutlinerPanel.h)) is the user interface on top of it.

| File | What |
|---|---|
| [Transform.h](Transform.h) | `LocalTransform` (translation, rotation quaternion, scale; reflected), `LocalMatrix`, `MultiplyAffine` on `core::Affine` |
| [Scene.h](Scene.h) / [Scene.cpp](Scene.cpp) | `SceneTables` (struct of arrays), handles, structure flush, edits, selection, `UpdateTransforms`, invariant checks |
| [SceneHistory.h](SceneHistory.h) / [SceneHistory.cpp](SceneHistory.cpp) | undo / redo of rename, reparent, local transform, visibility; groups |
| [ModelScene.h](ModelScene.h) / [ModelScene.cpp](ModelScene.cpp) | fill the scene from a `render::ModelAsset`, push world matrices into the renderer's `InstanceTable`, export them for the model viewer |
| [entities/EntityScene.h](entities/EntityScene.h) / [entities/EntityScene.cpp](entities/EntityScene.cpp) | `EntityScene`: the same scene on `engine/entities` (objects as entities; lights, cameras, probes and meshes as optional components; `Selected` / `Hovered` tags; destroy cascade; extraction into the renderer's `InstanceTable`) |
| [entities/EntityComponents.h](entities/EntityComponents.h), [entities/EntitySystems.h](entities/EntitySystems.h) / [entities/EntitySystems.cpp](entities/EntitySystems.cpp) | its components, stages and systems (Gather / Compose per depth level tag) |
| [entities/EntityMirror.h](entities/EntityMirror.h) / [entities/EntityMirror.cpp](entities/EntityMirror.cpp) | `SceneBackend::ENTITIES`: `SceneTables` rows mirrored into an `EntityScene`, propagated by its schedule, written back |
| [SceneJson.h](SceneJson.h) / [SceneJson.cpp](SceneJson.cpp) | save and load through reflection |
| [tests/SceneTests.cpp](tests/SceneTests.cpp) | `prismlab_scene_tests` (CTest) |
| [bench/SceneBench.cpp](bench/SceneBench.cpp) | `scene_bench` (not a CTest entry); numbers in [BENCHMARKS.md](BENCHMARKS.md) |

## Two backends: DOD tables and entity store

In both cases the tables are the document (file, undo, outliner rows, renderer links). The backend decides how the per-frame work runs.

| | `SceneBackend::DOD` | `SceneBackend::ENTITIES` |
|---|---|---|
| Storage of the frame data | runtime columns of `SceneTables`, rows sorted by depth | one entity per row in an `entities::World` (archetype columns), plus `SourceRow` |
| Propagation | one `ParallelFor` per hierarchy level | a Gather and a Compose system per depth tag, ordered by their declared access, run by the world's schedule on the same `jobs::JobSystem` |
| Structural edit | counting sort of the rows at the next flush | the same flush, then the mirror is rebuilt |
| Depth limit | `MAX_HIERARCHY_DEPTH` (4096) | `ENTITIES_MAX_HIERARCHY_DEPTH` (32); deeper scenes run the DOD kernel and count `m_EntityFallbackCount` |

Use the DOD tables when every row has the same shape and the work is one pass per level.
The editor scene is like that today. See [BENCHMARKS.md](BENCHMARKS.md).
Use the entity store form when objects carry optional data and systems select by it.
`EntityScene` keeps lights, cameras, probes and renderable meshes as components and selection and hover as tags. The destroy cascade, the propagation and the extraction are systems, and their order comes from their read / write sets.

Choosing:

- CMake:
  - `-DPRISMLAB_SCENE_BACKEND=dod` (the default) or `entities` sets `DEFAULT_SCENE_BACKEND` for every new scene.
  - `-DPRISMLAB_WITH_ENTITIES=OFF` builds without `engine::entities`. Every scene then runs DOD.
- Run time: call `scene::SetSceneBackend(scene, SceneBackend::ENTITIES)`.
  The editor takes `--scene-backend=dod|entities` and logs the backend in use.
- Tests: `prismlab_scene_tests` runs every scene test on DOD, `prismlab_scene_tests_entities` the same file with every scene on entity store, `prismlab_entities_scene_tests` the entity store scene on its own.

```cpp
#include <scene/Scene.h>
#include <scene/entities/EntityScene.h>

scene::SceneTables tables;
scene::SetSceneBackend(tables, scene::SceneBackend::ENTITIES);  // same API, propagation through engine/entities
scene::UpdateTransforms(tables, jobs);

scene::EntityScene world(jobs);                               // the entity store scene on its own
const entities::EntityHandle lamp = scene::CreateLight(world, { .m_Local = local }, { .m_Type = scene::LightType::SPOT });
scene::SetSelected(world, lamp, true);                      // a tag: the next flush moves the entity to another archetype
scene::Update(world, deltaSeconds);                         // cascade, propagation, extraction
```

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
The flush then removes dead rows and counting-sorts by depth in O(rows).
A flush with nothing to do costs one flag test.

The saved columns are the reflected part of `SceneTables`.
They are `m_Names`, `m_Parents`, `m_Locals`, `m_IsVisible`, `m_ModelInstances` and `m_SourceNodes`.
Everything in `SceneRuntime` is recomputed: world matrices, depths, handle map, dirty flags, selection and render rows.

## Usages

```cpp
#include <scene/Scene.h>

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

Undo / redo (structural changes that remove or create nodes clear the history, because older steps hold handles):

```cpp
#include <scene/SceneHistory.h>
scene::SceneHistory history;
scene::BeginHistoryGroup(history);                             // optional: one undo step for several edits
scene::EditReparent(scene, history, child, newParent);
scene::EditRename(scene, history, child, "Wheel");
scene::EndHistoryGroup(history);
scene::UndoEdit(scene, history);  scene::RedoEdit(scene, history);
```

glTF and the renderer:

```cpp
#include <scene/ModelScene.h>
render::ModelAsset model;  render::ImportGltfFile(path, model, report);
scene::FillSceneFromModel(scene, model);                       // glTF nodes -> scene nodes; mesh instances -> links
scene::UpdateTransforms(scene, jobs);
scene::ModelBinding binding = { .m_Model = &model, .m_PrimitiveMeshes = meshHandles, .m_Materials = materialHandles };
scene::ExtractStats stats = scene::ExtractToInstances(scene, binding, instanceTable, meshTable);   // add / move / remove rows
scene::ExportInstanceWorlds(scene, model.m_Instances.size(), worlds, shown);
render::ViewerSetInstanceTransforms(viewer, worlds, shown);    // the model viewer draws from the scene
```

JSON through reflection:

```cpp
#include <scene/SceneJson.h>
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
- A new per-row value the propagation job should compute: add it to `SceneRuntime` and to `PropagateColumns`/`PropagateRows` in [Scene.cpp](Scene.cpp).
  Rows of one level are independent, so a row may read its parent's row and write only its own.
- A new undoable edit: a `EditType` value, its fields in `SceneEdit`, a case in `Apply` and an `Edit...` function in [SceneHistory.cpp](SceneHistory.cpp).

## Run it by hand

```powershell
python -I tools\check.py --compilers msvc          # builds and runs prismlab_scene_tests among the rest
python -I tools\toolchains.py run msvc -- build\msvc\bin\Release\scene_bench.exe --repeat 7
```

The editor side is in [docs/MANUAL_TESTING.md](../../docs/MANUAL_TESTING.md) ("Outliner").
