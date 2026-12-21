// Source/Core/HandlePool.h
// Guide: Docs/Learn/01-dod-tables-and-handles.md
// HandlePool<T>: a SlotTable (Core/SlotTable.h: generations, free list, in-use state) plus one array of T items.
// Its Handle<T> (32-bit index + 32-bit generation) detects use after free. Fixed capacity unless the owner grows it.

#pragma once

#include <cstring>
#include <type_traits>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "Core/SlotTable.h"

namespace core
{
	// Generation 0 is never issued, so a default Handle is null. The type parameter keeps handles of different
	// pools from being mixed up at compile time.
	template <typename T>
	struct Handle
	{
		u32 m_Index = 0;
		u32 m_Generation = 0;

		friend bool operator==(Handle a, Handle b) = default;
	};

	template <typename T>
	bool IsNullHandle(Handle<T> handle)
	{
		return handle.m_Generation == 0;
	}

	inline constexpr u32 INVALID_HANDLE_POOL_INDEX = SLOT_INDEX_NONE;

	template <typename T>
	struct HandlePool
	{
		// m_Slots.m_Capacity items (at least one is allocated), indexed by slot
		T* m_Items = nullptr;
		// generations, free list and in-use state; its allocator owns m_Items too
		SlotTable m_Slots;
	};

	// Releases the pool storage; all handles and item pointers become invalid.
	template <typename T>
	void DestroyHandlePool(HandlePool<T>& pool)
	{
		if (pool.m_Items)
		{
			// creation allocated at least one
			const u64 itemCount = pool.m_Slots.m_Capacity ? pool.m_Slots.m_Capacity : 1;
			FreeArray(pool.m_Slots.m_Allocator, pool.m_Items, itemCount);
		}

		DestroySlotTable(pool.m_Slots);
		pool = HandlePool<T>{};
	}

	// Out of memory is reported by the result: an empty pool (m_Items == nullptr, capacity 0) that behaves as full.
	// The arrays come from `allocator` (zeroed): systems pass theirs down, there is no default.
	template <typename T>
	[[nodiscard]] HandlePool<T> CreateHandlePool(u32 capacity, Allocator allocator)
	{
		static_assert(std::is_trivially_destructible_v<T>);
		HandlePool<T> pool;

		// A capacity the slot table cannot index is refused before anything is allocated: an allocator may hand out a huge block
		// lazily (mimalloc on Linux does for 4 TiB), and the zero fill below would then touch every page until the machine runs
		// out of memory (WSL took 16 GB in seconds).
		if (capacity > SLOT_MAXIMUM_CAPACITY)
		{
			return {};
		}

		// Stop at the first failed allocation: allocating the other arrays after one failed would commit memory for nothing
		// (a 4 TiB pool whose item array failed still committed 16-36 GB on Windows and grew the pagefile).
		pool.m_Items = AllocateZeroedArray<T>(allocator, capacity ? capacity : 1);

		if (!pool.m_Items)
		{
			return {};
		}

		pool.m_Slots = CreateSlotTable(capacity, allocator);

		if (!pool.m_Slots.m_Rows)
		{
			FreeArray(allocator, pool.m_Items, capacity ? capacity : 1);

			return {};
		}

		return pool;
	}

	// Grows to `newCapacity` slots, keeping every item and handle. False when out of memory (pool unchanged).
	template <typename T>
	[[nodiscard]] bool GrowHandlePoolCapacity(HandlePool<T>& pool, u32 newCapacity)
	{
		static_assert(std::is_trivially_copyable_v<T>);
		const u32 oldCapacity = pool.m_Slots.m_Capacity;

		if (newCapacity <= oldCapacity)
		{
			return true;
		}

		// Refused before the item array is allocated, as CreateHandlePool does: GrowSlotTable would refuse it later, after the
		// allocator had already committed up to 4 Gi items.
		// A pool whose creation failed has no allocator to grow with.
		const bool isAllocatorValid = IsValid(pool.m_Slots.m_Allocator);

		if (newCapacity > SLOT_MAXIMUM_CAPACITY || !isAllocatorValid)
		{
			return false;
		}

		T* items = AllocateZeroedArray<T>(pool.m_Slots.m_Allocator, newCapacity);

		if (!items)
		{
			return false;
		}

		if (!GrowSlotTable(pool.m_Slots, newCapacity))
		{
			FreeArray(pool.m_Slots.m_Allocator, items, newCapacity);

			return false;
		}

		std::memcpy(items, pool.m_Items, sizeof(T) * oldCapacity);
		FreeArray(pool.m_Slots.m_Allocator, pool.m_Items, oldCapacity ? oldCapacity : 1);
		pool.m_Items = items;

		return true;
	}

	// Stores `value` in a free slot. Returns a null Handle when the pool is full.
	template <typename T>
	[[nodiscard]] Handle<T> AllocateHandle(HandlePool<T>& pool, const T& value = T{})
	{
		const u32 slot = AllocateSlot(pool.m_Slots);

		if (slot == SLOT_INDEX_NONE)
		{
			return Handle<T>{};
		}

		pool.m_Items[slot] = value;

		return Handle<T>{ .m_Index = slot, .m_Generation = GetSlotGeneration(pool.m_Slots, slot) };
	}

	template <typename T>
	bool IsHandleValid(const HandlePool<T>& pool, Handle<T> handle)
	{
		return IsSlotLive(pool.m_Slots, handle.m_Index, handle.m_Generation);
	}

	// Frees the slot and bumps its generation so old copies of the handle go stale. False for a stale/null handle.
	template <typename T>
	bool FreeHandle(HandlePool<T>& pool, Handle<T> handle)
	{
		return FreeSlot(pool.m_Slots, handle.m_Index, handle.m_Generation);
	}

	// The item, or nullptr for a stale/null handle. Freeing it, pool growth or destruction invalidates the pointer.
	template <typename T>
	T* FindHandlePoolItem(HandlePool<T>& pool, Handle<T> handle)
	{
		return IsHandleValid(pool, handle) ? &pool.m_Items[handle.m_Index] : nullptr;
	}

	// The item, or nullptr for a stale/null handle. Freeing it, pool growth or destruction invalidates the pointer.
	template <typename T>
	const T* FindHandlePoolItem(const HandlePool<T>& pool, Handle<T> handle)
	{
		return IsHandleValid(pool, handle) ? &pool.m_Items[handle.m_Index] : nullptr;
	}
} // namespace core
