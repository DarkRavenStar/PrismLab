# Performance

This page is for anyone who wants to know how fast PrismLab is today and how much memory it takes.
It holds one current figure per question, each with its unit and the way to measure it again.
The module pages under [Benchmarks](Benchmarks/README.md) explain the design variants that were compared and the method of each benchmark.

## The machine

Unless a line says otherwise, the figures were measured on 2026-12-25 on:

- Intel Core i7-14700KF (8 performance and 12 efficiency cores, 28 threads), 32 GB of memory;
- NVIDIA GeForce RTX 4070 with 12 GB (driver 610.88);
- Windows 11 Home, MSVC 19.40.33821, Release build unless the line says Debug.

Phone figures are from a Google Pixel 6 Pro (Mali-G78) with Android 16.
"Not measured" means that no measurement exists; no figure on this page is estimated.

The programs named below are in `Build/MSVC/Bin/Release/` after:

```powershell
cmake --preset msvc
```

```powershell
cmake --build --preset msvc-release
```

The two `cmake` commands need the Visual Studio environment ([BUILDING.md](BUILDING.md#when-windows-needs-the-visual-studio-environment)).

## Tools used to measure

The tools that have measured PrismLab, by question.
"Built in" means that the program or the repository holds it; the others are installed separately and are not needed to build or run PrismLab.

| Question | Tool | Where |
|---|---|---|
| time of one piece of code | the benchmark programs (`*Bench`) | built in, [Benchmarks](Benchmarks/README.md) |
| build and test time | `Tools/Check.py` | built in |
| frame, CPU and GPU time of the renderer | `PrismLabRender --scene stress` (GPU timestamps) | built in |
| frame time of the editor | `--report-timing`, the Performance tab | built in |
| time per zone and per job, as a timeline | Tracy | client built in, viewer separate |
| time per zone, as a table | `--zone-summary FILE` | built in |
| heap calls in one frame | the allocation tests (`*AllocationTests.cpp`) | built in |
| cache-line layout and padding | `PrismLabCLI --cache-lines`, `Tools/StructLayout.py` | built in |
| false sharing between cores | `EngineJobsFalseSharingBench` | built in |
| functions that take the most CPU time | Intel VTune Profiler (hotspots, software sampling) | separate |
| cache misses, simulated | DynamoRIO `drcachesim` | separate |
| time and hardware metrics of each GPU pass | NVIDIA Nsight Graphics (GPU Trace) | separate |
| draws, dispatches and barriers of one frame | RenderDoc, with `PrismLabRender --renderdoc-capture` | option built in, RenderDoc separate |
| peak memory of a process | Windows process memory counters | part of Windows |
| graphics memory of a process | Windows `GPU Process Memory` counters | part of Windows |
| graphics memory of the whole card | `nvidia-smi` | part of the NVIDIA driver |

On the Android phone:

| Question | Tool |
|---|---|
| CPU and GPU time per frame | `PrismLabRender` in the app (GPU timestamps) |
| memory | `adb shell dumpsys meminfo` |
| battery level and temperature | `adb shell dumpsys battery` |

Not measured with any tool so far: hardware cache-miss counters of the CPU, and the hardware counters of the phone's GPU.
How to record a Tracy capture or a zone table is in [RUNNING.md](RUNNING.md#profiling).

## Build time

Clean configure and build of every target, one preset after the other with nothing else running.
The tests ran with several presets side by side, so alone they are faster.
The Android and OpenHarmony rows are from 2026-12-21.
Measure with `python -I Tools/Check.py --compilers all --require gpu,dxc,extension`.

| Preset | Configure (s) | Build (s) | Tests (s) |
|---|---:|---:|---:|
| `msvc` Release | 3.8 | 52.9 | not measured |
| `msvc` Debug | 3.8 | 35.5 | 659.6 |
| `clang` (Windows, Debug) | 3.9 | 34.8 | 517.0 |
| `clang-cl` (Debug) | 4.5 | 35.2 | 551.4 |
| `window` (MinGW GCC, Debug) | 2.4 | 83.6 | 572.0 |
| `linux-gcc` (WSL) | 12.1 | 251.8 | 303.1 |
| `linux-clang` (WSL) | 11.9 | 207.7 | 223.2 |
| `android-arm64` | 1.5 | 33.3 | not run |
| `android-x86_64` | 1.3 | 45.4 | not run |
| `ohos-arm64` | 1.5 | 24.6 | not run |
| `ohos-x86_64` | 1.4 | 22.2 | not run |

## Compile time

Incremental rebuild of the `msvc` Release build with 4 parallel compiles (measured 2026-12-18).
Measure by changing the file and timing `cmake --build --preset msvc-release --parallel 4`.

| Change | Time (s) |
|---|---:|
| nothing | 2.8 |
| one leaf source file (`Source/UI/Canvas.cpp`) | 4.2 |
| a header that 24 files include (`Source/Core/Math.h`) | 60 |

Material graphs compile while the editor runs:

| Step | Time | Measure with |
|---|---:|---|
| lower, optimise and write HLSL, 20 nodes | 0.012 ms | `PrismLabMaterialBench` |
| the same, 200 nodes | 0.076 ms | `PrismLabMaterialBench` |
| the same, 2,000 nodes | 0.794 ms | `PrismLabMaterialBench` |
| DXC in process, one 200-node shader to DXIL (2026-11-08) | 22.9 ms | `PrismLabMaterialDXCBench` |
| DXC in process, one 200-node shader to SPIR-V (2026-11-08) | 31.5 ms | `PrismLabMaterialDXCBench` |

## Memory

Editor and renderer on the stress scene at 1920x1080, median of 5 runs (measured 2026-12-21).

| Process | Peak working set (MiB) | Rise in graphics memory, whole card (MiB) |
|---|---:|---:|
| `PrismLabEditor`, stress scene | 302 | 85 |
| `PrismLabRender`, 100,000 instances | 163 | 85 |

Video memory of the editor alone, one run each (measured 2026-12-21), from the Windows `GPU Process Memory` counters:

| Renderer and scene | Dedicated (MiB) | Shared, steady / peak (MiB) |
|---|---:|---:|
| native Vulkan, default scene | 126 | 61 / 61 |
| native Vulkan, stress scene | 123 | 61 / 69 |
| SDL GPU (Direct3D 12), default scene | 79 | 103 / 103 |
| SDL GPU (Direct3D 12), stress scene | 80 | 108 / 108 |

Textures:
the four 1K textures of the SciFiHelmet model take 5.3 MiB as BC7 and 21.3 MiB as RGBA8 (`PrismLabTextureCodecBench`).

Heap calls while editing a material (`PrismLabEditorAllocationTests`):
a warmed-up recompile makes 0 `operator new` calls in a frame, and a frame that drags a value to a new number makes 11.

On the phone the editor, in a Debug build, holds 275 MiB (PSS), with no growth over 5 minutes.

## Frame time

### Editor

Stress scene at 1920x1080 on the SDL GPU renderer with the frame limit off.

| Measure | Time (ms) |
|---|---:|
| first lit frame | 57 |
| steady frame, median | 3.0 |

Limited to four cores of the same machine, the steady frame took 2.9 ms on four performance cores and 4.9 ms on four efficiency cores, and the first frame 90 ms and 156 ms.
The graphics card stayed the RTX 4070, so this is not a figure for a low-end PC.

### Renderer: scene size, draw calls, CPU and GPU time

`PrismLabRender --backend vulkan --scene stress --instances N --frames 300 --size 1920x1080 --cull cpu` (or `gpu`).
Times are medians per frame.

| Instances | Visible | Triangles drawn | Culling on | Draw calls | CPU (ms) | GPU (ms) |
|---:|---:|---:|---|---:|---:|---:|
| 10,000 | 2,279 | 643,414 | CPU | 5 | 0.050 | 0.169 |
| 10,000 | 2,279 | 643,414 | GPU | 1 | 0.022 | 0.231 |
| 100,000 | 21,814 | 6,301,404 | CPU | 5 | 0.265 | 0.853 |
| 100,000 | 21,814 | 6,301,404 | GPU | 1 | 0.025 | 0.943 |
| 400,000 | 89,725 | 25,962,914 | CPU | 5 | 0.870 | 2.930 |
| 400,000 | 89,725 | 25,962,914 | GPU | 1 | 0.036 | 3.124 |

With culling on the GPU the one draw call is an indirect call whose draws the GPU writes.

On the phone, a Release build on native Vulkan draws 10,000 copies of the textured SciFiHelmet model under the studio environment at 1280x720: 2,495 visible and 5,300,228 triangles, not the scene of the table above.
Culling on the GPU takes 0.14 ms of CPU and 41.0 ms of GPU time per frame there, and culling on the CPU 1.23 ms and 41.1 ms.

### Model viewer

- 100 spheres in 25 materials with shadows draw with 27 draw calls (asserted by `PrismLabRenderRendererGPUTests`).

## CPU work

| Work | Time | Measure with |
|---|---:|---|
| frame preparation of 100,000 instances (cull, draw items, sort), 8 workers | 0.279 ms | `PrismLabRenderDODParallelBench` |
| draw lists for 100,000 draws | 0.96 ms | `PrismLabViewerPrepareBench` |
| instanced batches for 100,000 draws | 3.07 ms | `PrismLabViewerPrepareBench` |
| frame graph compile, 64 passes, no `operator new` call | 0.010 ms | `PrismLabMaterialAllocatorBench` |
| transforms of 1,000,000 scene nodes, wide tree, one thread | 9.0 ms | `PrismLabScenePropagationBench` (configure with `-DENGINE_SCENE_BENCH=ON`) |
| the same, 8 workers | 1.7 ms | `PrismLabScenePropagationBench` |
| transforms of 1,000,000 nodes in 1,000 chains, 8 workers | 9.1 ms | `PrismLabScenePropagationBench` |

## Job system

| Measure | Value | Measure with |
|---|---:|---|
| synthetic frame of jobs, 28 threads, median | 3.31 ms | `EngineJobsFrameBench` |
| jobs per second in that run | 42,261 | `EngineJobsFrameBench` |
| the same frame, 4 threads, median / 99th percentile | 6.05 / 7.95 ms | `EngineJobsFrameBench --threads 4` |
| 8 jobs submitted and waited for, back to back, median | 1.2 us | `EngineJobsBurstBench` |
| 64 jobs, back to back, median | 10.8 us | `EngineJobsBurstBench` |
| cost of one tiny job, 7 workers (2026-12-05) | 162.6 ns | `JobsBench` |
| cost of one `ParallelFor` chunk, 7 workers (2026-12-05) | 17.3 ns | `JobsBench` |

On four efficiency cores the same frame has a 99th percentile of 20.7 to 26.5 ms, above the 16.7 ms of 60 frames per second.

## Cache behaviour

### Layout of the GPU rows

`PrismLabCLI --cache-lines all`, 64-byte lines.
"Straddling" counts rows that touch more lines than their size needs.

| Struct | Row (B) | Rows per line | Straddling (%) |
|---|---:|---:|---:|
| `render::InstanceGPU` | 64 | 1.00 | 0 |
| `render::InstancePackedGPU` | 32 | 2.00 | 0 |
| `render::CullRecordGPU` | 32 | 2.00 | 0 |
| `render::MaterialGPU` | 80 | 0.80 (2 lines per row) | 0 |
| `render::MeshRecordGPU` | 64 | 1.00 | 0 |
| `render::ModelTextureSlot` | 32 | 2.00 | 0 |

### False sharing

Time of one atomic increment when each thread has its own counter, threads pinned to performance cores (measured 2026-12-25):

| Threads | Counters 8 bytes apart (ns) | 64 bytes apart (ns) |
|---:|---:|---:|
| 2 | 12.08 | 3.35 |
| 4 | 25.07 | 3.36 |
| 8 | 52.30 | 3.35 |

### Hardware counters

Cache misses, branch misses and memory bandwidth: not measured.
