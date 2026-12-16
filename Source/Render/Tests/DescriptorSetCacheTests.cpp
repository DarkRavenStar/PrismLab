// Source/Render/Tests/DescriptorSetCacheTests.cpp
// The table of the descriptor-set cache (DescriptorSetCache.h): it stays at its capacity however many sets are asked for,
// gives up the set unused longest but never one of the open frame, takes no new storage, agrees with a plain list through
// adds, finds and removals, and drops every row of the destroyed resources in one sweep.

#include "doctest/doctest.h"

#include "Render/DescriptorSetCache.h"


namespace
{
	constexpr u32 SMALL_CAPACITY = 4;
	constexpr u32 CAPACITY = 64;
	constexpr u32 DISTINCT_SET_COUNT = 10000;
	constexpr u32 SETS_PER_FRAME = 100; // more than the table holds
	constexpr u32 MODEL_CAPACITY = 16;
	constexpr u32 MODEL_KEY_COUNT = 40; // more keys than rows
	constexpr u32 MODEL_STEP_COUNT = 4000;
	// A linear congruential generator (Numerical Recipes), so every run takes the same steps.
	constexpr u32 RANDOM_MULTIPLIER = 1664525u;
	constexpr u32 RANDOM_INCREMENT = 1013904223u;

	render::DescriptorSetKey MakeKey(u32 setLayout, u64 resource)
	{
		render::DescriptorSetKey key;
		key.m_SetLayout = setLayout;
		key.m_ResourceCount = 1;
		key.m_Resources[0] = resource;

		return key;
	}

	render::DescriptorSetKey MakePairKey(u64 first, u64 second)
	{
		render::DescriptorSetKey key = MakeKey(0, first);
		key.m_ResourceCount = 2;
		key.m_Resources[1] = second;

		return key;
	}

	// A resource word as the backend packs a handle: the generation above the slot index.
	u64 PackedHandle(u32 index, u32 generation)
	{
		return (static_cast<u64>(generation) << 32) | index;
	}

	u32 NextRandom(u32& state)
	{
		state = state * RANDOM_MULTIPLIER + RANDOM_INCREMENT;

		return state >> 16; // the high bits are the better ones
	}
} // namespace

TEST_CASE("DescriptorSetCacheStaysAtItsCapacityOverManyDistinctSets")
{
	render::DescriptorSetCache cache;
	render::CreateDescriptorSetCache(cache, CAPACITY);
	const render::CachedSetRow* rows = cache.m_Rows.data();
	const u32* buckets = cache.m_Buckets.data();
	const u32* freeRows = cache.m_FreeCachedSets.data();
	u32 uncachedCount = 0;
	u32 largestCount = 0;

	for (u32 i = 0; i < DISTINCT_SET_COUNT; ++i)
	{
		const u64 frame = 1 + i / SETS_PER_FRAME;
		const render::DescriptorSetKey key = MakeKey(0, i);
		REQUIRE(render::FindCachedSet(cache, key, frame) == render::NO_CACHED_SET);

		// What the backend does on a miss.
		if (cache.m_FreeCachedSets.empty() && render::EvictOldestCachedSet(cache, frame - 1) == render::NO_CACHED_SET)
		{
			++uncachedCount;
			continue;
		}

		const u32 row = render::AddCachedSet(cache, key, frame);
		REQUIRE(row < CAPACITY);
		REQUIRE(render::FindCachedSet(cache, key, frame) == row);
		largestCount = render::GetCachedSetCount(cache) > largestCount ? render::GetCachedSetCount(cache) : largestCount;
	}

	CHECK(largestCount == CAPACITY);
	CHECK(render::GetCachedSetCount(cache) == CAPACITY);
	// Every frame fills the table once; its other sets find no row they may take.
	CHECK(uncachedCount == DISTINCT_SET_COUNT / SETS_PER_FRAME * (SETS_PER_FRAME - CAPACITY));
	CHECK(cache.m_Rows.data() == rows);
	CHECK(cache.m_Buckets.data() == buckets);
	CHECK(cache.m_FreeCachedSets.data() == freeRows);
}

TEST_CASE("DescriptorSetCacheGivesUpTheSetUnusedLongestButNoneOfTheOpenFrame")
{
	render::DescriptorSetCache cache;
	render::CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	CHECK(render::EvictOldestCachedSet(cache, 0) == render::NO_CACHED_SET); // empty

	u32 rows[SMALL_CAPACITY] = {};

	for (u32 i = 0; i < SMALL_CAPACITY; ++i)
	{
		rows[i] = render::AddCachedSet(cache, MakeKey(0, i), 1);
	}

	CHECK(render::EvictOldestCachedSet(cache, 0) == render::NO_CACHED_SET);
	CHECK(render::AddCachedSet(cache, MakeKey(0, SMALL_CAPACITY), 1) == render::NO_CACHED_SET);
	CHECK(render::GetCachedSetCount(cache) == SMALL_CAPACITY);

	// Frame 2 uses sets 2 and 0, in that order: 1 and then 3 have gone unused longest.
	CHECK(render::FindCachedSet(cache, MakeKey(0, 2), 2) == rows[2]);
	CHECK(render::FindCachedSet(cache, MakeKey(0, 0), 2) == rows[0]);
	CHECK(render::EvictOldestCachedSet(cache, 1) == rows[1]);
	CHECK(render::EvictOldestCachedSet(cache, 1) == rows[3]);
	CHECK(render::EvictOldestCachedSet(cache, 1) == render::NO_CACHED_SET);
	CHECK(render::FindCachedSet(cache, MakeKey(0, 1), 2) == render::NO_CACHED_SET);
	CHECK(render::FindCachedSet(cache, MakeKey(0, 3), 2) == render::NO_CACHED_SET);

	// A later frame may take them, the one used first before the other.
	CHECK(render::EvictOldestCachedSet(cache, 2) == rows[2]);
	CHECK(render::EvictOldestCachedSet(cache, 2) == rows[0]);
	CHECK(render::GetCachedSetCount(cache) == 0);
}

TEST_CASE("DescriptorSetCacheKeepsRowsOfFramesStillInFlight")
{
	render::DescriptorSetCache cache;
	render::CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	// Frames 1 and 2 each use two sets; frame 3 is recording. Only frame 1 has completed.
	const u32 first = render::AddCachedSet(cache, MakeKey(0, 0), 1);
	const u32 second = render::AddCachedSet(cache, MakeKey(0, 1), 1);
	const u32 third = render::AddCachedSet(cache, MakeKey(0, 2), 2);
	const u32 fourth = render::AddCachedSet(cache, MakeKey(0, 3), 2);
	CHECK(render::EvictOldestCachedSet(cache, 0) == render::NO_CACHED_SET); // nothing has completed
	CHECK(render::EvictOldestCachedSet(cache, 1) == first);
	CHECK(render::EvictOldestCachedSet(cache, 1) == second);
	// Frame 2 is still on the GPU: its rows stay, and the row is not freed behind its back.
	CHECK(render::EvictOldestCachedSet(cache, 1) == render::NO_CACHED_SET);
	CHECK(render::GetCachedSetCount(cache) == 2);
	// A row bound again by frame 3 is younger than the completed frame 2 and stays too.
	CHECK(render::FindCachedSet(cache, MakeKey(0, 2), 3) == third);
	CHECK(render::EvictOldestCachedSet(cache, 2) == fourth);
	CHECK(render::EvictOldestCachedSet(cache, 2) == render::NO_CACHED_SET);
	CHECK(render::FindCachedSet(cache, MakeKey(0, 2), 3) == third);
}

TEST_CASE("DescriptorSetCacheTellsKeysApartByLayoutAndResourceCount")
{
	render::DescriptorSetCache cache;
	render::CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	const render::DescriptorSetKey one = MakeKey(0, 7);
	const render::DescriptorSetKey otherLayout = MakeKey(1, 7);
	render::DescriptorSetKey longer = one;
	longer.m_ResourceCount = 2; // the second word is 0
	const u32 row = render::AddCachedSet(cache, one, 1);
	CHECK(render::FindCachedSet(cache, otherLayout, 1) == render::NO_CACHED_SET);
	CHECK(render::FindCachedSet(cache, longer, 1) == render::NO_CACHED_SET);
	const u32 otherRow = render::AddCachedSet(cache, otherLayout, 1);
	const u32 longerRow = render::AddCachedSet(cache, longer, 1);
	CHECK(render::FindCachedSet(cache, one, 1) == row);
	CHECK(render::FindCachedSet(cache, otherLayout, 1) == otherRow);
	CHECK(render::FindCachedSet(cache, longer, 1) == longerRow);

	render::RemoveCachedSet(cache, row);
	render::RemoveCachedSet(cache, row); // nothing the second time
	CHECK(render::GetCachedSetCount(cache) == 2);
	CHECK(render::FindCachedSet(cache, one, 1) == render::NO_CACHED_SET);
	CHECK(render::FindCachedSet(cache, otherLayout, 1) == otherRow);
}

TEST_CASE("DescriptorSetCacheAgreesWithAPlainListThroughAddsAndRemovals")
{
	render::DescriptorSetCache cache;
	render::CreateDescriptorSetCache(cache, MODEL_CAPACITY);
	// The model: per key its row (NO_CACHED_SET: not cached) and the step that used it last.
	u32 rowOfKey[MODEL_KEY_COUNT];
	u64 lastUseOfKey[MODEL_KEY_COUNT] = {};

	for (u32& row : rowOfKey)
	{
		row = render::NO_CACHED_SET;
	}

	u32 random = 1;

	for (u64 step = 1; step <= MODEL_STEP_COUNT; ++step)
	{
		const u32 key = NextRandom(random) % MODEL_KEY_COUNT;
		const bool shouldRemove = (NextRandom(random) & 3) == 0;

		if (rowOfKey[key] != render::NO_CACHED_SET && shouldRemove)
		{
			render::RemoveCachedSet(cache, rowOfKey[key]);
			rowOfKey[key] = render::NO_CACHED_SET;
		}
		else if (rowOfKey[key] != render::NO_CACHED_SET)
		{
			REQUIRE(render::FindCachedSet(cache, MakeKey(0, key), step) == rowOfKey[key]);
			lastUseOfKey[key] = step;
		}
		else
		{
			if (cache.m_FreeCachedSets.empty())
			{
				u32 oldestKey = MODEL_KEY_COUNT;

				for (u32 other = 0; other < MODEL_KEY_COUNT; ++other)
				{
					if (rowOfKey[other] != render::NO_CACHED_SET &&
						(oldestKey == MODEL_KEY_COUNT ||
							lastUseOfKey[other] < lastUseOfKey[oldestKey]))
					{
						oldestKey = other;
					}
				}

				REQUIRE(render::EvictOldestCachedSet(cache, step - 1) == rowOfKey[oldestKey]);
				rowOfKey[oldestKey] = render::NO_CACHED_SET;
			}

			rowOfKey[key] = render::AddCachedSet(cache, MakeKey(0, key), step);
			REQUIRE(rowOfKey[key] != render::NO_CACHED_SET);
			lastUseOfKey[key] = step;
		}

		// Every key is found where the model has it. On a copy: a lookup moves a set to the newest end.
		render::DescriptorSetCache copy = cache;
		u32 cachedCount = 0;

		for (u32 other = 0; other < MODEL_KEY_COUNT; ++other)
		{
			REQUIRE(render::FindCachedSet(copy, MakeKey(0, other), step) == rowOfKey[other]);
			cachedCount += rowOfKey[other] != render::NO_CACHED_SET ? 1u : 0u;
		}

		REQUIRE(render::GetCachedSetCount(cache) == cachedCount);
	}
}

TEST_CASE("DescriptorSetCacheDropsEveryRowOfTheRetiredResourcesInOneSweep")
{
	render::DescriptorSetCache cache;
	render::CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	const render::DescriptorSetKey first = MakePairKey(1, 2);
	const render::DescriptorSetKey second = MakePairKey(2, 3);
	const render::DescriptorSetKey third = MakePairKey(3, 4);
	const render::DescriptorSetKey fourth = MakeKey(0, 5);
	const u32 firstRow = render::AddCachedSet(cache, first, 1);
	const u32 secondRow = render::AddCachedSet(cache, second, 1);
	const u32 thirdRow = render::AddCachedSet(cache, third, 1);
	const u32 fourthRow = render::AddCachedSet(cache, fourth, 1);

	CHECK_FALSE(render::RetireCachedResource(cache, 5));
	CHECK_FALSE(render::RetireCachedResource(cache, 2));
	CHECK_FALSE(render::RetireCachedResource(cache, 6)); // no row names it
	CHECK(render::GetCachedSetCount(cache) == SMALL_CAPACITY); // nothing leaves before the sweep
	// The sweep takes rows of the open frame too: their resources are gone.
	render::SweepRetiredResources(cache);
	REQUIRE(cache.m_SweptRows.size() == 3);
	CHECK(cache.m_SweptRows[0] == firstRow);
	CHECK(cache.m_SweptRows[1] == secondRow);
	CHECK(cache.m_SweptRows[2] == fourthRow);
	CHECK(cache.m_RetiredResources.empty());
	CHECK(render::GetCachedSetCount(cache) == 1);
	CHECK(render::FindCachedSet(cache, first, 1) == render::NO_CACHED_SET);
	CHECK(render::FindCachedSet(cache, second, 1) == render::NO_CACHED_SET);
	CHECK(render::FindCachedSet(cache, fourth, 1) == render::NO_CACHED_SET);
	CHECK(render::FindCachedSet(cache, third, 1) == thirdRow);

	render::SweepRetiredResources(cache); // nothing listed
	CHECK(cache.m_SweptRows.empty());
	CHECK(render::GetCachedSetCount(cache) == 1);
}

TEST_CASE("DescriptorSetCacheNeverFindsTheSetOfADestroyedResourceAgain")
{
	render::DescriptorSetCache cache;
	render::CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	const render::DescriptorSetKey old = MakeKey(0, PackedHandle(7, 1));
	// the same slot, the next resource
	const render::DescriptorSetKey reused = MakeKey(0, PackedHandle(7, 2));

	render::AddCachedSet(cache, old, 1);
	CHECK(render::FindCachedSet(cache, reused, 1) == render::NO_CACHED_SET);

	render::RetireCachedResource(cache, PackedHandle(7, 1));
	render::SweepRetiredResources(cache);
	CHECK(render::FindCachedSet(cache, old, 1) == render::NO_CACHED_SET);
	CHECK(render::FindCachedSet(cache, reused, 1) == render::NO_CACHED_SET);
	CHECK(render::GetCachedSetCount(cache) == 0);
}

TEST_CASE("DescriptorSetCacheAsksForASweepWhenTheRetiredListIsFull")
{
	render::DescriptorSetCache cache;
	render::CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	const u64* retired = cache.m_RetiredResources.data();
	render::AddCachedSet(cache, MakeKey(0, 1), 1);

	for (u32 round = 0; round < 2; ++round)
	{
		for (u32 i = 1; i < render::RETIRED_RESOURCE_CAPACITY; ++i)
		{
			REQUIRE_FALSE(render::RetireCachedResource(cache, i));
		}

		CHECK(render::RetireCachedResource(cache, render::RETIRED_RESOURCE_CAPACITY));
		render::SweepRetiredResources(cache);
		CHECK(cache.m_RetiredResources.empty());
	}

	CHECK(render::GetCachedSetCount(cache) == 0);
	CHECK(cache.m_RetiredResources.data() == retired);
}
