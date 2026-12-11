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

## Interned names: StringID (Core/StringID.h)

`engine_core_string_id_bench` (Bench/StringIDBench.cpp) interns 20,000 distinct names of about 45 characters, each eight
times (160,000 calls), into `core::StringTable` and into the `core::FlatMap<std::string, u32>` the importers use, then finds
every name again by `std::string_view`, compares neighbouring names and copies the list. Measured 2026-12-12, i7-14700KF,
MSVC Release, median of seven samples, two runs, microseconds:

| Operation | std::string | StringID |
|---|---:|---:|
| intern 160,000 names | 13,233 / 17,268 | 10,928 / 11,410 |
| find 160,000 names | 9,314 / 9,547 | 9,785 / 9,925 |
| 160,000 equality tests | 1,319 / 2,014 | 195 / 194 |
| copy the 160,000-name list | 22,500 / 21,816 | 31 / 18 |

Finding by text costs the same (hashing the text dominates); the gains are in storing each text once, comparing and
copying ids. The first user is the Frame Graph panel (Editor/FrameGraphPanel.cpp), which rebuilds its canvas rows whenever
the renderer's plan changes. Its socket names are interned instead of copied into a `std::deque<std::string>`, a socket finds
its texture through a table indexed by StringID instead of a scan, and a reader finds its writers through per-name lists
instead of comparing names across every socket pair (Tests/FrameGraphPanelTests.cpp checks the links against that scan).
`prismlab_frame_graph_panel_bench`, microseconds per `SetFrameGraph`, two alternating runs:

| Plan | Before | After |
|---|---:|---:|
| demo, 7 passes | 6.63 / 6.45 | 5.99 / 5.86 |
| 50 passes, 247 sockets | 238.28 / 228.31 | 38.63 / 37.81 |
| 200 passes, 997 sockets | 2,488.08 / 2,540.39 | 144.83 / 141.71 |
| 800 passes, 3,997 sockets | 48,518.79 / 49,968.70 | 601.70 / 620.75 |

## Logging from many threads (Core/Log.cpp)

`core::Log` and `core::LogTo` hold no lock: each call checks the level, formats into a stack buffer and calls the sink.
`engine_core_log_bench` (Bench/LogBench.cpp) logs a three-argument line (`%u %u %f`) from 1 to 16 threads at once, best of
three runs, 2026-12-12, i7-14700KF (8 performance cores), MSVC Release:

| Threads | Dropping sink, ns per line per thread | lines per ms in all | Default sink to a file, ns per line per thread | lines per ms in all |
|---:|---:|---:|---:|---:|
| 1 | 303 | 3,304 | 3,656 | 274 |
| 2 | 307 | 6,507 | 8,561 | 234 |
| 4 | 324 | 12,364 | 21,173 | 189 |
| 8 | 388 | 20,614 | 42,544 | 188 |
| 16 | 499 | 32,050 | 85,837 | 186 |

A line below the minimum level costs 2.4 ns. With a sink that drops the line, throughput grows with the threads (the cost is
`vsnprintf`), so the log itself has no contention to remove. With the default sink the file write serializes the threads.
The same measurement with three sinks, 50,000 lines per thread written to a file: `fprintf` 271 and 190 lines per ms (1 and
8 threads), one `fwrite` of the formatted line 279 and 198, `WriteFile` on the stderr handle (no C runtime lock) 293 and 145.
The limit is the write itself, not a user-space lock, so a lock-free queue in front of the same sink would only help by
batching writes on a background thread; that makes logging asynchronous, and the lines logged just before an assert or a
crash would be lost unless every exit path drained the queue. Not adopted: logging is not on a hot path, and the default
sink stays synchronous. Tests/LogConcurrencyTests.cpp logs from eight threads at once and checks that every line arrives
whole and in its thread's order, and that filtered lines never reach the sink.

## Container layouts considered: SwissTable probing and a free-slot bitset

`engine_core_container_bench` (Bench/ContainerBench.cpp), 2026-12-12, i7-14700KF, MSVC Release, nanoseconds per
operation, median of seven samples; two runs, separated by `/`.

`core::FlatMap<u64, u32>` (linear probing over 16-byte slots, grows at 3/4) against a SwissTable-style map written in the
bench (16 control bytes per group compared with one SSE2 `pcmpeqb`, a 7-bit hash fragment per slot, keys and values in
their own arrays, triangular probing over groups, grows at 7/8), random u64 keys, lookups in shuffled order:

| Entries | Insert flat | Insert swiss | Hit flat | Hit swiss | Miss flat | Miss swiss |
|---:|---:|---:|---:|---:|---:|---:|
| 1,000 | 13.86 / 11.47 | 32.83 / 30.81 | 3.52 / 3.23 | 5.83 / 5.18 | 3.82 / 3.34 | 9.33 / 5.25 |
| 64,000 | 72.29 / 42.59 | 45.16 / 43.52 | 9.29 / 8.82 | 8.99 / 8.56 | 16.34 / 14.58 | 6.10 / 5.82 |
| 1,000,000 | 63.41 / 60.21 | 56.61 / 61.70 | 21.61 / 23.06 | 41.70 / 42.92 | 32.64 / 32.39 | 12.91 / 11.46 |

The group probe wins on misses in large tables (a miss stops at the first group with an empty byte), but a hit reads three
places (control byte, key, value) where FlatMap reads one slot, so hits are slower at 1,000 and 1,000,000 entries, and
small tables insert slower. FlatMap's users (shader cache, thumbnail cache, MaterialX import, the reflection registry, now
StringTable) look up keys that are mostly present, in tables of hundreds to thousands of entries. Not a clear win: FlatMap
stays as it is. A tuned SwissTable (keys and values in one slot array, abseil's probing details) might do better than this
version; that was not measured.

`core::SlotTable` (a LIFO free list in its 8-byte rows) against a two-level bitset of free slots (a summary word per 64
words; allocation takes the lowest free slot with two count-trailing-zeros), 1,048,576 slots. Churn frees a random live
slot and allocates one; visiting walks every slot in use, as Graph.cpp's topological sort and List* functions do with
IsSlotInUse:

| In use | Churn table | Churn bitset | Visit table (per live slot) | Visit bitset |
|---:|---:|---:|---:|---:|
| 10 % | 7.90 / 7.85 | 24.15 / 24.40 | 14.94 / 14.73 | 0.85 / 0.87 |
| 50 % | 15.86 / 20.28 | 66.25 / 104.28 | 8.25 / 8.35 | 0.83 / 0.82 |
| 90 % | 22.98 / 19.12 | 121.38 / 131.39 | 1.47 / 1.52 | 0.81 / 0.83 |

The bitset visits the slots in use 2 to 18 times faster (most on sparse tables), but every allocation and free is 3 to 7
times slower, because finding the lowest free slot scans the summary words. The graph tables' visits do far more work per
slot than the scan (dependent loads per link), and handles are allocated and freed on every edit, so SlotTable keeps its
free list. A live-slot bitset kept beside the free list (one more write per allocation and free) is the variant to measure
if a sparse table's scan ever shows up in a profile.
