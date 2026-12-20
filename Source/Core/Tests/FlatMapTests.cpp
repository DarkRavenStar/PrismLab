// Source/Core/Tests/FlatMapTests.cpp
// Adversarial coverage for collisions, ownership and refused capacity requests.

#include <utility>

#include "doctest/doctest.h"

#include "Core/FlatMap.h"
#include "Core/TrackingAllocator.h"

namespace
{
	struct CollidingHash
	{
		u64 operator()(u32) const
		{
			return ~u64{ 0 };
		}
	};

	using Map = core::FlatMap<u32, u32, CollidingHash>;
} // namespace

TEST_CASE("FlatMapCollisionsSurviveGrowthAndCopies")
{
	Map map;

	for (u32 key = 0; key < 500; ++key)
	{
		bool inserted = false;
		map.FindOrInsert(key, inserted) = key + 1;
		REQUIRE(inserted);
	}

	CHECK(map.Size() == 500);

	for (u32 key = 0; key < 500; ++key)
	{
		REQUIRE(map.Find(key) != nullptr);
		CHECK(*map.Find(key) == key + 1);
	}

	CHECK(map.Find(500u) == nullptr);
	Map copy(map);
	Map assigned;
	assigned = map;
	copy.FindOrInsert(0u) = 999;
	assigned.Clear();
	CHECK(*map.Find(0u) == 1);
	CHECK(*copy.Find(0u) == 999);
	CHECK(assigned.Find(0u) == nullptr);
	CHECK(map.Size() == 500);
	map.Reserve(u64{ 1 } << 61);
	CHECK(map.Size() == 500);
	CHECK(*map.Find(499u) == 500);
	map.FindOrInsert(500u) = 501;
	CHECK(*map.Find(500u) == 501);
}

TEST_CASE("FlatMapMovedFromMapsCanBeReused")
{
	Map source;
	source.FindOrInsert(7u) = 42;
	Map moved(std::move(source));
	CHECK(source.Size() == 0);
	CHECK(source.Find(7u) == nullptr);
	source.FindOrInsert(8u) = 43;
	CHECK(*source.Find(8u) == 43);
	Map assigned;
	assigned.FindOrInsert(99u) = 1;
	assigned = std::move(moved);
	CHECK(*assigned.Find(7u) == 42);
	CHECK(assigned.Find(99u) == nullptr);
	CHECK(moved.Size() == 0);
	CHECK(moved.Find(7u) == nullptr);
	moved.FindOrInsert(9u) = 44;
	CHECK(*moved.Find(9u) == 44);
}

TEST_CASE("FlatMapFindOrInsertSurvivesKeyAliasingItsOwnStorage")
{
	// The key argument lives inside the map's slots, which a growth step frees.
	core::FlatMap<u32, u32> map;
	constexpr u32 ALIAS_BASE = 5000;

	for (u32 key = 1; key <= 300; ++key)
	{
		map.FindOrInsert(key) = ALIAS_BASE + key;
		bool inserted = false;
		map.FindOrInsert(*map.Find(key), inserted) = key;
		CHECK(inserted);
	}

	CHECK(map.Size() == 600);

	for (u32 key = 1; key <= 300; ++key)
	{
		REQUIRE(map.Find(ALIAS_BASE + key) != nullptr);
		CHECK(*map.Find(ALIAS_BASE + key) == key);
	}
}

// the slot array comes from the allocator passed, and every byte goes back to it.
TEST_CASE("FlatMapTakesItsSlotsFromTheAllocatorPassed")
{
	core::AllocationTracker tracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "flat map",
		.m_GuardSize = 16,
	};

	{
		core::FlatMap<u64, u32> map(core::TrackingAllocator(tracker));
		// an empty map holds no slots; a debug STL may still allocate a container proxy, so compare with this baseline
		const u64 baseline = core::GetAllocationStats(tracker).m_AllocationCount;
		map.Reserve(100);
		const core::AllocationStats reserved = core::GetAllocationStats(tracker);
		CHECK(reserved.m_AllocationCount > baseline);

		for (u64 key = 0; key < 100; ++key)
		{
			map.FindOrInsert(key) = static_cast<u32>(key);
		}

		// Reserve covered it: no regrowth
		CHECK(core::GetAllocationStats(tracker).m_AllocationCount == reserved.m_AllocationCount);

		CHECK(*map.Find(u64{ 42 }) == 42);

		core::FlatMap<u64, u32> moved = std::move(map);
		CHECK(map.Size() == 0);
		CHECK(*moved.Find(u64{ 7 }) == 7);
		CHECK(core::GetAllocationStats(tracker).m_LiveCount >= 1);
	}

	const core::AllocationStats finished = core::GetAllocationStats(tracker);
	CHECK(finished.m_LiveCount == 0);
	CHECK(finished.m_FreeCount == finished.m_AllocationCount);
	CHECK(core::ReportLeaks(tracker, false) == 0);
	CHECK(core::CheckGuards(tracker) == 0);
}

TEST_CASE("FlatMapWithoutAnAllocatorStillWorks")
{
	core::FlatMap<u64, u32> map; // core::HeapAllocator()

	for (u64 key = 0; key < 1000; ++key)
	{
		map.FindOrInsert(key) = static_cast<u32>(key + 1);
	}

	CHECK(map.Size() == 1000);
	CHECK(*map.Find(u64{ 999 }) == 1000);
}
