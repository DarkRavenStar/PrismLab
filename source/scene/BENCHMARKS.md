# source/scene benchmarks

`scene_bench` ([bench/SceneBench.cpp](bench/SceneBench.cpp)) is not a CTest entry.
It measures the transform propagation of the scene tables at 10 000, 100 000 and 1 000 000 nodes.
It runs on the DOD backend, and on the entity store backend with `--backend both`.
Machine and build:

- Intel Core i7-14700KF with 20 cores and 28 logical processors.
- Windows 11.
- MSVC 19.40.33821 Release with `/O2`, engine preset `msvc`.
- Measured on 2026-11-08 with nothing else running.

All times are the best of 7 runs, in milliseconds.

Run (Release):

```
cmake --preset msvc
cmake --build --preset msvc-release --target scene_bench
build/msvc/bin/Release/scene_bench.exe [--repeat N] [--sizes 10000,100000,1000000] [--workers 0,4,8]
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

## DOD tables against the entity store backend (`--backend both`)

Same machine and compiler, 2026-11-08, `scene_bench --repeat 7 --backend both` at `7c2394c`.
`dod` is `SceneBackend::DOD`.
`entities` is `SceneBackend::ENTITIES`. The rows are mirrored into an `EntityScene`, propagated by its schedule and written back ([entities/EntityMirror.h](entities/EntityMirror.h)).
Both give the same world matrices.
The scene tests run on each backend against the same reference.
`BackendSwitchGivesTheSameWorldsAndFallsBackWhenTooDeep` compares the two checksums.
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
  - The reason is that the mirror pushes and writes back every row, and each level is two systems (gather, compose) instead of one pass.
- The entity store backend scales with workers as the DOD one does.
  On the wide shape at 1 000 000 nodes it takes 54 ms serial and 10 ms with 8 workers.
- A structural edit rebuilds the whole mirror.
  It takes 4 to 13 times the DOD flush: 473 against 81 ms at 1 000 000 nodes, flat.
- Scenes deeper than 32 levels run the DOD kernel on the entity store backend, so both columns match.
  The 1000-chain shape at 100 000 and 1 000 000 nodes is such a scene.
- An idle scene costs nothing on either backend.
