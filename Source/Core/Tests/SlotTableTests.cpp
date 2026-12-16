// Source/Core/Tests/SlotTableTests.cpp
// SlotTable: allocation order, generations, the retired state, growth, the live-slot bitset (ForEachLiveSlot, NextLiveSlot),
// and a random run checked against a model.
#include <algorithm>
#include <iterator>
#include <vector>

#include "doctest/doctest.h"

#include "Core/SlotTable.h"
#include "Core/TrackingAllocator.h"

using namespace core;

namespace
{
	struct SlotHandle
	{
		u32 m_Slot = 0;
		u32 m_Generation = 0;
	};

	SlotHandle Allocate(SlotTable& table)
	{
		const u32 slot = AllocateSlot(table);

		return
		{ .m_Slot = slot,
				 .m_Generation = slot == SLOT_INDEX_NONE ? 0 : GetSlotGeneration(table, slot) };
	}
	std::vector<u32> LiveByForEach(const SlotTable& table)
	{
		std::vector<u32> slots;
		ForEachLiveSlot
		(
			table,
			[&slots](u32 slot)
			{
				slots.push_back(slot);
			}
		);

		return slots;
	}

	std::vector<u32> LiveByNext(const SlotTable& table)
	{
		std::vector<u32> slots;

		for (u32 slot = NextLiveSlot(table, 0); slot != SLOT_INDEX_NONE;
			 slot = NextLiveSlot(table, slot + 1))
		{
			slots.push_back(slot);
		}

		return slots;
	}

	std::vector<u32> LiveByRows(const SlotTable& table)
	{
		std::vector<u32> slots;

		for (u32 slot = 0; slot < table.m_Capacity; ++slot)
		{
			if (IsSlotInUse(table, slot))
			{
				slots.push_back(slot);
			}
		}

		return slots;
	}

	// The bitset agrees with the rows: both visits list exactly the slots IN USE, and the summary marks exactly the
	// non-empty words.
	void CheckBitsetMatchesRows(const SlotTable& table)
	{
		const std::vector<u32> rows = LiveByRows(table);
		CHECK(LiveByForEach(table) == rows);
		CHECK(LiveByNext(table) == rows);
		CHECK(rows.size() == table.m_Count);
		const u32 wordCount = GetSlotLiveWordCount(table.m_Capacity);

		for (u32 word = 0; word < wordCount; ++word)
		{
			const bool isMarked =
				(table.m_LiveSummary[word / SLOT_BITS_PER_WORD] >> (word % SLOT_BITS_PER_WORD)) & 1;

			CHECK(isMarked == (table.m_LiveWords[word] != 0));
		}
	}
} // namespace

TEST_CASE("SlotTableHandsOutLowestSlotFirstAndReportsFull")
{
	SlotTable table = CreateSlotTable(3, HeapAllocator());
	REQUIRE(table.m_Rows != nullptr);
	CHECK(AllocateSlot(table) == 0);
	CHECK(AllocateSlot(table) == 1);
	CHECK(AllocateSlot(table) == 2);
	CHECK(AllocateSlot(table) == SLOT_INDEX_NONE);
	CHECK(table.m_Count == 3);
	DestroySlotTable(table);
	CHECK(table.m_Rows == nullptr);
}

TEST_CASE("SlotTableFreedSlotChangesGenerationAndIsReused")
{
	SlotTable table = CreateSlotTable(2, HeapAllocator());
	const SlotHandle first = Allocate(table);
	CHECK(IsSlotLive(table, first.m_Slot, first.m_Generation));
	CHECK(FreeSlot(table, first.m_Slot, first.m_Generation));
	CHECK(!IsSlotLive(table, first.m_Slot, first.m_Generation));
	// a second free of the stale handle is refused
	CHECK(!FreeSlot(table, first.m_Slot, first.m_Generation));

	const SlotHandle second = Allocate(table);
	CHECK(second.m_Slot == first.m_Slot); // the freed slot is first on the free list
	CHECK(second.m_Generation == first.m_Generation + 1);
	DestroySlotTable(table);
}

TEST_CASE("SlotTablePermanentlyRetiresSlotWhenGenerationWraps")
{
	// Seed generation to UINT32_MAX - 1: first FreeSlot advances to UINT32_MAX and keeps the slot reusable;
	// second FreeSlot wraps ++gen to 0 and permanently retires the slot off the free list.
	SlotTable table = CreateSlotTable(1, HeapAllocator());
	table.m_Rows[0].m_Generation = 0xfffffffeu;
	const SlotHandle penultimate = Allocate(table);
	REQUIRE(penultimate.m_Slot == 0);
	CHECK(penultimate.m_Generation == 0xfffffffeu);
	CHECK(FreeSlot(table, penultimate.m_Slot, penultimate.m_Generation));
	CHECK(GetSlotGeneration(table, 0) == 0xffffffffu);

	const SlotHandle last = Allocate(table);
	REQUIRE(last.m_Slot == 0);
	CHECK(last.m_Generation == 0xffffffffu);
	CHECK(FreeSlot(table, last.m_Slot, last.m_Generation));
	CHECK(GetSlotGeneration(table, 0) == 0);
	CHECK(table.m_Rows[0].m_NextFreeOrState == SLOT_STATE_EXHAUSTED);
	CHECK(table.m_Count == 0);
	CHECK(AllocateSlot(table) == SLOT_INDEX_NONE);
	CHECK(!IsSlotLive(table, 0, 0));
	CHECK(!IsSlotLive(table, 0, 1));
	CHECK(!IsSlotLive(table, 0, 0xffffffffu));
	CHECK(!ReviveSlot(table, 0, 0));
	CHECK(!ReleaseSlot(table, 0, 0));
	DestroySlotTable(table);

	// Same permanent retirement via RetireSlot + ReleaseSlot.
	SlotTable retiredTable = CreateSlotTable(1, HeapAllocator());
	retiredTable.m_Rows[0].m_Generation = 0xfffffffeu;
	const SlotHandle first = Allocate(retiredTable);
	REQUIRE(RetireSlot(retiredTable, first.m_Slot, first.m_Generation));
	REQUIRE(ReleaseSlot(retiredTable, first.m_Slot, first.m_Generation));
	const SlotHandle finalHandle = Allocate(retiredTable);
	REQUIRE(finalHandle.m_Slot == 0);
	CHECK(finalHandle.m_Generation == 0xffffffffu);
	REQUIRE(RetireSlot(retiredTable, finalHandle.m_Slot, finalHandle.m_Generation));
	REQUIRE(ReleaseSlot(retiredTable, finalHandle.m_Slot, finalHandle.m_Generation));
	CHECK(GetSlotGeneration(retiredTable, 0) == 0);
	CHECK(retiredTable.m_Rows[0].m_NextFreeOrState == SLOT_STATE_EXHAUSTED);
	CHECK(AllocateSlot(retiredTable) == SLOT_INDEX_NONE);
	CHECK(!ReviveSlot(retiredTable, 0, 0));
	CHECK(!ReleaseSlot(retiredTable, 0, 0));
	DestroySlotTable(retiredTable);
}

TEST_CASE("SlotTableRetireReviveAndRelease")
{
	SlotTable table = CreateSlotTable(2, HeapAllocator());
	const SlotHandle handle = Allocate(table);
	CHECK(RetireSlot(table, handle.m_Slot, handle.m_Generation));
	CHECK(!IsSlotLive(table, handle.m_Slot, handle.m_Generation)); // stale while retired
	CHECK(table.m_Count == 0);
	const SlotHandle other = Allocate(table);
	CHECK(other.m_Slot != handle.m_Slot); // a retired slot is not handed out
	CHECK(!FreeSlot(table, handle.m_Slot, handle.m_Generation)); // only an in-use slot can be freed
	CHECK(ReviveSlot(table, handle.m_Slot, handle.m_Generation)); // the same handle is live again
	CHECK(IsSlotLive(table, handle.m_Slot, handle.m_Generation));
	CHECK(!ReviveSlot(table, handle.m_Slot, handle.m_Generation)); // not retired any more
	CHECK(RetireSlot(table, handle.m_Slot, handle.m_Generation));
	CHECK(ReleaseSlot(table, handle.m_Slot, handle.m_Generation));
	// released: the old handle stays stale
	CHECK(!ReviveSlot(table, handle.m_Slot, handle.m_Generation));

	CHECK(!ReleaseSlot(table, handle.m_Slot, handle.m_Generation));
	CHECK(Allocate(table).m_Slot == handle.m_Slot); // and the slot is free for reuse
	DestroySlotTable(table);
}

TEST_CASE("SlotTableGrowKeepsEveryHandleAndAddsFreeSlots")
{
	SlotTable table = CreateSlotTable(2, HeapAllocator());
	const SlotHandle a = Allocate(table);
	const SlotHandle b = Allocate(table);
	CHECK(AllocateSlot(table) == SLOT_INDEX_NONE);
	REQUIRE(GrowSlotTable(table, 5));
	CHECK(table.m_Capacity == 5);
	CHECK(IsSlotLive(table, a.m_Slot, a.m_Generation));
	CHECK(IsSlotLive(table, b.m_Slot, b.m_Generation));
	CHECK(AllocateSlot(table) == 2); // the new slots, lowest first
	CHECK(AllocateSlot(table) == 3);
	CHECK(AllocateSlot(table) == 4);
	CHECK(AllocateSlot(table) == SLOT_INDEX_NONE);
	DestroySlotTable(table);
}

TEST_CASE("SlotTableRefusesWhatItCannotAddress")
{
	SlotTable table = CreateSlotTable(SLOT_MAXIMUM_CAPACITY + 1, HeapAllocator());
	CHECK(table.m_Rows == nullptr);
	CHECK(AllocateSlot(table) == SLOT_INDEX_NONE);
	CHECK(!IsSlotInUse(table, 0));
}

TEST_CASE("SlotTableTakesEveryByteFromItsAllocator")
{
	AllocationTracker tracker{ .m_Parent = HeapAllocator(), .m_Name = "slot table test" };
	SlotTable table = CreateSlotTable(8, TrackingAllocator(tracker));
	CHECK
	(
		GetAllocationStats(tracker).m_LiveBytes ==
		8 * sizeof(SlotRow) + GetSlotBitsetAllocationWords(8) * sizeof(u64)
	);

	REQUIRE(GrowSlotTable(table, 20));
	// the old rows and bitset were returned
	CHECK
	(
		GetAllocationStats(tracker).m_LiveBytes ==
		20 * sizeof(SlotRow) + GetSlotBitsetAllocationWords(20) * sizeof(u64)
	);

	DestroySlotTable(table);
	CHECK(GetAllocationStats(tracker).m_LiveBytes == 0);
	CHECK(ReportLeaks(tracker, false) == 0);
}

// Property: against a model that remembers the state of every handle ever issued, the table agrees after every step of a
// long pseudo-random mix of allocate, free, retire, revive, release and grow.
TEST_CASE("SlotTableAgreesWithAModelOverARandomRun")
{
	enum class State : u8
	{
		FREE,
		IN_USE,
		RETIRED,
	};
	struct Issued
	{
		SlotHandle m_Handle;
		State m_State = State::IN_USE;
	};
	SlotTable table = CreateSlotTable(4, HeapAllocator());
	std::vector<Issued> issued;
	u64 seed = 0x9e3779b97f4a7c15ull;
	const auto next = [&seed](u32 bound)
	{
		seed = seed * 6364136223846793005ull + 1442695040888963407ull;

		return static_cast<u32>((seed >> 33) % bound);
	};

	for (u32 step = 0; step < 1500; ++step)
	{
		const u32 action = next(6);

		if (action == 0)
		{
			const SlotHandle handle = Allocate(table);

			if (handle.m_Slot != SLOT_INDEX_NONE)
			{
				issued.push_back({ .m_Handle = handle, .m_State = State::IN_USE });
			}
			else
			{
				REQUIRE(GrowSlotTable(table, table.m_Capacity * 2));
			}
		}
		else if (!issued.empty())
		{
			Issued& entry = issued[next(static_cast<u32>(issued.size()))];
			const u32 slot = entry.m_Handle.m_Slot;
			const u32 generation = entry.m_Handle.m_Generation;

			if (action == 1)
			{
				CHECK(FreeSlot(table, slot, generation) == (entry.m_State == State::IN_USE));
				entry.m_State = entry.m_State == State::IN_USE ? State::FREE : entry.m_State;
			}
			else if (action == 2)
			{
				CHECK(RetireSlot(table, slot, generation) == (entry.m_State == State::IN_USE));
				entry.m_State = entry.m_State == State::IN_USE ? State::RETIRED : entry.m_State;
			}
			else if (action == 3)
			{
				CHECK(ReviveSlot(table, slot, generation) == (entry.m_State == State::RETIRED));
				entry.m_State = entry.m_State == State::RETIRED ? State::IN_USE : entry.m_State;
			}
			else if (action == 4)
			{
				CHECK(ReleaseSlot(table, slot, generation) == (entry.m_State == State::RETIRED));
				entry.m_State = entry.m_State == State::RETIRED ? State::FREE : entry.m_State;
			}
		}

		u32 inUseCount = 0;

		for (const Issued& entry : issued)
		{
			const bool isLive =
				IsSlotLive(table, entry.m_Handle.m_Slot, entry.m_Handle.m_Generation);

			CHECK(isLive == (entry.m_State == State::IN_USE));
			inUseCount += entry.m_State == State::IN_USE ? 1 : 0;
		}

		CHECK(table.m_Count == inUseCount);
		CheckBitsetMatchesRows(table);
	}

	DestroySlotTable(table);
}

TEST_CASE("SlotTableLiveBitsetOfAnEmptyTable")
{
	SlotTable table = CreateSlotTable(4096, HeapAllocator());
	REQUIRE(table.m_LiveWords != nullptr);
	CHECK(LiveByForEach(table).empty());
	CHECK(NextLiveSlot(table, 0) == SLOT_INDEX_NONE);
	CHECK(NextLiveSlot(table, 4095) == SLOT_INDEX_NONE);
	CHECK(NextLiveSlot(table, 4096) == SLOT_INDEX_NONE);
	CHECK(NextLiveSlot(table, SLOT_INDEX_NONE) == SLOT_INDEX_NONE);
	DestroySlotTable(table);

	// capacity 0 and a refused table: nothing to visit, nothing to read
	SlotTable none = CreateSlotTable(0, HeapAllocator());
	CHECK(LiveByForEach(none).empty());
	CHECK(NextLiveSlot(none, 0) == SLOT_INDEX_NONE);
	DestroySlotTable(none);
	SlotTable refused = CreateSlotTable(SLOT_MAXIMUM_CAPACITY + 1, HeapAllocator());
	CHECK(refused.m_LiveWords == nullptr);
	CHECK(LiveByForEach(refused).empty());
	CHECK(NextLiveSlot(refused, 0) == SLOT_INDEX_NONE);
}

TEST_CASE("SlotTableLiveBitsetOfAFullTable")
{
	// not a multiple of 64: the last word is partial, the summary has two words
	constexpr u32 CAPACITY = 4100;
	SlotTable table = CreateSlotTable(CAPACITY, HeapAllocator());

	for (u32 i = 0; i < CAPACITY; ++i)
	{
		REQUIRE(AllocateSlot(table) == i);
	}

	CHECK(AllocateSlot(table) == SLOT_INDEX_NONE);
	const std::vector<u32> live = LiveByForEach(table);
	REQUIRE(live.size() == CAPACITY);

	for (u32 i = 0; i < CAPACITY; ++i)
	{
		CHECK(live[i] == i);
		CHECK(NextLiveSlot(table, i) == i);
	}

	CHECK(NextLiveSlot(table, CAPACITY) == SLOT_INDEX_NONE);
	CheckBitsetMatchesRows(table);
	DestroySlotTable(table);
}

TEST_CASE("SlotTableLiveBitsetAtEdgeSlots")
{
	constexpr u32 CAPACITY = 8192;
	// first and last slot of a word, first slot of the second word, last slot of the first summary word (64 * 64 - 1),
	// first of the second summary word, the last slot
	const u32 edges[] = { 0, 63, 64, 4095, 4096, CAPACITY - 1 };
	SlotTable table = CreateSlotTable(CAPACITY, HeapAllocator());
	std::vector<u32> generations(CAPACITY);

	for (u32 i = 0; i < CAPACITY; ++i)
	{
		REQUIRE(AllocateSlot(table) == i);
		generations[i] = GetSlotGeneration(table, i);
	}

	// free everything but the edges
	for (u32 i = 0; i < CAPACITY; ++i)
	{
		if (std::find(std::begin(edges), std::end(edges), i) == std::end(edges))
		{
			REQUIRE(FreeSlot(table, i, generations[i]));
		}
	}

	CHECK(LiveByForEach(table) == std::vector<u32>(std::begin(edges), std::end(edges)));
	CHECK(NextLiveSlot(table, 0) == 0);
	CHECK(NextLiveSlot(table, 1) == 63);
	CHECK(NextLiveSlot(table, 63) == 63);
	CHECK(NextLiveSlot(table, 64) == 64);
	CHECK(NextLiveSlot(table, 65) == 4095);
	CHECK(NextLiveSlot(table, 4096) == 4096);
	CHECK(NextLiveSlot(table, 4097) == CAPACITY - 1);
	CHECK(NextLiveSlot(table, CAPACITY - 1) == CAPACITY - 1);
	CheckBitsetMatchesRows(table);

	// freeing an edge clears its bit, and its summary bit when the word turns empty; reuse sets both again (LIFO: the
	// last slot freed is handed out first)
	REQUIRE(FreeSlot(table, 4095, generations[4095]));
	CHECK(NextLiveSlot(table, 65) == 4096);
	CHECK((table.m_LiveSummary[0] >> 63 & 1) == 0);
	CheckBitsetMatchesRows(table);
	CHECK(AllocateSlot(table) == 4095);
	CHECK(NextLiveSlot(table, 65) == 4095);
	CHECK((table.m_LiveSummary[0] >> 63 & 1) == 1);

	// retire hides a slot from the visit, revive brings it back, release keeps it hidden
	const u32 generation = GetSlotGeneration(table, 63);
	REQUIRE(RetireSlot(table, 63, generation));
	CHECK(NextLiveSlot(table, 1) == 64);
	CheckBitsetMatchesRows(table);
	REQUIRE(ReviveSlot(table, 63, generation));
	CHECK(NextLiveSlot(table, 1) == 63);
	REQUIRE(RetireSlot(table, 63, generation));
	REQUIRE(ReleaseSlot(table, 63, generation));
	CHECK(NextLiveSlot(table, 1) == 64);
	CheckBitsetMatchesRows(table);
	DestroySlotTable(table);
}

TEST_CASE("SlotTableForEachLiveSlotAllowsFreeingTheVisitedSlot")
{
	SlotTable table = CreateSlotTable(300, HeapAllocator());

	for (u32 i = 0; i < 300; ++i)
	{
		REQUIRE(AllocateSlot(table) == i);
	}

	u32 visited = 0;
	ForEachLiveSlot
	(
		table,
		[&](u32 slot)
		{
			++visited;

			if (slot % 3 != 0)
			{
				CHECK(FreeSlot(table, slot, GetSlotGeneration(table, slot)));
			}
		}
	);

	CHECK(visited == 300);
	CHECK(table.m_Count == 100);
	CheckBitsetMatchesRows(table);
	DestroySlotTable(table);
}

TEST_CASE("SlotTableGrowKeepsTheLiveBitset")
{
	SlotTable table = CreateSlotTable(70, HeapAllocator());

	for (u32 i = 0; i < 70; ++i)
	{
		REQUIRE(AllocateSlot(table) == i);
	}

	REQUIRE(FreeSlot(table, 5, GetSlotGeneration(table, 5)));
	REQUIRE(GrowSlotTable(table, 5000)); // from 2 words to 79 words, from 1 summary word to 2
	CheckBitsetMatchesRows(table);
	CHECK(NextLiveSlot(table, 69) == 69);
	CHECK(NextLiveSlot(table, 70) == SLOT_INDEX_NONE);
	// the new slots come first, lowest first, then the old free list
	CHECK(AllocateSlot(table) == 70);

	for (u32 i = 71; i < 5000; ++i)
	{
		REQUIRE(AllocateSlot(table) == i);
	}

	CHECK(AllocateSlot(table) == 5);
	CHECK(AllocateSlot(table) == SLOT_INDEX_NONE);
	CHECK(LiveByForEach(table).size() == 5000);
	CheckBitsetMatchesRows(table);
	DestroySlotTable(table);
}
