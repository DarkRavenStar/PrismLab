# Source/Scene (`scene::`)

This page explains `Source/Scene`, the editor scene stored as data-oriented tables.
Read it to add scene data, change how transforms update, or save and load a scene.
The scene holds:

- Nodes in a hierarchy with local and world transforms.
- Visibility and selection.
- An undo history.
- Links to glTF nodes and to the renderer's instance table.
- A JSON file, written and read through `Source/Reflect`.

Target `prismlab::scene` links `prismlab::render_core`, `engine::undo`, `engine::core`, `engine::jobs` and `engine::reflect` publicly, and `engine::platform` privately.
It is host-free, so it builds with every preset.
The Android and OpenHarmony presets set `PRISMLAB_BUILD_TESTS=OFF`, so they build no tests.
The editor's Outliner panel ([Source/Editor/OutlinerPanel.h](../../Source/Editor/OutlinerPanel.h)) is the user interface on top of it.

- **[Transform.h](../../Source/Scene/Transform.h)**: `LocalTransformComponent` (translation, rotation quaternion, scale; reflected), `LocalMatrix`, `MultiplyAffine` on `core::Affine`.
- **[Scene.h](../../Source/Scene/Scene.h) / [Scene.cpp](../../Source/Scene/Scene.cpp)**: `SceneTables` (struct of arrays), handles, structure flush, edits, selection, `UpdateTransforms`, invariant checks.
- **[SceneHistory.h](../../Source/Scene/SceneHistory.h) / [SceneHistory.cpp](../../Source/Scene/SceneHistory.cpp)**: undo / redo of rename, reparent, local transform, visibility on the undo tree (`SCENE_CHANGES`); groups.
- **[ModelScene.h](../../Source/Scene/ModelScene.h) / [ModelScene.cpp](../../Source/Scene/ModelScene.cpp)**: fill the scene from a `render::ModelAsset`, push world matrices into the renderer's `InstanceTable`, export them for the model viewer.
- **[SceneJSON.h](../../Source/Scene/SceneJSON.h) / [SceneJSON.cpp](../../Source/Scene/SceneJSON.cpp)**: save and load through reflection.
- **[Tests/SceneTests.cpp](../../Source/Scene/Tests/SceneTests.cpp)**: `prismlab_scene_tests` (CTest).
- **[Bench/SceneBench.cpp](../../Source/Scene/Bench/SceneBench.cpp)**: `prismlab_scene_propagation_bench` (not a CTest entry); numbers in [Benchmarks/Scene.md](../Benchmarks/Scene.md).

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

Undo / redo on the undo tree of Source/Undo (`history.m_Undo`; undoing and then editing keeps the old branch; after nodes are destroyed or loaded, call `scene::ClearHistory(scene, history)`, because older steps hold handles):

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
  Only tests call it.
- `ExportInstanceWorlds` writes one world matrix and one visibility flag per model instance, and `render::ViewerSetInstanceTransforms` hands them to the model viewer.
  The editor does this when the scene's transform version changes ([../Editor/ModelViewerGPU.cpp](../../Source/Editor/ModelViewerGPU.cpp)).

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
#include <Scene/SceneJSON.h>
reflect::Registry registry = reflect::MakeRegistry();
scene::RegisterSceneReflection(registry);  /* other modules */  reflect::FinalizeRegistry(registry, &errors);
std::string text = scene::SceneToJSON(scene, registry, /*isPretty*/ true);
scene::SceneCheck result = scene::SceneFromJSON(scene, text, registry);      // validated aside; the scene is unchanged on failure
scene::SaveSceneFile(scene, registry, "scene.json", &error);  scene::LoadSceneFile(scene, registry, "scene.json", &error);
```

`SaveSceneFile` writes through `platform::WriteFileAtomically`, so a failed save leaves the old file.
`SceneFromJSON` builds the incoming scene aside and checks it fully before it touches `scene`.
`error` may be null in both file functions.

## Make your own

- A new saved column:
  - Add a `std::vector<T>` to `SceneTables`.
    The type must be reflected or a builtin.
  - Append it in `CreateNode`.
  - Permute it in `FlushStructure` (`PermuteColumn`).
  - Clear it in `ClearScene`.
  - Size-check it in `CheckSavedColumns`.
  - Move it in `SceneFromJSON` ([SceneJSON.cpp](../../Source/Scene/SceneJSON.cpp)).
- A new per-row value the propagation job should compute: add it to `SceneRuntime` and to `PropagateColumns`/`PropagateRows` in [Scene.cpp](../../Source/Scene/Scene.cpp).
  Rows of one level are independent, so a row may read its parent's row and write only its own.
- A new undoable edit:
  a `SceneChangeOp` value (and its name in `SCENE_OP_NAMES`), a case in `ApplySceneChange` and an `Edit...` function in [SceneHistory.cpp](../../Source/Scene/SceneHistory.cpp).

## Run it by hand

```powershell
python -I Tools\check.py --compilers msvc          # builds and runs prismlab_scene_tests among the rest
python -I Tools\toolchains.py run msvc -- build\msvc\bin\Release\prismlab_scene_propagation_bench.exe --repeat 7
```

The editor side is in [Docs/MANUAL_TESTING.md](../MANUAL_TESTING.md) ("Outliner").
