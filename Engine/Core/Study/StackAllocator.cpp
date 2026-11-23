// Engine/Core/StackAllocator.cpp
// Double-ended stack: front grows up, back grows down, both rewind to marks.
#include "Core/Study/StackAllocator.h"

#include "Core/Assert.h"

namespace
{
    void UpdatePeak(core::StackAllocator& stack)
    {
        const u64 used = stack.m_FrontSize + stack.m_BackSize;
        if (used > stack.m_PeakSize)
        {
            stack.m_PeakSize = used;
        }
    }

    void* FrontAllocate(void* context, u64 size, u64 alignment)
    {
        return core::AllocateFromStack(*static_cast<core::StackAllocator*>(context), core::StackEnd::FRONT, size, alignment);
    }

    void* BackAllocate(void* context, u64 size, u64 alignment)
    {
        return core::AllocateFromStack(*static_cast<core::StackAllocator*>(context), core::StackEnd::BACK, size, alignment);
    }

    bool FrontResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
    {
        MARK_UNUSED(alignment);
        core::StackAllocator& stack = *static_cast<core::StackAllocator*>(context);
        const u64 offset = static_cast<u64>(static_cast<u8*>(memory) - stack.m_Base);
        if (offset + oldSize != stack.m_FrontSize)
        {
            return newSize <= oldSize;
        }
        if (newSize > stack.m_Capacity - stack.m_BackSize - offset)
        {
            return false;
        }
        stack.m_FrontSize = offset + newSize;
        UpdatePeak(stack);
        return true;
    }

    // The back end grows downwards, so its blocks cannot grow in place (the start would move); shrinking keeps the block.
    bool BackResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
    {
        MARK_UNUSED(context);
        MARK_UNUSED(memory);
        MARK_UNUSED(alignment);
        return newSize <= oldSize;
    }

    void FrontFree(void* context, void* memory, u64 size, u64 alignment)
    {
        MARK_UNUSED(alignment);
        core::StackAllocator& stack = *static_cast<core::StackAllocator*>(context);
        const u64 offset = static_cast<u64>(static_cast<u8*>(memory) - stack.m_Base);
        if (offset + size == stack.m_FrontSize)
        {
            stack.m_FrontSize = offset;
        }
    }

    void BackFree(void* context, void* memory, u64 size, u64 alignment)
    {
        MARK_UNUSED(size);
        MARK_UNUSED(alignment);
        core::StackAllocator& stack = *static_cast<core::StackAllocator*>(context);
        const u64 offset = static_cast<u64>(static_cast<u8*>(memory) - stack.m_Base);
        if (stack.m_BackBlockCount == 0 || offset != stack.m_Capacity - stack.m_BackSize)
        {
            return;  // not the top block: it is released by a rewind
        }
        // The top of the back stack is its lowest address. The block ends where the previous block started minus the
        // padding that aligning it down left, and only the record knows that padding, so it restores the old size.
        const core::StackBackBlock& newest = stack.m_BackBlocks[stack.m_BackBlockCount - 1];
        if (newest.m_Start == offset)
        {
            stack.m_BackSize = newest.m_PreviousBackSize;
            --stack.m_BackBlockCount;
        }
    }

    constexpr core::AllocatorFunctions FRONT_FUNCTIONS = {
        .m_Allocate = FrontAllocate,
        .m_Resize = FrontResize,
        .m_Free = FrontFree,
    };

    constexpr core::AllocatorFunctions BACK_FUNCTIONS = {
        .m_Allocate = BackAllocate,
        .m_Resize = BackResize,
        .m_Free = BackFree,
    };
}  // namespace

namespace core
{
    StackAllocator CreateStackAllocator(u64 capacity, Allocator backing)
    {
        StackAllocator stack;
        stack.m_Base = static_cast<u8*>(Allocate(backing, capacity ? capacity : 1, MALLOC_ALIGNMENT));
        stack.m_Capacity = stack.m_Base ? capacity : 0;
        stack.m_Backing = stack.m_Base ? backing : Allocator{};
        return stack;
    }

    StackAllocator CreateStackAllocatorFromBuffer(void* memory, u64 size)
    {
        StackAllocator stack;
        stack.m_Base = static_cast<u8*>(memory);
        stack.m_Capacity = size;
        return stack;
    }

    void DestroyStackAllocator(StackAllocator& stack)
    {
        if (IsValid(stack.m_Backing))
        {
            Free(stack.m_Backing, stack.m_Base, stack.m_Capacity ? stack.m_Capacity : 1, MALLOC_ALIGNMENT);
        }
        stack = StackAllocator{};
    }

    void* AllocateFromStack(StackAllocator& stack, StackEnd end, u64 size, u64 alignment)
    {
        CORE_ASSERT(IsPowerOfTwo(alignment));
        const u64 base = reinterpret_cast<u64>(stack.m_Base);
        if (end == StackEnd::FRONT)
        {
            const u64 start = AlignUp(base + stack.m_FrontSize, alignment) - base;
            const u64 limit = stack.m_Capacity - stack.m_BackSize;
            if (start > limit || size > limit - start)
            {
                return nullptr;
            }
            stack.m_FrontSize = start + size;
            UpdatePeak(stack);
            return stack.m_Base + start;
        }
        const u64 top = stack.m_Capacity - stack.m_BackSize;  // offset of the current lowest back byte
        if (size > top)
        {
            return nullptr;
        }
        const u64 alignedAddress = (base + top - size) & ~(alignment - 1);  // the back grows down: align down
        if (alignedAddress < base || alignedAddress - base < stack.m_FrontSize)
        {
            return nullptr;
        }
        const u64 start = alignedAddress - base;
        if (stack.m_BackBlockCount < STACK_BACK_BLOCK_HISTORY)
        {
            stack.m_BackBlocks[stack.m_BackBlockCount++] = StackBackBlock{ .m_Start = start, .m_PreviousBackSize = stack.m_BackSize };
        }
        stack.m_BackSize = stack.m_Capacity - start;
        UpdatePeak(stack);
        return stack.m_Base + start;
    }

    void RewindStack(StackAllocator& stack, StackMark mark)
    {
        if (mark.m_End == StackEnd::FRONT)
        {
            CORE_ASSERT(mark.m_Size <= stack.m_FrontSize);
            stack.m_FrontSize = mark.m_Size;
        }
        else
        {
            CORE_ASSERT(mark.m_Size <= stack.m_BackSize);
            stack.m_BackSize = mark.m_Size;
            // Blocks that began at or after the mark are gone with it.
            while (stack.m_BackBlockCount > 0 && stack.m_BackBlocks[stack.m_BackBlockCount - 1].m_PreviousBackSize >= mark.m_Size)
            {
                --stack.m_BackBlockCount;
            }
        }
    }

    Allocator StackFrontAllocator(StackAllocator& stack)
    {
        return Allocator{ .m_Context = &stack, .m_Functions = &FRONT_FUNCTIONS };
    }

    Allocator StackBackAllocator(StackAllocator& stack)
    {
        return Allocator{ .m_Context = &stack, .m_Functions = &BACK_FUNCTIONS };
    }
}  // namespace core
