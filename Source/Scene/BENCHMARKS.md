# Source/Scene benchmarks

`prismlab_scene_propagation_bench` ([Bench/SceneBench.cpp](Bench/SceneBench.cpp)) is not a CTest entry.
It measures the transform propagation of the scene tables at 10 000, 100 000 and 1 000 000 nodes.
It runs on the DOD backend, and on the entity store backend with `--backend both`.
`--backend entities-native` measures an `EntityScene` driven directly, without the scene tables and the mirror between them: the same trees and columns, with the `Update` call alone timed.
Machine and build:

- Intel Core i7-14700KF with 20 cores and 28 logical processors.
- Windows 11.
- MSVC 19.40.33821 Release with `/O2`, engine preset `msvc`.
- Measured on 2026-11-08 with nothing else running.

All times are the best of 7 runs, in milliseconds.

Run (Release):

```
cmake --preset msvc
cmake --build --preset msvc-release --target prismlab_scene_propagation_bench
build/msvc/bin/Release/prismlab_scene_propagation_bench.exe [--repeat N] [--sizes 10000,100000,1000000] [--workers 0,4,8]
```

## Transform propagation (`UpdateTransforms`)

- `full` = every row dirty.
- `sparse` = 1 percent of the rows edited.
- `idle` = nothing edited. It is 0.000 ms for every case, so it is not listed.
- `serial` is the single-threaded reference.
- `0w`, `4w` and `8w` use the job system with that many workers. `0w` runs inline.

| Shape | Nodes | Levels | serial full | 0w full | 0w sparse | 4w full | 4w sparse | 8w full | 8w sparse |
|---|---|---|---|---|---|---|---|---|---|
| flat | 10000 | 1 | 0.034 | 0.034 | 0.007 | 0.034 | 0.007 | 0.011 | 0.005 |
| wide (x16) | 10000 | 5 | 0.087 | 0.087 | 0.009 | 0.043 | 0.007 | 0.043 | 0.009 |
| narrow (x2) | 10000 | 14 | 0.087 | 0.087 | 0.015 | 0.075 | 0.014 | 0.071 | 0.016 |
| 1000 chains | 10000 | 10 | 0.081 | 0.081 | 0.013 | 0.081 | 0.012 | 0.081 | 0.012 |
| flat | 100000 | 1 | 0.348 | 0.351 | 0.070 | 0.077 | 0.046 | 0.080 | 0.046 |
| wide (x16) | 100000 | 6 | 0.870 | 0.871 | 0.102 | 0.211 | 0.060 | 0.187 | 0.066 |
| narrow (x2) | 100000 | 17 | 0.876 | 0.875 | 0.196 | 0.276 | 0.085 | 0.237 | 0.092 |
| 1000 chains | 100000 | 100 | 0.868 | 0.864 | 0.436 | 0.873 | 0.433 | 0.862 | 0.438 |
| flat | 1000000 | 1 | 4.885 | 4.836 | 0.963 | 1.899 | 0.354 | 1.896 | 0.359 |
| wide (x16) | 1000000 | 6 | 8.962 | 8.994 | 9.537 | 2.221 | 2.817 | 1.990 | 2.520 |
| narrow (x2) | 1000000 | 20 | 8.956 | 8.971 | 9.501 | 2.389 | 2.912 | 1.971 | 2.712 |
| 1000 chains | 1000000 | 1000 | 8.957 | 8.957 | 8.926 | 8.942 | 8.873 | 8.940 | 8.870 |

Reading the table:
- Wide and flat hierarchies speed up with workers.
  At 1 000 000 nodes the full update on the flat shape takes 4.9 ms serial and 1.9 ms with 4 or 8 workers.
  On the wide and narrow shapes it takes 9.0 ms serial against 2.0 to 2.4 ms.
- The 1000-chain shape has 1000 levels at 1 000 000 nodes.
  Every level is a small job, so workers do not help. It takes 8.9 ms in every column.
- An idle scene costs nothing.

The table entered this page with commit `807d3742`; the page does not record which build was measured.

## How the parent matrix is found (full recompute)

The same level-by-level kernel finds the parent four ways:

- `row` is the parent row index. This is the layout in use.
- `slot` is the parent slot of a handle, one extra indirection.
- `handle` is the parent handle checked against the slot's generation.
- `walk` uses no level order. Each node walks to its root.

All four give the same matrices.

| Shape | Nodes | 1 thread row | slot | handle | walk | 8w row | 8w slot | 8w handle |
|---|---|---|---|---|---|---|---|---|
| flat | 10000 | 0.073 | 0.071 | 0.072 | 0.078 | 0.025 | 0.016 | 0.016 |
| wide (x16) | 10000 | 0.094 | 0.093 | 0.095 | 0.355 | 0.046 | 0.049 | 0.048 |
| narrow (x2) | 10000 | 0.093 | 0.093 | 0.096 | 1.097 | 0.081 | 0.081 | 0.083 |
| 1000 chains | 10000 | 0.090 | 0.090 | 0.092 | 0.453 | 0.090 | 0.090 | 0.092 |
| flat | 100000 | 0.616 | 0.610 | 0.612 | 0.629 | 0.084 | 0.090 | 0.083 |
| wide (x16) | 100000 | 0.937 | 0.931 | 0.955 | 4.205 | 0.182 | 0.206 | 0.233 |
| narrow (x2) | 100000 | 0.938 | 0.934 | 0.955 | 14.097 | 0.269 | 0.281 | 0.289 |
| 1000 chains | 100000 | 0.934 | 0.938 | 0.965 | 56.516 | 0.941 | 0.938 | 0.966 |
| flat | 1000000 | 6.475 | 6.500 | 6.667 | 6.743 | 2.238 | 2.152 | 2.359 |
| wide (x16) | 1000000 | 9.686 | 9.702 | 9.764 | 53.694 | 2.287 | 2.350 | 2.380 |
| narrow (x2) | 1000000 | 10.255 | 11.367 | 9.995 | 188.417 | 2.794 | 2.595 | 2.437 |
| 1000 chains | 1000000 | 9.586 | 9.532 | 9.868 | n/a | 9.666 | 9.598 | 9.798 |

Reading the table:
- Row, slot and handle differ by at most a few percent.
  The row index in use is as fast as any of them.
- Walking to the root costs about 4 to 60 times more on every shape but the flat one.
  - On the narrow shape at 1 000 000 nodes it takes 188 ms against 10 ms.
  - On the 1000 chains at 100 000 nodes it takes 57 ms against 0.9 ms.
  - It is not used.

The table entered this page with commit `807d3742`; the page does not record which build was measured.

## Memory per scene row

Computed from the element sizes of `SceneTables` and `SceneRuntime` in [Scene.h](Scene.h), not measured at run time.
`std::string` is 32 bytes in 64-bit MSVC Release and libstdc++ builds; text too long for its inline buffer is on the heap and not counted.
Vectors can hold more capacity than the rows in use.

| columns | bytes per row |
|---|---:|
| saved: `m_Names` (`std::string`) | 32 |
| saved: `m_Locals` (`LocalTransformComponent`, 10 `f32`) | 40 |
| saved: `m_Parents`, `m_ModelInstances`, `m_SourceNodes` (`u32` each) | 12 |
| saved: `m_IsVisible` | 1 |
| runtime: `m_Worlds` (`core::Affine`, 12 `f32`) | 48 |
| runtime: `m_Slots`, `m_Depths`, `m_RenderRows` (`u32` each) | 12 |
| runtime: `m_LocalDirty`, `m_WorldChanged`, `m_IsShown`, `m_IsSelected`, `m_IsDead` (`u8` each) | 5 |
| per handle slot: `m_SlotRows`, `m_SlotGenerations` (`u32` each) | 8 |
| total | 158 |

At 100,000 rows that is 15.8 MB (1 MB = 1,000,000 bytes).
Not included: `m_LevelStarts` (4 bytes per level), the lists of free slots and removed render rows, the scratch of `ExtractToInstances`, the undo history, and the `entities::World` of the entity store backend.

## DOD tables against the entity store backend (`--backend both`)

Same machine and compiler, 2026-11-08, `prismlab_scene_propagation_bench --repeat 7 --backend both` at `7c2394c`.
`dod` is `SceneBackend::DOD`.
`entities` is `SceneBackend::ENTITIES`. The rows are mirrored into an `EntityScene`, propagated by its schedule and written back ([Entity/EntityMirror.h](Entity/EntityMirror.h)).
Both give the same world matrices.
The scene tests run on each backend against the same reference.
`BackendSwitchGivesTheSameWorldsAtAnyDepth` compares the two checksums (it was `BackendSwitchGivesTheSameWorldsAndFallsBackWhenTooDeep` until 2026-11-21).
The bench's `same` column only checks each backend against its own first pass.
Best of 7, in milliseconds.
`full` = every row dirty, and `sparse` = 1 percent edited.
Idle is 0.000 for both and not listed.

| Shape | Nodes | Levels | dod serial full | entities serial full | dod 8w full | entities 8w full | dod 8w sparse | entities 8w sparse |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| flat | 10000 | 1 | 0.033 | 0.243 | 0.015 | 0.090 | 0.005 | 0.063 |
| wide (x16) | 10000 | 5 | 0.087 | 0.511 | 0.042 | 0.194 | 0.008 | 0.126 |
| narrow (x2) | 10000 | 14 | 0.087 | 0.517 | 0.076 | 0.284 | 0.016 | 0.194 |
| flat | 100000 | 1 | 0.347 | 2.477 | 0.070 | 0.405 | 0.048 | 0.263 |
| wide (x16) | 100000 | 6 | 0.870 | 5.216 | 0.187 | 0.935 | 0.055 | 0.508 |
| narrow (x2) | 100000 | 17 | 0.868 | 5.174 | 0.291 | 1.070 | 0.083 | 0.688 |
| flat | 1000000 | 1 | 4.891 | 27.737 | 1.581 | 7.086 | 0.322 | 1.935 |
| wide (x16) | 1000000 | 6 | 8.891 | 54.184 | 1.718 | 10.081 | 2.042 | 8.522 |
| narrow (x2) | 1000000 | 20 | 8.963 | 54.280 | 1.811 | 10.335 | 2.319 | 11.070 |
| 1000 chains | 1000000 | 1000 | 9.157 | 8.911 (DOD fallback) | 9.002 | 8.896 (DOD fallback) | 8.695 | 8.915 (DOD fallback) |

Structural edit: one node created under a root, propagated, destroyed, propagated (8 workers, best of 7, ms).

| Shape | Nodes | dod | entities |
|---|---:|---:|---:|
| flat | 10000 | 0.295 | 3.697 |
| wide (x16) | 10000 | 0.422 | 3.853 |
| flat | 100000 | 6.772 | 42.715 |
| wide (x16) | 100000 | 10.368 | 46.206 |
| flat | 1000000 | 81.008 | 472.795 |
| wide (x16) | 1000000 | 121.397 | 516.896 |

Reading the tables:
- For the scene as it is, with one row shape and a pass per level, the DOD tables are faster:
  - 6 to 7 times on a full serial update. At 1 000 000 nodes that is 8.9 against 54 ms.
  - 4 to 6 times with 8 workers. That is 1.7 against 10 ms.
  - 4 to 16 times on a sparse edit.
  - The reason is that the mirror pushes and writes back every row, and each level was two systems (gather, compose) instead of one pass.
- The entity store backend scales with workers as the DOD one does.
  On the wide shape at 1 000 000 nodes it takes 54 ms serial and 10 ms with 8 workers.
- A structural edit rebuilds the whole mirror.
  It takes 4 to 13 times the DOD flush: 473 against 81 ms at 1 000 000 nodes, flat.
- Scenes deeper than 32 levels ran the DOD kernel on the entity store backend, so both columns matched.
  The 1000-chain shape at 100 000 and 1 000 000 nodes was such a scene.
  Since 2026-11-21 the entity store backend has no depth limit; the next section has its numbers.
- An idle scene costs nothing on either backend.

## Hierarchy pass against the per-level systems (entity store backend)

On 2026-11-21 one hierarchy pass replaced the per-depth-level systems of the entity store backend ([README.md](README.md), section "Hierarchy pass (entity store backend)").
Same machine and compiler as above, with nothing else running.
`before` is commit `ef00c81`: a `DepthLevel<L>` tag and a gather and a compose system per level, at most 32 levels.
`after` is commit `7e1e2375`: one depth-ordered index and one system, in its default `AUTO` mode.
`dod` is the DOD kernel of the same `after` run, for scale.
`prismlab_scene_propagation_bench --repeat 7 --backend both --sizes 10000,100000,1000000`, best of 7, in milliseconds.
`(fallback)` marks a `before` row that ran the DOD kernel because the scene was deeper than 32 levels.

| Shape | Nodes | Levels | serial full before | serial full after | 8w full before | 8w full after | 8w sparse before | 8w sparse after | dod 8w full |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| flat | 10000 | 1 | 0.121 | 0.107 | 0.080 | 0.054 | 0.058 | 0.031 | 0.010 |
| wide (x16) | 10000 | 5 | 0.502 | 0.152 | 0.205 | 0.137 | 0.132 | 0.053 | 0.042 |
| narrow (x2) | 10000 | 14 | 0.509 | 0.153 | 0.297 | 0.138 | 0.200 | 0.060 | 0.077 |
| 1000 chains | 10000 | 10 | 0.466 | 0.149 | 0.303 | 0.132 | 0.209 | 0.067 | 0.081 |
| flat | 100000 | 1 | 1.165 | 1.178 | 0.236 | 0.232 | 0.150 | 0.137 | 0.057 |
| wide (x16) | 100000 | 6 | 4.952 | 1.598 | 0.867 | 0.463 | 0.576 | 0.228 | 0.157 |
| narrow (x2) | 100000 | 17 | 5.365 | 1.640 | 1.236 | 0.633 | 0.656 | 0.268 | 0.251 |
| 1000 chains | 100000 | 100 | 0.863 (fallback) | 1.637 | 0.867 (fallback) | 1.241 | 0.419 (fallback) | 0.912 | 0.859 |
| flat | 1000000 | 1 | 15.566 | 15.514 | 5.890 | 8.064 | 1.107 | 1.397 | 1.635 |
| wide (x16) | 1000000 | 6 | 53.682 | 19.333 | 10.015 | 8.004 | 8.841 | 6.723 | 1.629 |
| narrow (x2) | 1000000 | 20 | 54.624 | 19.645 | 10.135 | 8.630 | 11.205 | 9.507 | 1.823 |
| 1000 chains | 1000000 | 1000 | 8.997 (fallback) | 19.614 | 8.853 (fallback) | 15.579 | 8.751 (fallback) | 13.555 | 8.919 |

Structural edit on the entity store backend: one node created under a root, propagated, destroyed, propagated (8 workers, best of 7, ms).

| Shape | Nodes | before | after | dod |
|---|---:|---:|---:|---:|
| flat | 10000 | 5.106 | 3.950 | 0.624 |
| wide (x16) | 10000 | 4.478 | 3.817 | 0.587 |
| flat | 100000 | 42.986 | 34.545 | 6.473 |
| wide (x16) | 100000 | 48.196 | 38.846 | 9.519 |
| flat | 1000000 | 492.204 | 427.044 | 78.646 |
| wide (x16) | 1000000 | 539.488 | 471.987 | 122.093 |
| 1000 chains | 1000000 | 121.949 (fallback) | 481.142 | 125.102 |

The scene's own frame, `prismlab_scene_entities_bench --frames 30` ([Bench/EntitySceneBench.cpp](Bench/EntitySceneBench.cpp)), 100 000 objects in 5 levels, median of 30 frames, ms.
`moved` moves every root, so every object recomposes and is extracted again; `idle` edits nothing.

| Workers | moved before | moved after | idle before | idle after | plain arrays moved | plain arrays idle |
|---:|---:|---:|---:|---:|---:|---:|
| 0 | 4.623 | 1.935 | 1.295 | 0.093 | 1.796 | 0.178 |
| 1 | 2.796 | 1.383 | 0.738 | 0.097 | 1.328 | 0.127 |
| 8 | 1.459 | 1.153 | 0.316 | 0.093 | 0.944 | 0.100 |

The pass modes at 100 000 objects in 5 levels, 8 workers, propagation only (median of 30 frames): `SERIAL` 1.024 ms, `PARALLEL` 0.275 ms, `AUTO` 0.296 ms.
At 0 workers all three take about 1.1 ms.

Reading the tables:
- With 5 to 20 levels the hierarchy pass is faster than the per-level systems:
  - 2.8 to 3.3 times faster on a full serial update (53.7 against 19.3 ms at 1 000 000 nodes, wide).
  - 1.2 to 2.3 times faster with 8 workers (10.0 against 8.0 ms at 1 000 000 nodes, wide).
  - 1.2 to 3.3 times faster on a sparse edit.
- An idle frame of the scene is 3.4 to 14 times faster (1.295 against 0.093 ms at 0 workers): the pass skips every band before the first change, and the per-level systems ran a gather and a compose system per level even when nothing moved.
- A structural edit is 1.1 to 1.3 times faster.
- The flat shape at 1 000 000 nodes is 1.4 times slower with 8 workers (5.9 against 8.1 ms) and 1.3 times slower on a sparse edit.
  One band holds every object.
  Likely cause, not verified: the pass finds each object's columns through the entity table, where the old system walked the archetype chunks in order.
- The 1000-chain shape now runs on the entity store backend instead of the DOD kernel.
  It is 1.4 to 2.2 times slower than the DOD kernel there (15.6 against 8.9 ms at 1 000 000 nodes, 8 workers): in `AUTO` a band under `HIERARCHY_PARALLEL_MIN_ROWS` (8192) objects runs on one thread, and each of the 1000 bands holds 1000.
- The entity store backend is still slower than the DOD kernel on every shape: 1.4 to 5.4 times slower with 8 workers (8.0 against 1.6 ms at 1 000 000 nodes, wide), 1.2 times on the scene's moved frame at 8 workers.
  So the DOD backend stays the default (`PRISMLAB_SCENE_BACKEND=dod`).
- Memory is not measured here.
  The index holds per object a slot entity (8 bytes), a parent slot and an index-to-slot entry (4 bytes each), a world matrix (48 bytes) and two flags; the `DepthLevel<L>` tags and the `ParentWorld` component it replaced are gone.
