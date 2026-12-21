# PrismLab benchmarks

This page is for anyone who wants the headline performance numbers, or who wants to check a number quoted in another page.
It collects one table per area.
The per-module pages have the method, the variants and the reading of each table, and the command that reproduces it.

How to read the numbers:

- Every number is from a Release benchmark executable of this repository (MSVC 19.40.33821, Release `/O2`, Windows x64, RTX 4070), measured on the date given with each table (2026-12-05 for the tables without a date) and run with nothing else on the machine.
- Each table names its benchmark executable and source file; build it in Release with `cmake --build --preset msvc-release --target <executable>` and run `build/msvc/bin/Release/<executable>`; the scene benchmark needs `cmake --preset msvc -DENGINE_SCENE_BENCH=ON` first, and `engine_core_simd_math_bench` needs `-DENGINE_CORE_BENCH=ON`.
- A table or row marked Unverified has no benchmark source in the tree that reproduces it.
- Later commits are not re-measured (the figures dated 2026-12-21 are from the release-candidate build), so a struct size or a time can differ today.
- Warm-up and repeat counts are given with each table (for example 3 warm-up frames and the median of 200 in Render.md); the GPU driver version is recorded only for the native Vulkan table in [Render.md](Render.md#native-vulkan-against-sdl-gpu).

Per-module pages:

- [Core.md](Core.md): allocators, SIMD math, string ids, logging, containers.
- [Jobs.md](Jobs.md): the job-system variants and the defaults that follow.
- [Material.md](Material.md): DXC child process against in-process compiles.
- [Render.md](Render.md): CPU frame preparation, GPU frames, culling, backends.
- [Scene.md](Scene.md): transform propagation.

## At a glance

| Area | Measure | Now | Before | Change | Verdict |
|---|---|---:|---:|---:|---|
| Build time | Clean Windows Release build (`msvc-rel`) | 94.8 s | not compared | — | not compared |
| Compile time | Incremental rebuild after `Core/Math.h` edit | not measured | 60 s (18 Dec 2026) | — | not measured |
| Compile time | 2,000-node material compile (CPU) | 0.748 ms | 1.437 ms (20 Dec 2026) | -0.689 ms | BETTER |
| Memory | Desktop process CPU heap (RSS / working set) | not measured | not measured | — | not measured |
| Memory | Android editor 5-minute soak PSS (Pixel 6 Pro) | 275.1 MiB | 275.2 MiB (start of soak) | -0.07 MiB | SAME |
| CPU time | Viewer draw-batch prep (100,000 draws) | 2,663.8 µs | 3,135.6 µs (20 Dec 2026) | -471.8 µs | BETTER |
| CPU time | Stress scene, 400,000 instances (CPU cull) | 0.924 ms | 0.950 ms (18 Dec 2026) | -0.026 ms | SAME |
| GPU time | Stress scene, 400,000 instances, GPU cull (two runs) | 2.88 ms | 2.55 ms (18 Dec 2026) | +0.34 ms | WORSE |
| GPU memory | Desktop VRAM footprint | not measured | not measured | — | not measured |
| Cache layout | `MaterialGPU` struct size (64 B lines) | 80 B | 32 B (earlier layout) | +48 B | WORSE |
| Cache layout | Hardware cache-miss counters | not measured | not measured | — | not measured |

Desktop numbers are from a Release build (`/O2`, MSVC 19.40.33821, Windows x64) measured on an Intel Core i7-14700KF with an RTX 4070 on 21 Dec 2026.
The mobile memory soak was measured on a Pixel 6 Pro running Android 16 on the same date, and the clean Release build time is not compared with 18 Dec 2026 because the two runs used different job counts.
Details: [Build time](#build--verification-matrix), [Compile time](#material-compiler--shader-service), [Memory](#allocators--frame-graph), [CPU time](#renderer--gpu-display), [GPU time](#renderer--gpu-display), [Cache layout](#cache-line-layout-audit) (incremental header-edit rebuilds and GPU memory have no table on this page yet).

## How to record a baseline

A recording can be compared with a later one only if it states:

- the commit (`git rev-parse --short HEAD`) and whether the working tree had changes;
- the compiler with its version and the build type (the first lines of the CMake configure output print the compiler, for example `MSVC 19.40.33821.0`);
- the CPU (model, cores, threads), the GPU and the operating system;
- the GPU driver version and the memory of the machine;
- for a render run, the resolution (`--size`) and the number of frames (`--frames`);
- the warm-up, the repeat count and which statistic each number is (median, best of N, 95th percentile).

No tool writes the whole record.
`git rev-parse --short HEAD` gives the commit, the CMake configure output the compiler, and `prismlab_render --caps` the backend, the GPU name and the Vulkan version.
Each benchmark executable prints its sample count and statistic with its numbers (for example "median of 7 samples", "best of 7"), and the stress runs of `prismlab_render` take 3 warm-up frames before the frames they count.
The CPU model, the GPU driver version (`prismlab_render --caps` does not print it) and the memory of the machine are not printed by any tool of the repository: write them by hand next to the table.

### Changing performance code

Change one candidate at a time.
Before and after each change, run the baseline of the area and the tests that guard its behaviour: the correctness tests, the determinism checks, the golden-image (visual) checks and the allocation tests.
A change that is faster but fails one of them is not kept, and a change whose gain is inside the run-to-run noise of the baseline (a few percent in the tables of these pages) is not a gain.

## Build & Verification Matrix

Measured with `python -I Tools/Check.py --compilers all --require gpu,dxc,extension` on 2026-12-21 (11/11 rows PASS, 0 failed steps, 3,226.6 s in total, i7-14700KF; `--compilers all` leaves `zig` out, run it as `--compilers zig`). The `zig` row and the sanitizer row are older recordings, see the note below the table:

| Preset | Configure (s) | Build (s) | Test (s) | Status |
|---|---:|---:|---:|---|
| `msvc` (Windows Debug) | 8.0 | 94.3 | 488.4 | PASS |
| `msvc-rel` (Windows Release) | 8.5 | 94.8 | — | PASS (tests and smoke skipped) |
| `window` (Windows Debug) | 4.8 | 190.8 | 399.3 | PASS |
| `clang-cl` (Windows) | 8.1 | 103.3 | 363.5 | PASS |
| `clang` (Windows) | 7.4 | 94.9 | 306.4 | PASS |
| `zig` (Windows, earlier recording) | 3.1 | 168.8 | 203.4 | PASS |
| `android-arm64` | 1.5 | 33.3 | — | PASS (configured, built, symbol check; not run) |
| `android-x86_64` | 1.3 | 45.4 | — | PASS (configured, built, symbol check; not run) |
| `ohos-arm64` | 1.5 | 24.6 | — | PASS (configured, built, symbol check; not run) |
| `ohos-x86_64` | 1.4 | 22.2 | — | PASS (configured, built, symbol check; not run) |
| `linux-gcc` (WSL) | 15.2 | 159.4 | 253.1 | PASS (126 GPU tests skipped, WSL has no GPU) |
| `linux-clang` (WSL) | 14.6 | 170.9 | 211.6 | PASS (126 GPU tests skipped, WSL has no GPU) |
| `msvc-asan` / `linux-clang-asan-ubsan` / `linux-clang-tsan` (earlier recording) | — | — | — | 3/3 PASS (stress + fuzz) |

Every row except `zig` and the sanitizers is from that one run; the cross builds run no tests. For the four cross builds the smoke step only checks that the material library defines the generated node catalogue; nothing was run on a device or an emulator.

Unverified: the `zig` and sanitizer rows were measured once at an earlier development commit (the date is not recorded); the times are for orientation, and the matrix is re-run before each release.

## Renderer & GPU Display

| Benchmark | Before | After | Gain | Notes |
|---|---:|---:|---:|---|
| `ModelViewer` instancing (100 spheres, 25 materials + shadows) | 201 draw calls | 27 draw calls | **7.44x fewer** (-86.6%) | `202 -> 2` vertex uniform pushes; `0.000000` bad pixels vs. unbatched on Vulkan & D3D12 |
| Shared `SDL_GPU` zero-readback display (512x512, 20 frames) | 1.883 ms/frame | 0.660 ms/frame | **2.85x faster** | `-1.223 ms/frame` on RTX 4070 (`--renderer gpu`) |
| Shared `SDL_GPU` zero-readback display (1024x1024, 20 frames) | 2.725 ms/frame | 0.673 ms/frame | **4.05x faster** | `-2.052 ms/frame` on RTX 4070 (`--renderer gpu`) |

Unverified: no benchmark executable in the tree produces the two display rows; they were measured once and are not reproducible.
The instancing row is backed by the render test `Source/Render/Tests/RendererGPUTest.cpp`, which asserts 27 draw calls for the 100 spheres and fewer than a quarter of the uninstanced draw calls.

### `prismlab_viewer_prepare_bench` (CPU draw list + instanced batch build)

Median of 7 samples (50% opaque, 50% blended), measured on 2026-12-21 on an Intel Core i7-14700KF with MSVC 19.40.33821 (Release); executable `prismlab_viewer_prepare_bench` (Source/Render/Bench/ViewerPrepareBench.cpp), microseconds per frame:

| Draws | Lists (us) | Batches (us) |
|---:|---:|---:|
| 100 | 0.67 | 2.82 |
| 1,000 | 7.09 | 19.33 |
| 10,000 | 70.79 | 214.04 |
| 100,000 | 927.08 | 2,651.69 |

Three repeats of the run agreed within 8 %.
The bench prints the draw lists and the instanced batches separately; the method is in [Render.md](Render.md#model-viewer-draw-list-preparation).
Earlier recordings of the older bench, which printed one time per draw count, are no longer reproducible and are not kept here.

### `prismlab_render_dod_parallel_bench` (100,000 instances, 24,465 visible)

Best of 5 runs (ms); source Source/Render/Bench/DODParallelBench.cpp, usage `prismlab_render_dod_parallel_bench [--repeat N] [--instances N]`:

| Workers | Cull (ms) | Items (ms) | Sort (ms) | Frame CPU (ms) | Table fill (ms) |
|---:|---:|---:|---:|---:|---:|
| Serial | 0.1435 | 0.1256 | 0.1690 | 0.4590 | 5.453 |
| 2 | 0.0502 (2.86x) | 0.0457 (2.75x) | 0.1524 | 0.2806 (1.64x) | 1.530 (3.56x) |
| 4 | 0.0320 (4.48x) | 0.0351 (3.58x) | 0.1595 | 0.2522 (1.82x) | 1.401 (3.89x) |
| 8 | 0.0261 (5.50x) | 0.0243 (5.17x) | 0.1975 | 0.2715 (1.69x) | 1.246 (4.38x) |

## Job System

### `jobs_bench` (7 workers, Chase-Lev deque, futex wake, best of 5)

Source: Source/Jobs/Bench/JobsBench.cpp; the benchmark is built when `ENGINE_JOBS_ENABLE_VARIANTS` is on (the default in a build with tests); details in [Jobs.md](Jobs.md).

| Case | Total (ms) | Per-item |
|---|---:|---:|
| `tiny` (1,048,576 jobs) | 170.45 | 162.6 ns/job |
| `tiny-batch` (1,048,576 jobs) | not recorded | about 140 to 150 ns/job |
| `ParallelFor` (65,536 chunks) | 1.14 | 17.3 ns/chunk |
| `fan-out/in` (2,000 x 64 jobs) | 19.57 | 9.78 us/round |
| `fork-join fib(27)` | 2.93 | 4.6 ns/job |

The `tiny-batch` row is taken from [Jobs.md](Jobs.md) (148.5 ns/job at 7 workers in one table, 141.4 and 141.5 ns/job in a later one); an earlier run of this page printed 97.0 ns/job, which the later runs did not reproduce.

### `engine_jobs_frame_bench` (1,000 frames after 50 warm-up)

Source: Source/Jobs/Bench/JobsFrameBench.cpp, usage `engine_jobs_frame_bench [--threads 2,4,8,...] [--frames N] [--rounds N]`.
Unverified: this run differs slightly from the one in [Jobs.md](Jobs.md) (2026-11-08: 3.89 and 3.94 ms at 8 workers, background-lane medians 0, 1 and 10 us against 0 to 8 us here), and its "workers" are not reconciled with `--threads`, which counts the creating thread.


- 8 workers: **3.88 ms** median (`SUSPEND_FIBER`, 34,720 jobs/s) / **3.93 ms** (`HELP`, 34,209 jobs/s).
- 12–28 workers: **3.31 ms** median (`HELP`, 42,267–42,286 jobs/s).
- Background-lane latency inversion (200 rounds): with background lane enabled, median wait is **0–8 us** (`p99` 33–55 us) vs. **1,834–1,925 us** without background lane isolation.

## Allocators & Frame Graph

### `prismlab_material_allocator_bench` (repeat 50)

Source: Source/Material/Bench/AllocatorModesBench.cpp, usage `prismlab_material_allocator_bench [--repeat N]`; method and a second run in [Core.md](Core.md).
Unverified: the `CompileFrameGraph` row (0.008 ms, 0 `operator new`, 10.7 KiB) does not match the run in Core.md (0.031 ms, 227, 0.6 KiB).
The two are separate recordings of the same bench source: this table was recorded on 2026-12-06 and the Core.md table on 2026-11-07, both at earlier development commits, and the counts and peaks have changed since.
Neither page records the build or the commit that was measured, so the sources cannot say which row describes today's tree.
One run settles it: `prismlab_material_allocator_bench --repeat 50` from a Release build (`cmake --build --preset msvc-release`), then replace the row in both pages with its `CompileFrameGraph` lines and record the commit.

| Case | Memory path | Median (ms) | Best (ms) | `operator new`/run | Peak (KiB) |
|---|---|---:|---:|---:|---:|
| Material `Lower+Optimize` (200 nodes) | passed arena/mimalloc | 0.044 | 0.043 | 267 | 28.8 |
| Material `Lower+Optimize` (200 nodes) | CRT global | 0.142 | 0.116 | 267 | 28.8 |
| Material `Lower+Optimize` (2,000 nodes) | passed arena/mimalloc | 1.648 | 1.401 | 369 | 333.8 |
| Material `Lower+Optimize` (2,000 nodes) | CRT global | 2.420 | 2.224 | 369 | 333.8 |
| `CompileFrameGraph` (64 passes) | passed frame arena | 0.008 | 0.008 | 0 | 10.7 |
| 100k alloc+free (16..256 B) | arena | 0.275 | 0.273 | 0 | 13,224.1 |
| 100k alloc+free (16..256 B) | stack | 0.273 | 0.254 | 0 | 13,224.1 |
| 100k alloc+free (16..256 B) | mimalloc | 0.739 | 0.668 | 0 | 13,224.1 |
| 100k alloc+free (16..256 B) | CRT (`malloc`/`free`) | 7.349 | 6.974 | 0 | 13,224.1 |
| `Array<u32>` push 1M | arena | 0.439 | 0.435 | 0 | 4,096.0 |

## Material Compiler & Shader Service

### `prismlab_material_bench` (CPU front/middle/HLSL emit)

Source: Source/Material/Bench/MaterialBench.cpp, usage `prismlab_material_bench [--repeat N]`.
Measured on 2026-12-21 on an Intel Core i7-14700KF with MSVC 19.40.33821 (Release); three runs printed the same HLSL sizes:

| Graph size | Lower (ms) | Optimize (ms) | Emit HLSL (ms) | Total (ms) | Instructions | HLSL size |
|---:|---:|---:|---:|---:|---:|---:|
| 20 nodes | 0.006 | 0.004 | 0.002 | 0.013 | 46 | 6.7 KB |
| 200 nodes | 0.033 | 0.016 | 0.027 | 0.076 | 451 | 22.1 KB |
| 2,000 nodes | 0.308 | 0.164 | 0.276 | 0.748 | 4,501 | 185.7 KB |

### `prismlab_material_dxc_bench` (200-node, 451-instr, 22.1 KB HLSL; batch of 16)

Source: Source/Material/Bench/DXCBench.cpp, usage `prismlab_material_dxc_bench [--repeat N] [--batch K]`.
Both benches build the same 200-node chain (`Bench/ChainMaterial.h`) and print the size themselves, `prismlab_material_bench` in its `hlsl KB` column and `prismlab_material_dxc_bench` in its `material:` line.
The 22.1 KB is the size of the 200-node row above (2026-12-21); an earlier recording in [Material.md](Material.md) has 20.8 KB, from before a change of the HLSL output.

| Mode | Target | Workers | Warm wall (ms) | ms / compile |
|---|---|---:|---:|---:|
| Child process (`dxc.exe`) | DXIL | 4 | 298.4 | 18.65 |
| In-process (`dxcompiler`) | DXIL | 4 | 94.1 | **5.88** (3.17x faster) |
| Child process (`dxc.exe`) | SPIR-V | 4 | 451.7 | 28.23 |
| In-process (`dxcompiler`) | SPIR-V | 4 | 218.4 | **13.65** (2.07x faster) |

In-process compiles give 2.1 to 3.2 times the throughput of the child process.
Unverified: [Material.md](Material.md) holds a second recording of the same configuration with a faster child process (13.35 ms per compile for DXIL, 2.30x); the child-process rows differ between the two recordings and neither is repeated.

## Scene Transform Propagation

### `prismlab_scene_propagation_bench` (`UpdateTransforms`, best of 7, ms)

Source: Source/Scene/Bench/SceneBench.cpp, usage `prismlab_scene_propagation_bench [--repeat N] [--sizes 10000,100000,1000000] [--workers 0,4,8]`.

| Shape | Nodes | Levels | Serial full | 8w full | 8w 1% sparse | Idle |
|---|---:|---:|---:|---:|---:|---:|
| Flat | 100,000 | 1 | 0.345 | 0.058 (5.95x) | 0.041 | 0.0000 |
| Wide (x16) | 100,000 | 6 | 0.884 | 0.179 (4.94x) | 0.058 | 0.0000 |
| Flat | 1,000,000 | 1 | 4.834 | 1.611 (3.00x) | 0.296 | 0.0000 |
| Wide (x16) | 1,000,000 | 6 | 9.044 | 1.747 (5.18x) | 2.144 | 0.0000 |
| Narrow (x2) | 1,000,000 | 20 | 9.082 | 1.709 (5.31x) | 2.253 | 0.0000 |

This table was recorded on 2026-12-05 (the build is not recorded).
A run on 2026-12-21 (Intel Core i7-14700KF, MSVC 19.40.33821 Release) gave for the 8-worker full update at 1,000,000 nodes: flat 1.948 ms (2.55x), wide 1.938 ms (4.77x), narrow 2.161 ms (4.24x), and for the 1 % sparse update 0.485, 3.163 and 3.095 ms; the 8-worker full times in the table above are 10 to 21 % lower at 1,000,000 nodes, and the two agree at 100,000 flat nodes (0.061 against 0.058 ms).
[Scene.md](Scene.md) holds an older recording (2026-11-08) with more columns; its serial full times agree within 2 % and its 8-worker full times are 4 to 38 % higher than this table's.

## Cache-Line Layout Audit

Measured with `prismlab_cli --cache-lines all` (64-byte cache lines, Release; `--cache-line-bytes <bytes>` changes the line size; source Source/CLI/main.cpp and Source/Reflect/CacheLines.cpp):
The rows come from the run of 2026-12-05 except where a row says otherwise; later layout changes are not re-measured here.
Straddling counts the rows that need more cache lines than the row size requires at least (an 80-byte row always needs 2 lines, so none of its rows straddle by this count).

| Hot GPU / Core Struct | Row (B) | Lines/row | Rows/line | Straddling (%) |
|---|---:|---:|---:|---:|
| `render::InstanceGPU` | 64 | 1 | 1.00 | 0.0 |
| `render::InstancePackedGPU` | 32 | 1 | 2.00 | 0.0 |
| `render::CullRecordGPU` | 32 | 1 | 2.00 | 0.0 |
| `render::MaterialGPU` (80 B, as `static_assert(sizeof(MaterialGPU) == 80)` in RenderTables.h says; 32 B before the texture indices joined the row; computed by the audit's formula, not re-measured) | 80 | 2 | 0.80 | 0.0 |
| `render::MeshRecordGPU` | 64 | 1 | 1.00 | 0.0 |
| `render::ModelTextureSlot` | 32 | 1 | 2.00 | 0.0 |
| `render::SkyDesc` | 64 | 1 | 1.00 | 0.0 |
| `material::OptimizeStats` | 16 | 1 | 4.00 | 0.0 |
| `material::ShaderServiceStats` | 16 | 1 | 4.00 | 0.0 |
