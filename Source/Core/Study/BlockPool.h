// Source/Core/Study/BlockPool.h
// BlockPool: fixed-size blocks with an intrusive free list, behind the Allocator interface.
//
// When to use:
//   - It is the untyped sibling of Pool<T> (Pool.h, index-addressed).
//   - Use it where code asks for an Allocator and every request has the same size.
//     Examples: graph nodes, command records, small per-object state.
//   - O(1) allocate and free, no fragmentation, fixed capacity.
//
// USAGE:
//   core::BlockPool pool = core::CreateBlockPool(sizeof(Node), alignof(Node), 4096, core::HeapAllocator());
//   core::Allocator nodes = core::BlockPoolAllocator(pool);
//   Node* node = core::Create<Node>(nodes);  core::Destroy(nodes, node);    // nullptr once all 4096 are in use
//   core::DestroyBlockPool(pool);

#pragma once

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

namespace core
{
	struct BlockPool
	{
		u8* m_Blocks = nullptr;
		// first free block; each free block stores the next one in its first bytes
		void* m_FreeHead = nullptr;
		u64 m_BlockSize = 0; // at least sizeof(void*), a multiple of m_Alignment
		u64 m_Alignment = 0;
		u32 m_BlockCount = 0;
		u32 m_UsedCount = 0;
		u32 m_PeakUsedCount = 0;
		Allocator m_Backing{};
	};

	// Empty pool (m_Blocks == nullptr) when `backing` is out of memory or the blocks together do not fit 64 bits.
	[[nodiscard]] BlockPool CreateBlockPool(u64 blockSize, u64 alignment, u32 blockCount, Allocator backing);

	void DestroyBlockPool(BlockPool& pool);

	// nullptr when every block is in use.
	[[nodiscard]] void* AllocateBlock(BlockPool& pool);

	// A block that is already free is ignored when it was the last one freed, and reported in debug builds wherever it sits.
	void FreeBlock(BlockPool& pool, void* block);

	// True only for the start of a block, including a block currently on the free list.
	bool OwnsBlock(const BlockPool& pool, const void* memory);

	// Requests larger than the block size or more aligned than the pool fail (nullptr); Resize succeeds within a block.
	Allocator BlockPoolAllocator(BlockPool& pool);
} // namespace core
