// Adversarial coverage for collisions, ownership and refused capacity requests.

#include <utility>

#include "doctest/doctest.h"

#include "Core/FlatMap.h"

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
}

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
