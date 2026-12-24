# Performance

This page is for anyone who wants to know how fast PrismLab is today and how much memory it takes.
It holds one current figure per question, each with its unit and the way to measure it again.
The module pages under [Benchmarks](Benchmarks/README.md) explain the design variants that were compared and the method of each benchmark.

## The machine

Unless a line says otherwise, the figures were measured on 2026-12-21 on:

- Intel Core i7-14700KF (8 performance and 12 efficiency cores, 28 threads), 32 GB of memory;
- NVIDIA GeForce RTX 4070 with 12 GB (driver 610.88);
- Windows 11 Home, MSVC 19.40.33821, Release build unless the line says Debug.

Phone figures are from a Google Pixel 6 Pro (Mali-G78) with Android 16.
"Not measured" means that no measurement exists; no figure on this page is estimated.

The programs named below are in `build/msvc/bin/Release/` after:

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
| time of one piece of code | the benchmark programs (`*_bench`) | built in, [Benchmarks](Benchmarks/README.md) |
| build and test time | `Tools/Check.py` | built in |
| frame, CPU and GPU time of the renderer | `prismlab_render --scene stress` (GPU timestamps) | built in |
| frame time of the editor | `--report-timing`, the Performance tab | built in |
| time per zone and per job, as a timeline | Tracy | client built in, viewer separate |
| time per zone, as a table | `--zone-summary FILE` | built in |
| heap calls in one frame | the allocation tests (`*AllocationTests.cpp`) | built in |
| cache-line layout and padding | `prismlab_cli --cache-lines`, `Tools/StructLayout.py` | built in |
| false sharing between cores | `engine_jobs_false_sharing_bench` | built in |
| functions that take the most CPU time | Intel VTune Profiler (hotspots, software sampling) | separate |
| cache misses, simulated | DynamoRIO `drcachesim` | separate |
| time and hardware metrics of each GPU pass | NVIDIA Nsight Graphics (GPU Trace) | separate |
| draws, dispatches and barriers of one frame | RenderDoc, with `prismlab_render --renderdoc-capture` | option built in, RenderDoc separate |
| peak memory of a process | Windows process memory counters | part of Windows |
| graphics memory of a process | Windows `GPU Process Memory` counters | part of Windows |
| graphics memory of the whole card | `nvidia-smi` | part of the NVIDIA driver |

On the Android phone:

| Question | Tool |
|---|---|
| CPU and GPU time per frame | `prismlab_render` in the app (GPU timestamps) |
| memory | `adb shell dumpsys meminfo` |
| battery level and temperature | `adb shell dumpsys battery` |

Not measured with any tool so far: hardware cache-miss counters of the CPU, and the hardware counters of the phone's GPU.
How to record a Tracy capture or a zone table is in [RUNNING.md](RUNNING.md#profiling).

## Build time

Clean configure and build of every target, and the test run where one was made.
Measure with `python -I Tools/Check.py --compilers all --require gpu,dxc,extension`.

| Preset | Configure (s) | Build (s) | Tests (s) |
|---|---:|---:|---:|
| `msvc` Release | 8.5 | 94.8 | not measured |
| `msvc` Debug | 8.0 | 94.3 | 488.4 |
| `clang` (Windows, Debug) | 7.4 | 94.9 | 306.4 |
| `clang-cl` (Debug) | 8.1 | 103.3 | 363.5 |
| `window` (MinGW GCC, Debug) | 4.8 | 190.8 | 399.3 |
| `linux-gcc` (WSL) | 15.2 | 159.4 | 253.1 |
| `linux-clang` (WSL) | 14.6 | 170.9 | 211.6 |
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
| lower, optimise and write HLSL, 20 nodes | 0.012 ms | `prismlab_material_bench` |
| the same, 200 nodes | 0.076 ms | `prismlab_material_bench` |
| the same, 2,000 nodes | 0.748 ms | `prismlab_material_bench` |
| DXC in process, one 200-node shader to DXIL (2026-11-08) | 22.9 ms | `prismlab_material_dxc_bench` |
| DXC in process, one 200-node shader to SPIR-V (2026-11-08) | 31.5 ms | `prismlab_material_dxc_bench` |

## Memory

Editor and renderer on the stress scene at 1920x1080, median of 5 runs, on the released sources.

| Process | Peak working set (MiB) | Rise in graphics memory, whole card (MiB) |
|---|---:|---:|
| `prismlab_editor`, stress scene | 302 | 85 |
| `prismlab_render`, 100,000 instances | 163 | 85 |

Video memory of the editor alone, one run each, from the Windows `GPU Process Memory` counters:

| Renderer and scene | Dedicated (MiB) | Shared, steady / peak (MiB) |
|---|---:|---:|
| native Vulkan, default scene | 126 | 61 / 61 |
| native Vulkan, stress scene | 123 | 61 / 69 |
| SDL GPU (Direct3D 12), default scene | 79 | 103 / 103 |
| SDL GPU (Direct3D 12), stress scene | 80 | 108 / 108 |

Textures:
the four 1K textures of the SciFiHelmet model take 5.3 MiB as BC7 and 21.3 MiB as RGBA8 (`prismlab_texture_codec_bench`).

Heap calls while editing a material (`prismlab_editor_allocation_tests`):
a warmed-up recompile makes 0 `operator new` calls in a frame, and a frame that drags a value to a new number makes 11.

On the phone the editor, in a Debug build, holds 275 MiB (PSS), with no growth over 5 minutes.

## Frame time

### Editor

Stress scene at 1920x1080 on the SDL GPU renderer with the frame limit off, on the released sources.

| Measure | Time (ms) |
|---|---:|
| first lit frame | 81 |
| steady frame, median | 4.9 |

Limited to four cores of the same machine, the steady frame took 3.6 ms on four performance cores and 5.6 ms on four efficiency cores, and the first frame 93 ms and 155 ms; with all cores, that run gave 5.3 ms and 66 ms.
The graphics card stayed the RTX 4070, so this is not a figure for a low-end PC.

### Renderer: scene size, draw calls, CPU and GPU time

`prismlab_render --backend vulkan --scene stress --instances N --frames 300 --size 1920x1080 --cull cpu` (or `gpu`).
Times are medians per frame.

| Instances | Visible | Triangles drawn | Culling on | Draw calls | CPU (ms) | GPU (ms) |
|---:|---:|---:|---|---:|---:|---:|
| 10,000 | 2,279 | 643,414 | CPU | 5 | 0.051 | 0.158 |
| 10,000 | 2,279 | 643,414 | GPU | 1 | 0.024 | 0.230 |
| 100,000 | 21,814 | 6,301,404 | CPU | 5 | 0.283 | 0.739 |
| 100,000 | 21,814 | 6,301,404 | GPU | 1 | 0.030 | 0.889 |
| 400,000 | 89,725 | 25,962,914 | CPU | 5 | 0.900 | 2.455 |
| 400,000 | 89,725 | 25,962,914 | GPU | 1 | 0.055 | 2.883 |

With culling on the GPU the one draw call is an indirect call whose draws the GPU writes.

On the phone, a Release build on native Vulkan draws 10,000 copies of the textured SciFiHelmet model under the studio environment at 1280x720: 2,495 visible and 5,300,228 triangles, not the scene of the table above.
Culling on the GPU takes 0.14 ms of CPU and 41.0 ms of GPU time per frame there, and culling on the CPU 1.23 ms and 41.1 ms.

### Model viewer

- 100 spheres in 25 materials with shadows draw with 27 draw calls (asserted by `prismlab_render_renderer_gpu_tests`).
- Sharing the rendered texture with the interface, without a CPU read-back, takes 0.66 ms per frame at 512x512 and 0.67 ms at 1024x1024 (`--renderer gpu`, measured once on 2026-12-05; no program in the tree repeats it).

## CPU work

| Work | Time | Measure with |
|---|---:|---|
| frame preparation of 100,000 instances (cull, draw items, sort), 8 workers | 0.245 ms | `prismlab_render_dod_parallel_bench` |
| draw lists for 100,000 draws | 0.93 ms | `prismlab_viewer_prepare_bench` |
| instanced batches for 100,000 draws | 2.66 ms | `prismlab_viewer_prepare_bench` |
| frame graph compile, 64 passes, no `operator new` call | 0.009 ms | `prismlab_material_allocator_bench` |
| transforms of 1,000,000 scene nodes, wide tree, one thread | 9.2 ms | `prismlab_scene_propagation_bench` (configure with `-DENGINE_SCENE_BENCH=ON`) |
| the same, 8 workers | 1.9 ms | `prismlab_scene_propagation_bench` |
| transforms of 1,000,000 nodes in 1,000 chains, 8 workers | 9.0 ms | `prismlab_scene_propagation_bench` |

## Job system

| Measure | Value | Measure with |
|---|---:|---|
| synthetic frame of jobs, 28 threads, median | 3.31 ms | `engine_jobs_frame_bench` |
| jobs per second in that run | 42,259 | `engine_jobs_frame_bench` |
| the same frame, 4 threads, median / 99th percentile | 6.14 / 8.28 ms | `engine_jobs_frame_bench --threads 4` |
| 8 jobs submitted and waited for, back to back, median | 1.4 us | `engine_jobs_burst_bench` |
| 64 jobs, back to back, median | 10.5 us | `engine_jobs_burst_bench` |
| cost of one tiny job, 7 workers (2026-12-05) | 162.6 ns | `jobs_bench` |
| cost of one `ParallelFor` chunk, 7 workers (2026-12-05) | 17.3 ns | `jobs_bench` |

On four efficiency cores the same frame has a 99th percentile of 20.7 to 26.5 ms, above the 16.7 ms of 60 frames per second.

## Cache behaviour

### Layout of the GPU rows

`prismlab_cli --cache-lines all`, 64-byte lines.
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

Time of one atomic increment when each thread has its own counter, threads pinned to performance cores (measured 2026-11-08):

| Threads | Counters 8 bytes apart (ns) | 64 bytes apart (ns) |
|---:|---:|---:|
| 2 | 10.44 | 3.75 |
| 4 | 26.93 | 3.61 |
| 8 | 66.43 | 6.65 |

### Hardware counters

Cache misses, branch misses and memory bandwidth: not measured.
