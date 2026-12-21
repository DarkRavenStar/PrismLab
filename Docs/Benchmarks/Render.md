# Renderer benchmarks

This page is for anyone who changes the renderer and wants the measured cost of frame preparation, culling, GPU frames and the two backends.
The first sections measure the CPU side (what is measured, CPU, memory per row); the later ones the GPU: frames, golden image, GPU-driven culling, Hi-Z, particles, native Vulkan against SDL GPU, planned barriers, and the model viewer.
How to reproduce is in the paragraph below.

Measured on 2026-11-01 with MSVC 19.40 in Release (`/O2`).
The machine has an Intel Core i7-14700KF with 28 logical processors, an NVIDIA GeForce RTX 4070 and Windows 11.
Nothing else was running.
Reproduce: `python -I Tools/Check.py --compilers msvc` builds the tool.
For Release use `cmake --build build/msvc --config Release --target prismlab_render`, then `prismlab_render --scene stress --bench --instances N --frames 200`.
Source: `RunStressBench` in [Tools/RenderTool.cpp](../../Source/Render/Tools/RenderTool.cpp) for the CPU table; the GPU tables run the same tool without `--bench`.

Capture tools:
the repository has no flag or script for RenderDoc, Nsight Graphics or PresentMon, and it stores no capture taken with them.
The native Vulkan backend names its objects and labels its passes (the `debug-labels` tier, `VK_EXT_debug_utils`, used when the driver offers it; `--disable-tier debug-labels` turns it off), so a capture that someone takes by hand with such a tool, outside the repository, shows named passes.
The numbers on this page come from the timings `prismlab_render` prints itself: CPU time, frame wall time and, where the device has timestamp queries, GPU time.

## What is measured

The CPU work of one frame for one pass, from the camera to a ready draw stream.
It covers frustum cull, sort keys, radix sort and draw stream encoding (`PrepareDrawStream`).
The scene ([StressScene.h](../../Source/Render/StressScene.h)) has N instances on a jittered lattice, 5 procedural shapes, 32 material variants and a 30 degree camera.
The shapes are cube, sphere, torus, cylinder and plane.
The camera sits just outside the volume and orbits 0.01 rad per frame.
Roughly a quarter of the instances is visible, and the visible set changes every frame.
Median of 200 frames after 3 warm-up frames, milliseconds.
The data is [RenderTables.h](../../Source/Render/RenderTables.h) + [Cull.h](../../Source/Render/Cull.h): one struct of arrays, one `core::CullSpheres` call over four bounds arrays and the pass mask (the numbers below were measured with the earlier scalar loop).
"build" is the time to add every instance (`AddInstance` x N).

## CPU

| instances | version | build ms | cull ms | keys+sort ms | stream ms | CPU ms | visible | draws | bytes/frame |
|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1000 | DOD | 0.36 | 0.003 | 0.004 | 0.000 | 0.008 | 267 | 5 | 1112 |
| 10000 | DOD | 1.11 | 0.031 | 0.030 | 0.002 | 0.064 | 2386 | 5 | 9588 |
| 100000 | DOD | 8.33 | 0.317 | 0.294 | 0.017 | 0.631 | 22549 | 5 | 90240 |

"bytes/frame" is what the CPU path produces for the GPU each frame.
It is the draw stream words plus the visible-instance row list, at 4 bytes per visible instance.
The dirty-row upload of the instance table comes on top (below).
This table is the second of two runs on 2026-11-01.
The first differed by under 10 % in every row.
The page does not record which build was measured.

### What the numbers say

- The cull (then a scalar loop over four float arrays) is tight: 0.32 ms for 100k instances.
- Adding 100k instances costs 8 ms, because the table is filled row by row.
- Everything is far below a frame: 0.63 ms is 4 % of a 16.7 ms frame at 100k instances.
  The CPU-driven path is not the limit here.
  The GPU wall time below is.

## Memory per instance row

Computed from the element sizes of the columns in [RenderTables.h](../../Source/Render/RenderTables.h) and of the buffers in [GPUCuller.cpp](../../Source/Render/GPUCuller.cpp), not measured at run time.
The sizes of the two GPU records are fixed by `static_assert`.
Vectors and buffers can hold more capacity than the rows in use.

CPU, `InstanceTable`:

| columns | bytes per row |
|---|---:|
| `m_BoundsX`, `m_BoundsY`, `m_BoundsZ`, `m_BoundsRadius` (`f32` each) | 16 |
| `m_PassMask` (`u32`) | 4 |
| `m_WorldFromLocal` (`core::Affine`, 12 `f32`) | 48 |
| `m_Mesh`, `m_MeshGeneration`, `m_Material` (`u32` each) | 12 |
| total | 80 |

A free row adds a 4-byte entry in `m_FreeRows`, and `m_DirtyRows` holds one 8-byte version per block of 256 rows.

GPU:

| buffer | used by | bytes per row |
|---|---|---:|
| instance records (`InstanceGPU`) | both paths | 64 |
| cull records (`CullRecordGPU`) | GPU culling | 32 |
| bucket positions | GPU culling | 8 (2 words, `BUCKET_POSITION_WORDS_PER_ROW`, [GPUCuller.cpp](../../Source/Render/GPUCuller.cpp#L749)) |
| visible row list | GPU culling | 4 |
| second visible row list and visibility history | GPU culling with occlusion | 8 |

At 100,000 rows that is 8.0 MB on the CPU, and on the GPU 6.4 MB with CPU culling, 10.8 MB with GPU culling and 11.6 MB with occlusion (1 MB = 1,000,000 bytes).
The CPU path also uploads 4 bytes per visible instance each frame.

## GPU frames (offscreen, 960 x 540, 1 % of the instances move every frame)

Wall time of the whole frame:
dirty-row upload, cull, sort, stream, forward pass, submit, wait for the GPU (no readback except the last frame).

| instances | backend | visible | draws | triangles | dirty rows uploaded | CPU ms (cull+sort+stream) | frame wall ms |
|---:|---|---:|---:|---:|---:|---:|---:|
| 1000 | Direct3D 12 | 264 | 5 | 87,758 | 256 | 0.008 | 0.106 |
| 1000 | Vulkan | 264 | 5 | 87,758 | 256 | 0.008 | 0.081 |
| 10000 | Direct3D 12 | 2541 | 5 | 730,150 | 256 | 0.064 | 0.238 |
| 10000 | Vulkan | 2541 | 5 | 730,150 | 256 | 0.064 | 0.210 |
| 100000 | Direct3D 12 | 23659 | 5 | 6,800,206 | 1280 | 0.631 | 1.447 |
| 100000 | Vulkan | 23659 | 5 | 6,800,206 | 1280 | 0.632 | 1.355 |

These numbers were recorded on 2026-11-01, like the CPU table above; the page does not record which build was measured.

Notes:
- Five draw calls for any scene size, one per mesh.
  The pipeline is one, and material is a per-instance id read from a storage buffer.
  The whole draw stream for 100k instances is 11 words.
- Dirty-delta upload:
  moving 1 % of 100k rows (1000 rows) dirties 5 blocks of 256 rows.
  So 1280 rows (80 KiB) are uploaded, not the 6.4 MB table.
  The rest of each frame's upload is the visible-instance row list.
- The GPU numbers are for one RTX 4070 on one machine.
  The two backends agree within about 0.1 ms.
- Not measured:
  the frame time with the editor UI, a mobile GPU, a Release build with GCC or clang (the `window` preset builds Debug).

Screenshots (Vulkan, 640 x 360 and 512 x 288): [1k](../Screenshots/render_stress_1000.png), [10k](../Screenshots/render_stress_10000.png), [100k](../Screenshots/render_stress_100000.png).

## Golden image

`prismlab_render --golden-check Source/Render/Tests/Golden/preview_sphere.png --backend direct3d12|vulkan` renders a 256 x 256 sphere preview and compares it with [Tests/Golden/preview_sphere.png](../../Source/Render/Tests/Golden/preview_sphere.png).
The check allows a mean error of at most 1.0 of 255.
It also allows at most 0.5 % of the pixels off by more than 12 in any channel.
On the test machine both backends match the stored image exactly, with mean error 0.000 and worst channel difference 0.
The stored image was written from the Direct3D 12 run.
A different image, the plane preview, fails the check with mean error 49.5.
The tolerance is for other GPUs and drivers, where rasterization and `pow` round differently.
A mismatch writes `<golden>.actual-<backend>.png` next to the golden for inspection.

## GPU-driven tier: compute culling and indirect draws

Same machine and build as above (MSVC Release, RTX 4070), `prismlab_render --scene stress --frames N --cull cpu|gpu` with N from 60 to 100, median of the frames, Vulkan unless noted.
"CPU ms" is what the CPU spends per frame on culling.
On the CPU path that is cull + sort + stream.
On the GPU path it is recording the four compute passes.
"Frame wall ms" is the whole frame including the wait for the GPU.
SDL GPU has no timestamp queries, so the GPU time itself is not measurable.
Wall time minus CPU ms is an upper bound for it, with driver and submit included.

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

With 1 % of the instances moving every frame, so dirty rows are uploaded:

- 100k: CPU 1.519 ms, GPU 0.998 ms wall.
- 1M: CPU 13.180 ms, GPU 6.662 ms wall.
- Direct3D 12 at 1M: CPU 13.108 ms, GPU 6.680 ms, so the two backends agree.
The 1M frame uploads 1.5 MiB on the CPU path, which is transforms plus the visible row list.
The GPU path uploads 960 KiB, which is transforms plus cull records.
Both are for 10240 dirty rows.
The table and the figures for moving instances were recorded on 2026-11-01 (same machine and build as above); the page does not record which build was measured.

### Equality of the two paths

`prismlab_render_gpu_cull_*` (every backend) compares the GPU result with `CullInstances` for the 20k stress scene.
It checks that:

- The visible count is the same.
- The count per mesh is the same.
- The offsets equal the prefix sum.
- The indirect arguments (instance count, first instance) are the same per mesh.
- For every mesh the set of visible rows is the same, not only the count.
- A pass nobody draws in, an empty frustum and removed rows agree as well.
- With a depth test that hides nothing, the rows of both occlusion phases agree mesh by mesh.
The visible counts in the table differ by a handful: 2519 against 2522, 220720 against 220811.
Spheres exactly on a frustum plane are decided by float rounding, since the GPU fuses multiply-add.
It is not a different rule.

### When the GPU path pays

- The GPU path pays from about 30k instances.
  Frame wall time is 16 % lower at 30k, 24 % at 50k, 34 % at 100k and 51 % at 1M.
  Below that the CPU path is as fast or faster (10k: 0.22 against 0.27 ms) and simpler.
  `CullMode::AUTO` switches at `GPU_CULL_MIN_INSTANCES` = 30000 (and back to the CPU path only below `GPU_CULL_STAY_MIN_INSTANCES` = 24000, so a scene near the line does not flip every frame), and only where the probe recommends it (`ChooseCullMode`; on mobile the probe's recommendation selects `CullMode::GPU`).
- The gain is mostly CPU time:
  6.7 ms per frame at 1M instances for a single-threaded CPU cull.
  A parallel CPU cull (0.245 ms of frame preparation for 100k instances at 8 workers, [PERFORMANCE.md](../PERFORMANCE.md#cpu-work)) costs part of that back.
  One needing about 0.27 ms for 100k at 8 workers would need about 2.7 ms at 1M if it scaled.
  So the GPU path frees one core and about half the frame at 1M instances.
  At 1M the GPU path's 6.5 ms is the rasterization of 64 million triangles.
- What it costs:
  - No sort by material or depth.
    The CPU path's keys are not applied.
    Material is a per-instance id, so draws still merge by mesh, but front-to-back ordering for early-z is lost.
  - A non-deterministic order inside each mesh bucket.
  - One indirect command per mesh slot even when that mesh is not visible, so zero-instance draws are issued (SDL GPU, and native Vulkan without the `indirect-count` tier).
  - An extra culling table on the GPU, 32 bytes per instance, and 8 bytes per instance (two words) for its position in its mesh bucket.
- Mobile:
  measured once on 2026-12-13 on a Pixel 6 Pro (ARM Mali GPU, Android 16, Vulkan 1.3.283), stress scene at 10,000 instances, GPU against CPU culling, at an earlier development commit: 3.6x faster wall time, 5.45x faster GPU time and 29.4x less CPU time per frame.
  It was not measured on other phones.
  The probe recommends the GPU path on Android, OpenHarmony and iOS as on desktop, whenever the compute pipelines are created and the device has indirect draw (`RecommendGPUCulling` in [GPUCuller.h](../../Source/Render/GPUCuller.h)); the only mobile measurement is the Pixel 6 Pro above, and nothing was run on OpenHarmony or iOS.
  The non-zero `first_instance` of the indirect draws needs `drawIndirectFirstInstance`, which is optional on Vulkan; the native Vulkan backend enables it at device creation, and the ARM Mali GPU has it.

### What SDL GPU cannot express (needs a native Vulkan backend)

- A draw count read from a GPU buffer, such as `vkCmdDrawIndexedIndirectCount` or ExecuteIndirect with a count buffer.
  SDL's `draw_count` is a CPU argument, so empty meshes still cost an empty draw.
- Draw ID in the shader and per-draw data.
  The instance row list and `first_instance` stand in for it, which is why the indirect `first_instance` must be non-zero.
- Timestamp queries (GPU ms), mesh shaders, bindless descriptor tables and cluster/meshlet culling.
  A material table indexed by id works only through storage buffers.
  The Hi-Z pyramid is built: see the next section.
- Pipeline barriers and queue choice: SDL decides.
  The four compute passes are separate SDL compute passes, so it inserts the barriers between them.

## Hi-Z occlusion culling

`prismlab_render --scene stress --instances N --frames 100 --cull cpu|gpu [--occlusion on] --backend vulkan|direct3d12`, 1280 x 720, on the same machine as above, 2026-11-07.
The scene is the stress lattice and camera of the tables above.
The camera sits just outside one face of a dense volume, so much of the frustum is hidden behind the near instances.
This is a Debug build of the tool, MinGW GCC with the `window` preset.
The shaders are the same in any build, so only the CPU columns are inflated.
The CPU path costs 4.1 ms at 100k here against 0.64 ms in the Release table above.
Median of 100 frames, frame wall time = recording, submission and the wait for the GPU.
Occlusion needs a few frames to settle, because frame 0 draws everything and there is no depth yet.
The camera and its orbit are the ones of the tables above.

| instances | path | drawn | triangles | passes (render + compute) | attachment bytes | CPU ms | frame wall ms |
|---:|---|---:|---:|---:|---:|---:|---:|
| 100k | CPU | 23441 | 6.74 M | 1 + 0 | 3.7 MB | 4.088 | 5.170 |
| 100k | GPU frustum | 23441 | 6.74 M | 1 + 1 | 3.7 MB | 0.022 | 0.977 |
| 100k | GPU frustum + Hi-Z | 11007 | 2.57 M | 2 + 14 | 18.4 MB | 0.059 | 0.842 |
| 1M | CPU | 220750 | 63.9 M | 1 + 0 | 3.7 MB | 39.720 | 48.045 |
| 1M | GPU frustum | 220750 | 63.9 M | 1 + 1 | 3.7 MB | 0.032 | 6.463 |
| 1M | GPU frustum + Hi-Z | 66969 | 16.3 M | 2 + 14 | 18.4 MB | 0.064 | 2.274 |

The "2 + 14" pass counts were measured with one compute pass per pyramid level.
The current Hi-Z build is three dispatches (`HizPass0..2`, up to four levels each; see [Render.md](../Modules/Render.md#hi-z-occlusion-culling-off-by-default)), so the compute-pass count and the CPU recording time of the Hi-Z rows need a re-run; the drawn counts and the GPU columns do not depend on it.

Direct3D 12 at 100k:
GPU frustum 0.995 ms, with Hi-Z 0.972 ms (same drawn counts as Vulkan).
These numbers were recorded on 2026-11-07; the page does not record which build was measured.

### What the numbers say

- Where the view is mostly hidden the pass pays.
  At 1M instances the frame goes from 6.5 to 2.3 ms (65 % less), because the rasterizer draws 16 M triangles instead of 64 M.
  At 100k the gain is 14 % (0.98 to 0.84 ms), since the pyramid and the second pass eat most of it.
- What it costs:
  14 compute passes, a second forward pass, and more attachment traffic.
  The compute passes are 11 pyramid levels at 1280 x 720, two culling phases and the history update.
  Attachment traffic is 18.4 MB per frame against 3.7 MB.
  The reason is that the depth is stored once for the pyramid and colour and depth are loaded again by the second pass.
  On a tile GPU that traffic is the price to check first.
  It is not measured on one.
- The drawn count includes instances that phase 1 drew from last frame's history and this frame's depth then hides.
  They are counted in `FrameStats::m_InstancesOccluded` too, so `drawn + occluded` can exceed the frustum count while a view settles.
- A scene where nothing hides anything gains nothing and pays the cost above: `--occlusion` is off by default.
- Conservative, as tested:
  `prismlab_render_occlusion_gpu_tests` (every backend) renders a wall over a field of spheres with the camera turning.
  It compares every picture with the frustum-only picture.
  The mean difference is 0.000, and 765 of 1657 frustum-visible instances were hidden over the run.

## GPU particles

`prismlab_render --scene stress --instances 3000 --particles N --frames 120 --cull gpu --size 1280x720`, RTX 4070, Debug build of the tool (the shaders are the same in any build), median over the frames after warm-up.
The numbers are frame wall time: recording, submission and the wait for the GPU, with the 3000-instance GPU-culled scene (cull and draw) included.
Each frame runs three compute passes: reset, simulate with live-list compaction, and draw arguments.
One indirect indexed draw then draws the live particles as quads.
The CPU does none of the per-particle work.

| particles | Vulkan frame ms | Direct3D 12 frame ms | CPU ms spent by the renderer |
|---:|---:|---:|---:|
| 0 | 0.244 | 0.308 | 0.014 |
| 100,000 | 0.396 | 0.512 | 0.016 |
| 1,000,000 | 1.321 | 1.251 | 0.019 |

The date and the build of these numbers are not recorded.

- Cost per particle is about 1.1 ns of frame time at one million, taken as the difference to zero particles.
  It covers simulation and drawing together.
  GPU-only milliseconds are not measurable because SDL GPU has no timestamp queries, so this is wall time and includes the wait.
- The live count is only read back for the statistics and the test.
  In `prismlab_render_gpu_cull_gpu_tests`, after 40 steps 19,997 of 20,000 are alive on both backends.
  The draw command's instance count equals the counter, two runs agree, and probability 0 keeps all dead.
- SDL GPU cannot express here: a draw count from a GPU buffer, and timestamps.
  The live count is the instance count of one command, which works because there is one particle mesh.
  The particle pipeline does not enable blending, so particles are opaque discs.
  The three compute passes run inside one `Particles` frame graph pass; their buffers are imported into the graph.

## Native Vulkan against SDL GPU

The same stress scene through the two backends behind `render::Device`, measured on 2026-11-10.
Machine: Intel Core i7-14700KF (28 logical processors), NVIDIA GeForce RTX 4070 with driver 610.88, Windows 11, MSVC Release.
Other processes were running on the machine during the runs.
GPU timing tests did not overlap, other CPU work did.
Reproduce: `cmake --build --preset msvc-release --target prismlab_render prismlab_render_shaders`, then `prismlab_render --scene stress --instances N --frames 200 --size 960x540 --cull cpu|gpu --backend vulkan|sdlgpu-vulkan|direct3d12`.
Each number is the median of three runs.
Each run is the median of its frames after 3 warm-up frames, in milliseconds.
The orbit camera moves every frame and no instance moves.
"CPU ms" is cull + sort + stream on the CPU path and the recording of the culling passes on the GPU path.
The CPU path runs as the Forward pass's prepare job on a job system with 2 workers plus the calling thread (`TOOL_WORKER_COUNT` in [Tools/RenderTool.cpp](../../Source/Render/Tools/RenderTool.cpp)).
So it is not comparable with the single-threaded tables above.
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

- Native Vulkan is not faster than SDL GPU on Vulkan for this scene.
  Of six rows it is clearly ahead in one, 10k GPU culling with 15 % less frame wall time.
  At 1M instances the two are within 3 %.
- SDL GPU on Vulkan is ahead at 100k instances.
  It has 11 % less frame wall time on the CPU path (1.001 against 1.130 ms) and 9 % on the GPU path (0.767 against 0.839 ms).
  The cause is unknown.
- Runs of the same case differed by up to 8 % (native Vulkan, 100k, CPU path: 1.129 to 1.224 ms).
  So smaller differences are noise.
- SDL GPU on Direct3D 12 had the highest frame wall time in every row.
  It was 2 % to 20 % more than SDL GPU on Vulkan.
- The CPU path's work does not depend on the backend.
  Its CPU ms agree except at 1M, where SDL GPU on Vulkan measured 3.032 against about 2.75.
  That one row is unexplained.
- On the GPU path the native backend's CPU ms is higher, 0.050 against 0.026 at 1M.
  Recording the culling passes costs more there, by microseconds per frame.
  The cause is unknown.
- With 5 draws per frame the scene hardly exercises recording, which is where a thinner native backend would be expected to help.
  A scene with many draws is not measured.

## Planned barriers (native Vulkan)

Measured on 2026-12-02 with MSVC Release on an NVIDIA GeForce RTX 4070, 960 x 540, 200 frames.
Each cell is `off / on` in milliseconds: the median over 9 runs per side, alternated.
Reproduce: `prismlab_render --scene stress --instances N --frames 200 --size 960x540 --backend vulkan --cull cpu|gpu [--occlusion on]`, with `PRISMLAB_PLANNED_BARRIERS=0` and `1`.

| scene | CPU median | frame wall median | frame wall p95 | GPU median |
|---|---:|---:|---:|---:|
| 2000, CPU culling | 0.016 / 0.017 | 0.112 / 0.110 | 0.144 / 0.139 | 0.046 / 0.041 |
| 20000, CPU culling | 0.098 / 0.099 | 0.333 / 0.332 | 0.388 / 0.383 | 0.179 / 0.174 |
| 2000, GPU culling | 0.019 / 0.018 | 0.166 / 0.155 | 0.195 / 0.186 | 0.119 / 0.107 |
| 20000, GPU culling | 0.020 / 0.018 | 0.301 / 0.289 | 0.333 / 0.324 | 0.252 / 0.239 |
| 20000, GPU culling, occlusion | 0.036 / 0.027 | 0.370 / 0.300 | 0.414 / 0.348 | 0.311 / 0.241 |

- Frame wall time and GPU time fell in every scene (frame wall median by 0.3 % to 18.9 %, GPU median by 2.8 % to 22.5 %).
- The only values that rose are the CPU median (0.016 to 0.017) and the CPU 95th percentile (0.018 to 0.019) of the 2000-instance CPU-culling scene: one thousandth of a millisecond, the resolution of the printed value, with the runs of both sides overlapping.
- On 2026-12-02 the native Vulkan render tests (65 of them at that time, with synchronization validation on) passed with the barriers off and on, with no validation message.
- The planned barriers are the default; `PRISMLAB_PLANNED_BARRIERS=0` selects the full barrier at each pass boundary.


## Model viewer draw-list preparation

Measured on 2026-12-21 on Windows with an Intel Core i7-14700KF and MSVC 19.40.33821 (Release, `/O2`) at the release-candidate build.
[ViewerPrepareBench.cpp](../../Source/Render/Bench/ViewerPrepareBench.cpp) calls the production `BuildViewerDrawListsSystem` with warmed,
reused buffers and no GPU.
Build the `prismlab_viewer_prepare_bench` target in Release with tests enabled and run it.
The table gives the median of seven samples, each averaging enough frames to process at least one million draws.
All draws are visible and have indices; half are blended, one quarter are double-sided opaque, and positions are
unsorted with repeated distances.
The synthetic input uses no frustum, so these numbers exclude frustum tests and do
not represent complete viewer frame time.
The camera and draws stay fixed across frames.

| Draws | Opaque | Blended | Lists (us per frame) | Batches (us per frame) |
|---:|---:|---:|---:|---:|
| 100 | 50 | 50 | 0.67 | 2.82 |
| 1,000 | 500 | 500 | 7.09 | 19.33 |
| 10,000 | 5,000 | 5,000 | 70.79 | 214.04 |
| 100,000 | 50,000 | 50,000 | 927.08 | 2,651.69 |

"Lists" is `BuildViewerDrawListsSystem`, "Batches" is `BuildViewerDrawBatchesSystem` with the shadow batches included; each run produced 32 opaque and 32 shadow batches.
Three repeats of the run agreed within 8 %.
Earlier recordings of this page (2026-12-04 and 2026-12-12) came from an older bench that printed one time per draw count and are replaced by this run.

### Sorting

The distance sorts (`SortFrontToBack`, `SortBackToFront`) compute each squared
distance once and radix sort its float bits (stable, 8-bit digits, four passes at most); lists of fewer than 64 draws use
an insertion sort.
The opaque list is split into single- and double-sided draws before the sort.
The batch grouping
(`BuildViewerDrawBatchesSystem`) packs each item's five key fields, less their minimum and in as few bits as their range
needs, with the item index into a 128-bit key and radix sorts only the bytes that vary; lists of fewer than 128 items use
`std::sort`.
Source/Render/Tests/ViewerDrawSortParityTests.cpp checks the resulting order.
The bench also times
`BuildViewerDrawBatchesSystem` (shadow included), with draws spread over 64 index ranges (the "Batches" column above).

At 100,000 draws the batches take about 2.65 ms.
How much of that is the two sorts was not measured again; `prismlab_viewer_prepare_bench --zones` times the two profile zones.

## Texture codecs and mip residency

[TextureCodecBench.cpp](../../Source/Render/Tests/TextureCodecBench.cpp) compresses every image of one glTF model with the codecs the renderer already has
(BC7, BC5, BC4, ASTC 4x4, and RGBA8 as the lossless reference) and prints a plain text table.
Build the `prismlab_texture_codec_bench` target in Release with tests enabled, then run it with a model:

```
prismlab_texture_codec_bench Assets/SciFiHelmet_1k.glb [--quality fast|balanced|high] [--repeats N]
```

For each image and each distinct format that `ChooseTextureFormat` gives under four device descriptions (desktop BC, BC7 only, ASTC only, uncompressed) a row gives:

- the bytes of the full mip chain, and the bytes of the chain cut at the level a 1920 x 1080 screen needs (`GetResidentMipBytes` in [MipResidency.h](../../Source/Render/MipResidency.h));
- the encode time, the median of `--repeats` runs (default 3) on one thread, mip chain included;
- the PSNR of level 0 against the source after decoding with the library's own decoder (`DecompressLevel`);
- how many percent of its bytes the smallest format of that image would save, and the saving against the desktop choice with the gate verdict.

The totals give the same figures for each device description over all images, and say how many images were measured and how many were skipped because the source did not decode.
A policy whose images were not all compared (a failed encode or decode) shows `n/a` instead of a mean, worst case or verdict.
The resident bytes are the estimate for a texture that fits the screen once: the whole texture visible, no magnification, no partial view; a texture seen in part or magnified needs finer levels than this counts.
The gate is: pick a format only if bytes fall at least 30 percent at PSNR within 1 dB, judged against the desktop choice (per image in the rows, on the worst image in the totals).

## Timing run 2026-12-21

Commit `c787bc53ea`, build preset `msvc-release`.
Machine: Intel Core i7-14700KF (20 cores, 28 threads), 32 GB, Windows 11 Home 10.0.26300, MSVC 19.40.33821.0 (preset msvc-release).
The new column is the median of the runs given for each benchmark; the old column is the value the page held before, or - when it held none.
Numbers are rounded to 3 decimals, to 1 decimal from 1000 up, and a whole number is shown without decimals.
Each table shows the largest sizes only; the [full table of this run](Timing_2026-12-21.md) lists every number.

### `prismlab_texture_codec_bench` `SciFiHelmet_1k.glb --quality balanced --repeats 3`

Command: `build\msvc\bin\Release\prismlab_texture_codec_bench.exe Assets\SciFiHelmet_1k.glb --quality balanced --repeats 3`; 1 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| images measured | - | 4 | images |
| policy desktop: images | - | 4 | images |
| policy desktop: encode | - | 2530.1 | ms |
| policy bc7: images | - | 4 | images |
| policy bc7: encode | - | 2002.5 | ms |
| policy astc: images | - | 4 | images |
| policy astc: encode | - | 20806.7 | ms |
| policy rgba8: images | - | 4 | images |
| policy rgba8: encode | - | 61.6 | ms |

9 of 21 numbers shown.

### `prismlab_render_dod_parallel_bench`

Command: `build\msvc\bin\Release\prismlab_render_dod_parallel_bench.exe`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| workers 16: empty ParallelFor | - | 0.001 | ms |
| workers 16: cull | - | 0.025 | ms |
| workers 16: cull speed-up | - | 5.8 | x |
| workers 16: items | - | 0.036 | ms |
| workers 16: items speed-up | - | 4.61 | x |
| workers 16: sort | - | 0.183 | ms |
| workers 16: sort speed-up | - | 0.9 | x |
| workers 16: frame CPU | - | 0.327 | ms |
| workers 16: frame speed-up | - | 1.5 | x |
| workers 16: table fill | - | 1.232 | ms |
| workers 16: table fill speed-up | - | 4.57 | x |

11 of 55 numbers shown.

### `prismlab_viewer_prepare_bench`

Command: `build\msvc\bin\Release\prismlab_viewer_prepare_bench.exe`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| lists at 100 draws | 0.66 | 0.67 | us |
| lists at 1000 draws | 7.54 | 7.2 | us |
| lists at 10000 draws | 72.42 | 70.79 | us |
| lists at 100000 draws | 1,243.45 | 927.08 | us |
| batches at 100 draws | 2.93 | 2.82 | us |
| batches at 1000 draws | 25.94 | 19.7 | us |
| batches at 10000 draws | 233.10 | 203.26 | us |
| batches at 100000 draws | 5,102.30 | 2663.8 | us |

### `prismlab_frame_graph_panel_bench`

Command: `build\msvc\bin\Release\prismlab_frame_graph_panel_bench.exe`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| demo, 7 passes, per SetFrameGraph | - | 3.9 | us |
| synthetic, 50 passes, per SetFrameGraph | - | 23.81 | us |
| synthetic, 200 passes, per SetFrameGraph | - | 87.38 | us |
| synthetic, 800 passes, per SetFrameGraph | - | 392.14 | us |

### `prismlab_render` `--backend vulkan --scene stress --instances 10000 --frames 300 --size 1920x1080 --cull cpu`

Command: `build\msvc\bin\Release\prismlab_render.exe --backend vulkan --scene stress --instances 10000 --frames 300 --size 1920x1080 --cull cpu`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| median CPU | - | 0.051 | ms |
| p95 CPU | - | 0.059 | ms |
| p95 GPU timestamp time | - | 0.21 | ms |
| p95 frame time on the GPU queue | - | 0.372 | ms |
| median GPU (timestamps) | - | 0.201 | ms |
| visible instances | - | 2279 | instances |
| triangles | - | 643414 | triangles |
| barriers recorded in the last frame | - | 7 | barriers |
| dispatches in the last frame | - | 0 | dispatches |

### `prismlab_render` `--backend vulkan --scene stress --instances 10000 --frames 300 --size 1920x1080 --cull gpu`

Command: `build\msvc\bin\Release\prismlab_render.exe --backend vulkan --scene stress --instances 10000 --frames 300 --size 1920x1080 --cull gpu`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| median CPU | - | 0.019 | ms |
| p95 CPU | - | 0.049 | ms |
| p95 GPU timestamp time | - | 0.287 | ms |
| p95 frame time on the GPU queue | - | 0.372 | ms |
| median GPU (timestamps) | - | 0.277 | ms |
| visible instances | - | 2279 | instances |
| triangles | - | 643414 | triangles |
| barriers recorded in the last frame | - | 12 | barriers |
| dispatches in the last frame | - | 4 | dispatches |

### `prismlab_render` `--backend vulkan --scene stress --instances 100000 --frames 300 --size 1920x1080 --cull cpu`

Command: `build\msvc\bin\Release\prismlab_render.exe --backend vulkan --scene stress --instances 100000 --frames 300 --size 1920x1080 --cull cpu`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| median CPU | - | 0.273 | ms |
| p95 CPU | - | 0.404 | ms |
| p95 GPU timestamp time | - | 1.136 | ms |
| p95 frame time on the GPU queue | - | 1.668 | ms |
| median GPU (timestamps) | - | 1.091 | ms |
| visible instances | - | 21814 | instances |
| triangles | - | 6301404 | triangles |
| barriers recorded in the last frame | - | 7 | barriers |
| dispatches in the last frame | - | 0 | dispatches |

### `prismlab_render` `--backend vulkan --scene stress --instances 100000 --frames 300 --size 1920x1080 --cull gpu`

Command: `build\msvc\bin\Release\prismlab_render.exe --backend vulkan --scene stress --instances 100000 --frames 300 --size 1920x1080 --cull gpu`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| median CPU | - | 0.05 | ms |
| p95 CPU | - | 0.097 | ms |
| p95 GPU timestamp time | - | 1.327 | ms |
| p95 frame time on the GPU queue | - | 1.491 | ms |
| median GPU (timestamps) | - | 1.237 | ms |
| visible instances | - | 21814 | instances |
| triangles | - | 6301404 | triangles |
| barriers recorded in the last frame | - | 12 | barriers |
| dispatches in the last frame | - | 4 | dispatches |

### `prismlab_render` `--backend vulkan --scene stress --instances 400000 --frames 300 --size 1920x1080 --cull cpu`

Command: `build\msvc\bin\Release\prismlab_render.exe --backend vulkan --scene stress --instances 400000 --frames 300 --size 1920x1080 --cull cpu`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| median CPU | - | 0.924 | ms |
| p95 CPU | - | 1.27 | ms |
| p95 GPU timestamp time | - | 4.071 | ms |
| p95 frame time on the GPU queue | - | 5.369 | ms |
| median GPU (timestamps) | - | 3.781 | ms |
| visible instances | - | 89725 | instances |
| triangles | - | 25962914 | triangles |
| barriers recorded in the last frame | - | 7 | barriers |
| dispatches in the last frame | - | 0 | dispatches |

### `prismlab_render` `--backend vulkan --scene stress --instances 400000 --frames 300 --size 1920x1080 --cull gpu`

Command: `build\msvc\bin\Release\prismlab_render.exe --backend vulkan --scene stress --instances 400000 --frames 300 --size 1920x1080 --cull gpu`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| median CPU | - | 0.063 | ms |
| p95 CPU | - | 0.177 | ms |
| p95 GPU timestamp time | - | 4.552 | ms |
| p95 frame time on the GPU queue | - | 4.803 | ms |
| median GPU (timestamps) | - | 4.189 | ms |
| visible instances | - | 89725 | instances |
| triangles | - | 25962914 | triangles |
| barriers recorded in the last frame | - | 12 | barriers |
| dispatches in the last frame | - | 4 | dispatches |
