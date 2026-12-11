# Performance Architecture & Contributor Guide

This document records the measured performance architecture of PrismLab, why each technique was chosen over common alternatives, and how to add new structs, passes, or systems without regressing frame time or memory hygiene.

---

## 1. Measured Release Numbers (RTX 4070, i7-14700KF, MSVC Release)

| Workload | Before | After | Gain |
|---|---:|---:|---:|
| `20,000` helmets Vulkan (`SciFiHelmet_1k` + `FlightHelmet_1k`) — triangles/frame | `295,877,022` | `66,804,928` | `4.43×` fewer |
| `20,000` helmets Vulkan — median GPU (`p95`) | `28.147 ms` (`32.100 ms`) | `9.600 ms` (`9.796 ms`) | `2.93×` faster (`104 FPS`) |
| `20,000` helmets Vulkan — median CPU | `0.378 ms` | `0.048 ms` | `7.88×` faster |
| `20,000` helmets Vulkan — per-frame upload / draw commands | `68 KiB` / `7` draws | `0 KiB` / `1` draw | zero steady-state upload |
| `IBL` bake (`--ibl-bench --env studio`, `256` showcase, 8 threads) | `154.4 ms` (`1054.5 ms` 1T) | `124.9 ms` (`903.5 ms` 1T) | `1.24×` faster (`7.2×` scaling) |
| `IBL.cpp.obj` Release packed SIMD (`addps`/`mulps`) | `0` | `55` | vectorized mip downsample |
| `render::LightRecord` cache-line layout (`prismlab_cli --cache-lines`) | `60 B` (`87.5%` straddling) | `64 B` (`0.0%` straddling) | `1.00` row/cache-line |
| Model viewer draw lists, `100,000` draws (`prismlab_viewer_prepare_bench`) | `8,617 us` | `1,243 us` | `6.9×` faster (radix sort) |
| Model viewer batches, `100,000` draws, shadow included | `11,056 us` | `5,102 us` | `2.2×` faster (packed-key radix sort) |
| Frame Graph panel rebuild, `800` passes (`prismlab_frame_graph_panel_bench`) | `49,244 us` | `611 us` | `80×` faster (`StringID` names) |

### Mobile Hardware Verification (Pixel 6 Pro, ARM Mali GPU, Android 16, `arm64-v8a`, Vulkan `1.3.283`)
- **Live capability tiers (`--caps`, `EXIT=0`):** `bindless`, `buffer-address`, `local-read` (`VK_KHR_dynamic_rendering_local_read`), `transient`, `aliasing`, `timestamps`, `pipeline-cache`, and `wave-ops` (`subgroupSize = 16`) are all **`on`**; `indirect-count` and `async-compute` are `absent`, and `multiDrawIndirect = 0` (`maxDrawIndirectCount = 1`).
- **PBR golden renders on ARM Mali (`--backend vulkan`, all `EXIT=0`):** `preview_sphere.png` (mean error `0.017`), `viewer_material_grid.png` (mean error `0.030`), and `viewer_lit_grid.png` (mean error `0.019`) — all **`0.000%` off pixels** (max channel diff `1–2`).
- **CPU IBL bake on ARM64 NEON (`--ibl-bench --env sky`, 8 threads):** `43.18 s` 1T -> `9.01 s` job system (**`4.8×` scaling**, byte-identical across thread counts).
- **Mobile adaptations:** `multiDrawIndirect` is optional in `VulkanDevice.cpp` (falling back to a single-indirect draw loop in `VulkanCommands.cpp` when `maxDrawIndirectCount <= 1`), PBR shaders use `min16float` (`FP16`) intermediates where golden parity stays `0.000%`, thermal-headroom LOD scaling wires into `Platform/Thermal.h`, and event-driven idle redraw avoids burning battery/heat when the editor is idle.

---

## 2. Core Optimizations & Why Alternatives Were Rejected

### GPU-Driven Culling, LOD & Wave Aggregation (`Source/Render/Shaders/Cull.hlsl`, `GpuCuller.cpp`)
- **What we do:** `ModelShowcase` builds 3–4 `meshoptimizer` LOD index ranges per mesh. `Cull.hlsl` performs two-phase Hi-Z occlusion culling, selects the coarsest LOD within `GPU_LOD_MAX_ERROR_PIXELS` (`1.0 px`) using conservative near-side sphere depth, buckets visible instances by `(mesh, lod)` using SM 6.0 wave-ballot aggregation (`CSCountWave`, gated on `DEVICE_TIER_WAVE_OPS` with a portable `CSCount` fallback), and submits **1** `vkCmdDrawIndexedIndirectCount` call.
- **Why not CPU culling or per-mesh draws:** CPU culling streams `68+ KiB`/frame and records separate draws; GPU-driven indirect culling keeps `0 KiB`/frame steady-state uploads and `0.048 ms` CPU.
- **Why exact `uint` index ranges:** Storing index offsets in `float` loses integer precision above `16,777,216`; `MeshRecordGpu` keeps all index offsets and counts as `u32`.

### Zero-Allocation DOD Containers & Eliminating Node-Based Maps (`Source/Core/FlatMap.h`, `Array.h`, `Arena.h`)
- **What we do:**
  - Hot paths use dense integer handles (`HandlePool`, `SlotTable`), `core::Array<T>` (explicit `core::Allocator`, `memcpy` growth, in-place arena growth, no exceptions), and `core::Arena` (O(1) bulk reset).
  - External content-hash boundaries (`ShaderService`, `MaterialDocument` thumbnail cache, `MaterialX`, `Reflect/Registry`) use open-addressed **`core::FlatMap`** (contiguous array, linear probing, zero per-node heap allocations).
  - Dense import/navigation indices (`GltfImport`, `NavigationSelection`) use flat arrays indexed by slot ID instead of `std::map` / `std::unordered_map`.
- **Why not `std::map` / `std::unordered_map`:** Tree/bucket nodes chase pointers across heap allocations, thrash L1/L2 caches, and bypass custom allocators.

### Sorting and Interned Names (`Core/RadixSort.h`, `Render/ViewerDrawLists.cpp`, `Core/StringID.h`)
- **What we do:** Per-frame draw lists sort precomputed keys with a stable 8-bit LSD radix sort on reused scratch: a squared distance's float bits (non-negative, so they order like the floats), or a batch key packed from its fields' ranges into 128 bits with only the varying bytes sorted. Short lists keep an insertion sort or `std::sort`. Names that are stored, compared or copied many times are interned into a `core::StringTable` and handled as 4-byte `core::StringID`s.
- **Why not a comparison sort:** The merge sort recomputed two distances per comparison and moved through the draws in scattered order; the radix sort reads each key once (`Source/Render/BENCHMARKS.md`). Parity tests prove the exact order of the replaced sorts.
- **Measured and not adopted:** a SwissTable-style group probe for `core::FlatMap` and a free-slot bitset for `core::SlotTable`. Numbers and reasons are in `Source/Core/BENCHMARKS.md`.
- **Considered and not adopted:** a lock-free queue in front of the log sink. No queue was built or benchmarked; the logging benchmark measures only the existing synchronous sinks (the log holds no lock; the default sink is limited by the file write itself), with notes in `Source/Core/BENCHMARKS.md`.

### Concurrency: Designing Locks Out vs Mutexes vs Spinlocks (`Source/Jobs/`, `ShaderService.cpp`, `ContentUri.cpp`)
- **What we do:**
  - `Source/Jobs` uses lock-free Chase-Lev work-stealing deques (separated cache lines for owner `bottom` vs stealer `top`) and keeps OS sleep primitives (`WaitOnAddress` / `std::condition_variable`) only for idle worker parking (`0%` idle CPU).
  - `ShaderService` checks memory cache under lock, performs disk reads and zstd decompression **unlocked**, then reacquires with packaged-over-memory-over-disk precedence.
  - `ContentUri` uses an allocation-free sequence lock (`std::atomic` counter) instead of a mutex or leaked heap snapshots.
- **Why not user-space spinlocks or `std::future`:** Pure spinlocks suffer OS preemption convoying on Windows/Linux (Windows `SRWLOCK` already performs a short adaptive spin before sleeping); `std::future` heap-allocates a shared control block + mutex per future.

### CPU Vectorization & Cache-Line Hygiene (`Source/Render/IBL.cpp`, `Source/Core/Simd.h`)
- **What we do:** Prefer compiler auto-vectorization first via contiguous SoA arrays, 16-byte alignment, and `PRISMLAB_RESTRICT` pointers (`Core/BasicTypes.h`); use explicit SIMD (`Core/Simd.h` — SSE2/AVX2 on x86-64, NEON on ARM64) only where Release disassembly proves the compiler stayed scalar (as in `IBL.cpp` `BuildSourceMips`, verified via `dumpbin /DISASM`: `0` -> `55` packed SIMD instructions, byte-identical across thread counts).

---

## 3. Contributor Guide: Extending PrismLab Without Performance Regressions

1. **Adding a new hot struct:**
   - Order fields largest-to-smallest (16-byte `Vec4` / pointers -> 8-byte -> 4-byte -> 1-byte flags) and verify with `prismlab_cli --cache-lines <TypeName>` (`0%` straddling for hot per-instance/per-light arrays).
   - Keep cold debug/UI metadata out of hot GPU or per-frame tables.
2. **Adding a new pass or subsystem:**
   - Never add `std::map`, `std::unordered_map`, `std::set`, `std::function`, `std::shared_ptr`, or unapproved `std::mutex` in hot modules (`Tools/check.py` enforces this mechanically in `lint_step`).
   - Prefer direct generational handles (`HandlePool` / `SlotTable`) or dense `core::Array<T>` over hash maps; use `core::FlatMap` only at external string/content-hash boundaries.
   - Route per-frame or per-compile scratch work through a resettable `core::Arena` or reused member buffer (`clear()`), never a fresh per-frame `std::vector`.
   - Use early returns (guard clauses) to keep control flow flat and readable.
3. **Verifying changes:**
   - Run `python -IB Tools/check.py --fast` (format, container/layer/doc-link lint, tools, SPIR-V validation, CTests).
   - Measure Release benchmarks (`prismlab_render --ibl-bench`, `--scene stress --cull gpu`, `prismlab_cli --cache-lines`) before and after any hot-path change.
