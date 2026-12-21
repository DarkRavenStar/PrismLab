# PrismLab benchmarks

This page is for anyone who wants the headline performance numbers, or who wants to check a number quoted in another page.
It collects one table per area.
The per-module pages have the method, the variants and the reading of each table, and the command that reproduces it.

How to read the numbers:

- Every number is from a Release benchmark executable of this repository (`MSVC 14.40.33807`, Release `/O2`, Windows x64, RTX 4070, commit `dbf49e77`), run with nothing else on the machine.
- Each table names its benchmark executable and source file; build it in Release with `cmake --build --preset msvc-release --target <executable>` and run `build/msvc/bin/Release/<executable>`.
- The numbers were added to this page in commit `8a104a27`; a table or row marked Unverified has no benchmark source in the tree that reproduces it.
- Later commits are not re-measured, so a struct size or a time can differ today.
- Warm-up and repeat counts are given with each table (for example 3 warm-up frames and the median of 200 in Render.md); the GPU driver version and the memory of the machine are not recorded.

Per-module pages:

- [Core.md](Core.md): allocators, SIMD math, string ids, logging, containers.
- [Jobs.md](Jobs.md): the job-system variants and the defaults that follow.
- [Material.md](Material.md): DXC child process against in-process compiles.
- [Render.md](Render.md): CPU frame preparation, GPU frames, culling, backends.
- [Scene.md](Scene.md): transform propagation.

## Build & Verification Matrix

Measured with `python -I Tools/Check.py --compilers all` (12/12 rows PASS, 0 failed steps; `--compilers all` now leaves `zig` out, run it as `--compilers zig`) and `python -I Tools/Sanitize.py` (3/3 presets PASS, 0 excluded):

| Preset | Configure (s) | Build (s) | Test (s) | Status |
|---|---:|---:|---:|---|
| `msvc` (Windows Debug) | 5.5 | 16.9 | 329.1 | PASS (167/167 tests) |
| `msvc-rel` (Windows Release) | 4.5 | 109.5 | — | PASS |
| `window` (Windows Debug) | 2.9 | 164.1 | 219.5 | PASS |
| `clang-cl` (Windows) | 4.2 | 78.8 | 281.0 | PASS |
| `clang` (Windows) | 5.0 | 78.4 | 255.9 | PASS |
| `zig` (Windows) | 3.1 | 168.8 | 203.4 | PASS |
| `android-arm64` | 5.0 | 56.6 | — | PASS (configure/build/smoke) |
| `android-x86_64` | 3.8 | 52.4 | — | PASS (configure/build/smoke) |
| `ohos-arm64` | 3.1 | 33.3 | — | PASS (configure/build/smoke) |
| `ohos-x86_64` | 3.3 | 31.0 | — | PASS (configure/build/smoke) |
| `linux-gcc` (WSL) | 10.2 | 147.1 | 164.4 | PASS |
| `linux-clang` (WSL) | 13.2 | 191.6 | 146.7 | PASS |
| `msvc-asan` / `linux-clang-asan-ubsan` / `linux-clang-tsan` | — | — | — | 3/3 PASS (stress + fuzz) |

Unverified: the times and the test count (167) were recorded once and not re-run at this tip.

## Renderer & GPU Display

| Benchmark | Before | After | Gain | Notes |
|---|---:|---:|---:|---|
| `ModelViewer` instancing (100 spheres, 25 materials + shadows) | 201 draw calls | 27 draw calls | **7.44x fewer** (-86.6%) | `202 -> 2` vertex uniform pushes; `0.000000` bad pixels vs. unbatched on Vulkan & D3D12 |
| Shared `SDL_GPU` zero-readback display (512x512, 20 frames) | 1.883 ms/frame | 0.660 ms/frame | **2.85x faster** | `-1.223 ms/frame` on RTX 4070 (`--renderer gpu`) |
| Shared `SDL_GPU` zero-readback display (1024x1024, 20 frames) | 2.725 ms/frame | 0.673 ms/frame | **4.05x faster** | `-2.052 ms/frame` on RTX 4070 (`--renderer gpu`) |

Unverified: no benchmark executable in the tree produces these three rows.

### `prismlab_viewer_prepare_bench` (CPU draw list + instanced batch build)

Median of 7 samples (50% opaque, 50% blended); executable `prismlab_viewer_prepare_bench` (Source/Render/Bench/ViewerPrepareBench.cpp):

| Draws | CPU time / frame |
|---:|---:|
| 100 | 1.13 us |
| 1,000 | 17.95 us |
| 10,000 | 629.71 us |
| 100,000 | 8,048.78 us |

Unverified: this table comes from the older bench, which printed one time per draw count (commit `f73cc243`, 2026-12-04).
Commit `083cca85` (2026-12-12) made the bench print the lists and the batches separately, so a run of the current bench cannot refresh this column; see the lists and batches table in [Render.md](Render.md#model-viewer-draw-list-preparation).
[Render.md](Render.md#model-viewer-draw-list-preparation) holds a separate recording of the older bench (2026-12-04): 0.98, 24.80, 609.90 and 7,962.57 us.
The 1,000-draw rows differ by 38 % (17.95 against 24.80 us), the others by 1 to 15 %.
This page does not record when its run was made.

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
| `tiny-batch` (1,048,576 jobs) | 101.75 | 97.0 ns/job |
| `ParallelFor` (65,536 chunks) | 1.14 | 17.3 ns/chunk |
| `fan-out/in` (2,000 x 64 jobs) | 19.57 | 9.78 us/round |
| `fork-join fib(27)` | 2.93 | 4.6 ns/job |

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
The two are separate recordings of the same bench source: this table entered this page in commit `38679164` (2026-12-06), the Core.md table was recorded on 2026-11-07 (commit `c8e2b16c` added it to its page).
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

| Graph size | Lower (ms) | Optimize (ms) | Emit HLSL (ms) | Total (ms) | Instructions | HLSL size |
|---:|---:|---:|---:|---:|---:|---:|
| 20 nodes | 0.006 | 0.004 | 0.008 | 0.018 | 46 | 5.7 KB |
| 200 nodes | 0.032 | 0.017 | 0.085 | 0.135 | 451 | 21.1 KB |
| 2,000 nodes | 0.298 | 0.175 | 0.867 | 1.341 | 4,501 | 184.7 KB |

### `prismlab_material_dxc_bench` (200-node, 451-instr, 22.1 KB HLSL; batch of 16)

Source: Source/Material/Bench/DXCBench.cpp, usage `prismlab_material_dxc_bench [--repeat N] [--batch K]`.
Unverified: the 22.1 KB HLSL size differs from the 21.1 KB of the 200-node row above and from the 20.8 KB in [Material.md](Material.md).
Both figures above entered this page in commit `38679164` (2026-12-06), which also made `prismlab_material_bench` declare textures; the 20.8 KB of Material.md was recorded earlier (commit `95a8263f`, 2026-11-08), before that change.
Both benches build the same 200-node chain (`Bench/ChainMaterial.h`) and print the size themselves, `prismlab_material_bench` in its `hlsl KB` column and `prismlab_material_dxc_bench` in its `material:` line.
One run of each from the same build settles the size: `prismlab_material_bench --repeat 5` and `prismlab_material_dxc_bench --repeat 1 --batch 16`.

| Mode | Target | Workers | Warm wall (ms) | ms / compile |
|---|---|---:|---:|---:|
| Child process (`dxc.exe`) | DXIL | 4 | 298.4 | 18.65 |
| In-process (`dxcompiler`) | DXIL | 4 | 94.1 | **5.88** (3.17x faster) |
| Child process (`dxc.exe`) | SPIR-V | 4 | 451.7 | 28.23 |
| In-process (`dxcompiler`) | SPIR-V | 4 | 218.4 | **13.65** (2.07x faster) |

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

This is the newer recording (commit `dbf49e77`, 2026-12-05).
[Scene.md](Scene.md) holds an older one (2026-11-08) with more columns; its serial full times agree within 2 % and its 8-worker full times are 4 to 38 % higher.

## Cache-Line Layout Audit

Measured with `prismlab_cli --cache-lines all` (64-byte cache lines, Release; `--cache-line-bytes <bytes>` changes the line size; source Source/CLI/main.cpp and Source/Reflect/CacheLines.cpp):
The rows come from the run at commit `dbf49e77` except where a row says otherwise; later layout changes are not re-measured here.

| Hot GPU / Core Struct | Row (B) | Lines/row | Rows/line | Straddling (%) |
|---|---:|---:|---:|---:|
| `render::InstanceGPU` | 64 | 1 | 1.00 | 0.0 |
| `render::InstancePackedGPU` | 32 | 1 | 2.00 | 0.0 |
| `render::CullRecordGPU` | 32 | 1 | 2.00 | 0.0 |
| `render::MaterialGPU` (80 B since the texture indices joined the row; not re-measured, computed by the audit's formula from `static_assert(sizeof(MaterialGPU) == 80)`) | 80 | 2 | 0.80 | 0.0 |
| `render::MeshRecordGPU` | 64 | 1 | 1.00 | 0.0 |
| `render::ModelTextureSlot` | 32 | 1 | 2.00 | 0.0 |
| `render::SkyDesc` | 64 | 1 | 1.00 | 0.0 |
| `material::OptimizeStats` | 16 | 1 | 4.00 | 0.0 |
| `material::ShaderServiceStats` | 16 | 1 | 4.00 | 0.0 |
