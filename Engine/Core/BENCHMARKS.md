# engine::core allocator benchmarks

`prismlab_material_allocator_bench` (Source/Material/Bench/AllocatorModesBench.cpp) runs each case in both allocator modes:

- `passed`: scratch and frame memory come from arenas handed down, through `core::ScratchScope` and `core::GetFrameAllocator`.
  Other memory comes from `core::HeapAllocator()`, which is mimalloc.
- `global`: the same code with every allocator replaced by `core::CrtHeapAllocator()` (malloc and free).

Cases:

| Case | What runs |
|---|---|
| material Lower+Optimize, 200 and 2000 nodes | `material::Lower` then `material::Optimize` on the chain graph of the material benchmark |
| CompileFrameGraph, 64 passes | `render::CompileFrameGraph` on a chain of 64 passes with transient colour and depth targets, some culled |
| 100k alloc+free 16..256 B | 100 000 blocks of 16 to 256 bytes, freed in reverse order: C runtime heap, mimalloc, BinnedHeap (ours), arena, stack (back end), block pool |
| Array<u32> push 1M | `core::Array<u32>` grown by one million pushes, on an arena, mimalloc, BinnedHeap and the C runtime heap |

Columns:

- `memory`: the mode (`passed`, `global`) or, for the core patterns, the allocator.
- median and best time over `--repeat` runs (default 50).
- `new/run`: the calls to operator new in one run. A replaced operator new in the benchmark counts them, for std containers.
- `alloc/run` and `peak KiB`: the allocations through the allocator passed to the system, and their peak live bytes.
  They come from a separate run through `core::AllocationTracker`, so the timed runs carry no tracking cost.

Run (Release):

```
cmake --preset msvc
cmake --build --preset msvc-release --target prismlab_material_allocator_bench
build/msvc/bin/Release/prismlab_material_allocator_bench --repeat 50
```

## Results

Measured on 2026-11-07 on an Intel Core i7-14700KF with 20 cores and 28 logical processors.
The system was Windows 11 with nothing else running.
The build was MSVC 19.40.33821 Release (`/O2`) with the engine preset `msvc`.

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

These runs used `--repeat 50`.
The scratch arena peak was 64498.7 KiB and the frame arena peak was 0.8 KiB.
In the material cases `passed` is faster than `global` by median.
It is about 2.4 times faster with 200 nodes and 1.5 times with 2000 nodes.
`CompileFrameGraph` is level in both modes, because it makes 5 allocations.
mimalloc is 9.9 times faster than the C runtime heap in the alloc+free pattern.
The arena and the stack are 2.3 and 3.3 times faster than mimalloc.

## SIMD math (Core/Math.h)

`engine_core_simd_math_bench` was built in Release with MSVC and `-DENGINE_CORE_BENCH=ON`.
The backend is SSE2, the baseline of an x86-64 build without extra flags.
Each run used 1 048 576 elements, best of 15.
Times are ns per element:

| Function | scalar | SIMD | speed-up |
|---|---|---|---|
| Mat4 x Mat4 (chain) | 11.205 | 4.142 | x2.71 |
| Mat4 x Vec4 (single call) | 0.893 | 0.883 | x1.01 (both are the plain code, see below) |
| TransformVec4s (Vec4[]) | 2.407 | 0.962 | x2.50 |
| TransformPoints (SOA) | 1.163 | 0.441 | x2.64 |
| TransformPoints (Vec3[]) | 1.382 | 0.744 | x1.86 |
| TransformSpheres | 13.698 | 10.524 | x1.30 |
| ComposeAffines | 12.919 | 3.745 | x3.45 |
| TransformAabb | 4.860 | 2.649 | x1.83 |
| CullSpheres | 3.193 | 1.400 | x2.28 |

Both culling paths keep 398 376 of the spheres.
AVX2 and SSE4.1 are not benchmarked here.

### Mat4 x Vec4

An early version of `Multiply(Mat4, Vec4)` used the vector unit for a single vector.
It multiplied each matrix row by the vector, transposed the four products (eight shuffles) and added the columns.
It took 1.68 ns against 0.88 ns for the plain loop (x0.52).
Other variants, in the same loop shape (SSE2, ns per call):

- Loading the `Vec4` as one vector and storing the result straight into a `Vec4` took 3.03.
  This is slower because four scalar stores followed by one 16-byte load cannot be forwarded by the store buffer.
- Holding the matrix columns in registers in the caller took 0.95 to 1.00, level with the plain loop.
- The same column form over an array of `Vec4` took 1.15 against 2.45 for the plain loop over an array (x2.1).

The plain loop wins for one call.
The compiler overlaps the independent products of neighbouring calls.
A row-major matrix also cannot be used as columns without a transpose.
So `Multiply(Mat4, Vec4)` is the plain code, and `TransformVec4s` (matrix transposed once, then broadcast of each component) is the SIMD path for many vectors.
A dependent chain of single calls (latency instead of throughput) is not benchmarked.
