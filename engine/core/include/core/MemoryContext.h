// engine/core/include/core/MemoryContext.h
// The memory the application hands down to its systems, by lifetime (the Unity DOTS Allocator.Persistent / TempJob /
// Temp split): persistent (until freed), frame (until the same frame slot comes round again, so GPU uploads written
// this frame stay valid while the GPU reads them), scratch (per thread, until the end of the current task).
// USAGE (application, once):
//   core::FrameArenas frames = core::CreateFrameArenas(256ull << 20);                     // reserve per frame slot
//   core::ScratchArenas scratch = core::CreateScratchArenas(jobs.ThreadCount(), 1ull << 30);
//   core::MemoryContext memory{ .m_Mode = mode, .m_Persistent = core::HeapAllocator(), .m_Frames = &frames, .m_Scratch = &scratch };
//   every frame: core::BeginFrame(frames);   (after waiting for the GPU fence of the frame that used this slot)
// USAGE (system or job):
//   core::ScratchScope scratch(memory, jobs.CurrentThreadIndex());   // rewound when the scope ends
//   Compile(graph, core::GetPersistentAllocator(memory), scratch.m_Allocator);
// AllocatorMode::GLOBAL turns every getter into CrtHeapAllocator, so the same code runs with plain malloc / free.
#pragma once

#include <core/Allocator.h>
#include <core/Arena.h>
#include <core/BasicTypes.h>

namespace core
{
    // Frame slots: data written in frame N is read by the GPU while the CPU builds frame N + 1.
    constexpr u32 FRAMES_IN_FLIGHT = 2;
    // Scratch arenas per thread: a function that receives scratch memory from its caller takes its own temporaries from
    // the other one, so rewinding its scope cannot free what it returns (see GetScratchArena's `conflict`).
    constexpr u32 SCRATCH_ARENAS_PER_THREAD = 2;

    struct FrameArenas
    {
        Arena m_Arenas[FRAMES_IN_FLIGHT]{};
        u32 m_CurrentSlot = 0;
        u64 m_FrameNumber = 0;
    };

    // Virtual arenas (Arena.h): `reservePerFrame` is address space, memory is committed as frames use it.
    FrameArenas CreateFrameArenas(u64 reservePerFrame);
    void DestroyFrameArenas(FrameArenas& frames);
    // Advances to the next slot and resets it. Call after the GPU finished the frame that last used that slot.
    void BeginFrame(FrameArenas& frames);
    // Always allocates from the current slot (the allocator holds &frames, not the arena), so it may be kept across frames.
    Allocator FrameAllocator(FrameArenas& frames);
    inline Arena& GetCurrentFrameArena(FrameArenas& frames)
    {
        return frames.m_Arenas[frames.m_CurrentSlot];
    }

    // One table owned by the application, indexed by jobs::JobSystem::CurrentThreadIndex() (0 = main thread).
    // engine/core does not know about the job system: the caller passes the index.
    struct ScratchArenas
    {
        Arena* m_Arenas = nullptr;  // m_ThreadCount * SCRATCH_ARENAS_PER_THREAD, thread-major
        u32 m_ThreadCount = 0;
    };

    ScratchArenas CreateScratchArenas(u32 threadCount, u64 reservePerArena);
    void DestroyScratchArenas(ScratchArenas& scratch);
    // The calling thread's scratch arena that is not `conflict` (pass the arena behind the scratch allocator you were
    // given, or nullptr). Only the thread `threadIndex` may use the result.
    Arena& GetScratchArena(ScratchArenas& scratch, u32 threadIndex, const Arena* conflict = nullptr);

    struct MemoryContext
    {
        AllocatorMode m_Mode = DEFAULT_ALLOCATOR_MODE;
        Allocator m_Persistent = HeapAllocator();  // thread-safe; long-lived tables, assets, documents (mimalloc)
        FrameArenas* m_Frames = nullptr;  // nullptr = no frame memory (tools, tests): frame requests use m_Persistent
        ScratchArenas* m_Scratch = nullptr;  // nullptr = scratch requests use m_Persistent
    };

    inline Allocator GetPersistentAllocator(const MemoryContext& memory)
    {
        return memory.m_Mode == AllocatorMode::GLOBAL ? CrtHeapAllocator() : memory.m_Persistent;
    }

    inline Allocator GetFrameAllocator(const MemoryContext& memory)
    {
        if (memory.m_Mode == AllocatorMode::GLOBAL || !memory.m_Frames)
        {
            return GetPersistentAllocator(memory);
        }
        return FrameAllocator(*memory.m_Frames);
    }

    // A scratch allocation scope: arena + mark in PASSED mode, the C runtime heap in GLOBAL mode (where every temporary
    // must be freed by its owner, which core::Array and StdAllocator containers do in their destructors).
    struct ScratchScope
    {
        ScratchScope(const MemoryContext& memory, u32 threadIndex, const Arena* conflict = nullptr)
        {
            if (memory.m_Mode == AllocatorMode::GLOBAL || !memory.m_Scratch)
            {
                m_Allocator = GetPersistentAllocator(memory);
                return;
            }
            m_Arena = &GetScratchArena(*memory.m_Scratch, threadIndex, conflict);
            m_Mark = GetArenaMark(*m_Arena);
            m_Allocator = ArenaAllocator(*m_Arena);
        }
        ~ScratchScope()
        {
            if (m_Arena)
            {
                RewindArena(*m_Arena, m_Mark);
            }
        }
        ScratchScope(const ScratchScope&) = delete;
        ScratchScope& operator=(const ScratchScope&) = delete;

        Allocator m_Allocator{};
        Arena* m_Arena = nullptr;  // nullptr in GLOBAL mode
        u64 m_Mark = 0;
    };
}  // namespace core
