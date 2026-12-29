// Source/Graph/HandlePoolLifecycle.h
// Growth and the retire/revive/release life cycle on top of core::HandlePool, used by the graph tables.
//
// How it works:
//   - The pool is an item array and a core::SlotTable of { generation, next free or state } rows.
//   - Every function is a template over the pool's item type T, so no .cpp is needed.
//   - The state changes themselves are core::SlotTable functions (RetireSlot, ReviveSlot, ReleaseSlot).
//
// Used by Graph.cpp.

#pragma once

#include <cstring>
#include <type_traits>

#include "Core/HandlePool.h"

namespace graph
{
	// Why a third state besides "free" and "in use":
	//   - Undo must bring a removed node back with the SAME handle.
	//   - Then other changes in the history (which store handles) still point at it.
	//
	// States:
	//   - A removed row is therefore RETIRED: every handle to it reads as stale.
	//   - The slot stays off the free list, so nothing else can take it.
	//   - The slot is RELEASED (generation bumped, pushed on the free list) only when no change can bring it back any more.
	//   - That is when the history forgot the change (cleared, pruned, or a cancelled group), or history is off.
	//
	// Generations:
	//   - They are 32 bits.
	//   - A slot whose generation would pass the largest value is retired for good (core::SlotTable SLOT_STATE_EXHAUSTED).
	//   - It does not wrap, so an old handle never aliases a later object: stale-handle detection holds.

	// Grows the pool to `newCapacity` slots, keeping every handle valid. False when out of memory (pool unchanged).
	template <typename T>
	[[nodiscard]] bool GrowHandlePool(core::HandlePool<T>& pool, u32 newCapacity)
	{
		return core::GrowHandlePoolCapacity(pool, newCapacity);
	}

	// Allocates, growing by doubling when full. Null handle only when out of memory.
	template <typename T>
	[[nodiscard]] core::Handle<T> AllocateHandleWithGrowth(core::HandlePool<T>& pool, const T& value = T{})
	{
		if (pool.m_Slots.m_FreeHead == core::SLOT_INDEX_NONE)
		{
			const u32 capacity = pool.m_Slots.m_Capacity;
			const u32 newCapacity = capacity < 16 ? 16 : capacity * 2;

			if (!GrowHandlePool(pool, newCapacity))
			{
				return core::Handle<T>{};
			}
		}

		return core::AllocateHandle(pool, value);
	}

	// Makes sure the next `count` allocations cannot fail (walks at most `count` free-list entries), so a multi-row edit
	// such as "node plus its sockets" never stops half-way. False when out of memory.
	template <typename T>
	[[nodiscard]] bool ReserveFreeSlots(core::HandlePool<T>& pool, u32 count)
	{
		u32 freeCount = 0;

		for (u32 slot = pool.m_Slots.m_FreeHead; slot != core::SLOT_INDEX_NONE && freeCount < count;
			 slot = pool.m_Slots.m_Rows[slot].m_NextFreeOrState)
		{
			++freeCount;
		}

		if (freeCount >= count)
		{
			return true;
		}

		const u32 capacity = pool.m_Slots.m_Capacity;
		const u32 doubledCapacity = capacity < 16 ? 16 : capacity * 2;
		const u32 neededCapacity = capacity + (count - freeCount);

		return GrowHandlePool(pool, doubledCapacity > neededCapacity ? doubledCapacity : neededCapacity);
	}

	// In use -> retired: handles read as stale, the slot is kept. False for a stale handle.
	template <typename T>
	bool RetireHandle(core::HandlePool<T>& pool, core::Handle<T> handle)
	{
		return core::RetireSlot(pool.m_Slots, handle.m_Index, handle.m_Generation);
	}

	// True when ReviveHandle would succeed: the slot is retired and the handle is of its current life. Reads only, so a
	// change with several rows can check all of them before it revives the first.
	template <typename T>
	[[nodiscard]] bool IsHandleRetired(const core::HandlePool<T>& pool, core::Handle<T> handle)
	{
		if (handle.m_Index >= pool.m_Slots.m_Capacity)
		{
			return false;
		}

		const core::SlotRow& row = pool.m_Slots.m_Rows[handle.m_Index];

		return row.m_NextFreeOrState == core::SLOT_STATE_RETIRED &&
			row.m_Generation == handle.m_Generation;
	}

	// Retired -> in use, same handle. False for a slot that is not retired; the generation check catches a handle from an
	// older life of the slot.
	template <typename T>
	bool ReviveHandle(core::HandlePool<T>& pool, core::Handle<T> handle)
	{
		return core::ReviveSlot(pool.m_Slots, handle.m_Index, handle.m_Generation);
	}

	// Retired -> free: bumps the generation so the handle stays stale forever, then frees the slot for reuse.
	template <typename T>
	bool FreeRetiredHandle(core::HandlePool<T>& pool, core::Handle<T> handle)
	{
		return core::ReleaseSlot(pool.m_Slots, handle.m_Index, handle.m_Generation);
	}
} // namespace graph
