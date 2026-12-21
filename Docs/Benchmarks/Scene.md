# Source/Scene benchmarks

This page is for anyone who changes the scene tables or the transform propagation and wants the cost per node count, worker count and tree shape.
It says how to run the benchmark first, then gives the measured numbers.

`prismlab_scene_propagation_bench` ([Bench/SceneBench.cpp](../../Source/Scene/Bench/SceneBench.cpp)) is not a CTest entry.
It measures the transform propagation of the scene tables at 10 000, 100 000 and 1 000 000 nodes.
It prints three parts: 1 is `UpdateTransforms` (first table below), 2 is how the parent matrix is found (second table) and 3 is a structural edit (one node created and destroyed, each followed by `UpdateTransforms`); this page records parts 1 and 2.
Machine and build:

- Intel Core i7-14700KF with 20 cores and 28 logical processors.
- Windows 11.
- MSVC 19.40.33821 Release with `/O2`, engine preset `msvc`.
- Measured on 2026-11-08 with nothing else running.

All times are the best of 7 runs, in milliseconds.

Run (Release):

```
cmake --preset msvc -DENGINE_SCENE_BENCH=ON
cmake --build --preset msvc-release --target prismlab_scene_propagation_bench
build/msvc/bin/Release/prismlab_scene_propagation_bench.exe [--repeat N] [--sizes 10000,100000,1000000] [--workers 0,4,8]
```

`--workers` takes worker counts, and 0 is one of them: the job system then runs inline.
Left out, it is `0,4,8`.

## Transform propagation (`UpdateTransforms`)

- `full` = every row dirty.
- `sparse` = 1 percent of the rows edited.
- `idle` = nothing edited.
  It is 0.000 ms for every case, so it is not listed.
- `serial` is the single-threaded reference.
- `0w`, `4w` and `8w` use the job system with that many workers. `0w` runs inline.

Earlier measurement (2026-11-08; the table entered this page with commit `807d3742`).
The run of 2026-12-21 is in [Timing run 2026-12-21](#timing-run-2026-12-21) at the end of this page; where it measures the same rows, its numbers are the current ones.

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
  Every level has 1000 rows, under the 4096-row threshold, so it runs on the calling thread (`PARALLEL_LEVEL_MIN_ROWS`, see [Scene.md](../Modules/Scene.md)); workers cannot help.
  It takes 8.9 ms in every column.
- An idle scene costs nothing.

The table was recorded on 2026-11-08 and entered this page with commit `807d3742`; the page does not record which build was measured.
A recording of the same bench on 2026-12-21 (Intel Core i7-14700KF, MSVC 19.40.33821 Release) is close to this table at 1,000,000 nodes with 8 workers (flat 1.948 ms, wide 1.938 ms within 3 %; narrow 2.161 ms, 10 % higher) and 24 % below it for the flat 100,000-node case (0.061 ms).
The rows measured again on 2026-12-21 (commit `4c7210dce0`) are in [Timing_2026-12-21.md](Timing_2026-12-21.md).
The second table below is Part 2 of the bench, a different measurement, and is not comparable with either.

## How the parent matrix is found (full recompute)

The same level-by-level kernel finds the parent four ways:

- `row` is the parent row index.
  This is the layout in use.
- `slot` is the parent slot of a handle, one extra indirection.
- `handle` is the parent handle checked against the slot's generation.
- `walk` uses no level order.
  Each node walks to its root.

All four give the same matrices.
`n/a` in the table: the benchmark does not run `walk` for 1000 chains above 100 000 nodes.

Earlier measurement (2026-11-08; the table entered this page with commit `807d3742`).
The run of 2026-12-21 is in [Timing run 2026-12-21](#timing-run-2026-12-21) at the end of this page; where it measures the same rows, its numbers are the current ones.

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

The table was recorded on 2026-11-08 (the build is not recorded).

## Memory per scene row

Computed from the element sizes of `SceneTables` and `SceneRuntime` in [Scene.h](../../Source/Scene/Scene.h), not measured at run time.
`std::string` is 32 bytes in 64-bit MSVC Release and libstdc++ builds; text too long for its inline buffer is on the heap and not counted.
Vectors can hold more capacity than the rows in use.

| columns | bytes per row |
|---|---:|
| saved: `m_Names` (`std::string`) | 32 |
| saved: `m_Locals` (`LocalTransformComponent`, 10 `f32`) | 40 |
| saved: `m_Parents`, `m_ModelInstances`, `m_SourceNodes` (`u32` each) | 12 |
| saved: `m_IsVisible` | 1 |
| runtime: `m_Worlds` (`core::Affine`, 12 `f32`) | 48 |
| runtime: `m_Slots`, `m_Depths` (`u32` each) | 8 |
| runtime: `m_LocalDirty`, `m_WorldChanged`, `m_IsShown`, `m_IsSelected`, `m_IsDead` (`u8` each) | 5 |
| per handle slot: `m_SlotRows`, `m_SlotGenerations` (`u32` each) | 8 |
| total | 154 |

At 100,000 rows that is 15.4 MB (1 MB = 1,000,000 bytes).
Not included: `m_LevelStarts` (4 bytes per level), the list of free slots, the scratch columns of the structure flush (`m_ScratchNames`, `m_ScratchLocals`, `m_ScratchWorlds` and others: they take the capacity of one row of names, locals and worlds, 120 B per row, once a flush has run), the undo history.

## Timing run 2026-12-21

Commit `c787bc53ea`, build preset `msvc-release`.
Machine: Intel Core i7-14700KF (20 cores, 28 threads), 32 GB, Windows 11 Home 10.0.26300, MSVC 19.40.33821.0 (preset msvc-release).
The new column is the median of the runs given for each benchmark; the old column is the value the page held before, or - when it held none.
Numbers are rounded to 3 decimals, to 1 decimal from 1000 up, and a whole number is shown without decimals.
Each table shows the largest sizes only; the [full table of this run](Timing_2026-12-21.md) lists every number.

### `prismlab_scene_permute_bench` `--repeat 7 --sizes 1000,10000,100000,1000000 --workers 1,3,7`

Command: `build\msvc\bin\Release\prismlab_scene_permute_bench.exe --repeat 7 --sizes 1000,10000,100000,1000000 --workers 1,3,7`; 1 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| rows 1000000: element bytes (#1) | - | 4 | bytes |
| chunked, 7 workers (#1) | - | 0 | ms |
| chunked, 7 workers (#2) | - | 0 | ms |
| chunked, 7 workers (#3) | - | 0.004 | ms |
| chunked, 7 workers (#4) | - | 0.006 | ms |
| chunked, 7 workers (#5) | - | 0.047 | ms |
| chunked, 7 workers (#6) | - | 0.107 | ms |
| chunked, 7 workers (#7) | - | 0.308 | ms |
| chunked, 7 workers (#8) | - | 0.351 | ms |
| chunked, 7 workers (#9) | - | 0.001 | ms |
| chunked, 7 workers (#10) | - | 0.001 | ms |
| chunked, 7 workers (#11) | - | 0.006 | ms |

12 of 144 numbers shown.

### `prismlab_scene_propagation_bench` `--sizes 10000,100000 --repeat 5 --workers 4`

Command: `build\msvc\bin\Release\prismlab_scene_propagation_bench.exe --sizes 10000,100000 --repeat 5 --workers 4`; 1 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| UpdateTransforms flat, 100000 nodes, serial full | 0.348 | 0.347 | ms |
| UpdateTransforms wide (x16), 100000 nodes, serial full | 0.870 | 0.866 | ms |
| UpdateTransforms narrow (x2), 100000 nodes, serial full | 0.876 | 0.868 | ms |
| UpdateTransforms 1000 chains, 100000 nodes, serial full | 0.868 | 0.865 | ms |
| UpdateTransforms flat, 100000 nodes, 4 workers full | 0.077 | 0.08 | ms |
| UpdateTransforms wide (x16), 100000 nodes, 4 workers full | 0.211 | 0.207 | ms |
| UpdateTransforms narrow (x2), 100000 nodes, 4 workers full | 0.276 | 0.27 | ms |
| UpdateTransforms 1000 chains, 100000 nodes, 4 workers full | 0.873 | 0.867 | ms |
| UpdateTransforms flat, 100000 nodes, 4 workers sparse | 0.046 | 0.047 | ms |
| UpdateTransforms wide (x16), 100000 nodes, 4 workers sparse | 0.060 | 0.06 | ms |
| UpdateTransforms narrow (x2), 100000 nodes, 4 workers sparse | 0.085 | 0.086 | ms |
| UpdateTransforms 1000 chains, 100000 nodes, 4 workers sparse | 0.433 | 0.439 | ms |

12 of 52 numbers shown.

### `prismlab_scene_propagation_bench` `--sizes 10000,100000,1000000 --repeat 7`

Command: `build\msvc\bin\Release\prismlab_scene_propagation_bench.exe --sizes 10000,100000,1000000 --repeat 7`; 3 run(s).
Measured on commit `4c7210dce0`.

| label | old | new | unit |
|---|---:|---:|---|
| UpdateTransforms flat, 1000000 nodes, serial full | 4.885 | 4.941 | ms |
| UpdateTransforms wide (x16), 1000000 nodes, serial full | 8.962 | 9.249 | ms |
| UpdateTransforms narrow (x2), 1000000 nodes, serial full | 8.956 | 9.159 | ms |
| UpdateTransforms 1000 chains, 1000000 nodes, serial full | 8.957 | 9.154 | ms |
| UpdateTransforms flat, 1000000 nodes, 8 workers full | 1.896 | 1.693 | ms |
| UpdateTransforms wide (x16), 1000000 nodes, 8 workers full | 1.990 | 1.938 | ms |
| UpdateTransforms narrow (x2), 1000000 nodes, 8 workers full | 1.971 | 1.899 | ms |
| UpdateTransforms 1000 chains, 1000000 nodes, 8 workers full | 8.940 | 9.042 | ms |
| UpdateTransforms flat, 1000000 nodes, 8 workers sparse | 0.359 | 0.485 | ms |
| UpdateTransforms wide (x16), 1000000 nodes, 8 workers sparse | 2.520 | 2.888 | ms |
| UpdateTransforms narrow (x2), 1000000 nodes, 8 workers sparse | 2.712 | 3.095 | ms |
| UpdateTransforms 1000 chains, 1000000 nodes, 8 workers sparse | 8.870 | 9.416 | ms |

12 of 203 numbers shown.
