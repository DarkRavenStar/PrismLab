// Source/Core/MimallocBlocks.h
// Resize and free of a mimalloc block: the same for the process heap (Allocator.cpp) and a private heap (MimallocHeap.cpp),
// because mimalloc finds the owning heap from the block. Include only where CORE_HAS_MIMALLOC is 1.

#pragma once

#include "mimalloc.h"

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

namespace core
{
	inline bool ResizeMimallocBlock(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
	{
		MARK_UNUSED(context);
		MARK_UNUSED(alignment);

		if (newSize > MAX_ALLOCATION_BYTES)
		{
			return false; // would be truncated to a smaller size below
		}

		if (newSize <= oldSize)
		{
			// the block keeps its size class; mi_free_size_aligned accepts the smaller size
			return true;
		}

		// Grows only within the block's size class (mi_expand never moves); otherwise the caller copies.
		return mi_expand(memory, static_cast<size_t>(newSize)) != nullptr;
	}

	inline void FreeMimallocBlock(void* context, void* memory, u64 size, u64 alignment)
	{
		MARK_UNUSED(context);
		mi_free_size_aligned(memory, static_cast<size_t>(size), static_cast<size_t>(alignment));
	}
} // namespace core
