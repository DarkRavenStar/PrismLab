# engine::core benchmarks

This page is for anyone choosing an allocator, container or math path in `engine::core`, or checking why one was chosen.
It covers allocators (the first section), SIMD math, interned names, logging from many threads, and container layouts.
Each section says how to run its benchmark, then gives the measured numbers with the machine and date.

## Allocator benchmark

`prismlab_material_allocator_bench` (Source/Material/Bench/AllocatorModesBench.cpp) runs each case in both allocator modes:

- `passed`:
  scratch and frame memory come from arenas handed down, through `core::ScratchScope` and `core::GetFrameAllocator`.
  Other memory comes from `core::HeapAllocator()`, which is mimalloc.
- `global`:
  the same code with every allocator replaced by `core::CrtHeapAllocator()` (malloc and free).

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
- `new/run`:
  the calls to operator new in one run.
  A replaced operator new in the benchmark counts them, for std containers.
- `alloc/run` and `peak KiB`:
  the allocations through the allocator passed to the system, and their peak live bytes.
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
Source: `prismlab_material_allocator_bench`.
The counts and peaks changed in later commits; re-run the command above for today's values.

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

`engine_core_simd_math_bench` (Source/Core/Bench/SIMDMathBench.cpp, usage `engine_core_simd_math_bench [elements] [repeats]`) was built in Release with MSVC and `-DENGINE_CORE_BENCH=ON`.
This table was recorded once on the development machine; the date of the run is not recorded.
Build `engine_core_simd_math_bench` to reproduce it.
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

These variants are not in `Source/Core/Bench/SIMDMathBench.cpp`, so the timings above were recorded once and cannot be reproduced from the tree.
The plain loop wins for one call.
The compiler overlaps the independent products of neighbouring calls.
A row-major matrix also cannot be used as columns without a transpose.
So `Multiply(Mat4, Vec4)` is the plain code, and `TransformVec4s` (matrix transposed once, then broadcast of each component) is the SIMD path for many vectors.
A dependent chain of single calls (latency instead of throughput) is not benchmarked.

## Interned names: StringID (Core/StringID.h)

`engine_core_string_id_bench [names] [repeats]` (Source/Core/Bench/StringIDBench.cpp) interns 20,000 distinct names of about 40 characters, each eight
times (160,000 calls), into `core::StringTable` and into the `core::FlatMap<std::string, u32>` the importers use, then finds
every name again by `std::string_view`, compares neighbouring names and copies the list.
Measured 2026-12-21, i7-14700KF,
MSVC 19.40.33821 Release, median of seven samples, microseconds (first of three runs; the repeats agree within 10 %):

| Operation | std::string | StringID |
|---|---:|---:|
| intern 160,000 names (`FlatMap<std::string>` / `StringTable`) | 5,339.7 | 5,389.9 |
| find 160,000 names (`FlatMap<std::string>` / `StringTable`) | 3,687.8 | 4,569.5 |
| 160,000 equality tests | 344.9 | 97.0 |
| copy the 160,000-name list | 8,698.8 | 8.6 |

Finding by text is 13 to 24 % slower with `StringTable` over the three runs (the hash lookup also checks the table); the gains are in storing each text once, comparing and
copying ids (equality about 3.6 times faster, the copy of the list about a thousand times).
The first user is the Frame Graph panel (Editor/FrameGraphPanel.cpp), which rebuilds its canvas rows whenever
the renderer's plan changes.
Its socket names are interned instead of copied into a `std::deque<std::string>`, a socket finds
its texture through a table indexed by StringID instead of a scan, and a reader finds its writers through per-name lists
instead of comparing names across every socket pair (Source/Editor/Tests/FrameGraphPanelTests.cpp checks the links against that scan).
`prismlab_frame_graph_panel_bench` (Source/Editor/Bench/FrameGraphPanelBench.cpp), microseconds per `SetFrameGraph`, the run of 2026-12-21 (i7-14700KF, MSVC 19.40.33821 Release, median of seven samples, first of three runs):

| Plan | Time (us) |
|---|---:|
| demo, 7 passes | 3.85 |
| 50 passes, 247 sockets | 23.88 |
| 200 passes, 997 sockets | 88.41 |
| 800 passes, 3,997 sockets | 408.55 |

## Logging from many threads (Core/Log.cpp)

`core::Log` and `core::LogTo` hold no lock:
each call checks the level, formats into a stack buffer and calls the sink.
`engine_core_log_bench [--stderr] [lines per thread]` (Source/Core/Bench/LogBench.cpp) logs a three-argument line (`%u %u %f`) from 1 to 16 threads at once, best of
three runs, 2026-12-12, i7-14700KF (8 performance cores), MSVC Release:

| Threads | Dropping sink, ns per line per thread | lines per ms in all | Default sink to a file, ns per line per thread | lines per ms in all |
|---:|---:|---:|---:|---:|
| 1 | 303 | 3,304 | 3,656 | 274 |
| 2 | 307 | 6,507 | 8,561 | 234 |
| 4 | 324 | 12,364 | 21,173 | 189 |
| 8 | 388 | 20,614 | 42,544 | 188 |
| 16 | 499 | 32,050 | 85,837 | 186 |

The default-sink columns ran with `--stderr` and stderr redirected to a file.
A line below the minimum level costs 2.4 ns.
With a sink that drops the line, throughput grows with the threads (the cost is
`vsnprintf`), so the log itself has no contention to remove.
With the default sink the file write serializes the threads.
The same measurement with three sinks, 50,000 lines per thread written to a file: `fprintf` 271 and 190 lines per ms (1 and
8 threads), one `fwrite` of the formatted line 279 and 198, `WriteFile` on the stderr handle (no C runtime lock) 293 and 145.
`LogBench.cpp` has no such sink comparison, so these figures cannot be reproduced from the tree.
The limit is the write itself, not a lock, and the default sink stays synchronous so that the lines logged just before an
assert or a crash are written.
Source/Core/Tests/LogConcurrencyTests.cpp logs from eight threads at once and checks that every line arrives
whole and in its thread's order, and that filtered lines never reach the sink.

## Container layouts: FlatMap probing and the SlotTable live-slot bitset

`engine_core_container_bench` (Source/Core/Bench/ContainerBench.cpp, no arguments), 2026-12-13, i7-14700KF, MSVC 19.40.33821 Release (`/O2`),
nanoseconds, median of seven samples; two runs on a quiet machine, separated by `/`.

### FlatMap: linear probing, Robin Hood, inline-slot SwissTable

Four maps from random u64 keys to u32, filled by `FindOrInsert` into an empty map (with growth), then looked up in
shuffled order (hits) and with keys never inserted (misses).
Churn erases a random live key and inserts a new one at a
constant size, ns per erase+insert pair:

- `FlatMap`:
  `core::FlatMap<u64, u32>` itself (linear probing over 16-byte slots, grows at 3/4; it has no erase).
- `linear`:
  the same layout written in the bench with backward-shift erase (Knuth's Algorithm R).
- `robin`:
  Robin Hood probing over 16-byte `{key, value, distance}` slots, grows at 3/4.
  A lookup stops at the first entry
  closer to its home than the probe, and erase shifts the rest of the run back (no tombstones).
- `swiss`:
  a SwissTable with inline slots.
  16 control bytes per group are compared with one SSE2 `pcmpeqb` against a 7-bit
  hash fragment, and `{key, value}` slots sit in one array beside the control bytes (two memory touches per hit).
  Probing is
  triangular over groups, it grows at 7/8, and erase leaves a tombstone only in a group that was ever full.

| Entries | Map | Insert | Hit | Miss | Churn |
|---:|---|---:|---:|---:|---:|
| 64 | FlatMap | 6.02 / 6.19 | 1.38 / 1.37 | 1.43 / 1.43 | - |
| 64 | linear | 7.90 / 7.95 | 1.75 / 1.76 | 1.78 / 1.92 | 31.88 / 31.91 |
| 64 | robin | 15.02 / 15.01 | 1.88 / 1.87 | 2.01 / 1.89 | 24.93 / 24.97 |
| 64 | swiss | 14.13 / 14.49 | 2.86 / 2.87 | 2.38 / 2.41 | 21.44 / 22.01 |
| 1,000 | FlatMap | 6.20 / 6.19 | 1.36 / 1.38 | 1.43 / 1.44 | - |
| 1,000 | linear | 7.99 / 8.01 | 1.94 / 1.86 | 1.82 / 1.90 | 32.09 / 32.00 |
| 1,000 | robin | 16.71 / 16.61 | 1.99 / 2.01 | 1.91 / 1.90 | 25.37 / 24.92 |
| 1,000 | swiss | 14.38 / 14.76 | 2.65 / 2.65 | 2.53 / 2.52 | 10.48 / 10.79 |
| 64,000 | FlatMap | 28.42 / 28.85 | 5.37 / 5.29 | 10.71 / 10.36 | - |
| 64,000 | linear | 28.32 / 28.61 | 6.05 / 5.98 | 11.31 / 11.05 | 43.76 / 43.89 |
| 64,000 | robin | 35.68 / 35.88 | 6.86 / 6.72 | 9.40 / 9.39 | 30.67 / 30.91 |
| 64,000 | swiss | 22.57 / 23.17 | 3.76 / 3.72 | 2.90 / 2.95 | 18.64 / 18.60 |
| 1,000,000 | FlatMap | 39.89 / 42.46 | 13.81 / 14.10 | 23.44 / 20.50 | - |
| 1,000,000 | linear | 44.73 / 39.55 | 18.96 / 15.23 | 24.87 / 20.69 | 125.82 / 125.00 |
| 1,000,000 | robin | 51.24 / 48.59 | 17.61 / 16.50 | 19.75 / 19.62 | 74.92 / 72.92 |
| 1,000,000 | swiss | 29.77 / 31.14 | 18.47 / 18.86 | 6.52 / 6.72 | 65.09 / 71.10 |

FlatMap keeps linear probing.
Robin Hood inserts 2.4 to 2.7 times slower than FlatMap at 64 and 1,000 entries, because every insert swaps entries along
its run.
Its early exit only pays on misses in large tables (10 % at 64,000), and its hits are slower at every size.
The inline-slot SwissTable wins clearly at 64,000 entries: misses 3.6 times faster, hits 1.4 times, inserts 1.25 times,
churn 2.3 times against `linear`.
At 1,000,000 entries its misses are still 3 to 3.6 times faster and its inserts 1.3 times, but its hits are slower than
FlatMap's (18.5 against 13.8 to 14.1).
At 64 and 1,000 entries, though, it is about twice as slow as FlatMap on hits (2.65 against 1.37), misses and inserts.
FlatMap's users (shader cache, MaterialX import, the reflection registry, StringTable) hold hundreds to a few thousand mostly
present keys, so the small-table regression outweighs the large-table gain.
None of them erase, so FlatMap still has no erase.
Should a user need erase, the bench's backward-shift `linear` erase is the slowest of the three (32 ns at 1,000 entries
against 25 for Robin Hood and 10.5 for the SwissTable).

### SlotTable: LIFO free list plus a live-slot bitset

`core::SlotTable` keeps its LIFO free list for O(1) allocation and free.
Beside its rows it now keeps a bitset of the
slots in use: one bit per slot, plus a summary word per 64 words with a bit for each word that has any slot in use.
Allocate
and revive set one bit, and free and retire clear one.
A summary bit flips when its word turns empty or non-empty.
`ForEachLiveSlot` and `NextLiveSlot` walk the bits with count-trailing-zeros and skip 64 empty slots per zero word and 4,096 per
zero summary bit.
Measured on 1,048,576 slots, thinned at random to the occupancy:

- Churn frees a random live slot and allocates one, ns per free+allocate pair.
  The LIFO baseline is the same free list
  without the bitset, kept out of line as `core::AllocateSlot` and `core::FreeSlot` are.
- Visiting sums every slot in use, ns per live slot. `rows` is Graph.cpp's `IsSlotInUse` loop over every row.
  `ForEach` is `ForEachLiveSlot`, and `Next` is a `NextLiveSlot` loop (one out-of-line call per slot).

| In use | Churn LIFO | Churn hybrid | Visit rows | Visit ForEach | Visit Next |
|---:|---:|---:|---:|---:|---:|
| 10 % | 3.97 / 4.06 | 6.46 / 7.00 | 11.01 / 11.11 | 1.17 / 1.18 | 3.30 / 3.32 |
| 50 % | 5.87 / 6.06 | 8.44 / 9.25 | 6.32 / 6.41 | 0.52 / 0.46 | 2.37 / 2.37 |
| 90 % | 7.42 / 7.12 | 10.51 / 10.69 | 1.12 / 1.13 | 0.40 / 0.37 | 2.26 / 2.26 |

`HandlePool<T>` with a 16-byte item, summing a u32 field of every live item, ns per live item:

| Capacity | In use | Visit rows | Visit ForEach |
|---:|---:|---:|---:|
| 4,096 | 10 % | 5.93 / 6.19 | 0.43 / 0.43 |
| 4,096 | 50 % | 1.47 / 1.41 | 0.43 / 0.43 |
| 4,096 | 90 % | 0.47 / 0.45 | 0.44 / 0.44 |
| 65,536 | 10 % | 10.56 / 10.52 | 0.48 / 0.48 |
| 65,536 | 50 % | 6.13 / 6.10 | 0.53 / 0.54 |
| 65,536 | 90 % | 1.04 / 1.03 | 0.43 / 0.43 |

The bitset costs 2.5 to 3.6 ns per free+allocate pair, about 1.2 to 1.8 ns per allocation or free, and stays O(1).
`ForEachLiveSlot` visits the live slots 9.4 times faster than the row scan at 10 % occupancy, 12 to 14 times at 50 % and
about 3 times at 90 %.
On HandlePool items it is 14 to 22 times faster at 10 %, 3.3 to 11.6 times at 50 %, and level to 2.4 times at 90 %.
The bitset takes 1 bit per slot plus 1 bit per 64 slots: 128 KiB beside the 8 MiB of rows at 1,048,576 slots.
`NextLiveSlot` makes one call per slot and is slower than `ForEachLiveSlot`; it is for a loop that must stop or resume.
An earlier layout replaced the free list with a bitset of free slots (lowest slot first, 2026-12-12).
It visited as fast,
but its churn was 3 to 7 times slower (24 to 131 ns per pair), because every allocation searched the summary words.
That earlier layout is not in `ContainerBench.cpp`, so its figures cannot be reproduced from the tree.
The hybrid keeps the free list for churn and uses the bitset only for visiting.

## Timing run 2026-12-21

Commit `c787bc53ea`, build preset `msvc-release`.
Machine: Intel Core i7-14700KF (20 cores, 28 threads), 32 GB, Windows 11 Home 10.0.26300, MSVC 19.40.33821.0 (preset msvc-release).
The new column is the median of the runs given for each benchmark; the old column is the value the page held before, or - when it held none.
Numbers are rounded to 3 decimals, to 1 decimal from 1000 up, and a whole number is shown without decimals.
Each table shows the largest sizes only; the [full table of this run](Timing_2026-12-21.md) lists every number.

### `engine_core_radix_sort_bench`

Command: `build\msvc\bin\Release\engine_core_radix_sort_bench.exe`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| items 10000: RadixSortLsb 8 bit | - | 0.184 | ms |
| items 10000: local 11 bit | - | 0.106 | ms |
| items 10000: std::stable_sort | - | 0.322 | ms |
| items 10000: 8 bit / 11 bit | - | 1.71 | x |
| items 100000: RadixSortLsb 8 bit | - | 2.037 | ms |
| items 100000: local 11 bit | - | 1.275 | ms |
| items 100000: std::stable_sort | - | 4.131 | ms |
| items 100000: 8 bit / 11 bit | - | 1.6 | x |
| items 1000000: RadixSortLsb 8 bit | - | 24.059 | ms |
| items 1000000: local 11 bit | - | 14.693 | ms |
| items 1000000: std::stable_sort | - | 53.138 | ms |
| items 1000000: 8 bit / 11 bit | - | 1.63 | x |

### `engine_core_tests` `--test-case=LinearToSRGB8*`

Command: `build\msvc\bin\Release\engine_core_tests.exe --test-case=LinearToSRGB8*`; 1 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| max error over the sweep | - | 0.842 | codes |
| mean error over the sweep | - | 0.272 | codes |
| max difference of whole codes | - | 1 | codes |
| max error below the linear segment end | - | 0.837 | codes |

### `engine_core_container_bench`

Command: `build\msvc\bin\Release\engine_core_container_bench.exe`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| entries 1000000 FlatMap: insert | - | 33.31 | ns |
| entries 1000000 FlatMap: churn | - | 0 | ns |
| entries 1000000 linear: insert | - | 38.85 | ns |
| entries 1000000 linear: churn | - | 113 | ns |
| entries 1000000 robin: insert | - | 46.84 | ns |
| entries 1000000 robin: churn | - | 64.19 | ns |
| entries 1000000 swiss: insert | - | 29.59 | ns |
| entries 1000000 swiss: churn | - | 64.06 | ns |

8 of 64 numbers shown.

### `engine_core_container_pattern_bench`

Command: `build\msvc\bin\Release\engine_core_container_pattern_bench.exe`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| u32 temporary rows, count 262144: std | - | 4.15 | ns |
| Row16 temporary rows, count 262144: std | - | 12.3 | ns |
| Row64 temporary rows, count 12: std | - | 9.46 | ns |
| persistent rows, count 262144: std | - | 0.62 | ns |
| lists of lists, nodes 65536: vector<vector> | - | 29.3 | ns |
| key lookups, entries 262144 std::map: insert | - | 254.1 | ns |
| key lookups, entries 262144 std::unordered: insert | - | 75.2 | ns |
| key lookups, entries 262144 core::FlatMap: insert | - | 24.6 | ns |
| key lookups, entries 262144 sorted vector: insert | - | 54.7 | ns |
| short text, length 40: std::string | - | 30.32 | ns |

10 of 174 numbers shown.

### `engine_core_string_id_bench`

Command: `build\msvc\bin\Release\engine_core_string_id_bench.exe`; 3 run(s).

| label | old | new | unit |
|---|---:|---:|---|
| intern, FlatMap<std::string> | - | 5339.7 | us |
| find, FlatMap<std::string> | - | 3687.8 | us |
| intern, StringTable | - | 5389.9 | us |
| find, StringTable | - | 4541.2 | us |
| equality, std::string | - | 337.3 | us |
| copy list, std::string | - | 8618.1 | us |
| equality, StringID | - | 97 | us |
| copy list, StringID | - | 8.7 | us |
