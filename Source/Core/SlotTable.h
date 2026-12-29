// Source/Core/SlotTable.h
// SlotTable: the one slot allocator behind every generational handle (HandlePool<T>, the graph tables, the scene).
//
// Slots:
//   - A slot is an index plus a generation.
//   - The generation changes every time the slot is released, so a copy of an old handle reads as stale.
//   - The table holds no items. The owner keeps its columns (any number, any type) indexed by the same slot.
//   - Plain data and free functions, so a debugger shows the rows as they are: { generation, next free slot or state }.
//
// Live slots:
//   - Beside the rows, a bitset of the slots IN USE lets loops visit only the live slots.
//   - It has one bit per slot, plus a summary bit per 64-bit word that has any bit set.
//   - ForEachLiveSlot and NextLiveSlot skip 64 empty slots per zero word and 4096 per zero summary bit.
//   - So they do not read every row.
//
// Cost:
//   - Allocation and free stay O(1) through the free list.
//   - Each flips one bit, and the summary bit when its word turns empty or non-empty.
//
// States of one row (m_NextFreeOrState):
//   - A slot index below SLOT_STATE_EXHAUSTED means FREE.
//     It is on the free list and holds the next free slot (or SLOT_INDEX_NONE).
//   - SLOT_STATE_IN_USE means IN USE: handles with the current generation are valid.
//   - SLOT_STATE_RETIRED means RETIRED: handles read as stale and the slot is kept off the free list.
//     ReviveSlot brings it back with the same handle (undo), ReleaseSlot frees it for good.
//   - SLOT_STATE_EXHAUSTED means EXHAUSTED: the generation wrapped past UINT32_MAX.
//     The slot is permanently retired off the free list, so no freed handle can ever revalidate.
//
// USAGE:
//   core::SlotTable slots = core::CreateSlotTable(1024, allocator);       // m_Rows == nullptr when out of memory
//   u32 slot = core::AllocateSlot(slots);                                  // SLOT_INDEX_NONE when full
//   bool isLive = core::IsSlotLive(slots, slot, generation);
//   core::FreeSlot(slots, slot, generation);                               // in use -> free, generation + 1
//   core::ForEachLiveSlot(slots, [&](u32 slot) { ... });                  // every slot IN USE, lowest first
//   for (u32 s = core::NextLiveSlot(slots, 0); s != core::SLOT_INDEX_NONE; s = core::NextLiveSlot(slots, s + 1)) { ... }
//   core::GrowSlotTable(slots, 2048);                                      // the handles stay valid
//   core::DestroySlotTable(slots);

#pragma once

#include <bit>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

namespace core
{
	inline constexpr u32 SLOT_INDEX_NONE = 0xffffffffu; // end of the free list, or "no slot"
	inline constexpr u32 SLOT_STATE_IN_USE = 0xfffffffeu;
	inline constexpr u32 SLOT_STATE_RETIRED = 0xfffffffdu;
	inline constexpr u32 SLOT_STATE_EXHAUSTED = 0xfffffffcu;
	// slot indices stay below the state values
	inline constexpr u32 SLOT_MAXIMUM_CAPACITY = SLOT_STATE_EXHAUSTED;
	// slots per word of the live bitset, and words per summary word
	inline constexpr u32 SLOT_BITS_PER_WORD = 64;

	struct SlotRow
	{
		// 1 or more; 0 is never issued, so a default handle (generation 0) is always null
		u32 m_Generation = 1;
		u32 m_NextFreeOrState = SLOT_INDEX_NONE;
	};

	struct SlotTable
	{
		SlotRow* m_Rows = nullptr;
		u32 m_Capacity = 0;
		u32 m_Count = 0; // slots IN USE (retired slots are not counted)
		u32 m_FreeHead = SLOT_INDEX_NONE;
		// bit (slot % 64) of word (slot / 64) is set while the slot is IN USE; GetSlotLiveWordCount(m_Capacity) words
		u64* m_LiveWords = nullptr;
		// bit (word % 64) of summary word (word / 64) is set while m_LiveWords[word] != 0; follows m_LiveWords in the same
		// allocation
		u64* m_LiveSummary = nullptr;
		Allocator m_Allocator{}; // where m_Rows and m_LiveWords came from and go back to
	};

	inline u32 GetSlotLiveWordCount(u32 capacity)
	{
		return capacity / SLOT_BITS_PER_WORD + (capacity % SLOT_BITS_PER_WORD != 0 ? 1 : 0);
	}

	// u64 words of the one allocation behind m_LiveWords: the words, then the summary words (at least one in all).
	inline u64 GetSlotBitsetAllocationWords(u32 capacity)
	{
		const u32 words = GetSlotLiveWordCount(capacity);
		const u64 total = u64{ words } + GetSlotLiveWordCount(words);

		return total ? total : 1;
	}

	// An empty table (m_Rows == nullptr, m_Capacity == 0) that behaves as full when the allocation fails or the capacity is
	// above SLOT_MAXIMUM_CAPACITY. The lowest slot is handed out first.
	[[nodiscard]] SlotTable CreateSlotTable(u32 capacity, Allocator allocator);

	void DestroySlotTable(SlotTable& table);

	// Grows to `newCapacity` slots, keeping every row (and so every handle). The new slots go behind the free ones, lowest
	// index first, so slots that were never freed are always handed out in order. False when out of memory (table unchanged).
	[[nodiscard]] bool GrowSlotTable(SlotTable& table, u32 newCapacity);

	// FREE -> IN USE. SLOT_INDEX_NONE when no slot is free.
	[[nodiscard]] u32 AllocateSlot(SlotTable& table);

	inline bool IsSlotInUse(const SlotTable& table, u32 slot)
	{
		return slot < table.m_Capacity && table.m_Rows[slot].m_NextFreeOrState == SLOT_STATE_IN_USE;
	}

	// `slot` must be less than the table capacity.
	inline u32 GetSlotGeneration(const SlotTable& table, u32 slot)
	{
		return table.m_Rows[slot].m_Generation;
	}

	// True for a slot that is in use with exactly this generation.
	inline bool IsSlotLive(const SlotTable& table, u32 slot, u32 generation)
	{
		const bool isInUse = IsSlotInUse(table, slot);

		return isInUse && table.m_Rows[slot].m_Generation == generation;
	}

	// The first slot IN USE at or after `from`, or SLOT_INDEX_NONE.
	[[nodiscard]] u32 NextLiveSlot(const SlotTable& table, u32 from);

	// Calls visit(slot) for every slot whose bit is set in live word `word`, lowest first.
	template <typename Visitor>
	void ForEachLiveSlotOfWord(const SlotTable& table, u32 word, Visitor& visit)
	{
		for (u64 bits = table.m_LiveWords[word]; bits != 0; bits &= bits - 1)
		{
			visit(word * SLOT_BITS_PER_WORD + static_cast<u32>(std::countr_zero(bits)));
		}
	}

	// Calls visit(slot) for every slot IN USE, lowest first. Each word of the bitset is read once before its slots are
	// visited, so the visitor may free or retire the slot it is given; slots allocated during the visit may be missed.
	template <typename Visitor>
	void ForEachLiveSlot(const SlotTable& table, Visitor&& visit)
	{
		const u32 summaryCount = GetSlotLiveWordCount(GetSlotLiveWordCount(table.m_Capacity));

		for (u32 s = 0; s < summaryCount; ++s)
		{
			for (u64 summary = table.m_LiveSummary[s]; summary != 0; summary &= summary - 1)
			{
				const u32 word = s * SLOT_BITS_PER_WORD + static_cast<u32>(std::countr_zero(summary));
				ForEachLiveSlotOfWord(table, word, visit);
			}
		}
	}

	// IN USE -> FREE with the generation bumped, or permanently EXHAUSTED if ++generation wraps to 0. False for a stale or null handle.
	bool FreeSlot(SlotTable& table, u32 slot, u32 generation);

	// IN USE -> RETIRED: the handle reads as stale but the slot is kept. False for a stale handle.
	bool RetireSlot(SlotTable& table, u32 slot, u32 generation);

	// RETIRED -> IN USE with the same handle. False when the slot is not retired or `generation` is not its current one.
	bool ReviveSlot(SlotTable& table, u32 slot, u32 generation);

	// RETIRED -> FREE with the generation bumped, or permanently EXHAUSTED if ++generation wraps to 0, so the handle stays
	// stale for good. False when the slot is not retired or `generation` is not its current one.
	bool ReleaseSlot(SlotTable& table, u32 slot, u32 generation);
} // namespace core
