// engine/core/MemoryContext.cpp
// Frame arenas (double-buffered) and the per-thread scratch arena table.
#include <core/MemoryContext.h>

#include <atomic>
#include <cstdint>

#include <core/Assert.h>

namespace core
{
    // One per scratch slot. m_Thread is a token of the thread with scopes open on the slot (0 = none); only that
    // thread touches m_OpenScopeCount. A CAS claims the slot, so two threads that open scopes at once cannot both win.
    struct ScratchSlotOwner
    {
        std::atomic<std::uintptr_t> m_Thread{ 0 };
        u32 m_OpenScopeCount = 0;
    };
}  // namespace core

namespace
{
#if CORE_ASSERTS_ENABLED
    // Its address names the calling thread: unique among the threads alive at the same time, and never 0.
    thread_local char t_ScratchThreadToken = 0;
    // ScratchScopes open on this thread, over every table (OpenScratchScopeCount).
    thread_local u32 t_OpenScratchScopeCount = 0;

    std::uintptr_t CurrentScratchThreadToken()
    {
        return reinterpret_cast<std::uintptr_t>(&t_ScratchThreadToken);
    }
#endif

    core::Arena& CurrentArena(void* context)
    {
        core::FrameArenas& frames = *static_cast<core::FrameArenas*>(context);
        return frames.m_Arenas[frames.m_CurrentSlot];
    }

    void* FrameAllocate(void* context, u64 size, u64 alignment)
    {
        return core::AllocateFromArenaUninitialized(CurrentArena(context), size, alignment);
    }

    bool FrameResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
    {
        return core::Resize(core::ArenaAllocator(CurrentArena(context)), memory, oldSize, newSize, alignment);
    }

    void FrameFree(void* context, void* memory, u64 size, u64 alignment)
    {
        core::Free(core::ArenaAllocator(CurrentArena(context)), memory, size, alignment);
    }

    constexpr core::AllocatorFunctions FRAME_FUNCTIONS = {
        .m_Allocate = FrameAllocate,
        .m_Resize = FrameResize,
        .m_Free = FrameFree,
    };
}  // namespace

namespace core
{
    FrameArenas CreateFrameArenas(u64 reservePerFrame)
    {
        FrameArenas frames;
        for (Arena& arena : frames.m_Arenas)
        {
            arena = CreateVirtualArena(reservePerFrame);
        }
        return frames;
    }

    void DestroyFrameArenas(FrameArenas& frames)
    {
        for (Arena& arena : frames.m_Arenas)
        {
            DestroyArena(arena);
        }
        frames = FrameArenas{};
    }

    void BeginFrame(FrameArenas& frames)
    {
        ++frames.m_FrameNumber;
        frames.m_CurrentSlot = static_cast<u32>(frames.m_FrameNumber % FRAMES_IN_FLIGHT);
        ResetArena(frames.m_Arenas[frames.m_CurrentSlot]);
    }

    Allocator FrameAllocator(FrameArenas& frames)
    {
        return Allocator{ .m_Context = &frames, .m_Functions = &FRAME_FUNCTIONS };
    }

    bool CreateScratchArenas(ScratchArenas& scratch, Allocator tables, u32 slotCount, u64 reservePerArena)
    {
        scratch = ScratchArenas{};
        slotCount = slotCount ? slotCount : 1;
        const u64 count = static_cast<u64>(slotCount) * SCRATCH_ARENAS_PER_THREAD;
        scratch.m_Allocator = tables;
        scratch.m_Arenas = static_cast<Arena*>(Allocate(tables, sizeof(Arena) * count, alignof(Arena)));
        scratch.m_SlotOwners = static_cast<ScratchSlotOwner*>(Allocate(tables, sizeof(ScratchSlotOwner) * slotCount, alignof(ScratchSlotOwner)));
        if (!scratch.m_Arenas || !scratch.m_SlotOwners)
        {
            Free(tables, scratch.m_Arenas, sizeof(Arena) * count, alignof(Arena));
            Free(tables, scratch.m_SlotOwners, sizeof(ScratchSlotOwner) * slotCount, alignof(ScratchSlotOwner));
            scratch = ScratchArenas{};
            return false;
        }
        for (u64 i = 0; i < count; ++i)
        {
            new (scratch.m_Arenas + i) Arena{ CreateVirtualArena(reservePerArena) };
        }
        for (u32 i = 0; i < slotCount; ++i)
        {
            new (scratch.m_SlotOwners + i) ScratchSlotOwner{};
        }
        scratch.m_SlotCount = slotCount;
        for (u64 i = 0; i < count; ++i)
        {
            if (scratch.m_Arenas[i].m_Base == nullptr)  // the address space reservation was refused
            {
                DestroyScratchArenas(scratch);
                return false;
            }
        }
        return true;
    }

    void DestroyScratchArenas(ScratchArenas& scratch)
    {
        const u64 count = static_cast<u64>(scratch.m_SlotCount) * SCRATCH_ARENAS_PER_THREAD;
        for (u64 i = 0; i < count; ++i)
        {
            DestroyArena(scratch.m_Arenas[i]);
        }
        Free(scratch.m_Allocator, scratch.m_Arenas, sizeof(Arena) * count, alignof(Arena));
        for (u32 i = 0; i < scratch.m_SlotCount; ++i)
        {
            scratch.m_SlotOwners[i].~ScratchSlotOwner();
        }
        Free(scratch.m_Allocator, scratch.m_SlotOwners, sizeof(ScratchSlotOwner) * scratch.m_SlotCount, alignof(ScratchSlotOwner));
        scratch = ScratchArenas{};
    }

    Arena& GetScratchArena(ScratchArenas& scratch, u32 threadIndex, const Arena* conflict)
    {
        CORE_ASSERT_MESSAGE(threadIndex < scratch.m_SlotCount, "no scratch arena for this thread index");
#if CORE_ASSERTS_ENABLED
        if (scratch.m_SlotOwners != nullptr && threadIndex < scratch.m_SlotCount)
        {
            const std::uintptr_t owner = scratch.m_SlotOwners[threadIndex].m_Thread.load(std::memory_order_relaxed);
            CORE_ASSERT_MESSAGE
            (
                owner == 0 || owner == CurrentScratchThreadToken(),
                "two threads use one scratch slot at once: take the slot from jobs::JobSystem::CurrentScratchSlot"
            );
        }
#endif
        Arena* arenas = scratch.m_Arenas + static_cast<u64>(threadIndex) * SCRATCH_ARENAS_PER_THREAD;
        return &arenas[0] == conflict ? arenas[1] : arenas[0];
    }

    void BeginScratchSlotUse(ScratchArenas& scratch, u32 threadIndex)
    {
#if CORE_ASSERTS_ENABLED
        ++t_OpenScratchScopeCount;
        if (scratch.m_SlotOwners == nullptr || threadIndex >= scratch.m_SlotCount)
        {
            return;  // GetScratchArena reports the bad index
        }
        ScratchSlotOwner& owner = scratch.m_SlotOwners[threadIndex];
        const std::uintptr_t self = CurrentScratchThreadToken();
        std::uintptr_t expected = 0;
        if (owner.m_Thread.load(std::memory_order_relaxed) == self)
        {
            ++owner.m_OpenScopeCount;  // a nested scope of the same thread
        }
        else if (owner.m_Thread.compare_exchange_strong(expected, self, std::memory_order_acquire))
        {
            owner.m_OpenScopeCount = 1;
        }
        // Else another thread holds the slot: GetScratchArena, called next by ScratchScope, reports it.
#else
        MARK_UNUSED(scratch);
        MARK_UNUSED(threadIndex);
#endif
    }

    void EndScratchSlotUse(ScratchArenas& scratch, u32 threadIndex)
    {
#if CORE_ASSERTS_ENABLED
        --t_OpenScratchScopeCount;
        if (scratch.m_SlotOwners == nullptr || threadIndex >= scratch.m_SlotCount)
        {
            return;
        }
        ScratchSlotOwner& owner = scratch.m_SlotOwners[threadIndex];
        if (owner.m_Thread.load(std::memory_order_relaxed) == CurrentScratchThreadToken() && --owner.m_OpenScopeCount == 0)
        {
            owner.m_Thread.store(0, std::memory_order_release);
        }
#else
        MARK_UNUSED(scratch);
        MARK_UNUSED(threadIndex);
#endif
    }

    u32 OpenScratchScopeCount()
    {
#if CORE_ASSERTS_ENABLED
        return t_OpenScratchScopeCount;
#else
        return 0;
#endif
    }
}  // namespace core
