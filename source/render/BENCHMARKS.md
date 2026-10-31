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
