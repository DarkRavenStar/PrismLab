# Renderer benchmarks (R1)

Evidence level 3: measured on this PC, 2026-11-01, MSVC 19.40 Release (`/O2`), Intel Core i7-14700KF (28 logical processors), NVIDIA GeForce RTX 4070, Windows 11, run on an otherwise idle machine.
Reproduce: `python -I tools/check.py --compilers msvc` builds the tool; for Release use `cmake --build build/msvc --config Release --target prismlab_render`, then `prismlab_render --scene stress --bench --instances N --frames 200`.

## What is measured

The CPU work of one frame for one pass, from the camera to a ready draw stream: frustum cull, sort keys, radix sort, draw stream encoding (`PrepareDrawStream` / `EntityPrepareDrawStream`).
The same scene feeds both versions ([stress.h](stress.h)): N instances on a jittered lattice, 5 procedural shapes (cube, sphere, torus, cylinder, plane), 32 material variants, a 30 degree camera just outside the volume that orbits 0.01 rad per frame, so roughly a quarter of the instances is visible and the visible set changes every frame.
Median of 200 frames after 3 warm-up frames, milliseconds.

- **DOD** = [scene.h](scene.h) + [cull.h](cull.h): one struct of arrays, one branch-free loop over four bound arrays and the pass mask.
- **entity store** = [instances_entities.h](instances_entities.h) on `engine/entities`: a per-entity cull system that writes a result component, then a collect system, then the shared sort and stream.
- "build" is the time to add every instance (DOD `AddInstance` x N; entity store `Create` + 6 `Add` commands per entity + one flush).

## CPU, DOD against entity store

| instances | version | build ms | cull ms | keys+sort ms | stream ms | CPU ms | visible | draws | bytes/frame |
|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1000 | DOD | 0.36 | 0.003 | 0.004 | 0.000 | 0.008 | 267 | 5 | 1112 |
| 1000 | entity store 0 workers | 0.56 | 0.006 | 0.003 | 0.000 | 0.009 | 267 | 5 | 1112 |
| 1000 | entity store 4 workers | 0.60 | 0.007 | 0.003 | 0.000 | 0.011 | 267 | 5 | 1112 |
| 1000 | entity store 8 workers | 0.48 | 0.009 | 0.003 | 0.000 | 0.012 | 267 | 5 | 1112 |
| 10000 | DOD | 1.11 | 0.031 | 0.030 | 0.002 | 0.064 | 2386 | 5 | 9588 |
| 10000 | entity store 0 workers | 5.77 | 0.054 | 0.017 | 0.002 | 0.074 | 2386 | 5 | 9588 |
| 10000 | entity store 4 workers | 4.41 | 0.037 | 0.017 | 0.002 | 0.056 | 2386 | 5 | 9588 |
| 10000 | entity store 8 workers | 4.47 | 0.038 | 0.017 | 0.002 | 0.057 | 2386 | 5 | 9588 |
| 100000 | DOD | 8.33 | 0.317 | 0.294 | 0.017 | 0.631 | 22549 | 5 | 90240 |
| 100000 | entity store 0 workers | 66.71 | 0.922 | 0.172 | 0.017 | 1.113 | 22549 | 5 | 90240 |
| 100000 | entity store 4 workers | 48.19 | 0.312 | 0.168 | 0.017 | 0.496 | 22549 | 5 | 90240 |
| 100000 | entity store 8 workers | 49.33 | 0.266 | 0.166 | 0.017 | 0.451 | 22549 | 5 | 90240 |

"bytes/frame" is what the CPU path produces for the GPU each frame: the draw stream words plus the visible-instance row list (4 bytes per visible instance); it is the same for both versions because they build the same stream.
The dirty-row upload of the instance table comes on top (below).
Measured twice on 2026-11-01 (this table is the second run; the first differed by under 10 % in every row).

Both versions produce the same draw stream (tested: [tests/render_tests.cpp](tests/render_tests.cpp), `EntityAndDodBuildTheSameStream`, and the entity store result is identical at 0, 3, 8 and 27 workers).
The "keys+sort" column differs because the entity store collect step already computed the keys inside the cull system, so its second column only holds the radix sort; the CPU column is the fair total.

### What the numbers say

- At one thread the DOD cull is about 3 times faster (0.32 ms against 0.92 ms for 100k): one tight loop over four float arrays against a function call per entity that reads five components and writes one.
- With the scheduler's parallel chunks the entity store cull catches up and passes DOD (0.27 to 0.31 ms at 4 to 8 workers, 100k), which is the point of the access declarations: the cut into chunks is free for the programmer.
  The total CPU time drops below DOD (0.45 to 0.50 ms against 0.63 ms), because the per-entity cull result already carries the sort key.
- Adding 100k entities costs 48 to 67 ms against 8 ms for the table: every entity is created by commands, and the structural flush moves rows.
  That cost is paid on load, not per frame, but it is the argument for building the render table (DOD) from the editor's entity store entities with a sync system instead of making the render path walk entities.
- More workers help little beyond a few at this size: 4 workers give a 0.31 ms cull and 8 workers 0.27 ms at 100k, because the per-row work is a few dozen instructions and the chunk hand-out starts to matter (one run each, not a statistical comparison).
- Everything is far below a frame: 0.63 ms is 4 % of a 16.7 ms frame at 100k instances in the DOD path.
  The CPU-driven path is not the limit here; the GPU wall time below is.

Verdict: render tables stay DOD; entity store is for the editor-side objects and the same loop can be parallel there.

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
On this PC both backends match the stored image exactly (mean error 0.000, worst channel difference 0), which was written from the Direct3D 12 run.
A different image (the plane preview) fails the check (mean error 49.5), so the check discriminates.
The tolerance is for other GPUs and drivers, where rasterization and `pow` round differently; a mismatch writes `<golden>.actual-<backend>.png` next to the golden for inspection.

## GPU-driven tier (stage R3): compute culling and indirect draws

Same machine and build as above (MSVC Release, RTX 4070), `prismlab_render --scene stress --frames 60..100 --cull cpu|gpu`, median of the frames, Vulkan unless noted.
"CPU ms" is what the CPU spends per frame on culling (CPU path: cull + sort + stream; GPU path: recording the four compute passes).
"Frame wall ms" is the whole frame including the wait for the GPU: SDL GPU has no timestamp queries, so the GPU time itself is not measurable; wall time minus CPU ms is an upper bound for it (driver and submit included).

| instances | visible | path | CPU ms | frame wall ms |
|---:|---:|---|---:|---:|
| 10k | 2519 | CPU (R1) | 0.064 | 0.219 |
| 10k | 2522 | GPU (R3) | 0.011 | 0.273 |
| 30k | n/a | CPU (R1) | 0.197 | 0.531 |
| 30k | n/a | GPU (R3) | 0.012 | 0.447 |
| 50k | n/a | CPU (R1) | 0.316 | 0.775 |
| 50k | n/a | GPU (R3) | 0.015 | 0.593 |
| 100k | 23430 | CPU (R1) | 0.636 | 1.470 |
| 100k | 23420 | GPU (R3) | 0.017 | 0.972 |
| 1M | 220720 | CPU (R1) | 6.686 | 13.168 |
| 1M | 220811 | GPU (R3) | 0.020 | 6.503 |

With 1 % of the instances moving every frame (dirty rows uploaded): 100k CPU 1.519 ms / GPU 0.998 ms wall; 1M CPU 13.180 / GPU 6.662 ms wall; Direct3D 12 at 1M: CPU 13.108 / GPU 6.680 ms, so the two backends agree.
The 1M frame uploads 1.5 MiB (CPU path: transforms plus the visible row list) or 960 KiB (GPU path: transforms plus cull records) for 10240 dirty rows.

### Equality of the two paths

`prismlab_render_gpu_cull_*` (both backends) compares the GPU result with `CullInstances` for the 20k stress scene: same visible count, same count per mesh, offsets equal to the prefix sum, indirect arguments (instance count, first instance) per mesh, and for every mesh the same set of visible rows (not only the same count); a pass nobody draws in, an empty frustum and removed rows agree as well.
The visible counts in the table differ by a handful (2519 against 2522, 220720 against 220811): spheres exactly on a frustum plane are decided by float rounding (the GPU fuses multiply-add), not by a different rule.

### Verdict

- The GPU path pays from about 30k instances (16 % lower frame wall time at 30k, 24 % at 50k, 34 % at 100k, 51 % at 1M); below that the CPU path is as fast or faster (10k: 0.22 against 0.27 ms) and simpler. `CullMode::AUTO` switches at `GPU_CULL_MIN_INSTANCES` = 30000, and only where the probe recommends it.
- What it buys is mostly CPU time: 6.7 ms per frame at 1M instances for a single-threaded CPU cull. A parallel CPU cull would cost part of that back (the entity store version needed 0.27 ms for 100k at 8 workers, so about 2.7 ms at 1M if it scaled), so the honest claim is "frees one core and about half the frame at 1M", not "the CPU path cannot do it". At 1M the GPU path's 6.5 ms is the rasterization of 64 million triangles.
- What it costs: no sort by material or depth (the CPU path's keys are not applied; material is a per-instance id so draws still merge by mesh, but front-to-back ordering for early-z is lost), a non-deterministic order inside each mesh bucket, one indirect command per mesh slot even when that mesh is not visible (zero-instance draws are issued), and an extra culling table (32 bytes per instance) on the GPU.
- Mobile: not measured (no device), so level 0 there. The CPU path is the default on Android, OpenHarmony and iOS (the probe never recommends the GPU path there); the reasons to expect trouble are the non-zero `first_instance` in indirect draws (needs `drawIndirectFirstInstance`, optional on Vulkan), slow storage-buffer loads on tile GPUs and atomics throughput.

### What SDL GPU cannot express (needs the native Vulkan backend)

- A draw count read from a GPU buffer (`vkCmdDrawIndexedIndirectCount`, ExecuteIndirect with a count buffer): SDL's `draw_count` is a CPU argument, so empty meshes still cost an empty draw.
- Draw ID in the shader and per-draw data: the instance row list and `first_instance` stand in for it, which is why the indirect `first_instance` must be non-zero.
- Timestamp queries (GPU ms), mesh shaders, bindless descriptor tables (a material table indexed by id works only through storage buffers), cluster/meshlet culling, a hierarchical depth buffer pass (it needs compute on a depth texture: possible in principle, not built).
- Pipeline barriers and queue choice: SDL decides; the four compute passes are separate SDL compute passes so it inserts the barriers between them.

## GPU particles (stage R7)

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
