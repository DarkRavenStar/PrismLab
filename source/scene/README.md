# source/scene (`scene::`)

The editor scene on `engine/entities`: objects, lights, cameras and probes in a hierarchy, transform propagation level by level, selection and hover tags, and extraction into the renderer's DOD instance table.
Target `prismlab::scene` (links `prismlab::render_core`, `engine::entities`, `engine::jobs`, `engine::profile`); host-free, so it builds and tests with every preset.
Evidence level 1 (built and tested with MSVC, clang-cl, MinGW GCC, WSL GCC and WSL clang; numbers below measured on this PC, MSVC Release).

| File | What |
|---|---|
| [transform.h](transform.h) | `Transform` (local TRS), `Quat`, `LocalMatrix`, `MultiplyAffine` |
| [components.h](components.h) | every component, `MAX_HIERARCHY_DEPTH`, the `DepthLevel<L>` tags |
| [scene.h](scene.h) / [scene.cpp](scene.cpp) | the `Scene` facade: create, reparent, destroy, selection, render attachment, `Update` |
| [systems.h](systems.h) / [systems.cpp](systems.cpp) | stages, systems and world resources |
| [tests/scene_tests.cpp](tests/scene_tests.cpp) | `prismlab_scene_tests` (CTest) |
| [bench/scene_bench.cpp](bench/scene_bench.cpp) | `scene_bench` (not a CTest entry) |

## All usages

```cpp
#include <scene/scene.h>

jobs::JobSystem jobs(8);                       // 0 = inline mode (one thread, easy to step)
scene::Scene scene(jobs);                      // world + resources + schedule, ready to run

// Objects. The handle is valid at once; the data lands at the next flush (any read helper, or Update).
scene::ObjectDesc desc;
desc.m_Local.m_Position = { 0.0f, 1.0f, 0.0f };
desc.m_Mesh = cubeMesh;                        // render::MeshHandle; leave null for an empty (group) object
desc.m_Material = redMaterial;                 // render::MaterialHandle
entities::EntityHandle root = scene::CreateObject(scene, desc);
desc.m_Parent = root;
entities::EntityHandle child = scene::CreateObject(scene, desc);
entities::EntityHandle sun = scene::CreateLight(scene, {}, { .m_Kind = scene::LightKind::DIRECTIONAL });
entities::EntityHandle cam = scene::CreateCamera(scene, {}, {});
entities::EntityHandle probe = scene::CreateProbe(scene, {}, { .m_Radius = 8.0f });

// Hierarchy.
scene::SceneResult r = scene::SetParent(scene, child, sun);   // OK, STALE_HANDLE, SELF_PARENT, CYCLE, TOO_DEEP
scene::SetParent(scene, child, entities::INVALID_ENTITY);          // back to a root
scene::Destroy(scene, root);                                  // the subtree goes at the next Update
u32 depth = scene::GetDepth(scene, child);
entities::EntityHandle parent = scene::GetParent(scene, child);
bool alive = scene::IsAlive(scene, root);                     // false for stale handles

// Transforms.
scene::SetLocalTransform(scene, child, { .m_Position = { 1, 0, 0 } });
const render::Affine* world = scene::GetWorldTransform(scene, child);   // valid until the next flush / Update

// Selection and hover (editor).
scene::SetSelected(scene, child, true);
scene::ClearSelection(scene);
std::vector<entities::EntityHandle> selection;
scene::CollectSelection(scene, selection);    // entity-index order
scene::ApplyPickResult(scene, { .m_Entity = picked, .m_Distance = d });   // moves the Hovered tag
bool hovered = scene::IsHovered(scene, picked);

// Renderer: the scene writes the renderer's own tables.
render::InstanceTable instances;
scene::AttachRenderTables(scene, &instances, &meshes);
scene::SetRenderable(scene, child, sphereMesh, blueMaterial, render::PassBit(render::PassKind::FORWARD));
u32 row = scene::GetRenderRow(scene, child);  // render::INVALID_ROW before the first extraction

// Frame.
scene::Update(scene, 1.0f / 60.0f);           // pending changes, destroy cascade, propagation, extraction
const scene::ExtractStats& stats = scene::GetExtractStats(scene);   // added / updated / removed rows
u64 checksum = scene::WorldChecksum(scene);   // one number for the scene's world matrices
```

Tools read `scene.m_World` directly (`entities::GetSchedule(scene.m_World).DescribeSchedule()`, `scene.m_World.m_Core.DescribeEntity(handle)`).

## The model

Every scene object has the same data components: `Transform`, `WorldTransform`, `Parent`, `Depth`, `ParentWorld`, `TransformState`, `NameHash`, plus exactly one level tag `DepthLevel<L>`.
Mesh objects add `MeshRef`, `MaterialRef`, `RenderRow`; lights, cameras and probes add `Light`, `Camera`, `Probe`; the editor adds the tags `Selected` and `Hovered`.
Keeping the data set uniform means a reparent only swaps the level tag (one archetype move), never data columns.

Mutations happen between frames, through the facade:
- Create reserves the entity id at once (`EntityTable::Create`, the pattern `engine/graph`'s entity store variant uses) and records the components into the world's setup buffer; the next flush places them. A child reads its parent's `Depth`, so creating a tree breadth-first costs one flush per level.
- `SetParent` flushes pending changes, walks up from the new parent (cycle test and new depth in one walk), finds the child's subtree from `Parent` alone (one O(objects) pass builds a child index), writes `Parent` and every changed `Depth` at once and records the level-tag moves for the next flush.
- `Destroy` only queues the root. The `DestroyCascadeSystem` system, in the `Structure` stage, finds the subtrees and records one destroy per entity (in entity-index order); the stage's sync point applies them, so no later system sees a dangling `Parent`.
- Dirty flags are values (`TransformState::m_LocalDirty`, `m_WorldChanged`), not tags: a tag change is an archetype move, far too expensive for "moved this frame". `Static` was left out for the same reason; dirty skipping already makes an unmoved object cost one flag test per frame.

## Propagation: why it is race-free and deterministic

Schedule (`DescribeSchedule()` prints it with the edge reasons):

```
Structure (sync point)   DestroyCascadeSystem
Propagate (barrier)      Compose L0 -> Gather L1 -> Compose L1 -> Gather L2 -> ... -> Compose L31
Extract   (barrier)      ExtractRenderInstancesSystem
```

| System | Declared access |
|---|---|
| `Compose L0` | `Entity<R Transform, RW TransformState, RW WorldTransform, has DepthLevel<0>>` |
| `Gather L` | `Entity<R Parent, R TransformState, RW ParentWorld, has DepthLevel<L>>`, `Query<R WorldTransform, R TransformState>` (the parent, read only) |
| `Compose L` | `Entity<R Transform, R ParentWorld, RW TransformState, RW WorldTransform, has DepthLevel<L>>` |

No edge is written by hand.
The scheduler orders two systems of a stage when their declared access conflicts, so `Compose L-1 -> Gather L` (W->R `WorldTransform`, `TransformState`) and `Gather L -> Compose L` (W->R `ParentWorld`) follow from the signatures.
Inside one system no row is both read and written by different chunks: `Entity<>` writes only its own row, and the parent `Query<>` is read only (a writing `Query<>` would force serial chunks).
`ParentWorld` exists for exactly this: composing directly from the parent would put a read and a write of `WorldTransform` in one system, which is safe only because levels are disjoint archetypes, a fact the scheduler cannot check.
The copy costs 52 bytes per object; the level tags make each system visit only its level (free filtering, no per-row depth test).
Result: the frame equals running the systems serially in registration order, for any thread count; the tests check one checksum at 0, 8 and 27 workers and bit equality with a naive recursive reference.

## Extraction: what stays DOD and why

The renderer keeps consuming `render::InstanceTable` ([../render/scene.h](../render/scene.h)), unchanged: rows are stable ids mirrored to the GPU in 256-row dirty blocks, which an archetype row is not (it moves on every component change; [../render/instances_entities.cpp](../render/instances_entities.cpp) shows the extra `RenderRow` mapping that costs).
So the entity store owns the editor-side truth (hierarchy, optional components, tags) and the extraction system writes the DOD table through the renderer's own functions (`AddInstance`, `SetTransform`, `RemoveInstance`), in this order: rows freed by the cascade (entity-index order), rows whose mesh / material / pass mask changed (removed, re-added below), `SetTransform` for rows whose world matrix changed this frame, `AddInstance` for new rows sorted by entity index.
That order makes the table byte-identical (all columns, free list, dirty bits, `PackInstancesGpu` bytes) to building it by hand with `render::AddInstance` for the same scene; `SceneExtractionMatchesTheDodTable` checks it, including a moved root, a retargeted mesh and a destroyed subtree.
DOD also stays for the mesh registry, the material table, the draw packets and the cull loop.

## Adding a component or a system

1. Component: a plain struct in [components.h](components.h) plus `ENTITIES_COMPONENT(T)`; if every object needs it, add it in `CreateBase` ([scene.cpp](scene.cpp)), else give it a `Create*` function or a setter that records `SetupCommands(scene.m_World).Add(entity, value)`.
2. System: a free function in [systems.cpp](systems.cpp) whose parameters declare its access (`entities::Entity<entities::Def<...>>`, `entities::Query<...>`, `R&` resources, `entities::Commands`); register it in `RegisterSceneSystems` with a stage (`STAGE_STRUCTURE` if it records structural changes that later stages must see).
3. Run `prismlab_scene_tests`: `SceneScheduleAccessIsValidated` fails when the new system races (`StaticRaceCheck`, run-time `AccessValidator`).
4. Read `DescribeSchedule()` once to see which edges your system got and why.

## Tests

`prismlab_scene_tests`: hierarchy depth, propagation against a recursive reference (3000 objects, 12 levels, bit equality, edits and an idle frame), determinism at 0 / 8 / 27 workers (5000 objects, 12 frames with edits and a destroy), destroy cascade, reparent and destroy order in one frame, cycle / self / depth refusal, stale handles after destroy and slot reuse, selection and hover tags, extraction equality with the DOD table, schedule access validation (static race check 0, run-time conflicts 0 at 8 workers, an injected race is found).

```powershell
# PowerShell, from prismlab (your own build folder; apps off is enough)
cmake --preset msvc -B build/scene-msvc -DPRISMLAB_BUILD_APPS=OFF
cmake --build build/scene-msvc --config Release --target prismlab_scene_tests scene_bench
build\scene-msvc\bin\Release\prismlab_scene_tests.exe
build\scene-msvc\bin\Release\scene_bench.exe --frames 30
```

## Benchmarks

`scene_bench`, 2026-11-01, Intel Core i7-14700KF (28 threads), 32 GB, Windows 11, MSVC 19.40 Release, median of 30 frames, run under the machine lock.
`levels` chains of equal size (level L has objects / levels entries, flat = 1 level).
moved = every root moved, so every object recomposes and every row is re-extracted; propagate = sum of the Gather / Compose systems; extract = `ExtractRenderInstancesSystem`; idle = nothing moved (dirty skipping only); build = create everything plus the first `Update` (all rows added).

| objects | levels | workers | moved ms | propagate ms | extract ms | idle ms | build ms |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 10k | 1 | 0 | 0.17 | 0.07 | 0.09 | 0.03 | 11.3 |
| 10k | 1 | 1 | 0.17 | 0.04 | 0.10 | 0.04 | 9.9 |
| 10k | 1 | 8 | 0.19 | 0.03 | 0.10 | 0.07 | 9.6 |
| 10k | 5 | 0 | 0.97 | 0.86 | 0.10 | 0.70 | 11.2 |
| 10k | 5 | 1 | 0.58 | 0.45 | 0.10 | 0.39 | 9.5 |
| 10k | 5 | 8 | 0.40 | 0.25 | 0.10 | 0.26 | 8.7 |
| 10k | 12 | 0 | 1.09 | 0.98 | 0.10 | 0.80 | 10.8 |
| 10k | 12 | 1 | 0.76 | 0.62 | 0.10 | 0.53 | 10.1 |
| 10k | 12 | 8 | 0.80 | 0.65 | 0.10 | 0.57 | 9.2 |
| 100k | 1 | 0 | 1.64 | 0.66 | 0.95 | 0.16 | 128.0 |
| 100k | 1 | 1 | 1.35 | 0.35 | 0.97 | 0.16 | 111.0 |
| 100k | 1 | 8 | 1.15 | 0.13 | 0.95 | 0.18 | 95.1 |
| 100k | 5 | 0 | 9.66 | 8.67 | 0.97 | 6.90 | 112.4 |
| 100k | 5 | 1 | 5.46 | 4.48 | 0.95 | 3.63 | 93.4 |
| 100k | 5 | 8 | 2.29 | 1.27 | 0.95 | 1.11 | 81.9 |
| 100k | 12 | 0 | 10.81 | 9.87 | 0.97 | 7.88 | 117.5 |
| 100k | 12 | 1 | 6.18 | 5.11 | 0.96 | 4.15 | 89.0 |
| 100k | 12 | 8 | 2.74 | 1.74 | 0.94 | 1.41 | 77.5 |

Reading the numbers:
- The cost is the parent lookup in `Gather L` (`Query::Get`: liveness, archetype bit, two column lookups per object), not the matrix math: flat scenes (no Gather) propagate 100k objects in 0.13 to 0.66 ms, five levels need 8.7 ms on one thread, and the idle frame (copy skipped, lookup kept) is almost as expensive as the moved one.
- Parallelism helps where levels are wide (100k, 5 levels: 8.7 -> 1.3 ms at 8 workers) and not where they are narrow: 10k objects in 12 levels has 64 schedule nodes of about 800 objects each, and 8 workers are no faster than 1.
- Extraction is serial and costs about 10 ns per changed row (it is `render::SetTransform`), independent of the worker count.
- Build is dominated by the flushes (about 1 us per object).

Possible next steps (not done): an `engine/entities` `Query::Get` variant that caches the last archetype's columns (most parents of one chunk share an archetype), or a per-level "anything changed" count that lets an idle level skip its Gather entirely; both are listed in the status notes, not measured.
