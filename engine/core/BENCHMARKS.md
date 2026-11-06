# engine::core allocator benchmarks

`prismlab_allocator_bench` (source/material/bench/AllocatorModesBench.cpp) runs each case in both allocator modes:

- `passed`: scratch and frame memory from arenas handed down (`core::ScratchScope`, `core::GetFrameAllocator`), other memory from `core::HeapAllocator()` (mimalloc);
- `global`: the same code with every allocator replaced by `core::CrtHeapAllocator()` (malloc and free).

Cases:

| Case | What runs |
|---|---|
| material Lower+Optimize, 200 and 2000 nodes | `material::Lower` then `material::Optimize` on the chain graph of the material benchmark |
| CompileFrameGraph, 64 passes | `render::CompileFrameGraph` on a chain of 64 passes with transient colour and depth targets, some culled |
| 100k alloc+free 16..256 B | 100 000 blocks of 16 to 256 bytes, freed in reverse order: C runtime heap, mimalloc, BinnedHeap (ours), arena, stack (back end), block pool |
| Array<u32> push 1M | `core::Array<u32>` grown by one million pushes, on an arena, mimalloc, BinnedHeap and the C runtime heap |

Columns: `memory`, the mode (`passed`, `global`) or, for the core patterns, the allocator; median and best time over `--repeat` runs (default 50); `new/run`, the calls to operator new in one run (std containers, counted by a replaced operator new in the benchmark only); `alloc/run` and `peak KiB`, the allocations through the allocator passed to the system and their peak live bytes, from a separate run through `core::AllocationTracker` so the timed runs carry no tracking cost.

Run (Release):

```
cmake --preset msvc
cmake --build --preset msvc-release --target prismlab_allocator_bench
build/msvc/bin/Release/prismlab_allocator_bench --repeat 50
```

## Results

Measured on Intel Core i7-14700KF (20 cores, 28 logical processors), Windows 11, MSVC 19.40.33821 Release (`/O2`), engine preset `msvc`, 2026-11-07, nothing else running (timing lock held).

| Case | memory | median ms | best ms | new/run | alloc/run | peak KiB |
|---|---|---|---|---|---|---|
| material Lower+Optimize 200 nodes | passed | 0.058 | 0.046 | 267 | 663 | 28.8 |
| material Lower+Optimize 200 nodes | global | 0.141 | 0.117 | 267 | 861 | 28.8 |
| material Lower+Optimize 2000 nodes | passed | 1.677 | 1.462 | 369 | 6511 | 333.8 |
| material Lower+Optimize 2000 nodes | global | 2.464 | 2.300 | 369 | 8508 | 333.8 |
| CompileFrameGraph 64 passes | passed | 0.031 | 0.030 | 227 | 5 | 0.6 |
| CompileFrameGraph 64 passes | global | 0.031 | 0.030 | 227 | 5 | 0.6 |
| 100k alloc+free 16..256 B | crt | 6.826 | 6.114 | 0 | 100000 | 13224.1 |
| 100k alloc+free 16..256 B | mimalloc | 0.687 | 0.662 | 0 | 100000 | 13224.1 |
| 100k alloc+free 16..256 B | binned | 1.422 | 1.364 | 0 | 100000 | 13224.1 |
| 100k alloc+free 16..256 B | arena | 0.297 | 0.273 | 0 | 100000 | 13224.1 |
| 100k alloc+free 16..256 B | stack | 0.210 | 0.208 | 0 | 100000 | 13224.1 |
| 100k alloc+free 16..256 B | pool | 0.517 | 0.467 | 0 | 100000 | 13224.1 |
| Array<u32> push 1M | arena | 0.444 | 0.433 | 0 | 1 | 4096.0 |
| Array<u32> push 1M | mimalloc | 0.524 | 0.519 | 0 | 18 | 6144.0 |
| Array<u32> push 1M | binned | 1.531 | 1.468 | 0 | 18 | 6144.0 |
| Array<u32> push 1M | crt | 1.411 | 1.330 | 0 | 18 | 6144.0 |

`--repeat 50`; scratch arena peak 64498.7 KiB, frame arena peak 0.8 KiB.
In the material cases `passed` is about 2.4 times (200 nodes) and 1.5 times (2000 nodes) faster than `global` by median; `CompileFrameGraph` is level in both modes (it makes 5 allocations).
mimalloc is 9.9 times faster than the C runtime heap in the alloc+free pattern; the arena and the stack are 2.3 and 3.3 times faster than mimalloc.

## SIMD math (core/Math.h)

`simd_math_bench`, Release, built with `-DENGINE_CORE_BENCH=ON`, backend SSE2 (the baseline of an x86-64 build without extra flags), 1 048 576 elements, best of 15; ns per element:

| Function | scalar | SIMD | speed-up |
|---|---|---|---|
| Mat4 x Mat4 (chain) | 11.239 | 4.134 | x2.72 |
| Mat4 x Vec4 | 0.883 | 1.682 | x0.52 |
| TransformPoints (SoA) | 1.172 | 0.460 | x2.55 |
| TransformPoints (Vec3[]) | 1.390 | 0.741 | x1.87 |
| TransformSpheres | 13.725 | 10.860 | x1.26 |
| ComposeAffines | 13.165 | 3.763 | x3.50 |
| TransformAabb | 4.713 | 2.649 | x1.78 |
| CullSpheres | 3.164 | 1.396 | x2.27 |

Both culling paths keep 398 376 of the spheres.
`Mat4 x Vec4` is slower with SIMD at this backend (0.52 times the scalar speed).
No AVX2 or SSE4.1 run was made.
