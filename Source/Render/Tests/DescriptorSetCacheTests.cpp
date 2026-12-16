// Source/Render/Tests/DescriptorSetCacheTests.cpp
// The table of the descriptor-set cache (DescriptorSetCache.h): it stays at its capacity however many sets are asked for,
// gives up the set unused longest but never one of the open frame, takes no new storage, agrees with a plain list through
// adds, finds and removals, and drops every row of the destroyed resources in one sweep.
#include "doctest/doctest.h"

#include "Render/DescriptorSetCache.h"

using namespace render;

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

	DescriptorSetKey MakeKey(u32 setLayout, u64 resource)
	{
		DescriptorSetKey key;
		key.m_SetLayout = setLayout;
		key.m_ResourceCount = 1;
		key.m_Resources[0] = resource;

		return key;
	}

	DescriptorSetKey MakePairKey(u64 first, u64 second)
	{
		DescriptorSetKey key = MakeKey(0, first);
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
	DescriptorSetCache cache;
	CreateDescriptorSetCache(cache, CAPACITY);
	const CachedSetRow* rows = cache.m_Rows.data();
	const u32* buckets = cache.m_Buckets.data();
	const u32* freeRows = cache.m_FreeCachedSets.data();
	u32 uncachedCount = 0;
	u32 largestCount = 0;

	for (u32 i = 0; i < DISTINCT_SET_COUNT; ++i)
	{
		const u64 frame = 1 + i / SETS_PER_FRAME;
		const DescriptorSetKey key = MakeKey(0, i);
		REQUIRE(FindCachedSet(cache, key, frame) == NO_CACHED_SET);

		// What the backend does on a miss.
		if (cache.m_FreeCachedSets.empty() && EvictOldestCachedSet(cache, frame - 1) == NO_CACHED_SET)
		{
			++uncachedCount;
			continue;
		}

		const u32 row = AddCachedSet(cache, key, frame);
		REQUIRE(row < CAPACITY);
		REQUIRE(FindCachedSet(cache, key, frame) == row);
		largestCount = GetCachedSetCount(cache) > largestCount ? GetCachedSetCount(cache) : largestCount;
	}

	CHECK(largestCount == CAPACITY);
	CHECK(GetCachedSetCount(cache) == CAPACITY);
	// Every frame fills the table once; its other sets find no row they may take.
	CHECK(uncachedCount == DISTINCT_SET_COUNT / SETS_PER_FRAME * (SETS_PER_FRAME - CAPACITY));
	CHECK(cache.m_Rows.data() == rows);
	CHECK(cache.m_Buckets.data() == buckets);
	CHECK(cache.m_FreeCachedSets.data() == freeRows);
}

TEST_CASE("DescriptorSetCacheGivesUpTheSetUnusedLongestButNoneOfTheOpenFrame")
{
	DescriptorSetCache cache;
	CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	CHECK(EvictOldestCachedSet(cache, 0) == NO_CACHED_SET); // empty

	u32 rows[SMALL_CAPACITY] = {};

	for (u32 i = 0; i < SMALL_CAPACITY; ++i)
	{
		rows[i] = AddCachedSet(cache, MakeKey(0, i), 1);
	}

	CHECK(EvictOldestCachedSet(cache, 0) == NO_CACHED_SET);
	CHECK(AddCachedSet(cache, MakeKey(0, SMALL_CAPACITY), 1) == NO_CACHED_SET);
	CHECK(GetCachedSetCount(cache) == SMALL_CAPACITY);

	// Frame 2 uses sets 2 and 0, in that order: 1 and then 3 have gone unused longest.
	CHECK(FindCachedSet(cache, MakeKey(0, 2), 2) == rows[2]);
	CHECK(FindCachedSet(cache, MakeKey(0, 0), 2) == rows[0]);
	CHECK(EvictOldestCachedSet(cache, 1) == rows[1]);
	CHECK(EvictOldestCachedSet(cache, 1) == rows[3]);
	CHECK(EvictOldestCachedSet(cache, 1) == NO_CACHED_SET);
	CHECK(FindCachedSet(cache, MakeKey(0, 1), 2) == NO_CACHED_SET);
	CHECK(FindCachedSet(cache, MakeKey(0, 3), 2) == NO_CACHED_SET);

	// A later frame may take them, the one used first before the other.
	CHECK(EvictOldestCachedSet(cache, 2) == rows[2]);
	CHECK(EvictOldestCachedSet(cache, 2) == rows[0]);
	CHECK(GetCachedSetCount(cache) == 0);
}

TEST_CASE("DescriptorSetCacheKeepsRowsOfFramesStillInFlight")
{
	DescriptorSetCache cache;
	CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	// Frames 1 and 2 each use two sets; frame 3 is recording. Only frame 1 has completed.
	const u32 first = AddCachedSet(cache, MakeKey(0, 0), 1);
	const u32 second = AddCachedSet(cache, MakeKey(0, 1), 1);
	const u32 third = AddCachedSet(cache, MakeKey(0, 2), 2);
	const u32 fourth = AddCachedSet(cache, MakeKey(0, 3), 2);
	CHECK(EvictOldestCachedSet(cache, 0) == NO_CACHED_SET); // nothing has completed
	CHECK(EvictOldestCachedSet(cache, 1) == first);
	CHECK(EvictOldestCachedSet(cache, 1) == second);
	// Frame 2 is still on the GPU: its rows stay, and the row is not freed behind its back.
	CHECK(EvictOldestCachedSet(cache, 1) == NO_CACHED_SET);
	CHECK(GetCachedSetCount(cache) == 2);
	// A row bound again by frame 3 is younger than the completed frame 2 and stays too.
	CHECK(FindCachedSet(cache, MakeKey(0, 2), 3) == third);
	CHECK(EvictOldestCachedSet(cache, 2) == fourth);
	CHECK(EvictOldestCachedSet(cache, 2) == NO_CACHED_SET);
	CHECK(FindCachedSet(cache, MakeKey(0, 2), 3) == third);
}

TEST_CASE("DescriptorSetCacheTellsKeysApartByLayoutAndResourceCount")
{
	DescriptorSetCache cache;
	CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	const DescriptorSetKey one = MakeKey(0, 7);
	const DescriptorSetKey otherLayout = MakeKey(1, 7);
	DescriptorSetKey longer = one;
	longer.m_ResourceCount = 2; // the second word is 0
	const u32 row = AddCachedSet(cache, one, 1);
	CHECK(FindCachedSet(cache, otherLayout, 1) == NO_CACHED_SET);
	CHECK(FindCachedSet(cache, longer, 1) == NO_CACHED_SET);
	const u32 otherRow = AddCachedSet(cache, otherLayout, 1);
	const u32 longerRow = AddCachedSet(cache, longer, 1);
	CHECK(FindCachedSet(cache, one, 1) == row);
	CHECK(FindCachedSet(cache, otherLayout, 1) == otherRow);
	CHECK(FindCachedSet(cache, longer, 1) == longerRow);

	RemoveCachedSet(cache, row);
	RemoveCachedSet(cache, row); // nothing the second time
	CHECK(GetCachedSetCount(cache) == 2);
	CHECK(FindCachedSet(cache, one, 1) == NO_CACHED_SET);
	CHECK(FindCachedSet(cache, otherLayout, 1) == otherRow);
}

TEST_CASE("DescriptorSetCacheAgreesWithAPlainListThroughAddsAndRemovals")
{
	DescriptorSetCache cache;
	CreateDescriptorSetCache(cache, MODEL_CAPACITY);
	// The model: per key its row (NO_CACHED_SET: not cached) and the step that used it last.
	u32 rowOfKey[MODEL_KEY_COUNT];
	u64 lastUseOfKey[MODEL_KEY_COUNT] = {};

	for (u32& row : rowOfKey)
	{
		row = NO_CACHED_SET;
	}

	u32 random = 1;

	for (u64 step = 1; step <= MODEL_STEP_COUNT; ++step)
	{
		const u32 key = NextRandom(random) % MODEL_KEY_COUNT;
		const bool shouldRemove = (NextRandom(random) & 3) == 0;

		if (rowOfKey[key] != NO_CACHED_SET && shouldRemove)
		{
			RemoveCachedSet(cache, rowOfKey[key]);
			rowOfKey[key] = NO_CACHED_SET;
		}
		else if (rowOfKey[key] != NO_CACHED_SET)
		{
			REQUIRE(FindCachedSet(cache, MakeKey(0, key), step) == rowOfKey[key]);
			lastUseOfKey[key] = step;
		}
		else
		{
			if (cache.m_FreeCachedSets.empty())
			{
				u32 oldestKey = MODEL_KEY_COUNT;

				for (u32 other = 0; other < MODEL_KEY_COUNT; ++other)
				{
					if (rowOfKey[other] != NO_CACHED_SET &&
						(oldestKey == MODEL_KEY_COUNT ||
							lastUseOfKey[other] < lastUseOfKey[oldestKey]))
					{
						oldestKey = other;
					}
				}

				REQUIRE(EvictOldestCachedSet(cache, step - 1) == rowOfKey[oldestKey]);
				rowOfKey[oldestKey] = NO_CACHED_SET;
			}

			rowOfKey[key] = AddCachedSet(cache, MakeKey(0, key), step);
			REQUIRE(rowOfKey[key] != NO_CACHED_SET);
			lastUseOfKey[key] = step;
		}

		// Every key is found where the model has it. On a copy: a lookup moves a set to the newest end.
		DescriptorSetCache copy = cache;
		u32 cachedCount = 0;

		for (u32 other = 0; other < MODEL_KEY_COUNT; ++other)
		{
			REQUIRE(FindCachedSet(copy, MakeKey(0, other), step) == rowOfKey[other]);
			cachedCount += rowOfKey[other] != NO_CACHED_SET ? 1u : 0u;
		}

		REQUIRE(GetCachedSetCount(cache) == cachedCount);
	}
}

TEST_CASE("DescriptorSetCacheDropsEveryRowOfTheRetiredResourcesInOneSweep")
{
	DescriptorSetCache cache;
	CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	const DescriptorSetKey first = MakePairKey(1, 2);
	const DescriptorSetKey second = MakePairKey(2, 3);
	const DescriptorSetKey third = MakePairKey(3, 4);
	const DescriptorSetKey fourth = MakeKey(0, 5);
	const u32 firstRow = AddCachedSet(cache, first, 1);
	const u32 secondRow = AddCachedSet(cache, second, 1);
	const u32 thirdRow = AddCachedSet(cache, third, 1);
	const u32 fourthRow = AddCachedSet(cache, fourth, 1);

	CHECK_FALSE(RetireCachedResource(cache, 5));
	CHECK_FALSE(RetireCachedResource(cache, 2));
	CHECK_FALSE(RetireCachedResource(cache, 6)); // no row names it
	CHECK(GetCachedSetCount(cache) == SMALL_CAPACITY); // nothing leaves before the sweep
	// The sweep takes rows of the open frame too: their resources are gone.
	SweepRetiredResources(cache);
	REQUIRE(cache.m_SweptRows.size() == 3);
	CHECK(cache.m_SweptRows[0] == firstRow);
	CHECK(cache.m_SweptRows[1] == secondRow);
	CHECK(cache.m_SweptRows[2] == fourthRow);
	CHECK(cache.m_RetiredResources.empty());
	CHECK(GetCachedSetCount(cache) == 1);
	CHECK(FindCachedSet(cache, first, 1) == NO_CACHED_SET);
	CHECK(FindCachedSet(cache, second, 1) == NO_CACHED_SET);
	CHECK(FindCachedSet(cache, fourth, 1) == NO_CACHED_SET);
	CHECK(FindCachedSet(cache, third, 1) == thirdRow);

	SweepRetiredResources(cache); // nothing listed
	CHECK(cache.m_SweptRows.empty());
	CHECK(GetCachedSetCount(cache) == 1);
}

TEST_CASE("DescriptorSetCacheNeverFindsTheSetOfADestroyedResourceAgain")
{
	DescriptorSetCache cache;
	CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	const DescriptorSetKey old = MakeKey(0, PackedHandle(7, 1));
	// the same slot, the next resource
	const DescriptorSetKey reused = MakeKey(0, PackedHandle(7, 2));

	AddCachedSet(cache, old, 1);
	CHECK(FindCachedSet(cache, reused, 1) == NO_CACHED_SET);

	RetireCachedResource(cache, PackedHandle(7, 1));
	SweepRetiredResources(cache);
	CHECK(FindCachedSet(cache, old, 1) == NO_CACHED_SET);
	CHECK(FindCachedSet(cache, reused, 1) == NO_CACHED_SET);
	CHECK(GetCachedSetCount(cache) == 0);
}

TEST_CASE("DescriptorSetCacheAsksForASweepWhenTheRetiredListIsFull")
{
	DescriptorSetCache cache;
	CreateDescriptorSetCache(cache, SMALL_CAPACITY);
	const u64* retired = cache.m_RetiredResources.data();
	AddCachedSet(cache, MakeKey(0, 1), 1);

	for (u32 round = 0; round < 2; ++round)
	{
		for (u32 i = 1; i < RETIRED_RESOURCE_CAPACITY; ++i)
		{
			REQUIRE_FALSE(RetireCachedResource(cache, i));
		}

		CHECK(RetireCachedResource(cache, RETIRED_RESOURCE_CAPACITY));
		SweepRetiredResources(cache);
		CHECK(cache.m_RetiredResources.empty());
	}

	CHECK(GetCachedSetCount(cache) == 0);
	CHECK(cache.m_RetiredResources.data() == retired);
}
