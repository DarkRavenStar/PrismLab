# engine::core

This page explains `Source/Core`, the lowest layer: the types, memory, containers, handles, hashing and math that everything else uses.
Read it to pick an allocator, make a handle table, or write SIMD math.
It holds types, assert, log, memory (Allocator interface, Arena, StackAllocator, BlockPool, Pool, HandlePool, tracking, frame and scratch memory), Array, FlatMap, ListSpan, StringID (interned names), SIMD math, FNV-1a and XXH3 hashes.
Link with `target_link_libraries(app PRIVATE engine::core)`.
Include headers as `#include <Core/<header>.h>`.
No function or type in this library picks a heap for you: every create function and container that takes heap memory takes the `Allocator` it uses (virtual arenas and mimalloc heaps take none), and an `Array` or `StdAllocator` cannot be made without one.
Everything is in `namespace core` except the `u8 .. f64` aliases.
Style: public data structs plus free functions, and no exceptions.
Failures are return values (`nullptr`, `false`, null handle).

## Used by

State of every module of the library, so nothing that no program calls is mistaken for part of the engine.
`used` has a caller in an application (`prismlab`, the editor or the render tool), `wired next` has no application caller yet, `study` is example and benchmark code: it builds as `engine::core_study` (folder `Study/`), is linked only by tests and benchmarks, and `engine::core` does not contain it.

- **Allocator, Arena, Array, StdAllocator, LibraryAllocators, MemoryContext (frame and scratch memory), VirtualMemory** (used): graph, material, reflect, compress, render, editor.
- **HandlePool** (used): graph, render tables, scene.
- **SlotTable** (used): graph (and `HandlePool`).
- **BinnedHeap** (used): `HeapAllocator()` back end chosen by `PRISMLAB_HEAP`; the allocator benchmark.
- **`MimallocHeap.h`** (no application caller): tests.
- **ListSpan, Hash, Math, SIMD, Log, Assert** (used): everything.
- **FlatMap** (used): material, reflect.
- **StringID (`StringTable`)** (used): editor.
- **RadixSort, HalfFloat, BufferGrowth, PendingSlots, SRGBConversion** (used): render.
- **`Study/StackAllocator.h`** (study): tests, allocator benchmark.
- **`Study/BlockPool.h`** (study): tests, allocator benchmark.
- **`Study/Pool.h`** (study): tests.
- **`Study/StringPool.h`** (study): tests.
- **`TrackingAllocator.h`** (used): the editor's allocator report; tests (leak and byte counting for every module that takes an allocator), allocator benchmark.

## BasicTypes.h

`u8 u16 u32 u64`, `i8 i16 i32 i64`, `f32 f64` (global aliases).

## Assert.h

```cpp
CORE_ASSERT(index < count);
CORE_ASSERT_MESSAGE(ptr != nullptr, "texture must be loaded");
core::AssertHandler old = core::SetAssertHandler(MyHandler);  // MyHandler(expr, msg, file, line); returning continues
core::SetAssertHandler(nullptr);                              // back to log + abort
```

Asserts are active unless `NDEBUG` is defined.
Force them with `-DCORE_ASSERTS_ENABLED=0/1`.
When disabled the condition is not evaluated.

## Log.h

```cpp
CORE_LOG_INFO("loaded %u nodes from %s", count, path);   // TRACE DEBUG INFO WARNING ERROR
core::SetMinimumLogLevel(core::LogLevel::DEBUG);                  // default INFO
core::SetLogSink(MySink, &userData);                      // MySink(user, level, message); nullptr = stderr
core::LogContext mine{ .m_MinimumLevel = core::LogLevel::TRACE, .m_Sink = MySink, .m_SinkUserData = &userData };
core::LogTo(mine, core::LogLevel::INFO, "own log %d", 1);  // a log with its own level and sink; the macros use core::DefaultLogContext()
```

The enum value is `LogLevel::ERR` (not `ERROR`, a `<windows.h>` macro).
Formatted output is cut at 1023 bytes.

## Allocator.h: allocators are passed down

Every function of this library that allocates takes the allocators it needs as parameters, the way Zig's `std.mem.Allocator` works.
`core::Allocator` is a 16-byte value: a context pointer and a pointer to a table of functions (allocate, resize in place, free, and an optional zeroed allocate).
Free is sized: the caller passes the size and alignment back, so arenas, pools and the heap need no per-block header.

```cpp
void BuildTable(core::Allocator persistent, core::Allocator scratch);   // the caller decides where memory comes from
u32* rows = core::AllocateArray<u32>(scratch, count);                  // value-initialised; nullptr when out of memory
core::FreeArray(scratch, rows, count);
Node* node = core::Create<Node>(persistent, Node{ .m_Id = 3 });        // constructor runs; Destroy runs the destructor
core::Destroy(persistent, node);
void* grown = core::Reallocate(allocator, p, oldSize, newSize, 16);    // in place when the allocator can, else copy
```

| Allocator | Header | Use for | Thread-safe |
|---|---|---|---|
| `HeapAllocator()` | Allocator.h | general memory: mimalloc when built with `ENGINE_MIMALLOC_DIR`, else the C runtime heap | yes |
| `CrtHeapAllocator()` | Allocator.h | malloc and free (aligned variants above `alignof(std::max_align_t)`); the reference for measurements | yes |
| `BinnedHeapAllocator(heap)` | BinnedHeap.h | our general-purpose heap: 40 size classes in 64 KiB spans, pages above 32 KiB; kept to compare with mimalloc | yes |
| `PageAllocator()` | Allocator.h | large blocks straight from the OS (VirtualAlloc, mmap); Resize succeeds only when the page count stays the same | yes |
| `ArenaAllocator(arena)` | Arena.h | temporaries freed together; free and resize of the newest block are exact | no |
| `StackFrontAllocator`, `StackBackAllocator` | Study/StackAllocator.h | one block from both ends: persistent at the front, temporaries at the back | no |
| `BlockPoolAllocator(pool)` | Study/BlockPool.h | many objects of one size; O(1) free list | no |
| `FrameAllocator(frames)` | MemoryContext.h | per-frame data, double-buffered for the GPU | no |
| `TrackingAllocator(tracker)` | TrackingAllocator.h | wraps any of the above: counts, peak, leak report, guard bytes | optional |

### Containers

```cpp
core::Array<u32> order(scratch);                      // Zig ArrayList: trivially copyable T, frees in its destructor
if (!core::Reserve(order, 1000)) { /* out of memory */ }
core::PushReserved(order, 7);                         // inside the reserved capacity: nothing to check
if (!core::Push(order, 8) || !core::SetCount(order, 10, 0u)) { /* out of memory */ }
core::AsSpan(order);
core::StdUnorderedMap<u64, u32> seen(16, {}, {}, core::StdAllocator<std::pair<const u64, u32>>(scratch));
core::StdString key{ core::StdAllocator<char>(scratch) };   // and StdVector<T>
```

`Push`, `Reserve` and `SetCount` return false when the allocator is out of memory.
On an arena, an array that is the newest allocation grows in place.
`StdAllocator<T>` is the standard allocator model over a `core::Allocator`, for std containers that need a mature implementation (hash maps, strings, non-trivial types).
When it runs out of memory it logs and aborts, because std containers have no other way to fail.

### Memory context: lifetimes and the mode switch

```cpp
// Application, once:
core::FrameArenas frames = core::CreateFrameArenas(256ull << 20);                // address space per frame slot
core::ScratchArenas scratch;
if (!core::CreateScratchArenas(scratch, core::HeapAllocator(), jobs::ScratchSlotCount(jobs), 1ull << 30)) { /* out of memory or address space */ }  // one slot per thread
core::MemoryContext memory{ .m_Mode = mode, .m_Persistent = core::HeapAllocator(), .m_Frames = &frames, .m_Scratch = &scratch };
// Every frame, after waiting for the GPU fence of the frame that last used the slot:
core::BeginFrame(frames);
// In a system or a job:
core::ScratchScope temporary(memory, jobs::CurrentScratchSlot(jobs));               // rewound at the end of the scope
material::Lower(graph, catalogue, defaults, options, ir, diagnostics, temporary.m_Allocator);
render::CompileFrameGraph(graph, pool, core::GetFrameAllocator(memory));
```

| Lifetime | Getter | PASSED mode | GLOBAL mode |
|---|---|---|---|
| persistent | `GetPersistentAllocator(memory)` | `m_Persistent` (required; the application passes `HeapAllocator()`) | `CrtHeapAllocator()` |
| frame | `GetFrameAllocator(memory)` | the current frame arena, reset two frames later | `CrtHeapAllocator()` |
| scratch | `ScratchScope(memory, threadIndex)` | the thread's scratch arena, rewound at the end of the scope | `CrtHeapAllocator()` |

Each thread needs a scratch slot of its own: the arenas have no lock.
`jobs::CurrentScratchSlot()` gives one to the creator, every worker and every blocking thread.
Any other thread gets `NO_SCRATCH_SLOT`, and its `ScratchScope` takes the persistent heap.
A debug build asserts when two threads have a scope open on one slot.

`AllocatorMode` is chosen at run time in `MemoryContext::m_Mode`.
The CMake option `PRISMLAB_ALLOCATORS` sets `core::DEFAULT_ALLOCATOR_MODE`.
It takes `passed` or `global`, and the default is `passed`.
In GLOBAL mode every allocation is a C runtime heap block, and its owner frees it.
`Array` and the std containers do this in their destructors, so the same code is correct in both modes.

Scratch memory works with the job system like this.
The application owns one `ScratchArenas` table with two arenas per thread, indexed by `jobs::CurrentScratchSlot()` (0 is the main thread).
`Source/Jobs` does not know about the table.
A function that receives scratch memory from its caller and needs temporaries of its own passes the caller's arena as `conflict` (`ScratchScope(memory, thread, callerArena)`).
It then takes the thread's other arena, so its rewind cannot free what it returns.

These systems take allocators:

- `material::Lower` and `material::Optimize` take scratch memory.
- `render::CompileFrameGraph` takes frame memory.

Their older signatures without an allocator remain and use the heap.
Measurements: [Benchmarks/Core.md](../Benchmarks/Core.md).

The general-purpose heap is [mimalloc](https://github.com/microsoft/mimalloc) (`ThirdParty/mimalloc`, MIT, commit pinned in `deps.tsv`).
PrismLab sets `ENGINE_MIMALLOC_DIR` to it.
Source/Core then compiles `src/static.c` as the static library `engine::mimalloc`, without a malloc override.
`HeapAllocator()` calls `mi_malloc_aligned`, `mi_expand` and `mi_free_size_aligned`.
The CMake option `PRISMLAB_HEAP` picks what `HeapAllocator()` is.
It takes `mimalloc`, `binned` or `crt`.
A build without `ENGINE_MIMALLOC_DIR` uses the C runtime heap.
`core::HeapAllocatorName()` says which heap a build has.
`MimallocHeapAllocator()`, `CrtHeapAllocator()` and `BinnedHeapAllocator(heap)` stay available in every build for comparisons.
Every heap passes the same tests (`EveryHeapPassesTheSameTests`).

### Third-party libraries take our allocators

Libraries are used behind PrismLab's interfaces.
mimalloc is reached only through `core::Allocator`, with no malloc override.
Libraries with allocation callbacks get one of our allocators through `LibraryAllocators.h`.

```cpp
core::LibraryAllocator adaptor{ .m_Allocator = core::HeapAllocator() };   // the callbacks' user pointer
cgltf_options options{};  options.memory = { core::CgltfAllocate, core::CgltfFree, &adaptor };
ImGui::SetAllocatorFunctions(core::ImGuiAllocate, core::ImGuiFree, &adaptor);
stream.zalloc = core::MinizAllocate;  stream.zfree = core::MinizFree;  stream.opaque = &adaptor;
const VkAllocationCallbacks callbacks = core::MakeVulkanAllocationCallbacks(adaptor);   // VulkanAllocationCallbacks.h, also for VMA
```

| Callback shape | Adaptor |
|---|---|
| cgltf `cgltf_options::memory` | `CgltfAllocate`, `CgltfFree` |
| Dear ImGui `ImGuiMemAllocFunc`, `ImGuiMemFreeFunc` | `ImGuiAllocate`, `ImGuiFree` |
| miniz `mz_alloc_func`, `mz_free_func`, `mz_realloc_func` | `MinizAllocate`, `MinizFree`, `MinizReallocate` |
| Vulkan `VkAllocationCallbacks` (vkCreate*, VMA `pAllocationCallbacks`) | `MakeVulkanAllocationCallbacks` (header-only, include after the Vulkan headers) |
| malloc / realloc / free with a user pointer first | `CallbackMalloc`, `CallbackAlignedMalloc`, `CallbackRealloc`, `CallbackAlignedRealloc`, `CallbackFree` |

These callbacks free without a size, so each block carries a 16-byte header.
The functions are `AllocateUnsized`, `ReallocateUnsized` and `FreeUnsized`.
PrismLab code passes sizes, so it has no header cost.
libktx, basis_universal and astcenc have no runtime allocation callbacks.
SDL has none either, since its `SDL_SetMemoryFunctions` is process-wide.
Give these libraries caller-owned buffers where their API allows.
stb_truetype takes the adaptor in `stbtt_fontinfo::userdata`.
stb_image has only compile-time macros, so `ImageDecode.cpp` sets a thread-local around each decode.
A library that allocates from several threads needs a thread-safe allocator behind the adaptor (`HeapAllocator()`, or a tracker with `m_IsThreadSafe`).

### mimalloc heaps as scratch (MimallocHeap.h)

```cpp
core::MimallocScratchScope scratch;          // mi_heap_new; mi_heap_destroy (every block at once) at the end of the scope
Decode(bytes, persistent, scratch.m_Allocator);
```

A `mi_heap_t` belongs to the thread or job that created it, like a scratch arena.
Unlike an arena it supports real free and realloc.
That suits temporaries whose sizes are not known up front, such as decoders and parsers.
Only the creating thread allocates from it or destroys it.
Any thread may free a block.
Without mimalloc in the build the scope uses the C runtime heap and its owners free their blocks.

## VirtualMemory.h

```cpp
void* base = core::ReserveVirtualMemory(1ull << 30);   // address space only
if (base == nullptr || !core::CommitVirtualMemory(base, 64 * 1024)) { /* refused; else usable, zero-filled */ }
if (!core::DecommitVirtualMemory(base, 64 * 1024)) { /* still committed */ }
core::ReleaseVirtualMemory(base, 1ull << 30);

core::GuardedMapping stack;                            // guard pages below the usable bytes (fiber stacks)
if (core::MapGuardedMemory(64 * 1024, 1, stack)) { core::UnmapGuardedMemory(stack); }
```

`VirtualMemory.cpp` is the only place in the engine that asks the system for anonymous memory.

## Arena.h

```cpp
core::Arena arena = core::CreateArena(core::HeapAllocator(), 1 << 20);  // block from the allocator you pass; CreateArenaFromBuffer(mem, size) wraps your memory
Node* nodes = core::AllocateArrayFromArena<Node>(arena, 100);   // zeroed, aligned; nullptr when full
void* raw = core::AllocateFromArena(arena, 64, 32);             // size, alignment (power of two)
char* name = core::CopyStringToArena(arena, text, length);
u64 mark = core::GetArenaMark(arena);  /* scratch work */  core::RewindArena(arena, mark);
core::ResetArena(arena);  core::DestroyArena(arena);
```

`AllocateArrayFromArena` returns nullptr when `sizeof(T) * count` does not fit in 64 bits, like `core::AllocateArray`.

```cpp
core::Arena big = core::CreateVirtualArena(1ull << 30);   // reserves 1 GiB, commits in 64 KiB steps as it fills
core::Allocator allocator = core::ArenaAllocator(big);    // the Allocator interface (memory not zeroed)
{ core::ArenaScope scope(big); /* temporaries */ }        // rewound here
core::DecommitArena(big);                                 // returns committed pages above the used size
```

It never runs destructors, so use it only for trivially destructible types.
`m_PeakUsedSize` records the high-water mark (kept across resets) for sizing.

## Study/Pool.h

```cpp
core::Pool<Item> pool = core::CreatePool<Item>(1024, allocator);   // arrays come from `allocator` (there is no default: pass `HeapAllocator()` where nothing better is handed down); HandlePool and StringPool take one the same way
u32 i = core::AllocatePoolSlot(pool);            // INVALID_POOL_INDEX when full; slot is Item{}
core::GetPoolItem(pool, i).value = 3;
core::FreePoolSlot(pool, i);                  // false on double free / bad index
core::DestroyPool(pool);
```

When memory runs out, `CreatePool` and `CreateHandlePool` return an empty pool (`m_Items == nullptr`, capacity 0) that behaves as full.
Check `m_Items` after creating a large pool.

## HandlePool.h

```cpp
core::HandlePool<Node> pool = core::CreateHandlePool<Node>(4096, allocator);
core::Handle<Node> h = core::AllocateHandle(pool, Node{ .id = 5 });   // null handle when full
if (Node* node = core::FindHandlePoolItem(pool, h)) { /* valid */ }         // nullptr when stale or null
core::FreeHandle(pool, h);                                         // bumps the generation: copies of h go stale
core::IsNullHandle(h);  core::IsHandleValid(pool, h);
```

`Handle<T>` is `{ u32 m_Index; u32 m_Generation; }`, 8 bytes, generation 0 is never issued (default handle = null).
Handles of different `T` do not convert.
The generation is 32 bits and wraps after 2^32 - 1 releases of one slot, skipping 0.
Capacity is fixed unless the owner grows it (`GrowHandlePoolCapacity`); `Graph/HandlePoolLifecycle.h` adds growth by doubling and retire / revive / release calls on handles.
A `HandlePool<T>` is `T* m_Items` plus a `core::SlotTable m_Slots`.

## SlotTable.h

The one slot allocator behind every generational handle: rows of `{ u32 m_Generation; u32 m_NextFreeOrState; }` and a free-list head, with no items and no template.
A free slot holds the next free slot, `SLOT_STATE_IN_USE` marks a live one, and `SLOT_STATE_RETIRED` marks a slot kept off the free list so undo can bring it back with the same handle.
The owner keeps its columns of any type indexed by the slot.

```cpp
core::SlotTable slots = core::CreateSlotTable(1024, allocator);   // m_Rows == nullptr when out of memory
u32 slot = core::AllocateSlot(slots);                             // SLOT_INDEX_NONE when full
u32 generation = core::GetSlotGeneration(slots, slot);
core::IsSlotLive(slots, slot, generation);                        // true until the slot is freed or retired
core::FreeSlot(slots, slot, generation);                          // in use -> free, generation + 1
core::RetireSlot(slots, slot, generation);                        // in use -> retired: handles read stale
core::ReviveSlot(slots, slot, generation);                        // retired -> in use, same handle
core::ReleaseSlot(slots, slot, generation);                       // retired -> free, generation + 1
core::GrowSlotTable(slots, 2048);                                 // every handle stays valid
core::DestroySlotTable(slots);
```

## ListSpan.h

```cpp
int Sum(core::ListSpan<int> values);
Sum({ 1, 2, 3 });  Sum(array);  Sum(std::span<const int>(vec));
```

`{ const T* m_Data; u32 m_Count; }` with `begin/end/operator[]/IsEmpty`.
Use as a by-value parameter only: a span built from a braced list dangles after the call.
Use `std::span` for stored ranges.

## Study/StringPool.h

```cpp
core::StringPool pool = core::CreateStringPool(4096, core::HeapAllocator());
core::StringID id = core::InternString(pool, "Multiply");   // same text, same id; "" is id 0
std::string_view text = core::GetStringView(pool, id);        // or GetString -> const char*
core::FindString(pool, "Add");                              // id 0 if absent, never inserts
core::DestroyStringPool(pool);
```

The next `InternString` invalidates pointers from `GetString`.
Keep ids instead.
Text may contain NUL characters; `GetStringView` returns all of it.
`InternString` returns id 0 for text of 4 GiB or more and when memory runs out; the pool stays valid.

## Hash.h

```cpp
constexpr u32 h = core::Fnv1a32("Multiply");          // also Fnv1a64; string literal at compile time
u64 g = core::Fnv1a64(bytes, size);                    // short strings at run time, optional seed to chain
u64 k = core::HashBytes64(bytes, size);                // XXH3: byte ranges of any size (cache keys, checksums)
u64 k2 = core::HashBytes64(more, moreSize, k);         // chained: the previous hash is the seed of the next range
core::Hash128 id = core::HashBytes128(bytes, size);    // 128 bit, for content addressing
```

Names known at compile time keep FNV-1a, which is `constexpr`.
Bytes read at run time use XXH3.
That is xxHash 0.8.2, in [ThirdParty/xxhash](../../ThirdParty/xxhash).
`Hash.cpp` uses it as one header with the streaming API compiled out, so it allocates nothing and starts no threads.
The two families are never mixed in one key.
`engine_core_tests` prints both speeds over 16 MiB (`HashThroughputFnvVersusXxh3`).

## Math.h and SIMD.h

Vectors, matrices, affine transforms, spheres, boxes and frustum culling.
Matrices are stored as rows (`m_Values[row * 4 + column]`).
They use the column-vector convention, `clip = M * p`.
The hot functions have a SIMD path.
The plain C++ version stays available as `core::scalar::<Name>`; `ComposeAffines`, `TransformSpheres` and the `Vec3` array form compare against the single-item one.
The tests compare against it as the reference.

```cpp
core::Mat4 viewProjection = core::Multiply(projection, view);                 // SIMD; the same call as before
core::Vec4 clip = core::Multiply(viewProjection, core::Vec4{ x, y, z, 1.0f });           // Mat4 * Vec4: plain code, see below
core::TransformVec4s(viewProjection, in, count, out);                          // many Vec4 with one matrix: SIMD, may run in place
core::Affine world = core::Compose(parent, local);                            // parent * local (3x4)
core::ComposeAffines(parent, children, childCount, worldOfChildren);          // one parent over many children, may run in place

core::TransformPoints(a, xs, ys, zs, count, outXs, outYs, outZs);            // struct-of-arrays points, may run in place
core::TransformPoints(a, points, count, out);                                // Vec3 array
core::Sphere bounds = core::TransformSphere(local, a);                       // centre moved, radius grown to cover the sphere
core::TransformSpheres(locals, transforms, count, boundsOut);                // many spheres, one transform each
core::Aabb box = core::TransformAabb(a, localBox);                           // enclosing box of the transformed box

core::Mat4 transposed = core::Transpose(m);                                  // SIMD
core::Mat4 inverse;  bool isOk = core::Inverse(m, inverse);                   // general 4x4 (double precision inside); false when singular
core::Quat q = core::QuatFromAxisAngle(axis, radians);                        // axis normalized, right-handed
core::Mat4 rotation = core::QuatToMat4(q);  core::Quat back = core::Mat4ToQuat(rotation);   // q and -q are the same rotation

core::Frustum frustum = core::ExtractFrustum(viewProjection);
u32 visible = core::CullSpheres(frustum, xs, ys, zs, radii, passMask, passBit, count, rows);   // rows[0..visible) ascending; passMask may be nullptr
```

`CullSpheres` needs room for `count` entries in `rows`.
It uses the formula of the renderer's cull loop: `plane . center + d + radius >= 0` for all six planes.
It does not use `IsSphereInFrustum`, which compares `< -radius`.
The two differ only for a sphere within rounding of a plane.

### Which paths exist

`Core/SIMD.h` holds a 4-wide float type, `core::simd::Float4`, with one backend chosen at compile time from the compiler flags:

| Backend | Chosen when | Used by |
|---|---|---|
| AVX2 | `__AVX2__` (`-mavx2`, `/arch:AVX2`) | x86-64 PCs; `CullSpheres` also runs 8 spheres per step (needs `__AVX__`) |
| SSE4.1 | `__SSE4_1__` or `__AVX__` | x86-64; adds the blend instruction for `Select` |
| SSE2 | any x86-64 target (the baseline) | every 64-bit Windows build without extra flags |
| NEON | ARM64 (`__aarch64__`, `_M_ARM64`) | Android and HarmonyOS devices, Apple silicon, Windows on ARM |
| scalar | everything else, or `-DPRISMLAB_SIMD_FORCE_SCALAR=1` | the fallback; `Math.h` then runs the scalar code |

`Multiply(Mat4, Vec4)` for a single vector is plain code, not SIMD.
A row-major matrix needs a transpose per call, and that is slower than the scalar loop.
`TransformVec4s` does many vectors with one matrix and is the SIMD path.
`core::simd::ACTIVE_LEVEL` and `core::simd::LevelName(...)` say which one a build uses.
There is no run-time dispatch: build for the oldest CPU you support, or build two variants.
The type offers `Load Store Splat Zero Set Add Sub Mul Min Max Sqrt Abs GreaterEqual And MoveMask Select Transpose4x4`.
There is no fused multiply-add, so a vector lane rounds exactly like the scalar `a * b + c`.

### Accuracy

The SIMD versions add the products in the same order as the scalar code.
On x86 without FMA (`core::simd::IS_BITWISE_EXACT`) the results are equal.
A result of `0` may differ in the sign of the zero.
On ARM64 and in x86 builds with FMA the compiler may fuse the scalar reference.
A result can then differ by the rounding of one addition.
The tests accept `4 * FLT_EPSILON * (sum of the absolute values of the terms)`.
A cull decision can only differ for a sphere within about `1e-3` of a frustum plane.

### Writing your own SIMD loop

```cpp
using namespace core::simd;
for (u32 i = 0; i + 4 <= count; i += 4)
{
    Store(out + i, Add(Mul(Load(a + i), Splat(scale)), Load(b + i)));   // out = a * scale + b, four at a time
}
// handle the last count % 4 elements with plain code
```

Keep the order of the additions the same as the scalar version if the two must agree.
Math tests come in three layers, none of them depending on another math library:

1. `Tests/SIMDMathTests.cpp`: every SIMD function against the scalar path (`core::scalar`) on random inputs.
2. `Tests/MathIdentityTests.cpp`: mathematical identities.
   - `M * Inverse(M) = I`
   - rotations keep lengths and angles
   - quaternion to matrix to quaternion round trip
   - the transpose of a rotation is its inverse
   - projections map near to depth 0 and far to depth 1
   - frustum planes contain their corner points
   - `Inverse` reports singular matrices
3. `Tests/MathKnownValueTests.cpp`: a small table of hand-derived values, with the derivation written next to each.
   The values cover perspective, orthographic and look-at matrices, a projected point, products, rotations, frustum planes and sphere cases.
`Bench/SIMDMathBench.cpp` (target `engine_core_simd_math_bench`, built with `-DENGINE_CORE_BENCH=ON`, run it in a Release build) prints the scalar and the SIMD time of each function.

## Study/StackAllocator.h

```cpp
core::StackAllocator stack = core::CreateStackAllocator(64 << 20, core::HeapAllocator());  // backing: the allocator you pass
void* level = core::AllocateFromStack(stack, core::StackEnd::FRONT, size);    // persistent end, grows up
const core::StackMark mark = core::GetStackMark(stack, core::StackEnd::BACK);
void* temporary = core::AllocateFromStack(stack, core::StackEnd::BACK, size); // temporary end, grows down
core::RewindStack(stack, mark);
core::DestroyStackAllocator(stack);
```

Either end returns nullptr when the two ends would overlap.
Freeing the newest back-end block gives back its alignment padding too.
The stack records up to 16 live back-end blocks; a block allocated while 16 are recorded is released only by a rewind.

## Study/BlockPool.h

```cpp
core::BlockPool pool = core::CreateBlockPool(sizeof(Node), alignof(Node), 4096, core::HeapAllocator());
core::Allocator nodes = core::BlockPoolAllocator(pool);   // requests up to the block size; nullptr when all are used
core::DestroyBlockPool(pool);
```

`FreeBlock` ignores a block that was just freed again, and debug builds assert on any block that is already free.

## TrackingAllocator.h

```cpp
core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "import", .m_GuardSize = 16 };
core::Allocator allocator = core::TrackingAllocator(tracker);
core::GetAllocationStats(tracker);   // counts, live, peak and total bytes, guard failures
core::ReportLeaks(tracker);          // one warning per live block (serial, size); returns the count
core::CheckGuards(tracker);          // guard bytes are also checked on every free
```

## Debugger views

[core.natvis](../../Source/Core/core.natvis) (Visual Studio, and VS Code with `cppvsdbg`) is linked into every PDB that uses `engine::core`, so there is nothing to install: build a configuration with debug information using an MSVC-style linker, stop in the debugger and expand the value in Locals or Watch.

| Type | What the debugger shows |
| --- | --- |
| `Handle<T>` | `index:generation`, or `null` |
| `SlotTable` | in use, capacity and first free slot; `[slots]` has one row per slot: in use, retired, or free with the next free slot |
| `HandlePool<T>` | items in use and capacity; `[items]` has the item of every slot in use or retired, named by slot and generation; `slot table` opens the rows |

`[items]` lists 1000 entries at a time.
There is no GDB or LLDB version of these views.
`engine_core_natvis` (CTest) checks that the file is well-formed and uses only natvis elements the schema allows; whether the views read right is checked by hand in a debugger.

## Tests

`engine_core_tests` (CTest name the same): hashes, arena, pools, handle pool, slot table, flat map, radix sort, list span, string pool, string ids, log and assert, the three math layers above and the allocators.
The allocator tests cover alignment, in-place resize, rewind, double-ended collisions and pool exhaustion.
They also cover tracking counts, leaks and guards, frame and scratch arenas, and `Array` and `StdAllocator` in both modes.
