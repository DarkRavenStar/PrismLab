// Source/Core/Tests/SlotTableTests.cpp
// SlotTable: allocation order, generations, the retired state, growth, the live-slot bitset (ForEachLiveSlot, NextLiveSlot),
// and a random run checked against a model.

#include <algorithm>
#include <iterator>
#include <vector>

#include "doctest/doctest.h"

#include "Core/SlotTable.h"
#include "Core/TrackingAllocator.h"

namespace
{
	struct SlotHandle
	{
		u32 m_Slot = 0;
		u32 m_Generation = 0;
	};

	SlotHandle Allocate(core::SlotTable& table)
	{
		const u32 slot = core::AllocateSlot(table);

		return { .m_Slot = slot,
			.m_Generation = slot == core::SLOT_INDEX_NONE ? 0 : core::GetSlotGeneration(table, slot) };
	}

	std::vector<u32> LiveByForEach(const core::SlotTable& table)
	{
		std::vector<u32> slots;
		core::ForEachLiveSlot
		(
			table,
			[&slots](u32 slot)
			{
				slots.push_back(slot);
			}
		);

		return slots;
	}

	std::vector<u32> LiveByNext(const core::SlotTable& table)
	{
		std::vector<u32> slots;

		for (u32 slot = core::NextLiveSlot(table, 0); slot != core::SLOT_INDEX_NONE; slot = core::NextLiveSlot(table, slot + 1))
		{
			slots.push_back(slot);
		}

		return slots;
	}

	std::vector<u32> LiveByRows(const core::SlotTable& table)
	{
		std::vector<u32> slots;

		for (u32 slot = 0; slot < table.m_Capacity; ++slot)
		{
			if (core::IsSlotInUse(table, slot))
			{
				slots.push_back(slot);
			}
		}

		return slots;
	}

	// The bitset agrees with the rows: both visits list exactly the slots IN USE, and the summary marks exactly the
	// non-empty words.
	void CheckBitsetMatchesRows(const core::SlotTable& table)
	{
		const std::vector<u32> rows = LiveByRows(table);
		CHECK(LiveByForEach(table) == rows);
		CHECK(LiveByNext(table) == rows);
		CHECK(rows.size() == table.m_Count);
		const u32 wordCount = core::GetSlotLiveWordCount(table.m_Capacity);

		for (u32 word = 0; word < wordCount; ++word)
		{
			const bool isMarked =
				(table.m_LiveSummary[word / core::SLOT_BITS_PER_WORD] >> (word % core::SLOT_BITS_PER_WORD)) & 1;

			CHECK(isMarked == (table.m_LiveWords[word] != 0));
		}
	}

	// An allocator that hands out a fixed number of blocks and then refuses, to see what a failed growth leaves.
	struct LimitedAllocatorState
	{
		u32 m_AllowedAllocations = 0;
		u64 m_LiveBlocks = 0;
	};

	void* LimitedAllocate(void* context, u64 size, u64 alignment)
	{
		LimitedAllocatorState& state = *static_cast<LimitedAllocatorState*>(context);

		if (state.m_AllowedAllocations == 0)
		{
			return nullptr;
		}

		--state.m_AllowedAllocations;
		void* memory = core::Allocate(core::HeapAllocator(), size, alignment);
		state.m_LiveBlocks += memory ? 1u : 0u;

		return memory;
	}

	bool LimitedResize(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void LimitedFree(void* context, void* memory, u64 size, u64 alignment)
	{
		--static_cast<LimitedAllocatorState*>(context)->m_LiveBlocks;
		core::Free(core::HeapAllocator(), memory, size, alignment);
	}

	const core::AllocatorFunctions LIMITED_ALLOCATOR_FUNCTIONS
	{
		.m_Allocate = LimitedAllocate,
		.m_Resize = LimitedResize,
		.m_Free = LimitedFree,
	};
} // namespace

TEST_CASE("SlotTableHandsOutLowestSlotFirstAndReportsFull")
{
	core::SlotTable table = core::CreateSlotTable(3, core::HeapAllocator());
	REQUIRE(table.m_Rows != nullptr);
	CHECK(core::AllocateSlot(table) == 0);
	CHECK(core::AllocateSlot(table) == 1);
	CHECK(core::AllocateSlot(table) == 2);
	CHECK(core::AllocateSlot(table) == core::SLOT_INDEX_NONE);
	CHECK(table.m_Count == 3);
	core::DestroySlotTable(table);
	CHECK(table.m_Rows == nullptr);
}

TEST_CASE("SlotTableFreedSlotChangesGenerationAndIsReused")
{
	core::SlotTable table = core::CreateSlotTable(2, core::HeapAllocator());
	const SlotHandle first = Allocate(table);
	CHECK(core::IsSlotLive(table, first.m_Slot, first.m_Generation));
	CHECK(core::FreeSlot(table, first.m_Slot, first.m_Generation));
	CHECK(!core::IsSlotLive(table, first.m_Slot, first.m_Generation));
	// a second free of the stale handle is refused
	CHECK(!core::FreeSlot(table, first.m_Slot, first.m_Generation));

	const SlotHandle second = Allocate(table);
	CHECK(second.m_Slot == first.m_Slot); // the freed slot is first on the free list
	CHECK(second.m_Generation == first.m_Generation + 1);
	core::DestroySlotTable(table);
}

TEST_CASE("SlotTablePermanentlyRetiresSlotWhenGenerationWraps")
{
	// Seed generation to UINT32_MAX - 1: first FreeSlot advances to UINT32_MAX and keeps the slot reusable;
	// second FreeSlot wraps ++gen to 0 and permanently retires the slot off the free list.
	core::SlotTable table = core::CreateSlotTable(1, core::HeapAllocator());
	table.m_Rows[0].m_Generation = 0xfffffffeu;
	const SlotHandle penultimate = Allocate(table);
	REQUIRE(penultimate.m_Slot == 0);
	CHECK(penultimate.m_Generation == 0xfffffffeu);
	CHECK(core::FreeSlot(table, penultimate.m_Slot, penultimate.m_Generation));
	CHECK(core::GetSlotGeneration(table, 0) == 0xffffffffu);

	const SlotHandle last = Allocate(table);
	REQUIRE(last.m_Slot == 0);
	CHECK(last.m_Generation == 0xffffffffu);
	CHECK(core::FreeSlot(table, last.m_Slot, last.m_Generation));
	CHECK(core::GetSlotGeneration(table, 0) == 0);
	CHECK(table.m_Rows[0].m_NextFreeOrState == core::SLOT_STATE_EXHAUSTED);
	CHECK(table.m_Count == 0);
	CHECK(core::AllocateSlot(table) == core::SLOT_INDEX_NONE);
	CHECK(!core::IsSlotLive(table, 0, 0));
	CHECK(!core::IsSlotLive(table, 0, 1));
	CHECK(!core::IsSlotLive(table, 0, 0xffffffffu));
	CHECK(!core::ReviveSlot(table, 0, 0));
	CHECK(!core::ReleaseSlot(table, 0, 0));
	core::DestroySlotTable(table);

	// Same permanent retirement via RetireSlot + ReleaseSlot.
	core::SlotTable retiredTable = core::CreateSlotTable(1, core::HeapAllocator());
	retiredTable.m_Rows[0].m_Generation = 0xfffffffeu;
	const SlotHandle first = Allocate(retiredTable);
	REQUIRE(core::RetireSlot(retiredTable, first.m_Slot, first.m_Generation));
	REQUIRE(core::ReleaseSlot(retiredTable, first.m_Slot, first.m_Generation));
	const SlotHandle finalHandle = Allocate(retiredTable);
	REQUIRE(finalHandle.m_Slot == 0);
	CHECK(finalHandle.m_Generation == 0xffffffffu);
	REQUIRE(core::RetireSlot(retiredTable, finalHandle.m_Slot, finalHandle.m_Generation));
	REQUIRE(core::ReleaseSlot(retiredTable, finalHandle.m_Slot, finalHandle.m_Generation));
	CHECK(core::GetSlotGeneration(retiredTable, 0) == 0);
	CHECK(retiredTable.m_Rows[0].m_NextFreeOrState == core::SLOT_STATE_EXHAUSTED);
	CHECK(core::AllocateSlot(retiredTable) == core::SLOT_INDEX_NONE);
	CHECK(!core::ReviveSlot(retiredTable, 0, 0));
	CHECK(!core::ReleaseSlot(retiredTable, 0, 0));
	core::DestroySlotTable(retiredTable);
}

TEST_CASE("SlotTableRetireReviveAndRelease")
{
	core::SlotTable table = core::CreateSlotTable(2, core::HeapAllocator());
	const SlotHandle handle = Allocate(table);
	CHECK(core::RetireSlot(table, handle.m_Slot, handle.m_Generation));
	CHECK(!core::IsSlotLive(table, handle.m_Slot, handle.m_Generation)); // stale while retired
	CHECK(table.m_Count == 0);
	const SlotHandle other = Allocate(table);
	CHECK(other.m_Slot != handle.m_Slot); // a retired slot is not handed out
	CHECK(!core::FreeSlot(table, handle.m_Slot, handle.m_Generation)); // only an in-use slot can be freed
	CHECK(core::ReviveSlot(table, handle.m_Slot, handle.m_Generation)); // the same handle is live again
	CHECK(core::IsSlotLive(table, handle.m_Slot, handle.m_Generation));
	CHECK(!core::ReviveSlot(table, handle.m_Slot, handle.m_Generation)); // not retired any more
	CHECK(core::RetireSlot(table, handle.m_Slot, handle.m_Generation));
	CHECK(core::ReleaseSlot(table, handle.m_Slot, handle.m_Generation));
	// released: the old handle stays stale
	CHECK(!core::ReviveSlot(table, handle.m_Slot, handle.m_Generation));

	CHECK(!core::ReleaseSlot(table, handle.m_Slot, handle.m_Generation));
	CHECK(Allocate(table).m_Slot == handle.m_Slot); // and the slot is free for reuse
	core::DestroySlotTable(table);
}

TEST_CASE("SlotTableGrowKeepsEveryHandleAndAddsFreeSlots")
{
	core::SlotTable table = core::CreateSlotTable(2, core::HeapAllocator());
	const SlotHandle a = Allocate(table);
	const SlotHandle b = Allocate(table);
	CHECK(core::AllocateSlot(table) == core::SLOT_INDEX_NONE);
	REQUIRE(core::GrowSlotTable(table, 5));
	CHECK(table.m_Capacity == 5);
	CHECK(core::IsSlotLive(table, a.m_Slot, a.m_Generation));
	CHECK(core::IsSlotLive(table, b.m_Slot, b.m_Generation));
	CHECK(core::AllocateSlot(table) == 2); // the new slots, lowest first
	CHECK(core::AllocateSlot(table) == 3);
	CHECK(core::AllocateSlot(table) == 4);
	CHECK(core::AllocateSlot(table) == core::SLOT_INDEX_NONE);
	core::DestroySlotTable(table);
}

// Slots that were never freed are handed out as 0, 1, 2 ... also over a growth that leaves free slots behind: a graph rebuilt
// from its file then has the slots of the graph that was saved.
TEST_CASE("SlotTableGrowHandsOutTheLeftoverSlotsBeforeTheNewOnes")
{
	core::SlotTable table = core::CreateSlotTable(4, core::HeapAllocator());
	CHECK(core::AllocateSlot(table) == 0);
	CHECK(core::AllocateSlot(table) == 1);
	REQUIRE(core::GrowSlotTable(table, 6));

	for (u32 slot = 2; slot < 6; ++slot)
	{
		CHECK(core::AllocateSlot(table) == slot);
	}

	CHECK(core::AllocateSlot(table) == core::SLOT_INDEX_NONE);
	core::DestroySlotTable(table);
}

TEST_CASE("SlotTableRefusesWhatItCannotAddress")
{
	core::SlotTable table = core::CreateSlotTable(core::SLOT_MAXIMUM_CAPACITY + 1, core::HeapAllocator());
	CHECK(table.m_Rows == nullptr);
	CHECK(core::AllocateSlot(table) == core::SLOT_INDEX_NONE);
	CHECK(!core::IsSlotInUse(table, 0));
}

TEST_CASE("SlotTableTakesEveryByteFromItsAllocator")
{
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "slot table test" };
	core::SlotTable table = core::CreateSlotTable(8, core::TrackingAllocator(tracker));
	CHECK
	(
		core::GetAllocationStats(tracker).m_LiveBytes ==
		8 * sizeof(core::SlotRow) + core::GetSlotBitsetAllocationWords(8) * sizeof(u64)
	);

	REQUIRE(core::GrowSlotTable(table, 20));
	// the old rows and bitset were returned
	CHECK
	(
		core::GetAllocationStats(tracker).m_LiveBytes ==
		20 * sizeof(core::SlotRow) + core::GetSlotBitsetAllocationWords(20) * sizeof(u64)
	);

	core::DestroySlotTable(table);
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 0);
	CHECK(core::ReportLeaks(tracker, false) == 0);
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

	core::SlotTable table = core::CreateSlotTable(4, core::HeapAllocator());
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

			if (handle.m_Slot != core::SLOT_INDEX_NONE)
			{
				issued.push_back({ .m_Handle = handle, .m_State = State::IN_USE });
			}
			else
			{
				REQUIRE(core::GrowSlotTable(table, table.m_Capacity * 2));
			}
		}
		else if (!issued.empty())
		{
			Issued& entry = issued[next(static_cast<u32>(issued.size()))];
			const u32 slot = entry.m_Handle.m_Slot;
			const u32 generation = entry.m_Handle.m_Generation;

			if (action == 1)
			{
				CHECK(core::FreeSlot(table, slot, generation) == (entry.m_State == State::IN_USE));
				entry.m_State = entry.m_State == State::IN_USE ? State::FREE : entry.m_State;
			}
			else if (action == 2)
			{
				CHECK(core::RetireSlot(table, slot, generation) == (entry.m_State == State::IN_USE));
				entry.m_State = entry.m_State == State::IN_USE ? State::RETIRED : entry.m_State;
			}
			else if (action == 3)
			{
				CHECK(core::ReviveSlot(table, slot, generation) == (entry.m_State == State::RETIRED));
				entry.m_State = entry.m_State == State::RETIRED ? State::IN_USE : entry.m_State;
			}
			else if (action == 4)
			{
				CHECK(core::ReleaseSlot(table, slot, generation) == (entry.m_State == State::RETIRED));
				entry.m_State = entry.m_State == State::RETIRED ? State::FREE : entry.m_State;
			}
		}

		u32 inUseCount = 0;

		for (const Issued& entry : issued)
		{
			const bool isLive = core::IsSlotLive(table, entry.m_Handle.m_Slot, entry.m_Handle.m_Generation);

			CHECK(isLive == (entry.m_State == State::IN_USE));
			inUseCount += entry.m_State == State::IN_USE ? 1 : 0;
		}

		CHECK(table.m_Count == inUseCount);
		CheckBitsetMatchesRows(table);
	}

	core::DestroySlotTable(table);
}

TEST_CASE("SlotTableLiveBitsetOfAnEmptyTable")
{
	core::SlotTable table = core::CreateSlotTable(4096, core::HeapAllocator());
	REQUIRE(table.m_LiveWords != nullptr);
	CHECK(LiveByForEach(table).empty());
	CHECK(core::NextLiveSlot(table, 0) == core::SLOT_INDEX_NONE);
	CHECK(core::NextLiveSlot(table, 4095) == core::SLOT_INDEX_NONE);
	CHECK(core::NextLiveSlot(table, 4096) == core::SLOT_INDEX_NONE);
	CHECK(core::NextLiveSlot(table, core::SLOT_INDEX_NONE) == core::SLOT_INDEX_NONE);
	core::DestroySlotTable(table);

	// capacity 0 and a refused table: nothing to visit, nothing to read
	core::SlotTable none = core::CreateSlotTable(0, core::HeapAllocator());
	CHECK(LiveByForEach(none).empty());
	CHECK(core::NextLiveSlot(none, 0) == core::SLOT_INDEX_NONE);
	core::DestroySlotTable(none);
	core::SlotTable refused = core::CreateSlotTable(core::SLOT_MAXIMUM_CAPACITY + 1, core::HeapAllocator());
	CHECK(refused.m_LiveWords == nullptr);
	CHECK(LiveByForEach(refused).empty());
	CHECK(core::NextLiveSlot(refused, 0) == core::SLOT_INDEX_NONE);
}

TEST_CASE("SlotTableLiveBitsetOfAFullTable")
{
	// not a multiple of 64: the last word is partial, the summary has two words
	constexpr u32 CAPACITY = 4100;
	core::SlotTable table = core::CreateSlotTable(CAPACITY, core::HeapAllocator());

	for (u32 i = 0; i < CAPACITY; ++i)
	{
		REQUIRE(core::AllocateSlot(table) == i);
	}

	CHECK(core::AllocateSlot(table) == core::SLOT_INDEX_NONE);
	const std::vector<u32> live = LiveByForEach(table);
	REQUIRE(live.size() == CAPACITY);

	for (u32 i = 0; i < CAPACITY; ++i)
	{
		CHECK(live[i] == i);
		CHECK(core::NextLiveSlot(table, i) == i);
	}

	CHECK(core::NextLiveSlot(table, CAPACITY) == core::SLOT_INDEX_NONE);
	CheckBitsetMatchesRows(table);
	core::DestroySlotTable(table);
}

TEST_CASE("SlotTableLiveBitsetAtEdgeSlots")
{
	constexpr u32 CAPACITY = 8192;
	// first and last slot of a word, first slot of the second word, last slot of the first summary word (64 * 64 - 1),
	// first of the second summary word, the last slot
	const u32 edges[] = { 0, 63, 64, 4095, 4096, CAPACITY - 1 };
	core::SlotTable table = core::CreateSlotTable(CAPACITY, core::HeapAllocator());
	std::vector<u32> generations(CAPACITY);

	for (u32 i = 0; i < CAPACITY; ++i)
	{
		REQUIRE(core::AllocateSlot(table) == i);
		generations[i] = core::GetSlotGeneration(table, i);
	}

	// free everything but the edges
	for (u32 i = 0; i < CAPACITY; ++i)
	{
		if (std::find(std::begin(edges), std::end(edges), i) == std::end(edges))
		{
			REQUIRE(core::FreeSlot(table, i, generations[i]));
		}
	}

	CHECK(LiveByForEach(table) == std::vector<u32>(std::begin(edges), std::end(edges)));
	CHECK(core::NextLiveSlot(table, 0) == 0);
	CHECK(core::NextLiveSlot(table, 1) == 63);
	CHECK(core::NextLiveSlot(table, 63) == 63);
	CHECK(core::NextLiveSlot(table, 64) == 64);
	CHECK(core::NextLiveSlot(table, 65) == 4095);
	CHECK(core::NextLiveSlot(table, 4096) == 4096);
	CHECK(core::NextLiveSlot(table, 4097) == CAPACITY - 1);
	CHECK(core::NextLiveSlot(table, CAPACITY - 1) == CAPACITY - 1);
	CheckBitsetMatchesRows(table);

	// freeing an edge clears its bit, and its summary bit when the word turns empty; reuse sets both again (LIFO: the
	// last slot freed is handed out first)
	REQUIRE(core::FreeSlot(table, 4095, generations[4095]));
	CHECK(core::NextLiveSlot(table, 65) == 4096);
	CHECK((table.m_LiveSummary[0] >> 63 & 1) == 0);
	CheckBitsetMatchesRows(table);
	CHECK(core::AllocateSlot(table) == 4095);
	CHECK(core::NextLiveSlot(table, 65) == 4095);
	CHECK((table.m_LiveSummary[0] >> 63 & 1) == 1);

	// retire hides a slot from the visit, revive brings it back, release keeps it hidden
	const u32 generation = core::GetSlotGeneration(table, 63);
	REQUIRE(core::RetireSlot(table, 63, generation));
	CHECK(core::NextLiveSlot(table, 1) == 64);
	CheckBitsetMatchesRows(table);
	REQUIRE(core::ReviveSlot(table, 63, generation));
	CHECK(core::NextLiveSlot(table, 1) == 63);
	REQUIRE(core::RetireSlot(table, 63, generation));
	REQUIRE(core::ReleaseSlot(table, 63, generation));
	CHECK(core::NextLiveSlot(table, 1) == 64);
	CheckBitsetMatchesRows(table);
	core::DestroySlotTable(table);
}

TEST_CASE("SlotTableForEachLiveSlotAllowsFreeingTheVisitedSlot")
{
	core::SlotTable table = core::CreateSlotTable(300, core::HeapAllocator());

	for (u32 i = 0; i < 300; ++i)
	{
		REQUIRE(core::AllocateSlot(table) == i);
	}

	u32 visited = 0;
	core::ForEachLiveSlot
	(
		table,
		[&](u32 slot)
		{
			++visited;

			if (slot % 3 != 0)
			{
				CHECK(core::FreeSlot(table, slot, core::GetSlotGeneration(table, slot)));
			}
		}
	);

	CHECK(visited == 300);
	CHECK(table.m_Count == 100);
	CheckBitsetMatchesRows(table);
	core::DestroySlotTable(table);
}

TEST_CASE("SlotTableGrowKeepsTheLiveBitset")
{
	core::SlotTable table = core::CreateSlotTable(70, core::HeapAllocator());

	for (u32 i = 0; i < 70; ++i)
	{
		REQUIRE(core::AllocateSlot(table) == i);
	}

	REQUIRE(core::FreeSlot(table, 5, core::GetSlotGeneration(table, 5)));
	REQUIRE(core::GrowSlotTable(table, 5000)); // from 2 words to 79 words, from 1 summary word to 2
	CheckBitsetMatchesRows(table);
	CHECK(core::NextLiveSlot(table, 69) == 69);
	CHECK(core::NextLiveSlot(table, 70) == core::SLOT_INDEX_NONE);
	// the old free list comes first, then the new slots, lowest first
	CHECK(core::AllocateSlot(table) == 5);

	for (u32 i = 70; i < 5000; ++i)
	{
		REQUIRE(core::AllocateSlot(table) == i);
	}

	CHECK(core::AllocateSlot(table) == core::SLOT_INDEX_NONE);
	CHECK(LiveByForEach(table).size() == 5000);
	CheckBitsetMatchesRows(table);
	core::DestroySlotTable(table);
}

// The bitset, summary and free list at the sizes where a word or a summary word starts or ends, through fill, free,
// retire, growth, revive and refill.
TEST_CASE("SlotTableStaysConsistentAtWordEdgeCapacitiesWhileGrowing")
{
	const u32 capacities[] = { 0, 1, 63, 64, 65, 4095, 4096, 4097 };
	// more than two words, so growth always adds whole words as well as a partial one
	constexpr u32 GROWTH = 130;

	for (const u32 capacity : capacities)
	{
		INFO("capacity " << capacity);
		core::SlotTable table = core::CreateSlotTable(capacity, core::HeapAllocator());
		REQUIRE(table.m_Rows != nullptr);
		CheckBitsetMatchesRows(table);

		std::vector<SlotHandle> handles;

		for (SlotHandle handle = Allocate(table); handle.m_Slot != core::SLOT_INDEX_NONE; handle = Allocate(table))
		{
			handles.push_back(handle);
		}

		REQUIRE(handles.size() == capacity);
		CheckBitsetMatchesRows(table);

		u32 freedCount = 0;

		for (u32 i = 0; i < capacity; ++i)
		{
			if (i % 3 == 0)
			{
				REQUIRE(core::FreeSlot(table, handles[i].m_Slot, handles[i].m_Generation));
				++freedCount;
			}
			else if (i % 3 == 1)
			{
				REQUIRE(core::RetireSlot(table, handles[i].m_Slot, handles[i].m_Generation));
			}
		}

		CheckBitsetMatchesRows(table);

		REQUIRE(core::GrowSlotTable(table, capacity + GROWTH));
		CheckBitsetMatchesRows(table);

		for (u32 i = 0; i < capacity; ++i)
		{
			CHECK(core::IsSlotLive(table, handles[i].m_Slot, handles[i].m_Generation) == (i % 3 == 2));
		}

		for (u32 i = 1; i < capacity; i += 3)
		{
			REQUIRE(core::ReviveSlot(table, handles[i].m_Slot, handles[i].m_Generation));
		}

		CheckBitsetMatchesRows(table);

		u32 refilled = 0;

		while (core::AllocateSlot(table) != core::SLOT_INDEX_NONE)
		{
			++refilled;
		}

		CHECK(refilled == freedCount + GROWTH);
		CHECK(table.m_Count == capacity + GROWTH);
		CHECK(LiveByForEach(table).size() == capacity + GROWTH);
		CheckBitsetMatchesRows(table);

		for (u32 i = 0; i < capacity; i += 3)
		{
			// freed, then reused: the old handle is from a past life
			CHECK(!core::IsSlotLive(table, handles[i].m_Slot, handles[i].m_Generation));
		}

		core::DestroySlotTable(table);
	}
}

TEST_CASE("SlotTableGrowthRefusedByTheAllocatorLeavesTheTableUnchanged")
{
	LimitedAllocatorState state{ .m_AllowedAllocations = 2 }; // rows and bitset of the first table
	core::SlotTable table =
		core::CreateSlotTable(65, core::Allocator{ .m_Context = &state, .m_Functions = &LIMITED_ALLOCATOR_FUNCTIONS });

	REQUIRE(table.m_Rows != nullptr);
	CHECK(state.m_LiveBlocks == 2);

	const SlotHandle first = Allocate(table);
	const SlotHandle second = Allocate(table);

	// refused at the rows, then refused at the bitset after the rows were taken: both must leave the table as it was
	for (const u32 allowedAllocations : { 0u, 1u })
	{
		state.m_AllowedAllocations = allowedAllocations;
		CHECK(!core::GrowSlotTable(table, 200));
		CHECK(table.m_Capacity == 65);
		CHECK(state.m_LiveBlocks == 2); // the half-made growth was given back
		CHECK(core::IsSlotLive(table, first.m_Slot, first.m_Generation));
		CHECK(core::IsSlotLive(table, second.m_Slot, second.m_Generation));
		CheckBitsetMatchesRows(table);
		CHECK(core::AllocateSlot(table) == 2); // the free list still works
		REQUIRE(core::FreeSlot(table, 2, core::GetSlotGeneration(table, 2)));
	}

	state.m_AllowedAllocations = 2;
	REQUIRE(core::GrowSlotTable(table, 200));
	CHECK(state.m_LiveBlocks == 2); // the old rows and bitset went back
	CHECK(table.m_Capacity == 200);
	CHECK(core::IsSlotLive(table, first.m_Slot, first.m_Generation));
	CheckBitsetMatchesRows(table);

	core::DestroySlotTable(table);
	CHECK(state.m_LiveBlocks == 0);
}
