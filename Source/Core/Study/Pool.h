// Source/Core/Study/Pool.h
// Pool<T>: fixed-capacity free-list pool addressed by u32 index, for objects that need no stale-handle detection.

#pragma once

#include <cstring>
#include <type_traits>

#include "Core/Allocator.h"
#include "Core/Assert.h"
#include "Core/BasicTypes.h"

namespace core
{
	inline constexpr u32 INVALID_POOL_INDEX = 0xffffffffu;
	// Largest capacity a pool takes: indices stay below INVALID_POOL_INDEX. Larger requests are refused before any allocation (see CreatePool).
	inline constexpr u32 POOL_MAXIMUM_CAPACITY = INVALID_POOL_INDEX - 1;

	template <typename T>
	struct Pool
	{
		T* m_Items = nullptr;
		u32* m_NextFree = nullptr; // free-list link per slot; INVALID_POOL_INDEX ends it
		u8* m_InUse = nullptr; // 1 while the slot is allocated
		u32 m_Capacity = 0;
		u32 m_Count = 0;
		u32 m_FreeHead = INVALID_POOL_INDEX;
		// where the arrays came from and go back to; every byte of the pool goes through it
		Allocator m_Allocator{};
	};

	template <typename T>
	void DestroyPool(Pool<T>& pool);

	// Out of memory is reported by the result: an empty pool (m_Items == nullptr, m_Capacity == 0) that behaves as full.
	// The arrays come from `allocator` (zeroed); the default is the process heap, which is for tests and tools: systems pass
	// theirs down (the same shape Arena and the other containers have).
	template <typename T>
	[[nodiscard]] Pool<T> CreatePool(u32 capacity, Allocator allocator)
	{
		static_assert(std::is_trivially_destructible_v<T>);

		if (capacity > POOL_MAXIMUM_CAPACITY)
		{
			// refused before allocating: a heap may hand out a huge block lazily and the zero fill below would touch all of it
			return {};
		}

		const u32 slotCount = capacity ? capacity : 1;
		Pool<T> pool;
		pool.m_Allocator = allocator;
		// DestroyPool frees by it; an empty result is reset to 0 by the failure paths below
		pool.m_Capacity = capacity;
		// Stop at the first failed allocation: allocating the other arrays after one failed would commit memory for nothing
		// (a 4 TiB pool whose item array failed still committed 16-36 GB on Windows and grew the pagefile).
		pool.m_Items = AllocateZeroedArray<T>(allocator, slotCount);

		if (!pool.m_Items)
		{
			return {}; // empty pool: m_Items == nullptr, capacity 0
		}

		pool.m_NextFree = AllocateZeroedArray<u32>(allocator, slotCount);

		if (!pool.m_NextFree)
		{
			DestroyPool(pool); // frees what was allocated and leaves an empty pool

			return pool;
		}

		pool.m_InUse = AllocateZeroedArray<u8>(allocator, slotCount);

		if (!pool.m_InUse)
		{
			DestroyPool(pool); // frees what was allocated and leaves an empty pool

			return pool;
		}

		for (u32 i = capacity; i > 0; --i)
		{
			pool.m_NextFree[i - 1] = pool.m_FreeHead;
			pool.m_FreeHead = i - 1;
		}

		return pool;
	}

	template <typename T>
	void DestroyPool(Pool<T>& pool)
	{
		// creation allocated at least one slot
		const u64 slotCount = pool.m_Capacity ? pool.m_Capacity : 1;

		if (IsValid(pool.m_Allocator))
		{
			FreeArray(pool.m_Allocator, pool.m_Items, slotCount);
			FreeArray(pool.m_Allocator, pool.m_NextFree, slotCount);
			FreeArray(pool.m_Allocator, pool.m_InUse, slotCount);
		}

		pool = Pool<T>{};
	}

	// Returns the index of a value-initialised slot, or INVALID_POOL_INDEX when full.
	template <typename T>
	[[nodiscard]] u32 AllocatePoolSlot(Pool<T>& pool)
	{
		if (pool.m_FreeHead == INVALID_POOL_INDEX)
		{
			return INVALID_POOL_INDEX;
		}

		const u32 index = pool.m_FreeHead;
		pool.m_FreeHead = pool.m_NextFree[index];
		pool.m_InUse[index] = 1;
		pool.m_Items[index] = T{};
		++pool.m_Count;

		return index;
	}

	// Returns false (and changes nothing) for an out-of-range or already free index.
	template <typename T>
	bool FreePoolSlot(Pool<T>& pool, u32 index)
	{
		if (index >= pool.m_Capacity || !pool.m_InUse[index])
		{
			return false;
		}

		pool.m_InUse[index] = 0;
		pool.m_NextFree[index] = pool.m_FreeHead;
		pool.m_FreeHead = index;
		--pool.m_Count;

		return true;
	}

	template <typename T>
	bool IsPoolSlotUsed(const Pool<T>& pool, u32 index)
	{
		return index < pool.m_Capacity && pool.m_InUse[index] != 0;
	}

	// index must identify an allocated slot. Use the reference only until that slot is freed or the pool is destroyed.
	template <typename T>
	T& GetPoolItem(Pool<T>& pool, u32 index)
	{
		CORE_ASSERT(IsPoolSlotUsed(pool, index));

		return pool.m_Items[index];
	}

	// index must identify an allocated slot. Use the reference only until that slot is freed or the pool is destroyed.
	template <typename T>
	const T& GetPoolItem(const Pool<T>& pool, u32 index)
	{
		CORE_ASSERT(IsPoolSlotUsed(pool, index));

		return pool.m_Items[index];
	}
} // namespace core
