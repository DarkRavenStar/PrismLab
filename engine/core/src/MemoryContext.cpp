// engine/core/src/MemoryContext.cpp
// Frame arenas (double-buffered) and the per-thread scratch arena table.
#include <core/MemoryContext.h>

#include <core/Assert.h>

namespace
{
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

    ScratchArenas CreateScratchArenas(u32 threadCount, u64 reservePerArena)
    {
        ScratchArenas scratch;
        const u64 count = static_cast<u64>(threadCount ? threadCount : 1) * SCRATCH_ARENAS_PER_THREAD;
        scratch.m_Arenas = static_cast<Arena*>(Allocate(HeapAllocator(), sizeof(Arena) * count, alignof(Arena)));
        if (!scratch.m_Arenas)
        {
            return ScratchArenas{};
        }
        for (u64 i = 0; i < count; ++i)
        {
            new (scratch.m_Arenas + i) Arena{ CreateVirtualArena(reservePerArena) };
        }
        scratch.m_ThreadCount = threadCount ? threadCount : 1;
        return scratch;
    }

    void DestroyScratchArenas(ScratchArenas& scratch)
    {
        const u64 count = static_cast<u64>(scratch.m_ThreadCount) * SCRATCH_ARENAS_PER_THREAD;
        for (u64 i = 0; i < count; ++i)
        {
            DestroyArena(scratch.m_Arenas[i]);
        }
        Free(HeapAllocator(), scratch.m_Arenas, sizeof(Arena) * count, alignof(Arena));
        scratch = ScratchArenas{};
    }

    Arena& GetScratchArena(ScratchArenas& scratch, u32 threadIndex, const Arena* conflict)
    {
        CORE_ASSERT_MESSAGE(threadIndex < scratch.m_ThreadCount, "no scratch arena for this thread index");
        Arena* arenas = scratch.m_Arenas + static_cast<u64>(threadIndex) * SCRATCH_ARENAS_PER_THREAD;
        return &arenas[0] == conflict ? arenas[1] : arenas[0];
    }
}  // namespace core
