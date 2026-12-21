// Source/Core/Arena.cpp
// Arena creation (heap, buffer, virtual), aligned allocation, rewind and reset, and the Allocator adapter.

#include "Core/Arena.h"

#include <cstdlib>
#include <cstring>

#include "Core/Assert.h"
#include "Core/VirtualMemory.h"

namespace
{
	// Commits enough pages of a virtual arena to cover `requiredSize` used bytes.
	bool EnsureCommitted(core::Arena& arena, u64 requiredSize)
	{
		if (requiredSize <= arena.m_CommittedSize)
		{
			return true;
		}

		if (!arena.m_IsVirtual)
		{
			return false;
		}

		u64 target = core::AlignUp(requiredSize, core::ARENA_COMMIT_GRANULARITY);

		if (target > arena.m_Capacity)
		{
			target = arena.m_Capacity;
		}

		if (!core::CommitVirtualMemory(arena.m_Base + arena.m_CommittedSize, target - arena.m_CommittedSize))
		{
			return false;
		}

		arena.m_CommittedSize = target;

		return true;
	}

	bool IsTopAllocation(const core::Arena& arena, const void* memory, u64 size)
	{
		return static_cast<const u8*>(memory) + size == arena.m_Base + arena.m_UsedSize;
	}

	void* ArenaAllocate(void* context, u64 size, u64 alignment)
	{
		return core::AllocateFromArenaUninitialized(*static_cast<core::Arena*>(context), size, alignment);
	}

	bool ArenaResize(void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
	{
		MARK_UNUSED(alignment);
		core::Arena& arena = *static_cast<core::Arena*>(context);

		if (!IsTopAllocation(arena, memory, oldSize))
		{
			// shrinking anywhere is fine; the tail is lost until the next rewind
			return newSize <= oldSize;
		}

		const u64 offset = static_cast<u64>(static_cast<u8*>(memory) - arena.m_Base);

		if (newSize > arena.m_Capacity - offset)
		{
			return false;
		}

		const bool isCommitted = EnsureCommitted(arena, offset + newSize);

		if (!isCommitted)
		{
			return false;
		}

		arena.m_UsedSize = offset + newSize;

		if (arena.m_UsedSize > arena.m_PeakUsedSize)
		{
			arena.m_PeakUsedSize = arena.m_UsedSize;
		}

		return true;
	}

	void ArenaFree(void* context, void* memory, u64 size, u64 alignment)
	{
		MARK_UNUSED(alignment);
		core::Arena& arena = *static_cast<core::Arena*>(context);

		if (IsTopAllocation(arena, memory, size))
		{
			arena.m_UsedSize = static_cast<u64>(static_cast<u8*>(memory) - arena.m_Base);
		}
	}

	constexpr core::AllocatorFunctions ARENA_FUNCTIONS =
	{
		.m_Allocate = ArenaAllocate,
		.m_Resize = ArenaResize,
		.m_Free = ArenaFree,
	};
} // namespace

namespace core
{
	Arena CreateArena(Allocator backing, u64 capacity)
	{
		Arena arena;
		arena.m_Backing = backing;
		const u64 bytes = capacity ? capacity : 1;
		arena.m_Base = static_cast<u8*>(Allocate(backing, bytes, ARENA_DEFAULT_ALIGNMENT));

		if (arena.m_Base)
		{
			std::memset(arena.m_Base, 0, static_cast<size_t>(bytes));
		}

		arena.m_Capacity = arena.m_Base ? capacity : 0;
		arena.m_CommittedSize = arena.m_Capacity;
		arena.m_OwnsMemory = arena.m_Base != nullptr;

		return arena;
	}

	Arena CreateArenaFromBuffer(void* memory, u64 size)
	{
		Arena arena;
		arena.m_Base = static_cast<u8*>(memory);
		arena.m_Capacity = size;
		arena.m_CommittedSize = size;

		return arena;
	}

	Arena CreateVirtualArena(u64 reserveSize)
	{
		Arena arena;
		// The size is rounded after the reservation succeeds: a size that cannot be rounded to whole pages is refused there,
		// and rounding it first would wrap to a one-page arena of capacity 0.
		const u64 requested = reserveSize ? reserveSize : 1;
		arena.m_Base = static_cast<u8*>(ReserveVirtualMemory(requested));
		arena.m_Capacity = arena.m_Base ? AlignUp(requested, GetPageSize()) : 0;
		arena.m_OwnsMemory = arena.m_Base != nullptr;
		arena.m_IsVirtual = arena.m_Base != nullptr;

		return arena;
	}

	void DestroyArena(Arena& arena)
	{
		if (arena.m_OwnsMemory)
		{
			if (arena.m_IsVirtual)
			{
				ReleaseVirtualMemory(arena.m_Base, arena.m_Capacity);
			}
			else
			{
				Free(arena.m_Backing, arena.m_Base, arena.m_Capacity ? arena.m_Capacity : 1, ARENA_DEFAULT_ALIGNMENT);
			}
		}

		arena = Arena{};
	}

	void* AllocateFromArenaUninitialized(Arena& arena, u64 size, u64 alignment)
	{
		CORE_ASSERT(IsPowerOfTwo(alignment));
		const u64 address = reinterpret_cast<u64>(arena.m_Base) + arena.m_UsedSize;
		const u64 padding = (alignment - (address & (alignment - 1))) & (alignment - 1);

		if (padding > arena.m_Capacity - arena.m_UsedSize ||
			size > arena.m_Capacity - arena.m_UsedSize - padding)
		{
			return nullptr;
		}

		const u64 newUsedSize = arena.m_UsedSize + padding + size;

		if (!EnsureCommitted(arena, newUsedSize))
		{
			return nullptr;
		}

		u8* result = arena.m_Base + arena.m_UsedSize + padding;
		arena.m_UsedSize = newUsedSize;

		if (newUsedSize > arena.m_PeakUsedSize)
		{
			arena.m_PeakUsedSize = newUsedSize;
		}

		return result;
	}

	void* AllocateFromArena(Arena& arena, u64 size, u64 alignment)
	{
		void* result = AllocateFromArenaUninitialized(arena, size, alignment);

		if (result)
		{
			std::memset(result, 0, static_cast<size_t>(size));
		}

		return result;
	}

	char* CopyStringToArena(Arena& arena, const char* text, u64 length)
	{
		char* copy = static_cast<char*>(AllocateFromArenaUninitialized(arena, length + 1, 1));

		if (copy)
		{
			std::memcpy(copy, text, static_cast<size_t>(length));
			copy[length] = '\0';
		}

		return copy;
	}

	void RewindArena(Arena& arena, u64 mark)
	{
		CORE_ASSERT(mark <= arena.m_UsedSize);
		arena.m_UsedSize = mark;
	}

	void ResetArena(Arena& arena)
	{
		arena.m_UsedSize = 0;
	}

	void DecommitArena(Arena& arena, u64 keepSize)
	{
		if (!arena.m_IsVirtual)
		{
			return;
		}

		const u64 wanted = arena.m_UsedSize > keepSize ? arena.m_UsedSize : keepSize;
		// Limited to the reservation before the round-up: a keepSize near the top of u64 would wrap to 0 and decommit
		// every page, the used ones included.
		u64 keep = AlignUp(wanted < arena.m_Capacity ? wanted : arena.m_Capacity, ARENA_COMMIT_GRANULARITY);

		if (keep > arena.m_Capacity)
		{
			keep = arena.m_Capacity;
		}

		// A refused decommit leaves the committed size as it was: those pages are still usable.
		if (keep >= arena.m_CommittedSize)
		{
			return;
		}

		const bool isDecommitted = DecommitVirtualMemory(arena.m_Base + keep, arena.m_CommittedSize - keep);

		if (isDecommitted)
		{
			arena.m_CommittedSize = keep;
		}
	}

	Allocator ArenaAllocator(Arena& arena)
	{
		return Allocator{ .m_Context = &arena, .m_Functions = &ARENA_FUNCTIONS };
	}
} // namespace core
