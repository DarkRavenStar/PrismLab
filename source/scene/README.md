# source/scene (`scene::`)

The editor scene as data tables: nodes in a hierarchy with local and world transforms, visibility, selection, an undo history, links to glTF nodes and to the renderer's instance table, and a JSON file written and read through `engine/reflect`.
Target `prismlab::scene` (links `prismlab::render_core`, `engine::jobs`, `engine::reflect`); host-free, so it builds and tests with every preset.
The editor's Outliner panel ([source/editor/OutlinerPanel.h](../editor/OutlinerPanel.h)) is the user interface on top of it.

| File | What |
|---|---|
| [Transform.h](Transform.h) | `LocalTransform` (translation, rotation quaternion, scale; reflected), `LocalMatrix`, `MultiplyAffine` on `core::Affine` |
| [Scene.h](Scene.h) / [Scene.cpp](Scene.cpp) | `SceneTables` (struct of arrays), handles, structure flush, edits, selection, `UpdateTransforms`, invariant checks |
| [SceneHistory.h](SceneHistory.h) / [SceneHistory.cpp](SceneHistory.cpp) | undo / redo of rename, reparent, local transform, visibility; groups |
| [ModelScene.h](ModelScene.h) / [ModelScene.cpp](ModelScene.cpp) | fill the scene from a `render::ModelAsset`, push world matrices into the renderer's `InstanceTable`, export them for the model viewer |
| [SceneJson.h](SceneJson.h) / [SceneJson.cpp](SceneJson.cpp) | save and load through reflection |
| [tests/SceneTests.cpp](tests/SceneTests.cpp) | `prismlab_scene_tests` (CTest) |
| [bench/SceneBench.cpp](bench/SceneBench.cpp) | `scene_bench` (not a CTest entry); numbers in [BENCHMARKS.md](BENCHMARKS.md) |

## How the data is laid out

One row per node, columns in separate arrays (`SceneTables`).
Rows are kept in level order: every parent row is before its children, and the rows of one depth are contiguous (`m_Runtime.m_LevelStarts` gives each level's range).
Because of that the parent of a row is a plain row number in a `u32` column, and propagation needs no lookup structure.
Handles (`NodeHandle`, a `core::Handle` with slot and generation) are what the editor keeps; they stay valid when rows move and go stale when the node is destroyed.

Rows move only in `FlushStructure`, which every row reader calls first.
`CreateNode` appends, `SetParent` edits the parent column, `DestroyNode` marks the subtree; the flush then removes dead rows and counting-sorts by depth in O(rows).
A flush with nothing to do costs one flag test.

The saved columns (`m_Names`, `m_Parents`, `m_Locals`, `m_IsVisible`, `m_ModelInstances`, `m_SourceNodes`) are the reflected part of `SceneTables`; everything in `SceneRuntime` is recomputed (world matrices, depths, handle map, dirty flags, selection, render rows).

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

## Make your own

- A new saved column: add a `std::vector<T>` to `SceneTables` (the type must be reflected or a builtin), append it in `CreateNode`, permute it in `FlushStructure` (`PermuteColumn`), clear it in `ClearScene`, size-check it in `CheckSavedColumns`.
- A new per-row value the propagation job should compute: add it to `SceneRuntime` and to `PropagateColumns`/`PropagateRows` in [Scene.cpp](Scene.cpp); rows of one level are independent, so a row may read its parent's row and write only its own.
- A new undoable edit: a `EditKind` value, its fields in `SceneEdit`, a case in `Apply` and an `Edit...` function in [SceneHistory.cpp](SceneHistory.cpp).

## Run it by hand

```powershell
python -I tools\check.py --compilers msvc          # builds and runs prismlab_scene_tests among the rest
python -I tools\toolchains.py run msvc -- build\msvc\bin\Release\scene_bench.exe --repeat 7
```

The editor side is in [docs/MANUAL_TESTING.md](../../docs/MANUAL_TESTING.md) ("Outliner").
