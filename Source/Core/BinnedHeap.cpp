// Source/Core/BinnedHeap.cpp
// Size classes, span carving, per-class spin locks and the large-block path of BinnedHeap.
// Class table: 16, 32, ..., 128 (eight steps of 16), then four classes per power of two up to 32768:
//   (2^k, 2^(k+1)] is split into 5/4, 6/4, 7/4 and 8/4 of 2^k. Every power of two from 16 to 32768 is a class.

#include "Core/BinnedHeap.h"

#include <bit>
#include <cstring>
#include <new>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

#include "Core/Assert.h"

namespace
{
	// class spacing up to SMALL_LIMIT, and the minimum alignment of every block
	constexpr u64 SMALL_STEP = 16;
	constexpr u64 SMALL_LIMIT = 128;
	constexpr u32 SMALL_CLASS_COUNT = 8; // SMALL_LIMIT / SMALL_STEP
	constexpr u32 CLASSES_PER_DOUBLING = 4;
	constexpr u32 SMALL_LIMIT_LOG2 = 7; // log2(SMALL_LIMIT)
	constexpr u32 INITIAL_SPAN_CAPACITY = 64;

	u32 FloorLog2(u64 value)
	{
		// 0 gives 0, like the loop this replaced
		return value == 0 ? 0u : static_cast<u32>(std::bit_width(value)) - 1u;
	}

	// The caller asserts the alignment is a power of two and the size is at most BINNED_HEAP_LARGEST_CLASS, so the value
	// is at most 2^63, the largest power of two a u64 holds (bit_ceil is undefined above it).
	u64 RoundUpToPowerOfTwo(u64 value)
	{
		return std::bit_ceil(value);
	}

	// Tells the CPU this is a spin loop (saves power, frees the hyper-thread sibling). The same instructions as
	// JOBS_CPU_PAUSE in Jobs/JobSystem.cpp; core cannot include that file, so the three-line table is repeated here.
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#define BINNED_CPU_PAUSE() _mm_pause()
#elif defined(__x86_64__) || defined(__i386__)
#define BINNED_CPU_PAUSE() __builtin_ia32_pause()
#elif defined(__aarch64__) || defined(__arm__)
#define BINNED_CPU_PAUSE() __asm__ __volatile__("yield")
#else
#define BINNED_CPU_PAUSE() ((void)0)
#endif

	struct CORE_SCOPED_CAPABILITY SpinLock
	{
		explicit SpinLock(core::SpinFlag& flag) CORE_ACQUIRE(flag) CORE_NO_THREAD_SAFETY_ANALYSIS : m_Flag(flag)
		{
			while (m_Flag.m_IsLocked.exchange(true, std::memory_order_acquire))
			{
				while (m_Flag.m_IsLocked.load(std::memory_order_relaxed))
				{
					BINNED_CPU_PAUSE();
				}
			}
		}

		~SpinLock() CORE_RELEASE() CORE_NO_THREAD_SAFETY_ANALYSIS
		{
			m_Flag.m_IsLocked.store(false, std::memory_order_release);
		}

		SpinLock(const SpinLock&) = delete;
		SpinLock& operator=(const SpinLock&) = delete;

		core::SpinFlag& m_Flag;
	};

	// Appends `span` when the list has room; otherwise `capacity` receives the size the list has to grow to.
	// The lock is held for the whole call and guards only the read and the append, never an OS call.
	bool AppendSpanIfRoom(core::BinnedHeap& heap, void* span, u32& capacity)
	{
		SpinLock lock(heap.m_IsSpanListLocked);

		if (heap.m_SpanCount < heap.m_SpanCapacity)
		{
			heap.m_Spans[heap.m_SpanCount++] = span;

			return true;
		}

		capacity = heap.m_SpanCapacity ? heap.m_SpanCapacity * 2 : INITIAL_SPAN_CAPACITY;

		return false;
	}

	// Swaps `grown` in as the span list unless another thread already grew it to `capacity` or more.
	// Taken over lists leave through the references: `grown` becomes nullptr when it was installed, and `replaced`
	// holds the old list with its `replacedCapacity`. The lock guards only the pointer swap and the copy.
	void SwapInSpanList(core::BinnedHeap& heap, void**& grown, u32 capacity, void**& replaced, u32& replacedCapacity)
	{
		SpinLock lock(heap.m_IsSpanListLocked);

		if (heap.m_SpanCapacity >= capacity)
		{
			return;
		}

		if (heap.m_SpanCount > 0)
		{
			std::memcpy(grown, heap.m_Spans, sizeof(void*) * heap.m_SpanCount);
		}

		replaced = heap.m_Spans;
		replacedCapacity = heap.m_SpanCapacity;
		heap.m_Spans = grown;
		heap.m_SpanCapacity = capacity;
		grown = nullptr;
	}

	// Appends `span` to the heap's span list so DestroyBinnedHeap can release it; false when the list cannot grow.
	// The list is replaced outside the lock: the lock guards only the pointer swap and the append, never an OS call
	// (a thread holding it while the kernel maps pages would stall every other thread that needs a new span).
	bool RecordSpan(core::BinnedHeap& heap, void* span)
	{
		for (;;)
		{
			u32 capacity = 0;
			const bool isAppended = AppendSpanIfRoom(heap, span, capacity);

			if (isAppended)
			{
				return true;
			}

			void** grown = static_cast<void**>(core::Allocate(core::PageAllocator(), sizeof(void*) * capacity, alignof(void*)));

			if (!grown)
			{
				return false;
			}

			void** replaced = nullptr;
			u32 replacedCapacity = 0;
			SwapInSpanList(heap, grown, capacity, replaced, replacedCapacity);

			// Either the old list (we replaced it) or our spare one (another thread grew first) is released here.
			if (grown)
			{
				core::Free(core::PageAllocator(), grown, sizeof(void*) * capacity, alignof(void*));
			}
			else if (replaced)
			{
				core::Free(core::PageAllocator(), replaced, sizeof(void*) * replacedCapacity, alignof(void*));
			}
		}
	}

	// Takes a fresh span from the OS (no lock held) and records it. nullptr when the OS is out of memory.
	u8* TakeNewSpan(core::BinnedHeap& heap)
	{
		u8* span = static_cast<u8*>(core::Allocate(core::PageAllocator(), core::BINNED_HEAP_SPAN_SIZE, 1));

		if (!span)
		{
			return nullptr;
		}

		const bool isRecorded = RecordSpan(heap, span);

		if (!isRecorded)
		{
			core::Free(core::PageAllocator(), span, core::BINNED_HEAP_SPAN_SIZE, 1);

			return nullptr;
		}

		return span;
	}

	void* BinnedAllocate(void* context, u64 size, u64 alignment)
	{
		core::BinnedHeap& heap = *static_cast<core::BinnedHeap*>(context);
		const u32 classIndex = core::GetBinnedHeapClass(size, alignment);

		if (classIndex == core::BINNED_HEAP_CLASS_COUNT)
		{
			void* block = core::Allocate(core::PageAllocator(), size, alignment);

			if (block)
			{
				heap.m_LargeBytes.fetch_add(size, std::memory_order_relaxed);
			}

			return block;
		}

		core::BinnedHeapClass& sizeClass = heap.m_Classes[classIndex];

		for (;;)
		{
			{
				SpinLock lock(sizeClass.m_IsLocked);
				void* block = sizeClass.m_FreeHead;

				if (block)
				{
					std::memcpy(&sizeClass.m_FreeHead, block, sizeof(void*));
				}
				else if (sizeClass.m_SpanCursor != sizeClass.m_SpanEnd)
				{
					block = sizeClass.m_SpanCursor;
					sizeClass.m_SpanCursor += sizeClass.m_BlockSize;
				}

				if (block)
				{
					++sizeClass.m_UsedCount;

					return block;
				}
			}
			// The class is out of blocks: the OS call happens with the lock released.
			u8* span = TakeNewSpan(heap);

			if (!span)
			{
				return nullptr;
			}

			// Blocks are carved lazily: untouched pages of the span are never written.
			SpinLock lock(sizeClass.m_IsLocked);

			if (!sizeClass.m_FreeHead && sizeClass.m_SpanCursor == sizeClass.m_SpanEnd)
			{
				sizeClass.m_SpanCursor = span;
				sizeClass.m_SpanEnd = span + core::BINNED_HEAP_SPAN_SIZE - core::BINNED_HEAP_SPAN_SIZE % sizeClass.m_BlockSize;
			}

			// Otherwise another thread refilled the class first: this span stays recorded (released at destroy) and the
			// loop serves the request from what that thread installed. The race is rare and costs one span of address space.
		}
	}

	bool BinnedResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
	{
		core::BinnedHeap& heap = *static_cast<core::BinnedHeap*>(context);
		const u32 oldClass = core::GetBinnedHeapClass(oldSize, alignment);
		const u32 newClass = core::GetBinnedHeapClass(newSize, alignment);

		if (oldClass != core::BINNED_HEAP_CLASS_COUNT || newClass != core::BINNED_HEAP_CLASS_COUNT)
		{
			return oldClass == newClass; // same block size: nothing to do
		}

		if (!core::Resize(core::PageAllocator(), memory, oldSize, newSize, alignment))
		{
			return false;
		}

		// The block is freed with its new size, so the count follows it (unsigned arithmetic also covers a shrink).
		heap.m_LargeBytes.fetch_add(newSize - oldSize, std::memory_order_relaxed);

		return true;
	}

	void BinnedFree(void* context, void* memory, u64 size, u64 alignment)
	{
		core::BinnedHeap& heap = *static_cast<core::BinnedHeap*>(context);
		const u32 classIndex = core::GetBinnedHeapClass(size, alignment);

		if (classIndex == core::BINNED_HEAP_CLASS_COUNT)
		{
			core::Free(core::PageAllocator(), memory, size, alignment);
			heap.m_LargeBytes.fetch_sub(size, std::memory_order_relaxed);

			return;
		}

		core::BinnedHeapClass& sizeClass = heap.m_Classes[classIndex];
		SpinLock lock(sizeClass.m_IsLocked);
		CORE_ASSERT(sizeClass.m_UsedCount > 0);
		std::memcpy(memory, &sizeClass.m_FreeHead, sizeof(void*));
		sizeClass.m_FreeHead = memory;
		--sizeClass.m_UsedCount;
	}

	constexpr core::AllocatorFunctions BINNED_FUNCTIONS =
	{
		.m_Allocate = BinnedAllocate,
		.m_Resize = BinnedResize,
		.m_Free = BinnedFree,
	};
} // namespace

namespace core
{
	u32 GetBinnedHeapClass(u64 size, u64 alignment)
	{
		CORE_ASSERT(IsPowerOfTwo(alignment));
		u64 request = size ? size : 1;

		// A larger request is a large block already, and above 2^63 the round-up would never end.
		if (alignment > SMALL_STEP && request <= BINNED_HEAP_LARGEST_CLASS)
		{
			// Power-of-two classes are naturally aligned inside page-aligned spans (Allocate refuses > page size).
			request = RoundUpToPowerOfTwo(request > alignment ? request : alignment);
		}

		const u64 pageSize = GetPageSize();

		if (request > BINNED_HEAP_LARGEST_CLASS || alignment > pageSize)
		{
			return BINNED_HEAP_CLASS_COUNT;
		}

		if (request <= SMALL_LIMIT)
		{
			return static_cast<u32>((request + SMALL_STEP - 1) / SMALL_STEP - 1);
		}

		const u64 last = request - 1;
		// last is in [2^log2, 2^(log2 + 1)), log2 >= SMALL_LIMIT_LOG2
		const u32 log2 = FloorLog2(last);

		const u32 quarter = static_cast<u32>(last >> (log2 - 2)) - CLASSES_PER_DOUBLING; // 0..3

		return SMALL_CLASS_COUNT + (log2 - SMALL_LIMIT_LOG2) * CLASSES_PER_DOUBLING + quarter;
	}

	u64 GetBinnedHeapClassSize(u32 classIndex)
	{
		CORE_ASSERT(classIndex < BINNED_HEAP_CLASS_COUNT);

		if (classIndex < SMALL_CLASS_COUNT)
		{
			return (classIndex + 1) * SMALL_STEP;
		}

		const u32 group = (classIndex - SMALL_CLASS_COUNT) / CLASSES_PER_DOUBLING;
		const u32 quarter = (classIndex - SMALL_CLASS_COUNT) % CLASSES_PER_DOUBLING;
		const u32 log2 = SMALL_LIMIT_LOG2 + group;

		return static_cast<u64>(CLASSES_PER_DOUBLING + quarter + 1) << (log2 - 2);
	}

	void InitializeBinnedHeap(BinnedHeap& heap)
	{
		for (u32 i = 0; i < BINNED_HEAP_CLASS_COUNT; ++i)
		{
			heap.m_Classes[i].m_BlockSize = GetBinnedHeapClassSize(i);
		}
	}

	// Not analysed: the heap is destroyed once every allocating thread has stopped (see the header), so the span list and the
	// class fields are reset with no lock held.
	void DestroyBinnedHeap(BinnedHeap& heap) CORE_NO_THREAD_SAFETY_ANALYSIS
	{
		for (u32 i = 0; i < heap.m_SpanCount; ++i)
		{
			Free(PageAllocator(), heap.m_Spans[i], BINNED_HEAP_SPAN_SIZE, 1);
		}

		Free(PageAllocator(), heap.m_Spans, sizeof(void*) * heap.m_SpanCapacity, alignof(void*));
		heap.m_Spans = nullptr;
		heap.m_SpanCount = 0;
		heap.m_SpanCapacity = 0;

		for (BinnedHeapClass& sizeClass : heap.m_Classes)
		{
			sizeClass.m_FreeHead = nullptr;
			sizeClass.m_SpanCursor = nullptr;
			sizeClass.m_SpanEnd = nullptr;
			sizeClass.m_UsedCount = 0;
		}
	}

	Allocator BinnedHeapAllocator(BinnedHeap& heap)
	{
		return Allocator{ .m_Context = &heap, .m_Functions = &BINNED_FUNCTIONS };
	}

	BinnedHeap& GetGlobalBinnedHeap()
	{
		// Constructed in static storage on first use and never destroyed, so allocations made by other statics stay
		// valid until the process exits (the C runtime heap behaves the same).
		alignas(BinnedHeap) static u8 storage[sizeof(BinnedHeap)];
		static BinnedHeap* const heap = []
		{
			BinnedHeap* created = new (storage) BinnedHeap;
			InitializeBinnedHeap(*created);

			return created;
		}();

		return *heap;
	}
} // namespace core
