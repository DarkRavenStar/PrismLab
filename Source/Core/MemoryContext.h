// Source/Core/MemoryContext.h
// The memory the application hands down to its systems, by lifetime: persistent (until freed), frame (until the same frame
// slot comes round again, so GPU uploads written this frame stay valid while the GPU reads them), scratch (per thread, until
// the end of the current task).
// USAGE (application, once):
//   core::FrameArenas frames = core::CreateFrameArenas(256ull << 20);                     // reserve per frame slot
//   core::ScratchArenas scratch;
//   if (!core::CreateScratchArenas(scratch, core::HeapAllocator(), jobs::ScratchSlotCount(jobs), 1ull << 30)) { ... }
//   core::MemoryContext memory{ .m_Mode = mode, .m_Persistent = core::HeapAllocator(), .m_Frames = &frames, .m_Scratch = &scratch };
//   every frame: core::BeginFrame(frames);   (after waiting for the GPU fence of the frame that used this slot)
// USAGE (system or job):
//   core::ScratchScope scratch(memory, jobs::CurrentScratchSlot(jobs));   // rewound when the scope ends
//   Compile(graph, core::GetPersistentAllocator(memory), scratch.m_Allocator);
// AllocatorMode::GLOBAL turns every getter into CrtHeapAllocator, so the same code runs with plain malloc / free.

#pragma once

#include "Core/Allocator.h"
#include "Core/Arena.h"
#include "Core/BasicTypes.h"

namespace core
{
	// Frame slots: data written in frame N is read by the GPU while the CPU builds frame N + 1.
	inline constexpr u32 FRAMES_IN_FLIGHT = 2;
	// Scratch arenas per thread: a function that receives scratch memory from its caller takes its own temporaries from
	// the other one, so rewinding its scope cannot free what it returns (see GetScratchArena's `conflict`).
	inline constexpr u32 SCRATCH_ARENAS_PER_THREAD = 2;

	struct FrameArenas
	{
		Arena m_Arenas[FRAMES_IN_FLIGHT]{};
		u32 m_CurrentSlot = 0;
		u64 m_FrameNumber = 0;
	};

	// Virtual arenas (Arena.h): `reservePerFrame` is address space, memory is committed as frames use it.
	[[nodiscard]] FrameArenas CreateFrameArenas(u64 reservePerFrame);

	void DestroyFrameArenas(FrameArenas& frames);

	// Advances to the next slot and resets it. Call after the GPU finished the frame that last used that slot.
	void BeginFrame(FrameArenas& frames);

	// Always allocates from the current slot (the allocator holds &frames, not the arena), so it may be kept across frames.
	Allocator FrameAllocator(FrameArenas& frames);

	inline Arena& GetCurrentFrameArena(FrameArenas& frames)
	{
		return frames.m_Arenas[frames.m_CurrentSlot];
	}

	// A thread that owns no scratch slot (jobs::CurrentScratchSlot on a thread the system did not start).
	// A ScratchScope opened with it takes the persistent heap instead of an arena.
	inline constexpr u32 NO_SCRATCH_SLOT = 0xFFFFFFFFu;

	// Which thread has scopes open on one slot (debug check, MemoryContext.cpp).
	struct ScratchSlotOwner;

	// One table owned by the application, indexed by jobs::CurrentScratchSlot() (0 = main thread).
	//
	// Slots:
	//   - Size it with jobs::ScratchSlotCount(), which counts the blocking threads too.
	//   - Source/Core does not know about the job system: the caller passes the index ("slot").
	//   - m_SlotCount is the number of slots.
	//
	// Threads:
	//   - Every thread needs a slot of its own.
	//   - The arenas have no lock, and a scope rewinds like a stack.
	struct ScratchArenas
	{
		Arena* m_Arenas = nullptr; // m_SlotCount * SCRATCH_ARENAS_PER_THREAD, thread-major
		// m_SlotCount records, used only while asserts are on
		ScratchSlotOwner* m_SlotOwners = nullptr;
		u32 m_SlotCount = 0;
		// owns the two tables above (the arenas themselves are reserved address space)
		Allocator m_Allocator{};
	};

	// Fills `scratch`: the two tables come from `tables`, every arena reserves `reservePerArena` bytes of address space.
	// Returns false (and leaves `scratch` empty, everything released) when a table or a reservation fails.
	[[nodiscard]] bool CreateScratchArenas(ScratchArenas& scratch, Allocator tables, u32 slotCount, u64 reservePerArena);

	void DestroyScratchArenas(ScratchArenas& scratch);

	// The calling thread's scratch arena that is not `conflict` (pass the arena behind the scratch allocator you were
	// given, or nullptr). Only the thread `threadIndex` may use the result: with asserts on, it asserts that the slot
	// is in the table and that no other thread has a ScratchScope open on it.
	Arena& GetScratchArena(ScratchArenas& scratch, u32 threadIndex, const Arena* conflict = nullptr);

	// Scope counts are tracked in every build; the slot ownership check is a no-op when asserts are off. The first
	// scope on a slot claims it for the thread until its last scope ends; GetScratchArena catches other threads.
	void BeginScratchSlotUse(ScratchArenas& scratch, u32 threadIndex);

	// Pair with a begin on the same thread and slot.
	void EndScratchSlotUse(ScratchArenas& scratch, u32 threadIndex);

	// ScratchScopes open on the calling thread, in every build. JobWaitType::SUSPEND_FIBER never parks a job
	// while it is not 0 (and asserts): parked jobs resume in any order, which breaks the stack order a scope relies on.
	u32 OpenScratchScopeCount();

	struct MemoryContext
	{
		AllocatorMode m_Mode = DEFAULT_ALLOCATOR_MODE;
		// required; thread-safe; long-lived tables, assets, documents (mimalloc)
		Allocator m_Persistent{};
		// nullptr = no frame memory (tools, tests): frame requests use m_Persistent
		FrameArenas* m_Frames = nullptr;
		ScratchArenas* m_Scratch = nullptr; // nullptr = scratch requests use m_Persistent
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
	// `threadIndex` is the caller's slot (jobs::CurrentScratchSlot); NO_SCRATCH_SLOT takes the persistent
	// heap, with the same rule as GLOBAL mode.
	struct ScratchScope
	{
		ScratchScope(const MemoryContext& memory, u32 threadIndex, const Arena* conflict = nullptr)
		{
			if (memory.m_Mode == AllocatorMode::GLOBAL || !memory.m_Scratch || threadIndex == NO_SCRATCH_SLOT)
			{
				m_Allocator = GetPersistentAllocator(memory);

				return;
			}

			BeginScratchSlotUse(*memory.m_Scratch, threadIndex);
			m_Scratch = memory.m_Scratch;
			m_Slot = threadIndex;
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

			if (m_Scratch)
			{
				EndScratchSlotUse(*m_Scratch, m_Slot);
			}
		}

		ScratchScope(const ScratchScope&) = delete;

		ScratchScope& operator=(const ScratchScope&) = delete;

		Allocator m_Allocator{};
		Arena* m_Arena = nullptr; // nullptr in GLOBAL mode and without a slot
		u64 m_Mark = 0;
		// the table whose slot this scope holds (EndScratchSlotUse)
		ScratchArenas* m_Scratch = nullptr;
		u32 m_Slot = 0;
	};
} // namespace core
