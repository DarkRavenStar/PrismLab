# Canvas benchmarks

This page is for anyone checking what the node canvas costs per frame and per pointer test.

## Timing run 2026-12-25

Build preset `msvc-release`.
Machine: Intel Core i7-14700KF (20 cores, 28 threads), 32 GB, Windows 11 Home 10.0.26300, MSVC 19.40.33821.0 (preset msvc-release).
Each value is the median of the runs given for each benchmark.
Numbers are rounded to 3 decimals, to 1 decimal from 1000 up, and a whole number is shown without decimals.
Each table shows the largest sizes only.

### `PrismLabEditorAllocationTests` `--success --test-case=MaterialWarmedRecompileAlmostCallsNoOperatorNew,MaterialValueDragFrameCountsItsOperatorNew`

Command: `Build\MSVC\Bin\Release\PrismLabEditorAllocationTests.exe --success --test-case=MaterialWarmedRecompileAlmostCallsNoOperatorNew,MaterialValueDragFrameCountsItsOperatorNew`; 1 run(s).

| label | median | unit |
|---|---:|---|
| warmed recompile, operator new per frame | 0 | calls |
| drag frame with a new value, operator new per frame | 0 | calls |

### `PrismLabEditorAllocationTests` `--success --test-case=MaterialWarmedRecompileAlmostCallsNoOperatorNew,MaterialValueDragFrameCountsItsOperatorNew`

Command: `Build\MSVC\Bin\Debug\PrismLabEditorAllocationTests.exe --success --test-case=MaterialWarmedRecompileAlmostCallsNoOperatorNew,MaterialValueDragFrameCountsItsOperatorNew`; 1 run(s).

| label | median | unit |
|---|---:|---|
| warmed recompile, operator new per frame | 2 | calls |
| drag frame with a new value, operator new per frame | 4 | calls |

### `EngineUITests` `--test-case=HitGridMicrobenchmarkAt200And2000Nodes,CanvasFrameCostByViewAt200And2000Cards,CanvasLinkedSocketScanAndNodeRowSizeAt2000Cards`

Command: `Build\MSVC\Bin\Release\EngineUITests.exe --test-case=HitGridMicrobenchmarkAt200And2000Nodes,CanvasFrameCostByViewAt200And2000Cards,CanvasLinkedSocketScanAndNodeRowSizeAt2000Cards`; 1 run(s).

| label | median | unit |
|---|---:|---|
| node test, brute force, 2000 nodes | 1838 | ns |
| node test, grid, 2000 nodes | 39.4 | ns |
| node test, speed-up, 2000 nodes | 46.7 | x |
| socket test, brute force, 2000 nodes | 12188.9 | ns |
| socket test, grid, 2000 nodes | 95.5 | ns |
| socket test, speed-up, 2000 nodes | 127.7 | x |
| frame test, brute force, 2000 nodes | 23.5 | ns |
| frame test, grid, 2000 nodes | 5.8 | ns |
| frame test, speed-up, 2000 nodes | 4 | x |
| link test, brute force, 2000 nodes | 102629 | ns |
| link test, grid, 2000 nodes | 634.8 | ns |
| link test, speed-up, 2000 nodes | 161.7 | x |

12 of 37 numbers shown.
