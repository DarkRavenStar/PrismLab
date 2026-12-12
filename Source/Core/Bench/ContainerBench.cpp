// Source/Core/Bench/ContainerBench.cpp
// Not a CTest test: two container layouts considered for engine::core, measured against what core uses today.
//   1. core::FlatMap<u64, u32> (linear probing, one slot array) against a SwissTable-style map written here: 16 control bytes
//      per group, compared with one SSE2 instruction, a 7-bit hash fragment per slot, triangular probing over groups.
//   2. core::SlotTable (a LIFO free list over 8-byte rows) against a two-level u64 bitset of free slots (a summary word per 64
//      words, then the word: two count-trailing-zeros per allocation, lowest slot first), for allocate / free churn and for
//      visiting the slots in use, which Graph.cpp does with IsSlotInUse over every row.
// Run the Release build: engine_core_container_bench. Results and the decision are in Docs/Benchmarks/Core.md.
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#define CONTAINER_BENCH_HAS_SSE2 1
#endif

#include "Core/Allocator.h"
#include "Core/FlatMap.h"
#include "Core/SlotTable.h"

namespace
{
	constexpr u32 SAMPLE_COUNT = 7;
	constexpr u32 MAP_SIZES[] = { 1000, 64000, 1000000 };
	constexpr u32 TARGET_OPERATIONS = 4000000; // per sample, so small sizes repeat
	constexpr u32 RANDOM_SEED = 99;

	template <typename Work>
	f64 MedianNanosecondsPerOperation(u64 operations, Work work)
	{
		f64 samples[SAMPLE_COUNT] = {};
		for (f64& sample : samples)
		{
			const auto start = std::chrono::steady_clock::now();
			work();
			sample = std::chrono::duration<f64, std::nano>(std::chrono::steady_clock::now() - start)
						 .count() /
				static_cast<f64>(operations);
		}

		std::sort(samples, samples + SAMPLE_COUNT);

		return samples[SAMPLE_COUNT / 2];
	}

	volatile u64 g_Sink = 0;

#if CONTAINER_BENCH_HAS_SSE2
	// ---------------------------------------------------------------------------------------- SwissTable-style map
	constexpr u32 GROUP_WIDTH = 16;
	// 0b10000000: no slot; a full slot holds its 7-bit fragment (0..127)
	constexpr i8 CONTROL_EMPTY = -128;
	constexpr u64 FRAGMENT_BITS = 7;
	constexpr u64 FRAGMENT_MASK = (1u << FRAGMENT_BITS) - 1;
	// grows at a load of 7 / 8, as abseil's flat_hash_map
	constexpr u64 SWISS_LOAD_NUMERATOR = 7;
	constexpr u64 SWISS_LOAD_DENOMINATOR = 8;

	struct SwissMap
	{
		std::vector<i8> m_Control; // one byte per slot
		std::vector<u64> m_Keys;
		std::vector<u32> m_Values;
		u64 m_GroupMask = 0;
		u64 m_Count = 0;
	};

	void InitSwissMap(SwissMap& map, u64 groupCount)
	{
		map.m_Control.assign(groupCount * GROUP_WIDTH, CONTROL_EMPTY);
		map.m_Keys.assign(groupCount * GROUP_WIDTH, 0);
		map.m_Values.assign(groupCount * GROUP_WIDTH, 0);
		map.m_GroupMask = groupCount - 1;
		map.m_Count = 0;
	}

	u32 MatchMask(const i8* group, i8 value)
	{
		const __m128i control = _mm_loadu_si128(reinterpret_cast<const __m128i*>(group));

		return static_cast<u32>(_mm_movemask_epi8(_mm_cmpeq_epi8(control, _mm_set1_epi8(value))));
	}

	const u32* FindSwiss(const SwissMap& map, u64 key)
	{
		if (map.m_Control.empty())
		{
			return nullptr;
		}

		const u64 hash = core::IntegerHash{}(key);
		const i8 fragment = static_cast<i8>(hash & FRAGMENT_MASK);
		u64 group = (hash >> FRAGMENT_BITS) & map.m_GroupMask;
		for (u64 step = 1;; ++step)
		{
			const i8* control = map.m_Control.data() + group * GROUP_WIDTH;
			for (u32 match = MatchMask(control, fragment); match != 0; match &= match - 1)
			{
				const u64 slot = group * GROUP_WIDTH + static_cast<u32>(std::countr_zero(match));
				if (map.m_Keys[slot] == key)
				{
					return &map.m_Values[slot];
				}
			}

			if (MatchMask(control, CONTROL_EMPTY) != 0)
			{
				return nullptr;
			}

			// triangular: visits every group of a power-of-two table
			group = (group + step) & map.m_GroupMask;
		}
	}

	void InsertSwissUnchecked(SwissMap& map, u64 key, u32 value)
	{
		const u64 hash = core::IntegerHash{}(key);
		u64 group = (hash >> FRAGMENT_BITS) & map.m_GroupMask;
		for (u64 step = 1;; ++step)
		{
			const u32 empty = MatchMask(map.m_Control.data() + group * GROUP_WIDTH, CONTROL_EMPTY);
			if (empty != 0)
			{
				const u64 slot = group * GROUP_WIDTH + static_cast<u32>(std::countr_zero(empty));
				map.m_Control[slot] = static_cast<i8>(hash & FRAGMENT_MASK);
				map.m_Keys[slot] = key;
				map.m_Values[slot] = value;
				++map.m_Count;

				return;
			}

			group = (group + step) & map.m_GroupMask;
		}
	}

	void GrowSwiss(SwissMap& map)
	{
		SwissMap old = std::move(map);
		InitSwissMap(map, old.m_Control.empty() ? 1 : (old.m_GroupMask + 1) * 2);
		for (u64 slot = 0; slot < old.m_Control.size(); ++slot)
		{
			if (old.m_Control[slot] != CONTROL_EMPTY)
			{
				InsertSwissUnchecked(map, old.m_Keys[slot], old.m_Values[slot]);
			}
		}
	}

	void ReserveSwiss(SwissMap& map, u64 count)
	{
		u64 groups = 1;
		while (count * SWISS_LOAD_DENOMINATOR >= groups * GROUP_WIDTH * SWISS_LOAD_NUMERATOR)
		{
			groups *= 2;
		}

		InitSwissMap(map, groups);
	}

	u32& FindOrInsertSwiss(SwissMap& map, u64 key)
	{
		if (u32* found = const_cast<u32*>(FindSwiss(map, key)))
		{
			return *found;
		}

		if (map.m_Control.empty() ||
			(map.m_Count + 1) * SWISS_LOAD_DENOMINATOR >=
				map.m_Control.size() * SWISS_LOAD_NUMERATOR)
		{
			GrowSwiss(map);
		}

		InsertSwissUnchecked(map, key, 0);

		return *const_cast<u32*>(FindSwiss(map, key));
	}

	void MeasureMaps()
	{
		std::printf
		(
			"FlatMap<u64, u32> vs SwissTable-style map, ns per operation (median of %u samples)\n",
			SAMPLE_COUNT
		);

		std::printf
		(
			"%10s %12s %12s %12s %12s %12s %12s\n",
			"entries",
			"insert flat",
			"insert swiss",
			"hit flat",
			"hit swiss",
			"miss flat",
			"miss swiss"
		);

		std::mt19937_64 random(RANDOM_SEED);
		for (const u32 size : MAP_SIZES)
		{
			std::vector<u64> keys(size);
			std::vector<u64> misses(size);
			for (u32 i = 0; i < size; ++i)
			{
				keys[i] = random();
				misses[i] = random();
			}

			std::vector<u64> lookups = keys;
			std::shuffle(lookups.begin(), lookups.end(), random);
			const u32 repeats = std::max(1u, TARGET_OPERATIONS / size);
			const u64 operations = static_cast<u64>(repeats) * size;

			const f64 insertFlat = MedianNanosecondsPerOperation
			(
				operations,
				[&]
				{
					for (u32 r = 0; r < repeats; ++r)
					{
						core::FlatMap<u64, u32> map;
						for (u32 i = 0; i < size; ++i)
						{
							map.FindOrInsert(keys[i]) = i;
						}

						g_Sink = g_Sink + map.Size();
					}
				}
			);

			const f64 insertSwiss = MedianNanosecondsPerOperation
			(
				operations,
				[&]
				{
					for (u32 r = 0; r < repeats; ++r)
					{
						SwissMap map;
						for (u32 i = 0; i < size; ++i)
						{
							FindOrInsertSwiss(map, keys[i]) = i;
						}

						g_Sink = g_Sink + map.m_Count;
					}
				}
			);

			core::FlatMap<u64, u32> flat;
			SwissMap swiss;
			for (u32 i = 0; i < size; ++i)
			{
				flat.FindOrInsert(keys[i]) = i;
				FindOrInsertSwiss(swiss, keys[i]) = i;
			}

			const auto lookUp = [&](const std::vector<u64>& queries, auto find)
			{
				return MedianNanosecondsPerOperation
				(
					operations,
					[&]
					{
						u64 sum = 0;
						for (u32 r = 0; r < repeats; ++r)
						{
							for (const u64 key : queries)
							{
								const u32* value = find(key);
								sum += value ? *value : 1;
							}
						}

						g_Sink = g_Sink + sum;
					}
				);
			};

			const auto findFlat = [&](u64 key)
			{
				return flat.Find(key);
			};

			const auto findSwiss = [&](u64 key)
			{
				return FindSwiss(swiss, key);
			};

			std::printf
			(
				"%10u %12.2f %12.2f %12.2f %12.2f %12.2f %12.2f\n",
				size,
				insertFlat,
				insertSwiss,
				lookUp(lookups, findFlat),
				lookUp(lookups, findSwiss),
				lookUp(misses, findFlat),
				lookUp(misses, findSwiss)
			);
		}
	}
#endif

	// ------------------------------------------------------------------------------------ two-level bitset of free slots
	constexpr u32 BITS_PER_WORD = 64;
	constexpr u32 SLOT_CAPACITY = 1u << 20;
	constexpr u32 CHURN_OPERATIONS = 4000000;
	constexpr u32 OCCUPANCY_PERCENTS[] = { 10, 50, 90 };
	constexpr u32 PERCENT = 100;

	// Bit set = slot free. m_Summary bit w set = m_Words[w] has a free slot.
	struct FreeBitset
	{
		std::vector<u64> m_Words;
		std::vector<u64> m_Summary;
	};

	void InitFreeBitset(FreeBitset& bits, u32 capacity)
	{
		const u32 wordCount = (capacity + BITS_PER_WORD - 1) / BITS_PER_WORD;
		bits.m_Words.assign(wordCount, ~0ull);
		bits.m_Summary.assign((wordCount + BITS_PER_WORD - 1) / BITS_PER_WORD, ~0ull);
	}

	u32 AllocateBit(FreeBitset& bits)
	{
		for (u32 s = 0; s < bits.m_Summary.size(); ++s)
		{
			if (bits.m_Summary[s] == 0)
			{
				continue;
			}

			const u32 word =
				s * BITS_PER_WORD + static_cast<u32>(std::countr_zero(bits.m_Summary[s]));

			const u32 bit = static_cast<u32>(std::countr_zero(bits.m_Words[word]));
			bits.m_Words[word] &= bits.m_Words[word] - 1;
			if (bits.m_Words[word] == 0)
			{
				bits.m_Summary[s] &= ~(1ull << (word % BITS_PER_WORD));
			}

			return word * BITS_PER_WORD + bit;
		}

		return core::SLOT_INDEX_NONE;
	}

	void FreeBit(FreeBitset& bits, u32 slot)
	{
		const u32 word = slot / BITS_PER_WORD;
		bits.m_Words[word] |= 1ull << (slot % BITS_PER_WORD);
		bits.m_Summary[word / BITS_PER_WORD] |= 1ull << (word % BITS_PER_WORD);
	}

	void MeasureSlots()
	{
		std::printf
		(
			"\nSlotTable free list vs two-level free bitset, %u slots, ns per operation (median of %u samples)\n",
			SLOT_CAPACITY,
			SAMPLE_COUNT
		);

		std::mt19937 random(RANDOM_SEED);
		for (const u32 percent : OCCUPANCY_PERCENTS)
		{
			const u32 live = SLOT_CAPACITY / PERCENT * percent;
			core::SlotTable table = core::CreateSlotTable(SLOT_CAPACITY, core::HeapAllocator());
			FreeBitset bits;
			InitFreeBitset(bits, SLOT_CAPACITY);
			std::vector<u32> tableSlots;
			std::vector<u32> bitSlots;
			for (u32 i = 0; i < SLOT_CAPACITY; ++i)
			{
				tableSlots.push_back(core::AllocateSlot(table));
				bitSlots.push_back(AllocateBit(bits));
			}

			// Free a random set down to the occupancy, in a random order: the free list then hands slots out scattered.
			std::vector<u32> order(SLOT_CAPACITY);
			for (u32 i = 0; i < SLOT_CAPACITY; ++i)
			{
				order[i] = i;
			}

			std::shuffle(order.begin(), order.end(), random);
			for (u32 i = 0; i < SLOT_CAPACITY - live; ++i)
			{
				const u32 slot = order[i];
				(void)core::FreeSlot(table, slot, core::GetSlotGeneration(table, slot));
				FreeBit(bits, slot);
			}

			std::vector<u32> liveSlots(order.begin() + (SLOT_CAPACITY - live), order.end());
			// churn: free a random live slot, allocate one, keep the occupancy
			std::vector<u32> victims(CHURN_OPERATIONS);
			for (u32& victim : victims)
			{
				victim = static_cast<u32>(random() % live);
			}

			std::vector<u32> tableLive = liveSlots;
			const f64 churnTable = MedianNanosecondsPerOperation
			(
				CHURN_OPERATIONS,
				[&]
				{
					for (const u32 victim : victims)
					{
						u32& slot = tableLive[victim];
						(void)core::FreeSlot(table, slot, core::GetSlotGeneration(table, slot));
						slot = core::AllocateSlot(table);
					}
				}
			);

			std::vector<u32> bitLive = liveSlots;
			const f64 churnBits = MedianNanosecondsPerOperation
			(
				CHURN_OPERATIONS,
				[&]
				{
					for (const u32 victim : victims)
					{
						u32& slot = bitLive[victim];
						FreeBit(bits, slot);
						slot = AllocateBit(bits);
					}
				}
			);

			// visit every slot in use: Graph.cpp's IsSlotInUse loop, against walking the clear bits
			const f64 visitTable = MedianNanosecondsPerOperation
			(
				live,
				[&]
				{
					u64 sum = 0;
					for (u32 slot = 0; slot < table.m_Capacity; ++slot)
					{
						if (core::IsSlotInUse(table, slot))
						{
							sum += slot;
						}
					}

					g_Sink = g_Sink + sum;
				}
			);

			const f64 visitBits = MedianNanosecondsPerOperation
			(
				live,
				[&]
				{
					u64 sum = 0;
					for (u32 word = 0; word < bits.m_Words.size(); ++word)
					{
						for (u64 used = ~bits.m_Words[word]; used != 0; used &= used - 1)
						{
							sum += word * BITS_PER_WORD + static_cast<u32>(std::countr_zero(used));
						}
					}

					g_Sink = g_Sink + sum;
				}
			);

			std::printf
			(
				"  %3u%% in use: churn free+allocate  table %6.2f  bitset %6.2f   visit in-use slots  table %6.2f  bitset %6.2f\n",
				percent,
				churnTable,
				churnBits,
				visitTable,
				visitBits
			);

			core::DestroySlotTable(table);
		}
	}
} // namespace

int main()
{
#if CONTAINER_BENCH_HAS_SSE2
	MeasureMaps();
#else
	std::printf("no SSE2 on this target: the SwissTable comparison is skipped\n");
#endif
	MeasureSlots();

	return 0;
}
