// Source/Core/MimallocHeap.cpp
// mi_heap_t behind core::Allocator; empty stubs when Source/Core is built without mimalloc.

#include "Core/MimallocHeap.h"

#include "Core/Assert.h"

#if defined(CORE_HAS_MIMALLOC) && CORE_HAS_MIMALLOC
#include "mimalloc.h"

#include "Core/MimallocBlocks.h"

namespace
{
	void* HeapAllocate(void* context, u64 size, u64 alignment)
	{
		CORE_ASSERT(core::IsPowerOfTwo(alignment));

		if (size > core::MAX_ALLOCATION_BYTES)
		{
			return nullptr; // would be truncated to a short block below
		}

		return mi_heap_malloc_aligned
		(
			static_cast<mi_heap_t*>(context),
			static_cast<size_t>(size ? size : 1),
			static_cast<size_t>(alignment)
		);
	}

	void* HeapAllocateZeroed(void* context, u64 size, u64 alignment)
	{
		CORE_ASSERT(core::IsPowerOfTwo(alignment));

		if (size > core::MAX_ALLOCATION_BYTES)
		{
			return nullptr; // would be truncated to a short block below
		}

		return mi_heap_zalloc_aligned
		(
			static_cast<mi_heap_t*>(context),
			static_cast<size_t>(size ? size : 1),
			static_cast<size_t>(alignment)
		);
	}

	constexpr core::AllocatorFunctions MIMALLOC_HEAP_FUNCTIONS =
	{
		.m_Allocate = HeapAllocate,
		.m_Resize = core::ResizeMimallocBlock,
		.m_Free = core::FreeMimallocBlock,
		.m_AllocateZeroed = HeapAllocateZeroed,
	};
}  // namespace

namespace core
{
	MimallocHeap CreateMimallocHeap()
	{
		return MimallocHeap{ .m_Heap = mi_heap_new() };
	}

	void DestroyMimallocHeap(MimallocHeap& heap)
	{
		if (heap.m_Heap)
		{
			mi_heap_destroy(static_cast<mi_heap_t*>(heap.m_Heap));
		}

		heap = MimallocHeap{};
	}

	Allocator MimallocLocalHeapAllocator(MimallocHeap& heap)
	{
		if (!heap.m_Heap)
		{
			return Allocator{};
		}

		return Allocator{ .m_Context = heap.m_Heap, .m_Functions = &MIMALLOC_HEAP_FUNCTIONS };
	}
}  // namespace core
#else
namespace core
{
	MimallocHeap CreateMimallocHeap()
	{
		return MimallocHeap{};
	}

	void DestroyMimallocHeap(MimallocHeap& heap)
	{
		heap = MimallocHeap{};
	}

	Allocator MimallocLocalHeapAllocator(MimallocHeap& heap)
	{
		MARK_UNUSED(heap);

		return Allocator{};
	}
}  // namespace core
#endif
