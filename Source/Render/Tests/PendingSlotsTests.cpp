// Source/Render/Tests/PendingSlotsTests.cpp
// The pending slot list (PendingSlots.h): ascending, each slot once, no rows left behind by removed slots, and no new storage
// while the table's size is reserved.

#include <vector>

#include "doctest/doctest.h"

#include "Core/PendingSlots.h"


namespace
{
	constexpr u32 TABLE_SIZE = 8;
	constexpr u32 REUSE_COUNT = 4 * TABLE_SIZE; // more additions than the table has slots
} // namespace

TEST_CASE("PendingSlotsStayAscendingWithEachSlotOnce")
{
	std::vector<u32> slots;
	slots.reserve(TABLE_SIZE);
	constexpr u32 ADDED[] = { 5, 1, 7, 1, 0, 5 };

	for (const u32 slot : ADDED)
	{
		core::AddPendingSlot(slots, slot);
	}

	const std::vector<u32> afterAdding = { 0, 1, 5, 7 };
	CHECK(slots == afterAdding);

	core::RemovePendingSlot(slots, 1);
	core::RemovePendingSlot(slots, 6); // not listed, between two listed slots
	core::RemovePendingSlot(slots, TABLE_SIZE); // not listed, past the last one
	const std::vector<u32> afterRemoving = { 0, 5, 7 };
	CHECK(slots == afterRemoving);
}

TEST_CASE("PendingSlotsDoNotGrowWhenSlotsAreReused")
{
	std::vector<u32> slots;
	slots.reserve(TABLE_SIZE);
	const u32* storage = slots.data();

	// A resource created and destroyed again and again, with nothing draining the list in between.
	for (u32 i = 0; i < REUSE_COUNT; ++i)
	{
		core::AddPendingSlot(slots, i % TABLE_SIZE);
		core::RemovePendingSlot(slots, i % TABLE_SIZE);
	}

	CHECK(slots.empty());

	for (u32 i = 0; i < REUSE_COUNT; ++i)
	{
		core::AddPendingSlot(slots, TABLE_SIZE - 1 - i % TABLE_SIZE);
	}

	CHECK(slots.size() == TABLE_SIZE);
	CHECK(slots.data() == storage);
}
