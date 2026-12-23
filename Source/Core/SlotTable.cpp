// Source/Core/SlotTable.cpp
// Slot allocation with generations: create, grow, allocate, free, retire, revive, release, and the live-slot bitset.

#include "Core/SlotTable.h"

#include <bit>
#include <cstring>

namespace
{
	// Marks `slot` IN USE in the live bitset (and its word in the summary).
	void SetLiveBit(core::SlotTable& table, u32 slot)
	{
		const u32 word = slot / core::SLOT_BITS_PER_WORD;
		table.m_LiveWords[word] |= u64{ 1 } << (slot % core::SLOT_BITS_PER_WORD);
		table.m_LiveSummary[word / core::SLOT_BITS_PER_WORD] |= u64{ 1 } << (word % core::SLOT_BITS_PER_WORD);
	}

	// Clears `slot` in the live bitset; its summary bit goes when the word turns empty.
	void ClearLiveBit(core::SlotTable& table, u32 slot)
	{
		const u32 word = slot / core::SLOT_BITS_PER_WORD;
		table.m_LiveWords[word] &= ~(u64{ 1 } << (slot % core::SLOT_BITS_PER_WORD));

		if (table.m_LiveWords[word] == 0)
		{
			table.m_LiveSummary[word / core::SLOT_BITS_PER_WORD] &= ~(u64{ 1 } << (word % core::SLOT_BITS_PER_WORD));
		}
	}

	// Puts `slot` on the free list.
	void PushFree(core::SlotTable& table, u32 slot)
	{
		table.m_Rows[slot].m_NextFreeOrState = table.m_FreeHead;
		table.m_FreeHead = slot;
	}

	// Advances `slot`'s generation and returns it to the free list, or permanently retires it when ++generation wraps to 0.
	void AdvanceGenerationOrExhaust(core::SlotTable& table, u32 slot, u32 generation)
	{
		const u32 next = generation + 1;

		if (next == 0)
		{
			table.m_Rows[slot].m_Generation = 0;
			table.m_Rows[slot].m_NextFreeOrState = core::SLOT_STATE_EXHAUSTED;

			return;
		}

		table.m_Rows[slot].m_Generation = next;
		PushFree(table, slot);
	}
} // namespace

namespace core
{
	SlotTable CreateSlotTable(u32 capacity, Allocator allocator)
	{
		SlotTable table;

		if (capacity > SLOT_MAXIMUM_CAPACITY)
		{
			return table;
		}

		// always one row, so DestroySlotTable frees by the same count
		const u32 rowCount = capacity ? capacity : 1;
		SlotRow* rows = AllocateZeroedArray<SlotRow>(allocator, rowCount);

		if (!rows)
		{
			return table;
		}

		u64* bits = AllocateZeroedArray<u64>(allocator, GetSlotBitsetAllocationWords(capacity));

		if (!bits)
		{
			FreeArray(allocator, rows, rowCount);

			return table;
		}

		table.m_Rows = rows;
		table.m_LiveWords = bits;
		table.m_LiveSummary = bits + GetSlotLiveWordCount(capacity);
		table.m_Allocator = allocator;
		table.m_Capacity = capacity;

		for (u32 i = capacity; i > 0; --i)
		{
			table.m_Rows[i - 1] = SlotRow{ .m_Generation = 1, .m_NextFreeOrState = table.m_FreeHead };

			table.m_FreeHead = i - 1;
		}

		return table;
	}

	void DestroySlotTable(SlotTable& table)
	{
		if (table.m_Rows)
		{
			// Free in reverse allocation order (bitset last-in, rows first-in) so LIFO stack allocators reclaim both.
			FreeArray(table.m_Allocator, table.m_LiveWords, GetSlotBitsetAllocationWords(table.m_Capacity));

			FreeArray(table.m_Allocator, table.m_Rows, table.m_Capacity ? table.m_Capacity : 1);
		}

		table = SlotTable{};
	}

	bool GrowSlotTable(SlotTable& table, u32 newCapacity)
	{
		if (newCapacity <= table.m_Capacity)
		{
			return true;
		}

		// A table whose creation failed has no allocator to grow with.
		const bool isAllocatorValid = IsValid(table.m_Allocator);

		if (newCapacity > SLOT_MAXIMUM_CAPACITY || !isAllocatorValid)
		{
			return false;
		}

		SlotRow* rows = AllocateZeroedArray<SlotRow>(table.m_Allocator, newCapacity);

		if (!rows)
		{
			return false;
		}

		u64* bits = AllocateZeroedArray<u64>(table.m_Allocator, GetSlotBitsetAllocationWords(newCapacity));

		if (!bits)
		{
			FreeArray(table.m_Allocator, rows, newCapacity);

			return false;
		}

		// Word w and summary word s keep their index; the new slots are free, so their bits stay zero.
		const u32 oldWordCount = GetSlotLiveWordCount(table.m_Capacity);
		const u32 newWordCount = GetSlotLiveWordCount(newCapacity);

		if (table.m_Capacity)
		{
			std::memcpy(rows, table.m_Rows, sizeof(SlotRow) * table.m_Capacity);
			std::memcpy(bits, table.m_LiveWords, sizeof(u64) * oldWordCount);
			std::memcpy(bits + newWordCount, table.m_LiveSummary, sizeof(u64) * GetSlotLiveWordCount(oldWordCount));
		}

		// The new slots go behind the old free list, lowest index first: slots that were never freed are handed out in order,
		// also when the table grew while some were left.
		for (u32 i = table.m_Capacity; i < newCapacity; ++i)
		{
			rows[i] = SlotRow{ .m_Generation = 1, .m_NextFreeOrState = i + 1 < newCapacity ? i + 1 : SLOT_INDEX_NONE };
		}

		u32 lastFree = SLOT_INDEX_NONE;

		for (u32 slot = table.m_FreeHead; slot != SLOT_INDEX_NONE; slot = rows[slot].m_NextFreeOrState)
		{
			lastFree = slot;
		}

		if (lastFree != SLOT_INDEX_NONE)
		{
			rows[lastFree].m_NextFreeOrState = table.m_Capacity;
		}

		FreeArray(table.m_Allocator, table.m_Rows, table.m_Capacity ? table.m_Capacity : 1);
		FreeArray(table.m_Allocator, table.m_LiveWords, GetSlotBitsetAllocationWords(table.m_Capacity));

		table.m_Rows = rows;
		table.m_LiveWords = bits;
		table.m_LiveSummary = bits + newWordCount;
		table.m_FreeHead = lastFree != SLOT_INDEX_NONE ? table.m_FreeHead : table.m_Capacity;
		table.m_Capacity = newCapacity;

		return true;
	}

	u32 AllocateSlot(SlotTable& table)
	{
		const u32 slot = table.m_FreeHead;

		if (slot == SLOT_INDEX_NONE)
		{
			return SLOT_INDEX_NONE;
		}

		table.m_FreeHead = table.m_Rows[slot].m_NextFreeOrState;
		table.m_Rows[slot].m_NextFreeOrState = SLOT_STATE_IN_USE;
		SetLiveBit(table, slot);
		++table.m_Count;

		return slot;
	}

	bool FreeSlot(SlotTable& table, u32 slot, u32 generation)
	{
		if (!IsSlotLive(table, slot, generation))
		{
			return false;
		}

		AdvanceGenerationOrExhaust(table, slot, generation);
		ClearLiveBit(table, slot);
		--table.m_Count;

		return true;
	}

	bool RetireSlot(SlotTable& table, u32 slot, u32 generation)
	{
		if (!IsSlotLive(table, slot, generation))
		{
			return false;
		}

		table.m_Rows[slot].m_NextFreeOrState = SLOT_STATE_RETIRED;
		ClearLiveBit(table, slot);
		--table.m_Count;

		return true;
	}

	bool ReviveSlot(SlotTable& table, u32 slot, u32 generation)
	{
		if (slot >= table.m_Capacity ||
			table.m_Rows[slot].m_NextFreeOrState != SLOT_STATE_RETIRED ||
			table.m_Rows[slot].m_Generation != generation)
		{
			return false;
		}

		table.m_Rows[slot].m_NextFreeOrState = SLOT_STATE_IN_USE;
		SetLiveBit(table, slot);
		++table.m_Count;

		return true;
	}

	bool ReleaseSlot(SlotTable& table, u32 slot, u32 generation)
	{
		if (slot >= table.m_Capacity ||
			table.m_Rows[slot].m_NextFreeOrState != SLOT_STATE_RETIRED ||
			table.m_Rows[slot].m_Generation != generation)
		{
			return false;
		}

		AdvanceGenerationOrExhaust(table, slot, generation);

		return true;
	}

	u32 NextLiveSlot(const SlotTable& table, u32 from)
	{
		if (from >= table.m_Capacity)
		{
			return SLOT_INDEX_NONE;
		}

		// the rest of the word that holds `from`
		u32 word = from / SLOT_BITS_PER_WORD;
		const u64 rest = table.m_LiveWords[word] & (~u64{ 0 } << (from % SLOT_BITS_PER_WORD));

		if (rest != 0)
		{
			return word * SLOT_BITS_PER_WORD + static_cast<u32>(std::countr_zero(rest));
		}

		// then the summary: the next word with a live slot
		const u32 summaryCount = GetSlotLiveWordCount(GetSlotLiveWordCount(table.m_Capacity));
		++word;
		u32 s = word / SLOT_BITS_PER_WORD;

		if (s >= summaryCount)
		{
			return SLOT_INDEX_NONE;
		}

		u64 summary = table.m_LiveSummary[s] & (~u64{ 0 } << (word % SLOT_BITS_PER_WORD));

		while (summary == 0)
		{
			if (++s >= summaryCount)
			{
				return SLOT_INDEX_NONE;
			}

			summary = table.m_LiveSummary[s];
		}

		word = s * SLOT_BITS_PER_WORD + static_cast<u32>(std::countr_zero(summary));

		return word * SLOT_BITS_PER_WORD +
			static_cast<u32>(std::countr_zero(table.m_LiveWords[word]));
	}
} // namespace core
