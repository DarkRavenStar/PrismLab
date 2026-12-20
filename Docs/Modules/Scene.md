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

- **[Transform.h](../../Source/Scene/Transform.h)**:
  `LocalTransformComponent` (translation, rotation quaternion, scale; reflected), `LocalMatrix`, `MultiplyAffine` on `core::Affine`.
- **[Scene.h](../../Source/Scene/Scene.h) / [Scene.cpp](../../Source/Scene/Scene.cpp)**:
  `SceneTables` (struct of arrays), handles, structure flush, edits, selection, `UpdateTransforms`, invariant checks.
- **[SceneHistory.h](../../Source/Scene/SceneHistory.h) / [SceneHistory.cpp](../../Source/Scene/SceneHistory.cpp)**: undo / redo of rename, reparent, local transform, visibility on the undo tree (`SCENE_CHANGES`); groups.
- **[ModelScene.h](../../Source/Scene/ModelScene.h) / [ModelScene.cpp](../../Source/Scene/ModelScene.cpp)**: fill the scene from a `render::ModelAsset`, push world matrices into the renderer's `InstanceTable`, export them for the model viewer.
- **[SceneJSON.h](../../Source/Scene/SceneJSON.h) / [SceneJSON.cpp](../../Source/Scene/SceneJSON.cpp)**: save and load through reflection.
- **[Tests/SceneTests.cpp](../../Source/Scene/Tests/SceneTests.cpp)**: `prismlab_scene_tests` (CTest).
- **[Bench/SceneBench.cpp](../../Source/Scene/Bench/SceneBench.cpp)**: `prismlab_scene_propagation_bench` (not a CTest entry; option `ENGINE_SCENE_BENCH`, OFF by default); numbers in [Benchmarks/Scene.md](../Benchmarks/Scene.md).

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
They are `m_Names`, `m_Parents`, `m_Locals`, `m_IsVisible`, `m_ModelInstances` and `m_SourceNodes`, plus the file header fields `m_FileVersion` and `m_LocalsLayoutHash` (the layout hash of `LocalTransformComponent` in the build that wrote the file, compared on load; [Scene.h](../../Source/Scene/Scene.h#L138-L141)).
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
scene::UpdateTransforms(scene, jobs);                          // one ParallelFor per level of 4096 rows or more; smaller levels run on this thread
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
render::ModelAsset model;  render::ImportGLTFFile(path, model, report);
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

## How it works

### Handles, slots and rows

A `NodeHandle` is a slot number and a generation.
Two columns of `SceneRuntime` connect the handle to the data: `m_SlotRows` (slot to row, `NO_ROW` for a free slot) and `m_Slots` (row to slot).
A handle is alive when its generation equals the slot's current one and the slot still has a row ([Scene.cpp](../../Source/Scene/Scene.cpp#L22-L31)).
`DestroyNode` frees the slot at once and bumps its generation, so every copy of the handle is stale immediately, while the row stays until the next flush ([Scene.cpp](../../Source/Scene/Scene.cpp#L54-L75)).
A flush moves rows and rewrites `m_SlotRows`, so a handle survives it and a row number does not.

### Keeping rows in level order

`CreateNode` appends a row (its cost is the walk up to the root, to check the depth limit) and `SetParent` rewrites one entry of the parent column.
Both only mark the structure dirty.
`FlushStructure` ([Scene.cpp](../../Source/Scene/Scene.cpp#L592-L623)) repairs the order in one pass of four steps:

1. `ResolveDepths`:
   the depth of every row, and "dead because an ancestor is dead".
   Each row is resolved once; an unresolved row walks up until it meets a resolved ancestor ([Scene.cpp](../../Source/Scene/Scene.cpp#L217-L273)).
2. `BuildLevelStarts` and `AssignNewRows`: a stable counting sort by depth.
   Count the survivors per depth, prefix-sum the counts, and give each survivor the next free place of its depth.
   If every survivor keeps its row, the move is skipped.
3. `MoveColumnsToNewRows`:
   the parent column is rewritten through the new numbering, and every other column is permuted into a new array ([Scene.cpp](../../Source/Scene/Scene.cpp#L332-L369)).
4. The level table `m_LevelStarts` is stored and the version counters move.

```mermaid
flowchart LR
    E["edits: CreateNode, SetParent,<br/>DestroyNode mark the structure dirty"] --> F{"FlushStructure<br/>(called by every row reader)"}
    F -->|nothing dirty| R["return: one flag test"]
    F -->|dirty| D["1. depth of every row"] --> C["2. counting sort by depth"] --> M["3. permute every column<br/>(skipped if no row moves)"] --> L["4. m_LevelStarts, versions"]
```

Cost:
O(rows) for the flush, plus one pass over each column when rows move, with no comparison sort.
`SetParent` also scans the rows after the child to find the height of its subtree for the depth limit, and `DestroyNode` scans the rows after the node for its descendants, so both are O(rows) per call; `DestroyNodes` does the work of many destroys in one pass and one flush ([Scene.cpp](../../Source/Scene/Scene.cpp#L521-L590)).
The levels exist because a parent row is always before its child rows; the alternative, a pointer or handle tree walked from the root, makes each node chase memory, and a walk to the root for every node was measured 4 to 60 times slower on every shape but the flat one ([Benchmarks/Scene.md](../Benchmarks/Scene.md#how-the-parent-matrix-is-found-full-recompute)).

### Transform propagation

`UpdateTransforms` ([Scene.cpp](../../Source/Scene/Scene.cpp#L878-L913)):

1. Flush the structure.
   If no row is dirty, clear last frame's `m_WorldChanged` flags if any are set, and return: an idle scene costs nothing.
2. For each level, in order, run the kernel over its rows ([PropagateRows](../../Source/Scene/Scene.cpp#L123-L158)).
   A root with a dirty local gets `world = LocalMatrix(local)`.
   A child is recomputed when its own local is dirty or its parent's `m_WorldChanged` is set: `world = parentWorld * LocalMatrix(local)`, and `m_IsShown = own visibility and parent's m_IsShown`.
   `m_WorldChanged` is written for every row, so a change flows down the tree and no further.
3. A level of at least `PARALLEL_LEVEL_MIN_ROWS` (4096) rows is one `ParallelFor` in chunks of `PROPAGATE_ROWS_PER_JOB` (2048) rows.
   A smaller level runs on the calling thread, because a job costs more than the work.
   The finished level is the barrier: the next level reads parent rows that are final.
4. `EndPropagation` bumps the version counters.

A row writes only its own row of the columns and reads only a row of an earlier level, so there are no locks and the result is the same for any worker count (a test compares it with the serial version, [SceneTests.cpp](../../Source/Scene/Tests/SceneTests.cpp)).

```mermaid
flowchart TD
    A["UpdateTransforms"] --> B["FlushStructure"] --> C{"any dirty row?"}
    C -->|no| Z["return"]
    C -->|yes| L0["level 0: roots<br/>world = local matrix"]
    L0 --> L1["level 1: world = parent world x local<br/>only where dirty or parent changed"]
    L1 --> L2["level 2 ..."]
    L2 --> E["EndPropagation: versions bumped"]
    L1 -.->|"level has 4096 rows or more"| P["ParallelFor, 2048 rows per chunk"]
```

Measured cost, from [Benchmarks/Scene.md](../Benchmarks/Scene.md), produced by `prismlab_scene_propagation_bench` and recorded in commit `807d3742` (Intel Core i7-14700KF, MSVC Release, 2026-11-08, best of 7): a full update of 1 000 000 flat nodes takes 4.9 ms serial and 1.9 ms on 4 or 8 workers; a 1 000 000 node tree of 6 or 20 levels takes 9.0 ms serial and 2.0 to 2.4 ms on 4 or 8 workers.
The shape with 1000 chains has 1000 levels of 1000 rows each, so every level is under 4096 rows and runs on the calling thread: it takes 8.9 ms in every worker column.
The kernel visits every row of a dirty scene (a flag test per row), and an edited row dirties its whole subtree.
So the "sparse" case (1 percent of the rows edited) is 5 times cheaper than a full update on the flat shape (0.96 ms against 4.9 ms serial at 1 000 000 nodes) but costs the same as a full update on the tree shapes (9.5 ms against 9.0 ms).

### Save and load

`SceneToJSON` writes the reflected columns (names, parents as row numbers, locals, visibility, links) with the layout hash.
`SceneFromJSON` ([SceneJSON.cpp](../../Source/Scene/SceneJSON.cpp#L73-L138)) reads into a separate scene, runs `CheckSavedColumns` (version, equal column lengths, parents in range, finite transforms, no cycle, depth limit) and repairs rotations that are off unit length.
It then runs `RebuildRuntime` on the incoming scene (flush, which sorts if the rows are not in level order; allocate handles; mark every row dirty) and only then replaces the content of `scene`, so a bad file leaves the old scene untouched.
JSON fields are read by name, so a file written with another layout of `LocalTransformComponent` still loads (new fields take their defaults, removed ones are ignored), and the result says "migrated" in `SceneCheck::m_Message`.
The file is written through `platform::WriteFileAtomically`.
Rows are saved in level order, so a load needs no sort in the normal case and a parent is always before its children.

### Memory

Per row the tables take 158 bytes, about 15.8 MB at 100 000 rows (computed, not measured: [Benchmarks/Scene.md](../Benchmarks/Scene.md#memory-per-scene-row)).
The two largest columns are the name (`std::string`, 32 bytes) and the world matrix (`core::Affine`, 48 bytes).

## Make your own

- A new saved column:
  - Add a `std::vector<T>` to `SceneTables`.
    The type must be reflected or a builtin.
  - Append it in `CreateNode`.
  - Permute it in `MoveColumnsToNewRows` (`PermuteColumn`, called by `FlushStructure`).
  - Clear it in `ClearScene`.
  - Size-check it in `CheckSavedColumns`.
  - Move it in `SceneFromJSON` ([SceneJSON.cpp](../../Source/Scene/SceneJSON.cpp)).
- A new per-row value the propagation job should compute: add it to `SceneRuntime` and to `PropagateColumns`/`PropagateRows` in [Scene.cpp](../../Source/Scene/Scene.cpp).
  Rows of one level are independent, so a row may read its parent's row and write only its own.
- A new undoable edit:
  a `SceneChangeOp` value (and its name in `SCENE_OP_NAMES`), a case in `ApplySceneChange` and an `Edit...` function in [SceneHistory.cpp](../../Source/Scene/SceneHistory.cpp).

## Run it by hand

```powershell
python -I Tools\Check.py --compilers msvc          # builds and runs prismlab_scene_tests among the rest
cmake --preset msvc -DENGINE_SCENE_BENCH=ON        # the benchmark is off by default
cmake --build --preset msvc-release --target prismlab_scene_propagation_bench
python -I Tools\Toolchains.py run msvc -- build\msvc\bin\Release\prismlab_scene_propagation_bench.exe --repeat 7
```

The editor side is in [Docs/MANUAL_TESTING.md](../MANUAL_TESTING.md) ("Outliner").
