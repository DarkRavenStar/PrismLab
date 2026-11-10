# Renderer benchmarks

Measured on 2026-11-01, MSVC 19.40 Release (`/O2`), Intel Core i7-14700KF (28 logical processors), NVIDIA GeForce RTX 4070, Windows 11, with nothing else running.
Reproduce: `python -I tools/check.py --compilers msvc` builds the tool; for Release use `cmake --build build/msvc --config Release --target prismlab_render`, then `prismlab_render --scene stress --bench --instances N --frames 200`.

## What is measured

The CPU work of one frame for one pass, from the camera to a ready draw stream: frustum cull, sort keys, radix sort, draw stream encoding (`PrepareDrawStream`).
The scene ([StressScene.h](StressScene.h)) has N instances on a jittered lattice, 5 procedural shapes (cube, sphere, torus, cylinder, plane), 32 material variants, and a 30 degree camera just outside the volume that orbits 0.01 rad per frame, so roughly a quarter of the instances is visible and the visible set changes every frame.
Median of 200 frames after 3 warm-up frames, milliseconds.
The data is [SceneTables.h](SceneTables.h) + [Cull.h](Cull.h): one struct of arrays, one branch-free loop over four bound arrays and the pass mask.
"build" is the time to add every instance (`AddInstance` x N).

## CPU

| instances | version | build ms | cull ms | keys+sort ms | stream ms | CPU ms | visible | draws | bytes/frame |
|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1000 | DOD | 0.36 | 0.003 | 0.004 | 0.000 | 0.008 | 267 | 5 | 1112 |
| 10000 | DOD | 1.11 | 0.031 | 0.030 | 0.002 | 0.064 | 2386 | 5 | 9588 |
| 100000 | DOD | 8.33 | 0.317 | 0.294 | 0.017 | 0.631 | 22549 | 5 | 90240 |

"bytes/frame" is what the CPU path produces for the GPU each frame: the draw stream words plus the visible-instance row list (4 bytes per visible instance).
The dirty-row upload of the instance table comes on top (below).
Measured twice on 2026-11-01 (this table is the second run; the first differed by under 10 % in every row).

### What the numbers say

- The cull is one tight loop over four float arrays: 0.32 ms for 100k instances.
- Adding 100k instances costs 8 ms; the table is filled row by row.
- Everything is far below a frame: 0.63 ms is 4 % of a 16.7 ms frame at 100k instances.
  The CPU-driven path is not the limit here; the GPU wall time below is.

## GPU frames (offscreen, 960 x 540, 1 % of the instances move every frame)

Wall time of the whole frame: dirty-row upload, cull, sort, stream, forward pass, submit, wait for the GPU (no readback except the last frame).

| instances | backend | visible | draws | triangles | dirty rows uploaded | CPU ms (cull+sort+stream) | frame wall ms |
|---:|---|---:|---:|---:|---:|---:|---:|
| 1000 | Direct3D 12 | 264 | 5 | 87,758 | 256 | 0.008 | 0.106 |
| 1000 | Vulkan | 264 | 5 | 87,758 | 256 | 0.008 | 0.081 |
| 10000 | Direct3D 12 | 2541 | 5 | 730,150 | 256 | 0.064 | 0.238 |
| 10000 | Vulkan | 2541 | 5 | 730,150 | 256 | 0.064 | 0.210 |
| 100000 | Direct3D 12 | 23659 | 5 | 6,800,206 | 1280 | 0.631 | 1.447 |
| 100000 | Vulkan | 23659 | 5 | 6,800,206 | 1280 | 0.632 | 1.355 |

Notes:
- Five draw calls for any scene size: one per mesh (the pipeline is one, and material is a per-instance id read from a storage buffer).
  The whole draw stream for 100k instances is 11 words.
- Dirty-delta upload: moving 1 % of 100k rows (1000 rows) dirties 5 blocks of 256 rows, so 1280 rows (80 KiB) are uploaded, not the 6.4 MB table; the rest of each frame's upload is the visible-instance row list.
- The GPU numbers are for one RTX 4070 on one machine; the two backends agree within about 0.1 ms.
- Not measured: the frame time with the editor UI, a mobile GPU, a Release build with GCC or clang (the `window` preset builds Debug).

Screenshots (Vulkan, 640 x 360 and 512 x 288): [1k](../../docs/screenshots/render_stress_1000.png), [10k](../../docs/screenshots/render_stress_10000.png), [100k](../../docs/screenshots/render_stress_100000.png).

## Golden image

`prismlab_render --golden-check tests/golden/preview_sphere.png --backend direct3d12|vulkan` renders a 256 x 256 sphere preview and compares it with [tests/golden/preview_sphere.png](tests/golden/preview_sphere.png): mean error at most 1.0 of 255 and at most 0.5 % of the pixels off by more than 12 in any channel.
On the test machine both backends match the stored image exactly (mean error 0.000, worst channel difference 0), which was written from the Direct3D 12 run.
A different image (the plane preview) fails the check (mean error 49.5), so the check discriminates.
The tolerance is for other GPUs and drivers, where rasterization and `pow` round differently; a mismatch writes `<golden>.actual-<backend>.png` next to the golden for inspection.

## GPU-driven tier: compute culling and indirect draws

Same machine and build as above (MSVC Release, RTX 4070), `prismlab_render --scene stress --frames 60..100 --cull cpu|gpu`, median of the frames, Vulkan unless noted.
"CPU ms" is what the CPU spends per frame on culling (CPU path: cull + sort + stream; GPU path: recording the four compute passes).
"Frame wall ms" is the whole frame including the wait for the GPU: SDL GPU has no timestamp queries, so the GPU time itself is not measurable; wall time minus CPU ms is an upper bound for it (driver and submit included).

| instances | visible | path | CPU ms | frame wall ms |
|---:|---:|---|---:|---:|
| 10k | 2519 | CPU | 0.064 | 0.219 |
| 10k | 2522 | GPU | 0.011 | 0.273 |
| 30k | n/a | CPU | 0.197 | 0.531 |
| 30k | n/a | GPU | 0.012 | 0.447 |
| 50k | n/a | CPU | 0.316 | 0.775 |
| 50k | n/a | GPU | 0.015 | 0.593 |
| 100k | 23430 | CPU | 0.636 | 1.470 |
| 100k | 23420 | GPU | 0.017 | 0.972 |
| 1M | 220720 | CPU | 6.686 | 13.168 |
| 1M | 220811 | GPU | 0.020 | 6.503 |

With 1 % of the instances moving every frame (dirty rows uploaded): 100k CPU 1.519 ms / GPU 0.998 ms wall; 1M CPU 13.180 / GPU 6.662 ms wall; Direct3D 12 at 1M: CPU 13.108 / GPU 6.680 ms, so the two backends agree.
The 1M frame uploads 1.5 MiB (CPU path: transforms plus the visible row list) or 960 KiB (GPU path: transforms plus cull records) for 10240 dirty rows.

### Equality of the two paths

`prismlab_render_gpu_cull_*` (both backends) compares the GPU result with `CullInstances` for the 20k stress scene: same visible count, same count per mesh, offsets equal to the prefix sum, indirect arguments (instance count, first instance) per mesh, and for every mesh the same set of visible rows (not only the same count); a pass nobody draws in, an empty frustum and removed rows agree as well.
The visible counts in the table differ by a handful (2519 against 2522, 220720 against 220811): spheres exactly on a frustum plane are decided by float rounding (the GPU fuses multiply-add), not by a different rule.

### When the GPU path pays

- The GPU path pays from about 30k instances (16 % lower frame wall time at 30k, 24 % at 50k, 34 % at 100k, 51 % at 1M); below that the CPU path is as fast or faster (10k: 0.22 against 0.27 ms) and simpler. `CullMode::AUTO` switches at `GPU_CULL_MIN_INSTANCES` = 30000, and only where the probe recommends it.
- What it buys is mostly CPU time: 6.7 ms per frame at 1M instances for a single-threaded CPU cull. A parallel CPU cull would cost part of that back (a parallel cull needing about 0.27 ms for 100k at 8 workers would need about 2.7 ms at 1M if it scaled), so the GPU path frees one core and about half the frame at 1M instances. At 1M the GPU path's 6.5 ms is the rasterization of 64 million triangles.
- What it costs: no sort by material or depth (the CPU path's keys are not applied; material is a per-instance id so draws still merge by mesh, but front-to-back ordering for early-z is lost), a non-deterministic order inside each mesh bucket, one indirect command per mesh slot even when that mesh is not visible (zero-instance draws are issued), and an extra culling table (32 bytes per instance) on the GPU.
- Mobile: not measured (no device), so untested there. The CPU path is the default on Android, OpenHarmony and iOS (the probe never recommends the GPU path there); the reasons to expect trouble are the non-zero `first_instance` in indirect draws (needs `drawIndirectFirstInstance`, optional on Vulkan), slow storage-buffer loads on tile GPUs and atomics throughput.

### What SDL GPU cannot express (needs a native Vulkan backend)

- A draw count read from a GPU buffer (`vkCmdDrawIndexedIndirectCount`, ExecuteIndirect with a count buffer): SDL's `draw_count` is a CPU argument, so empty meshes still cost an empty draw.
- Draw ID in the shader and per-draw data: the instance row list and `first_instance` stand in for it, which is why the indirect `first_instance` must be non-zero.
- Timestamp queries (GPU ms), mesh shaders, bindless descriptor tables (a material table indexed by id works only through storage buffers), cluster/meshlet culling (the Hi-Z pyramid is built: see the next section).
- Pipeline barriers and queue choice: SDL decides; the four compute passes are separate SDL compute passes so it inserts the barriers between them.

## Hi-Z occlusion culling

`prismlab_render --scene stress --instances N --frames 100 --cull cpu|gpu [--occlusion on] --backend vulkan|direct3d12`, 1280 x 720, the stress lattice and camera of the tables above (a camera just outside one face of a dense volume: much of the frustum is hidden behind the near instances), same machine as above, 2026-11-07.
Debug build of the tool (MinGW GCC, the `window` preset; the shaders are the same in any build, so only the CPU columns are inflated: the CPU path costs 4.1 ms at 100k here against 0.64 ms in the Release table above).
Median of 100 frames, frame wall time = recording, submission and the wait for the GPU.
Occlusion needs a few frames to settle (frame 0 draws everything, there is no depth yet); the camera and its orbit are the ones of the tables above.

| instances | path | drawn | triangles | passes (render + compute) | attachment bytes | CPU ms | frame wall ms |
|---:|---|---:|---:|---:|---:|---:|---:|
| 100k | CPU | 23441 | 6.74 M | 1 + 0 | 3.7 MB | 4.088 | 5.170 |
| 100k | GPU frustum | 23441 | 6.74 M | 1 + 1 | 3.7 MB | 0.022 | 0.977 |
| 100k | GPU frustum + Hi-Z | 11007 | 2.57 M | 2 + 14 | 18.4 MB | 0.059 | 0.842 |
| 1M | CPU | 220750 | 63.9 M | 1 + 0 | 3.7 MB | 39.720 | 48.045 |
| 1M | GPU frustum | 220750 | 63.9 M | 1 + 1 | 3.7 MB | 0.032 | 6.463 |
| 1M | GPU frustum + Hi-Z | 66969 | 16.3 M | 2 + 14 | 18.4 MB | 0.064 | 2.274 |

Direct3D 12 at 100k: GPU frustum 0.995 ms, with Hi-Z 0.972 ms (same drawn counts as Vulkan).

### What the numbers say

- Where the view is mostly hidden the pass pays: at 1M instances the frame goes from 6.5 to 2.3 ms (65 % less) because the rasterizer draws 16 M triangles instead of 64 M; at 100k the gain is 14 % (0.98 to 0.84 ms), the pyramid and the second pass eat most of it.
- What it costs: 14 compute passes (11 pyramid levels at 1280 x 720, two culling phases, the history update), a second forward pass, and attachment traffic of 18.4 MB per frame against 3.7 MB (the depth is stored once for the pyramid and colour and depth are loaded again by the second pass). On a tile GPU that traffic is the price to check first; it is not measured on one.
- The drawn count includes instances that phase 1 drew from last frame's history and this frame's depth then hides; they are counted in the stats panel's "occluded" too, so `drawn + occluded` can exceed the frustum count while a view settles.
- A scene where nothing hides anything gains nothing and pays the cost above: `--occlusion` is off by default.
- Conservative by test: `prismlab_render_occlusion_test` (both backends) renders a wall over a field of spheres with the camera turning and compares every picture with the frustum-only picture (mean difference 0.000, 765 of 1657 frustum-visible instances hidden over the run).

## GPU particles

`prismlab_render --scene stress --instances 3000 --particles N --frames 120 --cull gpu --size 1280x720`, RTX 4070, Debug build of the tool (the shaders are the same in any build), median over the frames after warm-up.
The numbers are frame wall time: recording, submission and the wait for the GPU, with the 3000-instance GPU-culled scene (cull and draw) included.
Each frame runs three compute passes (reset, simulate with live-list compaction, draw arguments) and one indirect indexed draw of the live particles as quads; the CPU does none of the per-particle work.

| particles | Vulkan frame ms | Direct3D 12 frame ms | CPU ms spent by the renderer |
|---:|---:|---:|---:|
| 0 | 0.244 | 0.308 | 0.014 |
| 100,000 | 0.396 | 0.512 | 0.016 |
| 1,000,000 | 1.321 | 1.251 | 0.019 |

- Cost per particle is about 1.1 ns of frame time at one million (the difference to zero particles over a million), simulation and drawing together; GPU-only milliseconds are not measurable (no timestamp queries in SDL GPU), so this is wall time and includes the wait.
- The live count is only read back for the statistics and the test (`gpu_cull_test`: after 40 steps 19,997 of 20,000 are alive on both backends, the draw command's instance count equals the counter, two runs agree, probability 0 keeps all dead).
- SDL GPU cannot express here: a draw count from a GPU buffer (the live count is the instance count of one command, which works because there is one particle mesh); blending (the device wrapper has no blend state, so particles are opaque discs); timestamps; the compute passes are not frame graph passes yet.

## Native Vulkan against SDL GPU

The same stress scene through the two backends behind `render::Device`, on commit 49d0df2, measured on 2026-11-10.
Machine: Intel Core i7-14700KF (28 logical processors), NVIDIA GeForce RTX 4070 (driver 610.88), Windows 11, MSVC Release.
Other processes were running on the machine during the runs (GPU timing tests were kept apart by a machine-wide lock; other CPU work was not).
Reproduce: `cmake --build --preset msvc-release --target prismlab_render prismlab_render_shaders`, then `prismlab_render --scene stress --instances N --frames 200 --size 960x540 --cull cpu|gpu --backend vulkan|sdlgpu-vulkan|direct3d12`.
Each number is the median of three runs, each run being the median of its frames after 3 warm-up frames, in milliseconds; the orbit camera moves every frame and no instance moves.
"CPU ms" is cull + sort + stream on the CPU path and the recording of the culling passes on the GPU path; the CPU path runs as the Forward pass's prepare job on a job system with 2 workers plus the calling thread (`TOOL_WORKER_COUNT` in [tools/RenderTool.cpp](tools/RenderTool.cpp)), so it is not comparable with the single-threaded tables above.
"Frame wall ms" is the whole frame: upload, CPU work, recording, submit and the wait for the GPU.
All three backends drew the same number of visible instances and 5 draws in every row.

| instances | cull | visible | backend | CPU ms | frame wall ms |
|---:|---|---:|---|---:|---:|
| 10k | CPU | 2381 | native Vulkan | 0.062 | 0.240 |
| 10k | CPU | 2381 | SDL GPU on Vulkan | 0.061 | 0.223 |
| 10k | CPU | 2381 | SDL GPU on Direct3D 12 | 0.060 | 0.264 |
| 10k | GPU | 2381 | native Vulkan | 0.027 | 0.261 |
| 10k | GPU | 2381 | SDL GPU on Vulkan | 0.019 | 0.307 |
| 10k | GPU | 2381 | SDL GPU on Direct3D 12 | 0.019 | 0.347 |
| 100k | CPU | 22505 | native Vulkan | 0.368 | 1.130 |
| 100k | CPU | 22505 | SDL GPU on Vulkan | 0.364 | 1.001 |
| 100k | CPU | 22505 | SDL GPU on Direct3D 12 | 0.360 | 1.174 |
| 100k | GPU | 22505 | native Vulkan | 0.026 | 0.839 |
| 100k | GPU | 22505 | SDL GPU on Vulkan | 0.018 | 0.767 |
| 100k | GPU | 22505 | SDL GPU on Direct3D 12 | 0.020 | 0.918 |
| 1M | CPU | 222239 | native Vulkan | 2.748 | 8.779 |
| 1M | CPU | 222239 | SDL GPU on Vulkan | 3.032 | 8.822 |
| 1M | CPU | 222239 | SDL GPU on Direct3D 12 | 2.759 | 8.972 |
| 1M | GPU | 222239 | native Vulkan | 0.050 | 6.037 |
| 1M | GPU | 222239 | SDL GPU on Vulkan | 0.026 | 5.897 |
| 1M | GPU | 222239 | SDL GPU on Direct3D 12 | 0.028 | 6.152 |

### What the numbers say

- Native Vulkan is not faster than SDL GPU on Vulkan for this scene: of six rows it is clearly ahead in one (10k GPU culling, 15 % less frame wall time), and at 1M instances the two are within 3 %.
- SDL GPU on Vulkan is ahead at 100k instances: 13 % less frame wall time on the CPU path and 9 % on the GPU path. The cause was not investigated.
- Runs of the same case differed by up to 8 % (native Vulkan, 100k, CPU path: 1.129 to 1.224 ms), so smaller differences are noise.
- SDL GPU on Direct3D 12 had the highest frame wall time in every row (2 % to 20 % more than SDL GPU on Vulkan).
- The CPU path's work does not depend on the backend, and its CPU ms agree except at 1M, where SDL GPU on Vulkan measured 3.032 against about 2.75; that one row is unexplained.
- On the GPU path the native backend's CPU ms is higher (0.050 against 0.026 at 1M): recording the culling passes costs more there, by microseconds per frame. The cause was not investigated.
- With 5 draws per frame the scene hardly exercises recording, which is where a thinner native backend would be expected to help; a many-draw scene was not measured.
