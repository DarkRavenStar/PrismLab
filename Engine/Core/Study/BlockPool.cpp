// Engine/Core/BlockPool.cpp
// Fixed-size block pool: the free list threads through the free blocks themselves.
#include "Core/Study/BlockPool.h"

#include <cstring>

#include "Core/Assert.h"

namespace
{
    void* PoolAllocate(void* context, u64 size, u64 alignment)
    {
        core::BlockPool& pool = *static_cast<core::BlockPool*>(context);
        if (size > pool.m_BlockSize || alignment > pool.m_Alignment)
        {
            return nullptr;
        }
        return core::AllocateBlock(pool);
    }

    bool PoolResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
    {
        MARK_UNUSED(memory);
        MARK_UNUSED(oldSize);
        MARK_UNUSED(alignment);
        return newSize <= static_cast<core::BlockPool*>(context)->m_BlockSize;
    }

    void PoolFree(void* context, void* memory, u64 size, u64 alignment)
    {
        MARK_UNUSED(size);
        MARK_UNUSED(alignment);
        core::FreeBlock(*static_cast<core::BlockPool*>(context), memory);
    }

    constexpr core::AllocatorFunctions POOL_FUNCTIONS = {
        .m_Allocate = PoolAllocate,
        .m_Resize = PoolResize,
        .m_Free = PoolFree,
    };
}  // namespace

namespace core
{
    BlockPool CreateBlockPool(u64 blockSize, u64 alignment, u32 blockCount, Allocator backing)
    {
        CORE_ASSERT(IsPowerOfTwo(alignment));
        BlockPool pool;
        pool.m_Alignment = alignment < alignof(void*) ? alignof(void*) : alignment;
        pool.m_BlockSize = AlignUp(blockSize < sizeof(void*) ? sizeof(void*) : blockSize, pool.m_Alignment);
        const u64 bytes = pool.m_BlockSize * (blockCount ? blockCount : 1);
        pool.m_Blocks = static_cast<u8*>(Allocate(backing, bytes, pool.m_Alignment));
        if (!pool.m_Blocks)
        {
            return BlockPool{};
        }
        pool.m_BlockCount = blockCount;
        pool.m_Backing = backing;
        // Thread the list front to back so the first allocations are adjacent in memory.
        for (u32 i = blockCount; i > 0; --i)
        {
            void* block = pool.m_Blocks + (i - 1) * pool.m_BlockSize;
            std::memcpy(block, &pool.m_FreeHead, sizeof(void*));
            pool.m_FreeHead = block;
        }
        return pool;
    }

    void DestroyBlockPool(BlockPool& pool)
    {
        if (pool.m_Blocks)
        {
            Free(pool.m_Backing, pool.m_Blocks, pool.m_BlockSize * (pool.m_BlockCount ? pool.m_BlockCount : 1),
                 pool.m_Alignment);
        }
        pool = BlockPool{};
    }

    void* AllocateBlock(BlockPool& pool)
    {
        void* block = pool.m_FreeHead;
        if (!block)
        {
            return nullptr;
        }
        std::memcpy(&pool.m_FreeHead, block, sizeof(void*));
        ++pool.m_UsedCount;
        if (pool.m_UsedCount > pool.m_PeakUsedCount)
        {
            pool.m_PeakUsedCount = pool.m_UsedCount;
        }
        return block;
    }

    void FreeBlock(BlockPool& pool, void* block)
    {
        if (!block)
        {
            return;
        }
        CORE_ASSERT_MESSAGE(OwnsBlock(pool, block), "block does not belong to this pool");
#if CORE_ASSERTS_ENABLED
        // Debug builds walk the whole free list: a block that is already on it is a double free, wherever it sits.
        for (void* free = pool.m_FreeHead; free; std::memcpy(&free, free, sizeof(void*)))
        {
            CORE_ASSERT_MESSAGE(free != block, "block freed twice");
        }
#endif
        // Cheap checks that stay in release builds: the free list is threaded through the blocks, so freeing the same
        // block twice in a row would make it point at itself and hand it out twice. These refuse that case and a free
        // with nothing allocated. A double free that is not directly repeated is caught only by the debug walk above.
        if (block == pool.m_FreeHead || pool.m_UsedCount == 0)
        {
            return;
        }
        std::memcpy(block, &pool.m_FreeHead, sizeof(void*));
        pool.m_FreeHead = block;
        --pool.m_UsedCount;
    }

    bool OwnsBlock(const BlockPool& pool, const void* memory)
    {
        const u8* bytes = static_cast<const u8*>(memory);
        const u8* end = pool.m_Blocks + pool.m_BlockSize * pool.m_BlockCount;
        return bytes >= pool.m_Blocks && bytes < end &&
               static_cast<u64>(bytes - pool.m_Blocks) % pool.m_BlockSize == 0;
    }

    Allocator BlockPoolAllocator(BlockPool& pool)
    {
        return Allocator{ .m_Context = &pool, .m_Functions = &POOL_FUNCTIONS };
    }
}  // namespace core
