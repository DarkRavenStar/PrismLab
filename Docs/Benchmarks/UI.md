# Canvas benchmarks

This page is for anyone checking what the node canvas costs per frame and per pointer test.

## Timing run 2026-12-21

Commit `c787bc53ea`, build preset `msvc-release`.
Machine: Intel Core i7-14700KF (20 cores, 28 threads), 32 GB, Windows 11 Home 10.0.26300, MSVC 19.40.33821.0 (preset msvc-release).
The new column is the median of the runs given for each benchmark; the old column is the value the page held before, or - when it held none.
Numbers are rounded to 3 decimals, to 1 decimal from 1000 up, and a whole number is shown without decimals.
Each table shows the largest sizes only; the [full table of this run](Timing_2026-12-21.md) lists every number.

### `prismlab_editor_allocation_tests` `--success --test-case=MaterialWarmedRecompileAlmostCallsNoOperatorNew,MaterialValueDragFrameCountsItsOperatorNew`

Command: `build\msvc\bin\Release\prismlab_editor_allocation_tests.exe --success --test-case=MaterialWarmedRecompileAlmostCallsNoOperatorNew,MaterialValueDragFrameCountsItsOperatorNew`; 1 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| warmed recompile, operator new per frame | - | 0 | calls |
| drag frame with a new value, operator new per frame | - | 11 | calls |

### `prismlab_editor_allocation_tests` `--success --test-case=MaterialWarmedRecompileAlmostCallsNoOperatorNew,MaterialValueDragFrameCountsItsOperatorNew`

Command: `build\msvc\bin\Debug\prismlab_editor_allocation_tests.exe --success --test-case=MaterialWarmedRecompileAlmostCallsNoOperatorNew,MaterialValueDragFrameCountsItsOperatorNew`; 1 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| warmed recompile, operator new per frame | - | 2 | calls |
| drag frame with a new value, operator new per frame | - | 19 | calls |

### `engine_ui_tests` `--test-case=HitGridMicrobenchmarkAt200And2000Nodes,CanvasFrameCostByViewAt200And2000Cards,CanvasLinkedSocketScanAndNodeRowSizeAt2000Cards`

Command: `build\msvc\bin\Release\engine_ui_tests.exe --test-case=HitGridMicrobenchmarkAt200And2000Nodes,CanvasFrameCostByViewAt200And2000Cards,CanvasLinkedSocketScanAndNodeRowSizeAt2000Cards`; 1 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| node test, brute force, 2000 nodes | - | 1765.4 | ns |
| node test, grid, 2000 nodes | - | 37.9 | ns |
| node test, speed-up, 2000 nodes | - | 46.6 | x |
| socket test, brute force, 2000 nodes | - | 14441.8 | ns |
| socket test, grid, 2000 nodes | - | 99.8 | ns |
| socket test, speed-up, 2000 nodes | - | 144.7 | x |
| frame test, brute force, 2000 nodes | - | 21 | ns |
| frame test, grid, 2000 nodes | - | 5.9 | ns |
| frame test, speed-up, 2000 nodes | - | 3.6 | x |
| link test, brute force, 2000 nodes | - | 101542.9 | ns |
| link test, grid, 2000 nodes | - | 627.6 | ns |
| link test, speed-up, 2000 nodes | - | 161.8 | x |

12 of 37 numbers shown.
