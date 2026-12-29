// Source/Core/Bench/RadixSortBench.cpp
// Not a CTest test: core::RadixSortLsb (8-bit digits) against an 11-bit digit LSD radix sort and std::stable_sort.
//
// Input:
//   - The keys are 64-bit, laid out like the draw-item keys of the culling pass.
//   - That layout is pass, pipeline, mesh, lod, material, depth.
//   - Each key has a 32-bit payload.
//
// The 11-bit sort:
//   - RadixSortLsb takes its digit through the callback and fixes the digit width at 8 bits.
//   - So the 11-bit sort is a local copy of the pass the renderer's culling code runs (Render/Cull.cpp, SortDrawItems).
//   - It is kept here as the measuring stick. It is not shared code.
//
// Results:
//   - Both radix sorts are stable and skip a digit every key shares.
//   - So their results must be identical, which the benchmark checks.
//   - It prints the median time per size.
//
// Usage:
//   - Run the Release build: EngineCoreRadixSortBench [repeats].

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <utility>
#include <vector>

#include "Core/RadixSort.h"

namespace
{
	constexpr u32 DEFAULT_REPEATS = 15; // timed runs per size; the median is printed
	constexpr u32 ITEM_COUNTS[] = { 10000, 100000, 1000000 }; // visible instances: a small scene up to a crowded one
	constexpr u32 RANDOM_SEED = 4242;

	// Key layout of the draw items, least significant field first (bit widths from Render/Cull.h).
	constexpr u32 KEY_BITS_DEPTH = 22;
	constexpr u32 KEY_BITS_MATERIAL = 16;
	constexpr u32 KEY_BITS_LOD = 2;
	constexpr u32 KEY_BITS_MESH = 12;
	constexpr u32 KEY_BITS_PIPELINE = 8;
	constexpr u32 KEY_SHIFT_MATERIAL = KEY_BITS_DEPTH;
	constexpr u32 KEY_SHIFT_LOD = KEY_SHIFT_MATERIAL + KEY_BITS_MATERIAL;
	constexpr u32 KEY_SHIFT_MESH = KEY_SHIFT_LOD + KEY_BITS_LOD;
	constexpr u32 KEY_SHIFT_PIPELINE = KEY_SHIFT_MESH + KEY_BITS_MESH;
	constexpr u32 KEY_SHIFT_PASS = KEY_SHIFT_PIPELINE + KEY_BITS_PIPELINE;

	// How many distinct values each field takes in a typical frame: few passes, pipelines and meshes, many depths.
	constexpr u32 PASS_VALUES = 2;
	constexpr u32 PIPELINE_VALUES = 16;
	constexpr u32 MESH_VALUES = 200;
	constexpr u32 LOD_VALUES = 4;
	constexpr u32 MATERIAL_VALUES = 64;

	constexpr u32 BITS_PER_BYTE = 8;
	constexpr u32 KEY_BYTES = sizeof(u64);
	constexpr u32 KEY_BITS = 64;
	constexpr u32 WIDE_DIGIT_BITS = 11;
	constexpr u32 WIDE_DIGIT_COUNT = 1u << WIDE_DIGIT_BITS;
	constexpr u32 WIDE_PASS_COUNT = (KEY_BITS + WIDE_DIGIT_BITS - 1) / WIDE_DIGIT_BITS;

	struct SortItem
	{
		u64 m_Key = 0;
		u32 m_Row = 0;
	};

	volatile u64 g_Sink = 0; // keeps the sorted results alive

	u8 ByteOf(const SortItem& item, u32 byte)
	{
		return static_cast<u8>(item.m_Key >> (byte * BITS_PER_BYTE));
	}

	std::vector<SortItem> MakeItems(u32 count)
	{
		std::mt19937_64 random(RANDOM_SEED);
		const u64 depthMask = (u64{ 1 } << KEY_BITS_DEPTH) - 1;
		std::vector<SortItem> items(count);

		for (u32 i = 0; i < count; ++i)
		{
			const u64 pass = random() % PASS_VALUES;
			const u64 pipeline = random() % PIPELINE_VALUES;
			const u64 mesh = random() % MESH_VALUES;
			const u64 lod = random() % LOD_VALUES;
			const u64 material = random() % MATERIAL_VALUES;
			const u64 depth = random() & depthMask;
			items[i].m_Key = (pass << KEY_SHIFT_PASS) | (pipeline << KEY_SHIFT_PIPELINE) | (mesh << KEY_SHIFT_MESH) |
				(lod << KEY_SHIFT_LOD) | (material << KEY_SHIFT_MATERIAL) | depth;
			items[i].m_Row = i;
		}

		return items;
	}

	u32 WideDigitOf(u64 key, u32 radixPass)
	{
		return static_cast<u32>((key >> (radixPass * WIDE_DIGIT_BITS)) & (WIDE_DIGIT_COUNT - 1));
	}

	// The 11-bit LSD radix sort of Render/Cull.cpp on caller-owned buffers: histograms of all passes in one scan, a pass
	// whose digit is shared by every key skipped. Returns the buffer that holds the sorted items.
	SortItem* SortWide(SortItem* items, SortItem* scratch, u32 count, std::vector<u32>& histogram)
	{
		histogram.assign(static_cast<size_t>(WIDE_PASS_COUNT) * WIDE_DIGIT_COUNT, 0);

		for (u32 i = 0; i < count; ++i)
		{
			for (u32 radixPass = 0; radixPass < WIDE_PASS_COUNT; ++radixPass)
			{
				++histogram[radixPass * WIDE_DIGIT_COUNT + WideDigitOf(items[i].m_Key, radixPass)];
			}
		}

		SortItem* from = items;
		SortItem* to = scratch;

		for (u32 radixPass = 0; radixPass < WIDE_PASS_COUNT; ++radixPass)
		{
			u32* counts = &histogram[radixPass * WIDE_DIGIT_COUNT];

			if (counts[WideDigitOf(from[0].m_Key, radixPass)] == count)
			{
				continue; // every key has the same digit here: the pass would not move anything
			}

			u32 offset = 0;

			for (u32 digit = 0; digit < WIDE_DIGIT_COUNT; ++digit)
			{
				const u32 itemsWithDigit = counts[digit];
				counts[digit] = offset;
				offset += itemsWithDigit;
			}

			for (u32 i = 0; i < count; ++i)
			{
				to[counts[WideDigitOf(from[i].m_Key, radixPass)]++] = from[i];
			}

			std::swap(from, to);
		}

		return from;
	}

	// Median of `repeats` runs: each run restores the unsorted input first (not timed), then times `sort`.
	template <typename Sort>
	f64 MedianMilliseconds(u32 repeats, const std::vector<SortItem>& input, std::vector<SortItem>& items, Sort sort)
	{
		std::vector<f64> samples;

		for (u32 repeat = 0; repeat < repeats; ++repeat)
		{
			items = input;
			const auto start = std::chrono::steady_clock::now();
			sort();
			samples.push_back(std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count());
		}

		std::sort(samples.begin(), samples.end());

		return samples[samples.size() / 2];
	}

	bool IsSameOrder(const SortItem* a, const SortItem* b, u32 count)
	{
		for (u32 i = 0; i < count; ++i)
		{
			if (a[i].m_Key != b[i].m_Key || a[i].m_Row != b[i].m_Row)
			{
				return false;
			}
		}

		return true;
	}

	// Sorts one size with every method; returns false when the radix sorts disagree or the order is wrong.
	bool RunSize(u32 count, u32 repeats)
	{
		const std::vector<SortItem> input = MakeItems(count);
		std::vector<SortItem> items;
		std::vector<SortItem> scratch(count);
		std::vector<u32> histogram;
		const SortItem* narrowResult = nullptr;
		const SortItem* wideResult = nullptr;

		const f64 narrowMs = MedianMilliseconds
		(
			repeats,
			input,
			items,
			[&]
			{
				SortItem* sorted = core::RadixSortLsb(items.data(), scratch.data(), count, 0, KEY_BYTES, ByteOf);
				g_Sink = g_Sink + sorted[count / 2].m_Key;
				narrowResult = sorted;
			}
		);

		// The sorted copy is kept for the comparison below: later runs overwrite `items` and `scratch`.
		const std::vector<SortItem> narrowSorted(narrowResult, narrowResult + count);

		const f64 wideMs = MedianMilliseconds
		(
			repeats,
			input,
			items,
			[&]
			{
				SortItem* sorted = SortWide(items.data(), scratch.data(), count, histogram);
				g_Sink = g_Sink + sorted[count / 2].m_Key;
				wideResult = sorted;
			}
		);

		const bool isSame = IsSameOrder(narrowSorted.data(), wideResult, count);

		const f64 stableMs = MedianMilliseconds
		(
			repeats,
			input,
			items,
			[&]
			{
				std::stable_sort
				(
					items.begin(),
					items.end(),
					[](const SortItem& a, const SortItem& b)
					{
						return a.m_Key < b.m_Key;
					}
				);

				g_Sink = g_Sink + items[count / 2].m_Key;
			}
		);

		const bool isStableSame = IsSameOrder(narrowSorted.data(), items.data(), count);

		std::printf("%10u %16.3f %17.3f %16.3f %8.2f\n", count, narrowMs, wideMs, stableMs, narrowMs / wideMs);

		return isSame && isStableSame;
	}
} // namespace

int main(int argc, char** argv)
{
	const u32 repeats = argc > 1 ? static_cast<u32>(std::strtoul(argv[1], nullptr, 10)) : DEFAULT_REPEATS;

	if (repeats == 0)
	{
		std::printf("Usage: EngineCoreRadixSortBench [repeats]\n");

		return 1;
	}

	std::printf("repeats %u; keys laid out like draw items, 64-bit key + 32-bit row (16 bytes), median ms\n", repeats);
	std::printf("%10s %16s %17s %16s %8s\n", "items", "RadixSortLsb 8b", "local 11-bit", "std::stable_sort", "8b/11b");

	bool isOk = true;

	for (const u32 count : ITEM_COUNTS)
	{
		const bool isSizeOk = RunSize(count, repeats);
		isOk = isSizeOk && isOk;
	}

	if (!isOk)
	{
		std::printf("the sorted orders differ\n");

		return 1;
	}

	return 0;
}
