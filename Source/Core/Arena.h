// Source/Core/Arena.h
// Arena: linear allocator over one block; free everything at once with ResetArena or rewind to a mark.
// Three backings: a heap block (CreateArena), memory you own (CreateArenaFromBuffer), or reserved address space that is
// committed as it fills (CreateVirtualArena: one contiguous block that can grow to gigabytes, so marks stay plain offsets).
// ArenaAllocator(arena) exposes it through the Allocator interface (Allocator.h); ArenaScope rewinds at scope end.

#pragma once

#include <type_traits>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

namespace core
{
	inline constexpr u64 ARENA_DEFAULT_ALIGNMENT = 16;
	// A virtual arena commits at least this much at a time (fewer system calls; 16 pages of 4 KiB).
	inline constexpr u64 ARENA_COMMIT_GRANULARITY = 64 * 1024;

	struct Arena
	{
		u8* m_Base = nullptr;
		u64 m_Capacity = 0; // usable bytes (for a virtual arena: the reservation)
		u64 m_UsedSize = 0;
		u64 m_CommittedSize = 0; // bytes backed by memory; equal to m_Capacity unless m_IsVirtual
		// highest m_UsedSize since creation (ResetArena keeps it): sizing information
		u64 m_PeakUsedSize = 0;
		// where an arena made by CreateArena gets and returns its memory; unused by the other two
		Allocator m_Backing{};
		bool m_OwnsMemory = false;
		bool m_IsVirtual = false;
	};

	// Allocates `capacity` zeroed bytes from `backing` (the caller's allocator, never a hidden heap). DestroyArena returns
	// them to the same allocator.
	[[nodiscard]] Arena CreateArena(Allocator backing, u64 capacity);

	// Wraps memory you own (stack array, static buffer); DestroyArena only clears the struct.
	[[nodiscard]] Arena CreateArenaFromBuffer(void* memory, u64 size);

	// Reserves `reserveSize` bytes of address space and commits pages as allocations reach them. Memory is only used
	// for what was touched; DecommitArena gives it back. Empty arena (m_Base == nullptr) when the reservation fails.
	[[nodiscard]] Arena CreateVirtualArena(u64 reserveSize);

	// Invalidates arena allocations and releases owned backing memory; borrowed buffers remain owned by the caller.
	void DestroyArena(Arena& arena);

	// Returns `size` zeroed bytes aligned to `alignment` (power of two), or nullptr when the arena is full.
	[[nodiscard]] void* AllocateFromArena(Arena& arena, u64 size, u64 alignment = ARENA_DEFAULT_ALIGNMENT);

	// Same without zeroing (what the Allocator interface returns).
	[[nodiscard]] void* AllocateFromArenaUninitialized(Arena& arena, u64 size, u64 alignment = ARENA_DEFAULT_ALIGNMENT);

	// Typed array of `count` zeroed elements; T must be trivially destructible (the arena never runs destructors).
	// nullptr when the arena is full or sizeof(T) * count does not fit in 64 bits.
	template <typename T>
	[[nodiscard]] T* AllocateArrayFromArena(Arena& arena, u64 count)
	{
		static_assert(std::is_trivially_destructible_v<T>);

		// Same guard as core::AllocateArray: a product that wraps around would hand out less than `count` elements.
		if (count > ~0ull / sizeof(T))
		{
			return nullptr;
		}

		return static_cast<T*>(AllocateFromArena(arena, sizeof(T) * count, alignof(T)));
	}

	// Copies `length` characters plus a terminator into the arena. Returns nullptr when full.
	[[nodiscard]] char* CopyStringToArena(Arena& arena, const char* text, u64 length);

	inline u64 GetArenaMark(const Arena& arena)
	{
		return arena.m_UsedSize;
	}

	// `mark` must not exceed the current used size; allocations after it are invalidated.
	void RewindArena(Arena& arena, u64 mark);

	// Invalidates all allocations while retaining the backing memory and peak usage.
	void ResetArena(Arena& arena);

	inline u64 GetArenaRemainingSize(const Arena& arena)
	{
		return arena.m_Capacity - arena.m_UsedSize;
	}

	// Virtual arenas: returns the committed pages above the used size (keeping `keepSize` bytes committed) to the system.
	void DecommitArena(Arena& arena, u64 keepSize = ARENA_COMMIT_GRANULARITY);

	// The Allocator interface over `arena` (which must outlive every use). Free and Resize of the most recent allocation
	// move the top back or forward (stack order costs nothing); any other Free is a no-op until Reset or Rewind.
	Allocator ArenaAllocator(Arena& arena);

	// Rewinds the arena to where it was at construction: everything allocated in the scope is released at its end.
	struct ArenaScope
	{
		explicit ArenaScope(Arena& arena)
			: m_Arena(&arena)
			, m_Mark(arena.m_UsedSize)
		{
		}

		~ArenaScope()
		{
			RewindArena(*m_Arena, m_Mark);
		}

		ArenaScope(const ArenaScope&) = delete;

		ArenaScope& operator=(const ArenaScope&) = delete;

		Arena* m_Arena = nullptr;
		u64 m_Mark = 0;
	};
} // namespace core
