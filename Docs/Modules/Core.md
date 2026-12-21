# engine::core

This page explains `Source/Core`, the lowest layer:
the types, memory, containers, handles, hashing and math that everything else uses.
Read it to pick an allocator, make a handle table, or write SIMD math.
It holds types, assert, log, memory (Allocator interface, Arena, HandlePool, SlotTable, tracking, frame and scratch memory), Array, FlatMap, ListSpan, StringID (interned names), SIMD math, FNV-1a and XXH3 hashes.
The stack allocator, block pool, fixed pool and string pool are example code in `engine::core_study` (see "Used by").
Link with `target_link_libraries(app PRIVATE engine::core)`.
Include headers as `#include <Core/<header>.h>`.
No function or type in this library picks a heap for you: every create function and container that takes heap memory takes the `Allocator` it uses (virtual arenas and mimalloc heaps take none), and an `Array` or `StdAllocator` cannot be made without one.
Only a default-constructed `FlatMap` or `StringTable` uses `HeapAllocator()`, and both also take an `Allocator`.
Everything is in `namespace core` except the `u8 .. f64` aliases.
Style: public data structs plus free functions, and no exceptions.
Failures are return values (`nullptr`, `false`, null handle).

## Used by

State of every module of the library, so nothing that no program calls is mistaken for part of the engine.
`used` has a caller in an application (`prismlab`, the editor or the render tool), `wired next` has no application caller yet, `study` is example and benchmark code: it builds as `engine::core_study` (folder `Study/`), is linked only by tests and benchmarks, and `engine::core` does not contain it.

- **Allocator, Arena, Array, StdAllocator, LibraryAllocators, MemoryContext (frame and scratch memory), VirtualMemory** (used): graph, material, reflect, compress, render, editor, jobs, ui, platform.
- **HandlePool** (used): graph, render tables, scene.
- **SlotTable** (used): graph (and `HandlePool`).
- **BinnedHeap** (used): `HeapAllocator()` back end chosen by `PRISMLAB_HEAP`; the allocator benchmark.
- **`MimallocHeap.h`** (no application caller): tests.
- **ListSpan** (no application caller): tests.
- **Hash, Math, SIMD, Log, Assert** (used): everything.
- **FlatMap** (used): material, reflect.
- **StringID (`StringTable`)** (used): editor.
- **RadixSort, HalfFloat, BufferGrowth, PendingSlots, SRGBConversion** (used): render.
- **`Study/StackAllocator.h`** (study): tests, allocator benchmark.
- **`Study/BlockPool.h`** (study): tests, allocator benchmark.
- **`Study/Pool.h`** (study): tests.
- **`Study/StringPool.h`** (study): tests.
- **`TrackingAllocator.h`** (used):
  the editor's allocator report; tests (leak and byte counting for every module that takes an allocator), allocator benchmark.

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
core::SetLogSink(MySink, &userData);                      // MySink(user, level, message); nullptr = the default sink (stderr; logcat on Android; stderr and hilog on HarmonyOS)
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
| `HeapAllocator()` | Allocator.h | general memory: selected by `PRISMLAB_HEAP`; mimalloc by default when `ENGINE_MIMALLOC_DIR` is set, else the C runtime heap | yes |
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
core::StdVector<u32> values{ core::StdAllocator<u32>(scratch) };   // an std container over a core::Allocator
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
With `PRISMLAB_HEAP=mimalloc` (the default), a build without `ENGINE_MIMALLOC_DIR` uses the C runtime heap.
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
libktx and astcenc are used without allocation callbacks.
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

## How the memory pieces work

The sections above are the calls.
This one is what they do inside, what each costs, and why the set looks like this.
Allocator times come from [Benchmarks/Core.md](../Benchmarks/Core.md) (Intel Core i7-14700KF, MSVC Release, 2026-11-07).
The SIMD times come from a Release build with MSVC whose date and machine were not recorded.
Source: the allocator and `Array` timings in this section are from `Source/Material/Bench/AllocatorModesBench.cpp` (target `prismlab_material_allocator_bench`), recorded on 2026-11-07.

### The Allocator interface

An `Allocator` is two pointers:
a context and a table of three functions (`allocate`, `resize`, `free`, plus an optional zeroed allocate) ([Allocator.h](../../Source/Core/Allocator.h#L36-L52)).
Every call is one indirect call through the table, and the backend is chosen by the caller at run time.
The free function receives the size and the alignment, so a heap can find the size class from the size and keep no header in front of the block.
That is why the arena, the pool and the binned heap carry no per-block bookkeeping.
The price is a rule for the caller: it must remember the size it allocated (`core::Array` and `FreeArray` do).

### Arena: a bump pointer

`AllocateFromArenaUninitialized` ([Arena.cpp](../../Source/Core/Arena.cpp#L170)) is five steps:

1. Compute the padding that aligns `base + used` up to the requested power-of-two alignment.
2. Refuse (return `nullptr`) if padding plus size does not fit in the remaining bytes.
   The test subtracts instead of adding, so a huge size cannot wrap around.
3. For a virtual arena, commit more pages if the new end is past `m_CommittedSize`.
4. Move `m_UsedSize` forward and update `m_PeakUsedSize`.
5. Return the address (the `Allocator` form stops here, `AllocateFromArena` then clears the bytes).

A mark is just the used size, and `RewindArena` stores it back, so freeing any number of allocations is one store.
No atomics and no lock: an arena belongs to one thread at a time.
`Free` of the newest block moves the end back, and `Resize` of the newest block moves it forward in place, which is how an `Array` on an arena grows without copying; any other free is ignored until the next rewind.

A virtual arena ([CreateVirtualArena](../../Source/Core/Arena.cpp#L139)) reserves address space once (for example 1 GiB) and commits it in steps of at least `ARENA_COMMIT_GRANULARITY` (64 KiB).
The block stays contiguous however far it grows, so a mark stays a plain offset and pointers never move.
The cost is one operating-system call per 64 KiB of growth, and none for a rewind.
`DecommitArena` gives back the committed pages above the used size and `keepSize` (64 KiB by default).

Why an arena at all:
most of the engine's temporaries share one lifetime (a frame, a pass, one job).
Measured, 100,000 allocations of 16 to 256 bytes with all freed afterwards: arena 0.297 ms, `HeapAllocator()` (mimalloc) 0.687 ms, C runtime heap 6.826 ms (medians, [Benchmarks/Core.md](../Benchmarks/Core.md#results)).
Growing an `Array<u32>` to one million entries: arena 0.444 ms, mimalloc 0.524 ms.

### Frame and scratch memory

```mermaid
sequenceDiagram
    participant CPU
    participant S0 as frame slot 0
    participant S1 as frame slot 1
    participant GPU
    CPU->>S0: BeginFrame (frame 2): reset slot 0, build the frame in it
    CPU->>GPU: submit frame 2, the GPU reads slot 0
    CPU->>S1: BeginFrame (frame 3): reset slot 1, build the frame in it
    Note over S0,GPU: slot 0 is not touched while the GPU may still read it
    CPU->>S0: BeginFrame (frame 4): reset slot 0, after the fence of frame 2
```

- **Frame memory** ([MemoryContext.cpp](../../Source/Core/MemoryContext.cpp#L93)): `FRAMES_IN_FLIGHT` (2) virtual arenas.
  `BeginFrame` adds one to the frame number, picks slot `number % 2` and resets that arena, which is one store.
  The caller must wait for the GPU fence of the frame that last used the slot first, because data written for the GPU lives in the arena.
  `FrameAllocator` stores a pointer to the `FrameArenas`, not to one arena, so an allocator kept across frames always allocates from the current slot.
- **Scratch memory**: `ScratchArenas` holds `SCRATCH_ARENAS_PER_THREAD` (2) arenas for each slot of `jobs::ScratchSlotCount()`, thread-major.
  A `ScratchScope` takes the slot's arena, remembers its mark and rewinds in the destructor.
  Why two arenas: a function that gets scratch memory from its caller and also needs temporaries of its own takes the other arena (`conflict`), so rewinding its own scope can never free what it returns.
  Because no lock protects an arena, each thread needs its own slot.
  A build with assertions records which thread has scopes open on a slot (a compare-and-swap on a thread token) and asserts when a second thread opens one.
- `OpenScratchScopeCount()` is a thread-local counter kept in every build, so the fiber wait can refuse to park a job while a scope is open (parked jobs resume in any order, scopes rewind like a stack).
- `AllocatorMode::GLOBAL` makes every getter return the C runtime heap, so the same code runs with `malloc` and `free` for comparison.
  Measured with `prismlab_material_allocator_bench`: `material::Lower` plus `Optimize` on 200 nodes took 0.058 ms in `passed` mode against 0.141 ms in `global` mode, and on 2000 nodes 1.677 ms against 2.464 ms (medians).

### The binned heap

`BinnedHeap` is our own general-purpose heap, kept beside mimalloc so the two can be compared ([BinnedHeap.cpp](../../Source/Core/BinnedHeap.cpp)).

- **Size classes.**
  Requests up to 128 bytes round up to a multiple of 16 (8 classes).
  Above that there are four classes per doubling, up to 32,768 bytes: 5/4, 6/4, 7/4 and 8/4 of each power of two (32 more classes, 40 in all).
  The class index is computed arithmetically from the request (a floor-log2 and a shift), with no table search.
  From the class spacing, a request above 128 bytes wastes at most 25 percent.
- **Memory.**
  Each class carves its blocks from 64 KiB spans taken from the operating system, lazily: a cursor moves through the newest span, so untouched pages are never written.
  A freed block becomes the head of the class's free list and stores the next pointer in its own first bytes.
  Spans are given back only when the heap is destroyed.
- **Threads.**
  One spin lock per class, held only for a pointer swap; the operating-system call to get a span happens with the lock released.
- **Large requests** (above 32 KiB, or aligned beyond a page) go straight to `PageAllocator`.

Why it is not the default:
in the 100,000-allocation pattern it took 1.422 ms against 0.687 ms for mimalloc (about 2.1 times, from the two medians), and for the million-entry `Array<u32>` 1.531 ms against 0.524 ms ([Benchmarks/Core.md](../Benchmarks/Core.md#results)).
`HeapAllocator()` therefore calls mimalloc when it is built in; mimalloc was 9.9 times faster than the C runtime heap in that pattern.

### Handle tables and slot tables

```mermaid
flowchart LR
    H["Handle: index 7, generation 3"] --> R["SlotTable row 7: generation 3, state IN USE"]
    R --> I["items[7] in the owner's arrays"]
    F["FreeSlot(7, 3)"] --> G["row 7: generation 4, pushed on the free list"]
    G -. "an old Handle(7, 3) now fails IsSlotLive" .-> R
```

A `SlotTable` row is `{ u32 m_Generation; u32 m_NextFreeOrState }` ([SlotTable.h](../../Source/Core/SlotTable.h#L47)).
`AllocateSlot` pops the head of a LIFO free list, `FreeSlot` pushes the slot back with its generation increased by one, so both are O(1) with no search.
A handle is valid when its slot is in use and the generations match.
The generation is one `u32` compare, which is why use after free is caught without a lock or a refcount.
`RETIRED` keeps a slot off the free list (undo can bring it back with the same handle), and `EXHAUSTED` is described under "SlotTable.h".
The owner keeps its columns (any number, any type) indexed by the slot; `HandlePool<T>` is one such column.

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
The generation is 32 bits and starts at 1.
When a slot has been released 2^32 - 1 times, the slot is retired for good (`SLOT_STATE_EXHAUSTED`) instead of wrapping, so an old handle can never become valid again by accident.
Capacity is fixed unless the owner grows it (`GrowHandlePoolCapacity`); `Graph/HandlePoolLifecycle.h` adds growth by doubling and retire / revive / free-retired calls on handles.
A `HandlePool<T>` is `T* m_Items` plus a `core::SlotTable m_Slots`.

## SlotTable.h

The one slot allocator behind every generational handle:
rows of `{ u32 m_Generation; u32 m_NextFreeOrState; }` and a free-list head, with no items and no template.
A free slot holds the next free slot, `SLOT_STATE_IN_USE` marks a live one, and `SLOT_STATE_RETIRED` marks a slot kept off the free list so undo can bring it back with the same handle.
`SLOT_STATE_EXHAUSTED` marks a slot whose generation reached the top of `u32`: it never goes back on the free list, so no stale handle can match it again.
The owner keeps its columns of any type indexed by the slot.

Beside the rows the table keeps a bitset of the slots in use:
one bit per slot, and a summary bit per 64-bit word that has any bit set.
Allocation and free stay O(1) through the free list and each flips one bit (and the summary bit when a word turns empty or non-empty).
`ForEachLiveSlot` and `NextLiveSlot` walk the bits with count-trailing-zeros, so they skip 64 empty slots per zero word and 4,096 per zero summary bit instead of reading every row.
Measured on 1,048,576 slots, visiting the slots in use costs 1.17 ns per slot at 10 percent occupancy with `ForEachLiveSlot`, against 11.0 ns for a loop over every row, and about 3 times less at 90 percent ([Benchmarks/Core.md](../Benchmarks/Core.md#slottable-lifo-free-list-plus-a-live-slot-bitset)).
The bitset costs 2.5 to 3.6 ns more per free-and-allocate pair and 128 KiB beside 8 MiB of rows at that size.
Source: `Source/Core/Bench/ContainerBench.cpp` (target `engine_core_container_bench`), recorded on 2026-12-13.
An earlier layout that replaced the free list with a bitset of free slots visited just as fast, but its churn was 3 to 7 times slower, because every allocation searched the summary words; the free list stays for churn and the bitset serves visiting.

```cpp
core::SlotTable slots = core::CreateSlotTable(1024, allocator);   // m_Rows == nullptr when out of memory
u32 slot = core::AllocateSlot(slots);                             // SLOT_INDEX_NONE when full
u32 generation = core::GetSlotGeneration(slots, slot);
core::IsSlotLive(slots, slot, generation);                        // true until the slot is freed or retired
core::FreeSlot(slots, slot, generation);                          // in use -> free, generation + 1
core::RetireSlot(slots, slot, generation);                        // in use -> retired: handles read stale
core::ReviveSlot(slots, slot, generation);                        // retired -> in use, same handle
core::ReleaseSlot(slots, slot, generation);                       // retired -> free, generation + 1
core::ForEachLiveSlot(slots, [&](u32 slot) { /* every slot in use, lowest first */ });
for (u32 s = core::NextLiveSlot(slots, 0); s != core::SLOT_INDEX_NONE; s = core::NextLiveSlot(slots, s + 1)) { }   // the same, resumable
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
core::StringPoolID id = core::InternString(pool, "Multiply");   // same text, same id; "" is id 0
std::string_view text = core::GetStringView(pool, id);        // or GetString -> const char*
core::FindString(pool, "Add");                              // id 0 if absent, never inserts
core::DestroyStringPool(pool);
```

The next `InternString` invalidates pointers from `GetString`.
Keep ids instead.
Text may contain NUL characters; `GetStringView` returns all of it.
`InternString` returns id 0 for text longer than 4,294,967,289 bytes (4 GiB minus 7) and when memory runs out; the pool stays valid.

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
A key may use both by chaining one through the seed of the other, but the same bytes are never hashed with both.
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
| NEON | ARM64 (`__aarch64__`, `_M_ARM64`) | the Android and HarmonyOS builds. The backend ran in the editor on one Android phone; the unit tests have not run on ARM64, and HarmonyOS has never run on a device. Apple silicon and Windows on ARM have no preset and were never built |
| scalar | everything else, or `-DPRISMLAB_SIMD_FORCE_SCALAR=1` | the fallback; `Math.h` then runs the scalar code |

`Multiply(Mat4, Vec4)` for a single vector is plain code, not SIMD.
A row-major matrix needs a transpose per call, and that is slower than the scalar loop.
`TransformVec4s` does many vectors with one matrix and is the SIMD path.
`core::simd::ACTIVE_LEVEL` and `core::simd::LevelName(...)` say which one a build uses.
There is no run-time dispatch: build for the oldest CPU you support, or build two variants.
The type offers `Load Store Splat Zero Set Add Sub Mul Min Max Sqrt Abs Greater GreaterEqual Less And MoveMask Select Transpose4x4 GetLane DotColumns`.
There is no fused multiply-add, so a vector lane rounds exactly like the scalar `a * b + c`.

### How the SIMD paths work

```mermaid
flowchart TD
    C["Math.h function, e.g. CullSpheres"] --> Q{"ACTIVE_LEVEL is SCALAR?"}
    Q -- yes --> S["core::scalar code (the reference)"]
    Q -- no --> V["same arithmetic on Float4: __m128, or float32x4_t on ARM64"]
    V --> T["the last count % lanes items use the scalar formula"]
```

- `Float4` wraps one native 4-lane register behind a small free-function set, and the backend is chosen at compile time (`if constexpr` on `ACTIVE_LEVEL`), so there is no run-time check and no function-pointer call.
  The scalar backend and `core::scalar::<Name>` are the same code the tests use as the reference.
- Every SIMD function adds its products in the same order as the scalar one and uses no fused multiply-add.
  So the two results are bit-identical, unless the compiler fuses the scalar `a * b + c`; then they can differ by an ULP or two.
  `IS_BITWISE_EXACT` tells the tests which comparison to make.
- The matrix layout decides which function is vector code.
  `Multiply(Mat4, Mat4)` and `Compose` build each output row as `a0*B0 + a1*B1 + a2*B2 + a3*B3` with the right-hand rows loaded once and each left-hand element broadcast (`Splat`), so rows need no transpose.
  `TransformVec4s` transposes the matrix once, then makes each vector as `c0*x + c1*y + c2*z + c3*w`.
  A single `Multiply(Mat4, Vec4)` would pay that transpose per call, which is why it stays plain code (measured in [Benchmarks/Core.md](../Benchmarks/Core.md#mat4-x-vec4): 1.68 ns against 0.88 ns).
- **`CullSpheres` step by step.**
  The spheres are stored as separate `x`, `y`, `z` and `radius` arrays, so one load gives 8 (AVX) or 4 values of one component.
  For each block it starts with all lanes true and, for each of the 6 frustum planes, computes `nx*x + ny*y + nz*z + d + radius` for every lane and ANDs the lane mask with "that value is not below zero".
  The mask goes through `MoveMask` into a bit pattern, and the visible indices are appended without a branch: the index is always written at `outRows[written]` and `written` grows by the keep bit (so `outRows` needs room for `count` entries).
  An optional `passMask` is folded into the same keep bit.
  The items left over after the last full block use the scalar formula.
- Cost:
  measured with the SSE2 backend over 1,048,576 elements, in a Release build with MSVC whose date and machine were not recorded, `CullSpheres` takes 1.400 ns per sphere against 3.193 ns scalar (x2.28), `Multiply(Mat4, Mat4)` 4.142 against 11.205 ns (x2.71), `ComposeAffines` 3.745 against 12.919 ns (x3.45) and `TransformSpheres` 10.524 against 13.698 ns (x1.30) ([Benchmarks/Core.md](../Benchmarks/Core.md#simd-math-coremathh)).
  The AVX2 and SSE4.1 paths are not benchmarked.
  Source: `Source/Core/Bench/SIMDMathBench.cpp` (target `engine_core_simd_math_bench`), recorded on 2026-11-07.

### Accuracy

The SIMD versions add the products in the same order as the scalar code.
On x86 without FMA (`core::simd::IS_BITWISE_EXACT`) the results are equal.
MSVC with `/arch:AVX2` counts as "may fuse": it can turn the scalar `a * b + c` into a fused multiply-add on its own, so `IS_BITWISE_EXACT` is false there.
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

1. `Tests/SIMDMathTests.cpp`:
   every SIMD function against the scalar path (`core::scalar`) on random inputs.
2. `Tests/MathIdentityTests.cpp`: mathematical identities.
   - `M * Inverse(M) = I`
   - rotations keep lengths and angles
   - quaternion to matrix to quaternion round trip
   - the transpose of a rotation is its inverse
   - projections map near to depth 0 and far to depth 1
   - frustum planes contain their corner points
   - `Inverse` reports singular matrices
3. `Tests/MathKnownValueTests.cpp`:
   a small table of hand-derived values, with the derivation written next to each.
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

`engine_core_tests` (CTest name the same):
hashes, arena, pools, handle pool, slot table, flat map, radix sort, list span, string pool, string ids, log and assert, logging from many threads, pending slots, the math tests, the three math layers above and the allocators.
`engine_core_simd_scalar_tests` runs the three math layers again with `PRISMLAB_SIMD_FORCE_SCALAR=1`.
The allocator tests cover alignment, in-place resize, rewind, double-ended collisions and pool exhaustion.
They also cover tracking counts, leaks and guards, frame and scratch arenas, and `Array` and `StdAllocator` in both modes.
