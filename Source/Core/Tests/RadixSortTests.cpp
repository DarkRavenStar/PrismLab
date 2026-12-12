// Source/Core/Tests/RadixSortTests.cpp
// RadixSortLsb: the same order as std::stable_sort by the same key bytes, for random keys, partial byte ranges, keys that
// share every byte (no pass runs) and short lists.
#include <algorithm>
#include <random>
#include <vector>

#include "doctest/doctest.h"

#include "Core/RadixSort.h"

using namespace core;

namespace
{
	constexpr u32 BITS_PER_BYTE = 8;
	constexpr u32 RANDOM_SEED = 1234;

	u8 ByteOf(u64 value, u32 byte)
	{
		return static_cast<u8>(value >> (byte * BITS_PER_BYTE));
	}

	// The key bytes [firstByte, firstByte + byteCount) of `value` as one number.
	u64 KeyOf(u64 value, u32 firstByte, u32 byteCount)
	{
		const u64 shifted = value >> (firstByte * BITS_PER_BYTE);

		return byteCount >= sizeof(u64) ? shifted
										: shifted & ((u64{ 1 } << (byteCount * BITS_PER_BYTE)) - 1);
	}

	// Radix sorts a copy of `values` and checks it against std::stable_sort by the same key.
	void CheckMatchesStableSort(const std::vector<u64>& values, u32 firstByte, u32 byteCount)
	{
		std::vector<u64> items = values;
		std::vector<u64> scratch(values.size());
		const u64* sorted = RadixSortLsb
		(
			items.data(),
			scratch.data(),
			static_cast<u32>(items.size()),
			firstByte,
			byteCount,
			ByteOf
		);

		std::vector<u64> expected = values;
		std::stable_sort
		(
			expected.begin(),
			expected.end(),
			[&](u64 a, u64 b)
			{
				return KeyOf(a, firstByte, byteCount) < KeyOf(b, firstByte, byteCount);
			}
		);

		CHECK(std::equal(expected.begin(), expected.end(), sorted));
	}
} // namespace

TEST_CASE("RadixSortLsbMatchesStableSortOnRandomKeys")
{
	std::mt19937_64 random(RANDOM_SEED);

	for (const u32 count : { 0u, 1u, 2u, 3u, 255u, 256u, 257u, 5000u })
	{
		std::vector<u64> values(count);

		for (u64& value : values)
		{
			value = random();
		}

		CheckMatchesStableSort(values, 0, 8);
		// the high half only: the low half rides along, ties keep input order
		CheckMatchesStableSort(values, 4, 4);

		CheckMatchesStableSort(values, 1, 2);
	}
}

TEST_CASE("RadixSortLsbKeepsInputOrderOfEqualKeys")
{
	// Few distinct keys in the high byte, the input position in the low bytes: the sort by the high byte alone must leave every
	// run of equal keys in ascending position.
	constexpr u32 COUNT = 3000;
	constexpr u32 DISTINCT_KEYS = 5;
	std::mt19937 random(RANDOM_SEED);
	std::vector<u64> values(COUNT);

	for (u32 i = 0; i < COUNT; ++i)
	{
		values[i] = (static_cast<u64>(random() % DISTINCT_KEYS) << 56) | i;
	}

	CheckMatchesStableSort(values, 7, 1);
}

TEST_CASE("RadixSortLsbSkipsBytesEveryKeyShares")
{
	// Every key has the same bytes: no pass runs and the items stay where they are.
	std::vector<u64> items(100, 0x1122334455667788ull);
	std::vector<u64> scratch(items.size());
	CHECK
	(
		RadixSortLsb(items.data(), scratch.data(), static_cast<u32>(items.size()), 0, 8, ByteOf) ==
		items.data()
	);

	// One varying byte: exactly one pass runs, so the result is in the scratch buffer.
	std::vector<u64> oneByte = { 0x0300, 0x0100, 0x0200 };
	std::vector<u64> oneByteScratch(oneByte.size());
	const u64* sorted = RadixSortLsb(oneByte.data(), oneByteScratch.data(), 3, 0, 8, ByteOf);

	CHECK(sorted == oneByteScratch.data());
	CHECK((sorted[0] == 0x0100 && sorted[1] == 0x0200 && sorted[2] == 0x0300));
}

TEST_CASE("RadixSortLsbRefusesKeysWiderThanItsHistograms")
{
	std::vector<u64> items = { 2, 1 };
	std::vector<u64> scratch(items.size());
	CHECK
	(
		RadixSortLsb(items.data(), scratch.data(), 2, 0, RADIX_MAX_KEY_BYTES + 1, ByteOf) ==
		items.data()
	);

	CHECK((items[0] == 2 && items[1] == 1));
}
