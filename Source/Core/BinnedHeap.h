// Source/Core/BinnedHeap.h
// BinnedHeap: our own general-purpose heap, kept beside mimalloc to compare.
// core::HeapAllocator uses mimalloc unless the CMake option PRISMLAB_HEAP=binned picks this one.
//
// How it works:
//   - Small requests go to 40 size classes (16 to 32768 bytes, four classes per power of two).
//   - Each class carves blocks from 64 KiB spans taken from the OS.
//   - Larger requests go straight to pages.
//
// Free blocks:
//   - The free list of a class threads through its free blocks.
//   - Every Free passes its size (Allocator.h), so the class is computed from the size.
//   - There is no block header and no pointer-to-span lookup.
//
// USAGE:
//   core::BinnedHeap heap;  core::InitializeBinnedHeap(heap);
//   core::Allocator general = core::BinnedHeapAllocator(heap);       // thread-safe (one spin lock per size class)
//   core::DestroyBinnedHeap(heap);                                   // returns every span to the OS
//
// Alignment:
//   - Up to 16 bytes for every size.
//   - Larger alignments (up to the page size) round the request up to a power of two.
//   - The blocks of that class are naturally aligned.
//
// Memory:
//   - Spans are never returned before DestroyBinnedHeap.

#pragma once

#include <atomic>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "Core/ThreadSafety.h"

namespace core
{
	inline constexpr u32 BINNED_HEAP_CLASS_COUNT = 40;
	inline constexpr u64 BINNED_HEAP_LARGEST_CLASS = 32768; // larger requests go to PageAllocator
	inline constexpr u64 BINNED_HEAP_SPAN_SIZE = 64 * 1024; // the OS allocation granularity

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // "structure was padded due to alignment specifier": the padding is intentional
#endif

	// One cache line per class: the spin lock and free list of a class are written by whichever threads allocate in it, and
	// neighbouring classes must not share the line.
	struct alignas(64) BinnedHeapClass
	{
		core::SpinFlag m_IsLocked;
		void* m_FreeHead CORE_GUARDED_BY(m_IsLocked) = nullptr; // freed blocks; each stores the next one in its first bytes
		u8* m_SpanCursor CORE_GUARDED_BY(m_IsLocked) = nullptr; // next never-used block in the class's newest span
		u8* m_SpanEnd CORE_GUARDED_BY(m_IsLocked) = nullptr;
		u64 m_BlockSize = 0;
		u64 m_UsedCount CORE_GUARDED_BY(m_IsLocked) = 0;
	};

	struct BinnedHeap
	{
		BinnedHeapClass m_Classes[BINNED_HEAP_CLASS_COUNT]{};
		core::SpinFlag m_IsSpanListLocked;
		// every span, for DestroyBinnedHeap; grown under m_IsSpanListLocked
		void** m_Spans CORE_GUARDED_BY(m_IsSpanListLocked) = nullptr;
		u32 m_SpanCount CORE_GUARDED_BY(m_IsSpanListLocked) = 0;

		u32 m_SpanCapacity CORE_GUARDED_BY(m_IsSpanListLocked) = 0;
		std::atomic<u64> m_LargeBytes{ 0 }; // bytes currently in page-sized large blocks
	};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

	// Call before obtaining allocations from a fresh heap.
	void InitializeBinnedHeap(BinnedHeap& heap);

	// Releases all small-block spans; free large allocations and stop concurrent use before destroying the heap.
	void DestroyBinnedHeap(BinnedHeap& heap);

	// The heap must outlive the allocator and its allocations; allocation and free are thread-safe.
	Allocator BinnedHeapAllocator(BinnedHeap& heap);

	// Class index for a request (BINNED_HEAP_CLASS_COUNT when it goes to the large path); exposed for tests.
	u32 GetBinnedHeapClass(u64 size, u64 alignment);

	// `classIndex` must be less than BINNED_HEAP_CLASS_COUNT.
	u64 GetBinnedHeapClassSize(u32 classIndex);

	// The process-wide instance HeapAllocator uses when PRISMLAB_HEAP=binned (created on first use, never destroyed,
	// like the C runtime heap).
	BinnedHeap& GetGlobalBinnedHeap();
} // namespace core
