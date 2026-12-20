// Source/Core/Tests/FlatMapTests.cpp
// Adversarial coverage for collisions, ownership and refused capacity requests.

#include <unordered_map>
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

	// A seeded operation stream compared step by step with std::unordered_map as the reference.
	template <typename MapType>
	void RunReferenceStream(u64 seed)
	{
		constexpr u32 OPERATION_COUNT = 20000;
		// few keys against many operations: repeated inserts, growth across several thresholds and many hits
		constexpr u32 KEY_RANGE = 700;
		constexpr u32 RESERVE_RANGE = 1500;
		// the 64-bit linear congruential generator constants of Knuth's MMIX
		constexpr u64 GENERATOR_MULTIPLIER = 6364136223846793005ull;
		constexpr u64 GENERATOR_INCREMENT = 1442695040888963407ull;
		constexpr u32 GENERATOR_SHIFT = 33;
		// cumulative percentages of the operation mix
		constexpr u32 INSERT_UNTIL = 55;
		constexpr u32 FIND_UNTIL = 80;
		constexpr u32 RESERVE_UNTIL = 86;
		constexpr u32 CLEAR_UNTIL = 88;
		constexpr u32 COPY_UNTIL = 94;

		u64 state = seed;
		auto next = [&state]()
		{
			state = state * GENERATOR_MULTIPLIER + GENERATOR_INCREMENT;

			return static_cast<u32>(state >> GENERATOR_SHIFT);
		};

		MapType map;
		std::unordered_map<u32, u32> reference;

		for (u32 step = 0; step < OPERATION_COUNT; ++step)
		{
			const u32 operation = next() % 100;
			const u32 key = next() % KEY_RANGE;

			if (operation < INSERT_UNTIL)
			{
				const u32 value = next();
				bool isNew = false;
				map.FindOrInsert(key, isNew) = value;
				CHECK(isNew == (reference.find(key) == reference.end()));
				reference[key] = value;
			}
			else if (operation < FIND_UNTIL)
			{
				const auto expected = reference.find(key);
				const u32* found = map.Find(key);
				REQUIRE((found != nullptr) == (expected != reference.end()));

				if (found)
				{
					CHECK(*found == expected->second);
				}
			}
			else if (operation < RESERVE_UNTIL)
			{
				map.Reserve(next() % RESERVE_RANGE);
			}
			else if (operation < CLEAR_UNTIL)
			{
				map.Clear();
				reference.clear();
			}
			else if (operation < COPY_UNTIL)
			{
				// a copy is independent: a write to the original afterwards must not show in the copy
				MapType copy(map);
				const u64 sizeAtCopy = copy.Size();
				const u32* heldBefore = copy.Find(key);
				const bool hadKey = heldBefore != nullptr;
				const u32 valueBefore = hadKey ? *heldBefore : 0;
				map.FindOrInsert(key) = 0;
				reference[key] = 0;
				CHECK(copy.Size() == sizeAtCopy);
				const u32* heldAfter = copy.Find(key);
				CHECK((heldAfter != nullptr) == hadKey);

				if (hadKey && heldAfter != nullptr)
				{
					CHECK(*heldAfter == valueBefore);
				}
			}
			else
			{
				MapType moved(std::move(map));
				map = std::move(moved);
			}

			REQUIRE(map.Size() == reference.size());
		}

		u64 visited = 0;
		map.ForEach
		(
			[&](u32 key, u32 value)
			{
				const auto expected = reference.find(key);
				REQUIRE(expected != reference.end());
				CHECK(expected->second == value);
				++visited;
			}
		);

		CHECK(visited == reference.size());
	}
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

TEST_CASE("FlatMapMoveAssignedToItselfStaysValid")
{
	Map map;
	map.FindOrInsert(3u) = 30;
	map.FindOrInsert(4u) = 40;
	// reached through a reference so the compiler does not warn about a self-move
	Map& alias = map;
	map = std::move(alias);
	CHECK(map.Size() == 2);
	REQUIRE(map.Find(3u) != nullptr);
	CHECK(*map.Find(3u) == 30);
	REQUIRE(map.Find(4u) != nullptr);
	CHECK(*map.Find(4u) == 40);
	map.FindOrInsert(5u) = 50;
	CHECK(map.Size() == 3);
	CHECK(*map.Find(5u) == 50);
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

TEST_CASE("FlatMapMatchesAReferenceMapOverASeededOperationStream")
{
	constexpr u64 FIRST_SEED = 1;
	constexpr u64 SECOND_SEED = 987654321;
	RunReferenceStream<core::FlatMap<u32, u32>>(FIRST_SEED);
	RunReferenceStream<core::FlatMap<u32, u32>>(SECOND_SEED);
	RunReferenceStream<Map>(FIRST_SEED); // every key collides: the longest probe runs
}
