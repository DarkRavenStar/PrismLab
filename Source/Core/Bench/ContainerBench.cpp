// Source/Core/Bench/ContainerBench.cpp
// Not a CTest test: container layouts considered for engine::core, measured against each other.
//   1. Three open-addressed maps from u64 to u32, written here with the same interface (FindOrInsert, Find, Erase), plus
//      core::FlatMap itself:
//        linear  linear probing over one {key, value, used} slot array, grows at 3/4, backward-shift erase (Knuth's
//                Algorithm R); core::FlatMap's layout, which has no erase
//        robin   Robin Hood probing over one {key, value, distance} slot array, grows at 3/4: a lookup stops as soon as
//                it meets a slot closer to its home than the probe, erase shifts the run behind back by one (no tombstones)
//        swiss   a SwissTable with inline slots: 16 control bytes per group compared with one SSE2 pcmpeqb, a 7-bit hash
//                fragment per slot, {key, value} slots in one array beside the control bytes, triangular probing over
//                groups, grows at 7/8, erase leaves a tombstone only in a group that was ever full
//      for inserts into an empty map, hits and misses in shuffled order, and erase+insert churn at a constant size.
//   2. core::SlotTable's live-slot bitset (one bit per slot plus a summary word per 64 words, kept beside the LIFO free list)
//      against the free list alone, for allocate / free churn and for visiting the slots in use (Graph.cpp's IsSlotInUse
//      loop over every row against ForEachLiveSlot), on 1,048,576 slots and on HandlePool<T> items.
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
#include "Core/HandlePool.h"
#include "Core/SlotTable.h"

// The LIFO baseline below is kept out of line, as core::AllocateSlot and core::FreeSlot are (they live in SlotTable.cpp): an
// inlined baseline would measure the call, not the bitset.
#if defined(_MSC_VER)
#define CONTAINER_BENCH_NOINLINE __declspec(noinline)
#else
#define CONTAINER_BENCH_NOINLINE __attribute__((noinline))
#endif

namespace
{
	constexpr u32 SAMPLE_COUNT = 7;
	constexpr u32 MAP_SIZES[] = { 64, 1000, 64000, 1000000 };
	constexpr u32 TARGET_OPERATIONS = 4000000; // per sample, so small sizes repeat
	constexpr u32 CHURN_STEPS = 1000000; // erase+insert pairs per sample
	constexpr u32 RANDOM_SEED = 99;

	template <typename Work>
	f64 MedianNanosecondsPerOperation(u64 operations, Work work)
	{
		f64 samples[SAMPLE_COUNT] = {};

		for (u32 i = 0; i < SAMPLE_COUNT; ++i)
		{
			const auto start = std::chrono::steady_clock::now();
			work(i);
			samples[i] =
				std::chrono::duration<f64, std::nano>(std::chrono::steady_clock::now() - start)
					.count() /
				static_cast<f64>(operations);
		}

		std::sort(samples, samples + SAMPLE_COUNT);

		return samples[SAMPLE_COUNT / 2];
	}

	volatile u64 g_Sink = 0;

	u64 HashKey(u64 key)
	{
		return core::IntegerHash{}(key);
	}

	// ------------------------------------------------------------------------------------------------- linear probing
	// grows at a load of 3 / 4, as core::FlatMap
	constexpr u64 LOAD_NUMERATOR = 3;
	constexpr u64 LOAD_DENOMINATOR = 4;
	constexpr u64 MINIMUM_CAPACITY = 16;

	struct LinearMap
	{
		struct Slot
		{
			u64 m_Key = 0;
			u32 m_Value = 0;
			bool m_IsUsed = false;
		};

		std::vector<Slot> m_Slots;
		u64 m_Count = 0;

		u64 Size() const
		{
			return m_Count;
		}

		void Rehash(u64 capacity)
		{
			std::vector<Slot> old = std::move(m_Slots);
			m_Slots.assign(capacity, Slot{});
			const u64 mask = capacity - 1;

			for (const Slot& slot : old)
			{
				if (slot.m_IsUsed)
				{
					u64 index = HashKey(slot.m_Key) & mask;

					while (m_Slots[index].m_IsUsed)
					{
						index = (index + 1) & mask;
					}

					m_Slots[index] = slot;
				}
			}
		}

		u32& FindOrInsert(u64 key)
		{
			if ((m_Count + 1) * LOAD_DENOMINATOR >= m_Slots.size() * LOAD_NUMERATOR)
			{
				Rehash(m_Slots.empty() ? MINIMUM_CAPACITY : m_Slots.size() * 2);
			}

			const u64 mask = m_Slots.size() - 1;
			u64 index = HashKey(key) & mask;

			while (m_Slots[index].m_IsUsed)
			{
				if (m_Slots[index].m_Key == key)
				{
					return m_Slots[index].m_Value;
				}

				index = (index + 1) & mask;
			}

			m_Slots[index] = Slot{
				.m_Key = key,
				.m_Value = 0,
				.m_IsUsed = true,
			};

			++m_Count;

			return m_Slots[index].m_Value;
		}

		u64 FindIndex(u64 key) const
		{
			if (m_Count == 0)
			{
				return ~0ull;
			}

			const u64 mask = m_Slots.size() - 1;
			u64 index = HashKey(key) & mask;

			while (m_Slots[index].m_IsUsed)
			{
				if (m_Slots[index].m_Key == key)
				{
					return index;
				}

				index = (index + 1) & mask;
			}

			return ~0ull;
		}

		const u32* Find(u64 key) const
		{
			const u64 index = FindIndex(key);

			return index == ~0ull ? nullptr : &m_Slots[index].m_Value;
		}

		// Knuth's Algorithm R: move each later entry of the run into the hole when the hole lies between its home and it.
		bool Erase(u64 key)
		{
			u64 hole = FindIndex(key);

			if (hole == ~0ull)
			{
				return false;
			}

			const u64 mask = m_Slots.size() - 1;

			for (u64 next = (hole + 1) & mask; m_Slots[next].m_IsUsed; next = (next + 1) & mask)
			{
				const u64 home = HashKey(m_Slots[next].m_Key) & mask;

				if (((next - home) & mask) >= ((next - hole) & mask))
				{
					m_Slots[hole] = m_Slots[next];
					hole = next;
				}
			}

			m_Slots[hole] = Slot{};
			--m_Count;

			return true;
		}
	};

	// ---------------------------------------------------------------------------------------------- Robin Hood probing
	struct RobinMap
	{
		struct Slot
		{
			u64 m_Key = 0;
			u32 m_Value = 0;
			u32 m_Distance = 0; // 0: empty; otherwise 1 + the distance from the key's home slot
		};

		std::vector<Slot> m_Slots;
		u64 m_Count = 0;

		u64 Size() const
		{
			return m_Count;
		}

		// Places `slot` at its Robin Hood position; returns where the entry that came in first ended up.
		u64 Place(Slot slot)
		{
			const u64 mask = m_Slots.size() - 1;
			u64 index = HashKey(slot.m_Key) & mask;
			slot.m_Distance = 1;

			for (;; index = (index + 1) & mask, ++slot.m_Distance)
			{
				if (m_Slots[index].m_Distance < slot.m_Distance)
				{
					return PlaceFrom(index, slot);
				}
			}
		}

		// Puts `slot` at `index` and carries the entry it displaces (and so on) to the next empty slot.
		u64 PlaceFrom(u64 index, Slot slot)
		{
			const u64 mask = m_Slots.size() - 1;
			const u64 placed = index;

			while (m_Slots[index].m_Distance != 0)
			{
				if (m_Slots[index].m_Distance < slot.m_Distance)
				{
					std::swap(m_Slots[index], slot);
				}

				index = (index + 1) & mask;
				++slot.m_Distance;
			}

			m_Slots[index] = slot;

			return placed;
		}

		void Rehash(u64 capacity)
		{
			std::vector<Slot> old = std::move(m_Slots);
			m_Slots.assign(capacity, Slot{});

			for (const Slot& slot : old)
			{
				if (slot.m_Distance != 0)
				{
					Place(slot);
				}
			}
		}

		u32& FindOrInsert(u64 key)
		{
			if ((m_Count + 1) * LOAD_DENOMINATOR >= m_Slots.size() * LOAD_NUMERATOR)
			{
				Rehash(m_Slots.empty() ? MINIMUM_CAPACITY : m_Slots.size() * 2);
			}

			const u64 mask = m_Slots.size() - 1;
			u64 index = HashKey(key) & mask;

			for (u32 distance = 1;; index = (index + 1) & mask, ++distance)
			{
				const Slot& slot = m_Slots[index];

				if (slot.m_Distance < distance)
				{
					++m_Count;

					return m_Slots[PlaceFrom
								   (
									   index,
									   Slot{
										   .m_Key = key,
										   .m_Value = 0,
										   .m_Distance = distance,
									   }
								   )]
						.m_Value;
				}

				if (slot.m_Distance == distance && slot.m_Key == key)
				{
					return m_Slots[index].m_Value;
				}
			}
		}

		u64 FindIndex(u64 key) const
		{
			if (m_Count == 0)
			{
				return ~0ull;
			}

			const u64 mask = m_Slots.size() - 1;
			u64 index = HashKey(key) & mask;

			for (u32 distance = 1;; index = (index + 1) & mask, ++distance)
			{
				const Slot& slot = m_Slots[index];

				if (slot.m_Distance < distance)
				{
					return ~0ull;
				}

				if (slot.m_Distance == distance && slot.m_Key == key)
				{
					return index;
				}
			}
		}

		const u32* Find(u64 key) const
		{
			const u64 index = FindIndex(key);

			return index == ~0ull ? nullptr : &m_Slots[index].m_Value;
		}

		bool Erase(u64 key)
		{
			u64 hole = FindIndex(key);

			if (hole == ~0ull)
			{
				return false;
			}

			const u64 mask = m_Slots.size() - 1;

			for (u64 next = (hole + 1) & mask; m_Slots[next].m_Distance > 1;
				 next = (next + 1) & mask)
			{
				m_Slots[hole] = m_Slots[next];
				--m_Slots[hole].m_Distance;
				hole = next;
			}

			m_Slots[hole] = Slot{};
			--m_Count;

			return true;
		}
	};

#if CONTAINER_BENCH_HAS_SSE2
	// ------------------------------------------------------------------------------------ SwissTable with inline slots
	constexpr u32 GROUP_WIDTH = 16;
	// 0b10000000: never used; 0b11111110: erased (a tombstone); a full slot holds its 7-bit fragment (0..127)
	constexpr i8 CONTROL_EMPTY = -128;
	constexpr i8 CONTROL_DELETED = -2;
	constexpr u64 FRAGMENT_BITS = 7;
	constexpr u64 FRAGMENT_MASK = (1u << FRAGMENT_BITS) - 1;
	// grows at a load of 7 / 8, as abseil's flat_hash_map
	constexpr u64 SWISS_LOAD_NUMERATOR = 7;
	constexpr u64 SWISS_LOAD_DENOMINATOR = 8;

	u32 MatchMask(const i8* group, i8 value)
	{
		const __m128i control = _mm_loadu_si128(reinterpret_cast<const __m128i*>(group));

		return static_cast<u32>(_mm_movemask_epi8(_mm_cmpeq_epi8(control, _mm_set1_epi8(value))));
	}

	// Empty or deleted: the control bytes with the top bit set.
	u32 MatchFree(const i8* group)
	{
		return static_cast<u32>
		(
			_mm_movemask_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(group)))
		);
	}

	struct SwissMap
	{
		struct Slot
		{
			u64 m_Key = 0;
			u32 m_Value = 0;
		};

		std::vector<i8> m_Control; // one byte per slot
		std::vector<Slot> m_Slots;
		u64 m_GroupMask = 0;
		u64 m_Count = 0;
		// inserts into never-used slots left before the next rehash (tombstones use it up)
		u64 m_GrowthLeft = 0;

		u64 Size() const
		{
			return m_Count;
		}

		void Init(u64 groupCount)
		{
			m_Control.assign(groupCount * GROUP_WIDTH, CONTROL_EMPTY);
			m_Slots.assign(groupCount * GROUP_WIDTH, Slot{});
			m_GroupMask = groupCount - 1;
			m_Count = 0;
			m_GrowthLeft = groupCount * GROUP_WIDTH * SWISS_LOAD_NUMERATOR / SWISS_LOAD_DENOMINATOR;
		}

		// Slot index of the first empty or deleted slot on the probe sequence of `hash`.
		u64 FindFree(u64 hash) const
		{
			u64 group = (hash >> FRAGMENT_BITS) & m_GroupMask;

			for (u64 step = 1;; ++step)
			{
				const u32 free = MatchFree(m_Control.data() + group * GROUP_WIDTH);

				if (free != 0)
				{
					return group * GROUP_WIDTH + static_cast<u32>(std::countr_zero(free));
				}

				// triangular: visits every group of a power-of-two table
				group = (group + step) & m_GroupMask;
			}
		}

		// Rebuilds at twice the size, or at the same size when tombstones (not entries) filled it.
		void Rehash()
		{
			const u64 capacity = m_Control.size();
			u64 groups = capacity == 0 ? 1 : capacity / GROUP_WIDTH;

			if (m_Count * 2 * SWISS_LOAD_DENOMINATOR >= capacity * SWISS_LOAD_NUMERATOR)
			{
				groups *= 2;
			}

			std::vector<i8> oldControl = std::move(m_Control);
			std::vector<Slot> oldSlots = std::move(m_Slots);
			const u64 count = m_Count;
			Init(groups);

			for (u64 slot = 0; slot < oldControl.size(); ++slot)
			{
				if (oldControl[slot] >= 0)
				{
					const u64 hash = HashKey(oldSlots[slot].m_Key);
					const u64 index = FindFree(hash);
					m_Control[index] = static_cast<i8>(hash & FRAGMENT_MASK);
					m_Slots[index] = oldSlots[slot];
				}
			}

			m_Count = count;
			m_GrowthLeft -= count;
		}

		u64 FindIndex(u64 key, u64 hash) const
		{
			if (m_Control.empty())
			{
				return ~0ull;
			}

			const i8 fragment = static_cast<i8>(hash & FRAGMENT_MASK);
			u64 group = (hash >> FRAGMENT_BITS) & m_GroupMask;

			for (u64 step = 1;; ++step)
			{
				const i8* control = m_Control.data() + group * GROUP_WIDTH;

				for (u32 match = MatchMask(control, fragment); match != 0; match &= match - 1)
				{
					const u64 slot =
						group * GROUP_WIDTH + static_cast<u32>(std::countr_zero(match));

					if (m_Slots[slot].m_Key == key)
					{
						return slot;
					}
				}

				if (MatchMask(control, CONTROL_EMPTY) != 0)
				{
					return ~0ull;
				}

				group = (group + step) & m_GroupMask;
			}
		}

		const u32* Find(u64 key) const
		{
			const u64 index = FindIndex(key, HashKey(key));

			return index == ~0ull ? nullptr : &m_Slots[index].m_Value;
		}

		u32& FindOrInsert(u64 key)
		{
			const u64 hash = HashKey(key);
			const u64 found = FindIndex(key, hash);

			if (found != ~0ull)
			{
				return m_Slots[found].m_Value;
			}

			if (m_Control.empty())
			{
				Rehash();
			}

			u64 index = FindFree(hash);

			if (m_Control[index] == CONTROL_EMPTY && m_GrowthLeft == 0)
			{
				Rehash();
				index = FindFree(hash);
			}

			m_GrowthLeft -= m_Control[index] == CONTROL_EMPTY ? 1 : 0;
			m_Control[index] = static_cast<i8>(hash & FRAGMENT_MASK);
			m_Slots[index] = Slot{ .m_Key = key, .m_Value = 0 };
			++m_Count;

			return m_Slots[index].m_Value;
		}

		// Groups are aligned and a probe leaves a group only when it has no empty byte, so a group that still has one was
		// never passed: its slot can go back to empty. Otherwise it becomes a tombstone.
		bool Erase(u64 key)
		{
			const u64 index = FindIndex(key, HashKey(key));

			if (index == ~0ull)
			{
				return false;
			}

			const u64 group = index / GROUP_WIDTH;

			if (MatchMask(m_Control.data() + group * GROUP_WIDTH, CONTROL_EMPTY) != 0)
			{
				m_Control[index] = CONTROL_EMPTY;
				++m_GrowthLeft;
			}
			else
			{
				m_Control[index] = CONTROL_DELETED;
			}

			--m_Count;

			return true;
		}
	};
#endif

	struct MapRow
	{
		f64 m_Insert = 0;
		f64 m_Hit = 0;
		f64 m_Miss = 0;
		f64 m_Churn = 0; // per erase+insert pair; 0 when the map has no Erase
	};

	struct MapKeys
	{
		std::vector<u64> m_Keys;
		std::vector<u64> m_Lookups; // m_Keys shuffled
		std::vector<u64> m_Misses;
		std::vector<u32> m_ChurnVictims; // SAMPLE_COUNT * CHURN_STEPS indices into the live keys
		std::vector<u64> m_ChurnKeys; // SAMPLE_COUNT * CHURN_STEPS new keys
	};

	template <typename Map>
	MapRow MeasureMap(const MapKeys& keys)
	{
		const u32 size = static_cast<u32>(keys.m_Keys.size());
		const u32 repeats = std::max(1u, TARGET_OPERATIONS / size);
		const u64 operations = static_cast<u64>(repeats) * size;
		MapRow row;
		row.m_Insert = MedianNanosecondsPerOperation
		(
			operations,
			[&](u32)
			{
				for (u32 r = 0; r < repeats; ++r)
				{
					Map map;

					for (u32 i = 0; i < size; ++i)
					{
						map.FindOrInsert(keys.m_Keys[i]) = i;
					}

					g_Sink = g_Sink + map.Size();
				}
			}
		);

		Map map;

		for (u32 i = 0; i < size; ++i)
		{
			map.FindOrInsert(keys.m_Keys[i]) = i;
		}

		const auto lookUp = [&](const std::vector<u64>& queries)
		{
			return MedianNanosecondsPerOperation
			(
				operations,
				[&](u32)
				{
					u64 sum = 0;

					for (u32 r = 0; r < repeats; ++r)
					{
						for (const u64 key : queries)
						{
							const u32* value = map.Find(key);
							sum += value ? *value : 1;
						}
					}

					g_Sink = g_Sink + sum;
				}
			);
		};

		row.m_Hit = lookUp(keys.m_Lookups);
		row.m_Miss = lookUp(keys.m_Misses);

		if constexpr (requires { map.Erase(u64{}); })
		{
			std::vector<u64> live = keys.m_Keys;
			row.m_Churn = MedianNanosecondsPerOperation
			(
				CHURN_STEPS,
				[&](u32 sample)
				{
					const u64 first = static_cast<u64>(sample) * CHURN_STEPS;

					for (u64 i = first; i < first + CHURN_STEPS; ++i)
					{
						u64& key = live[keys.m_ChurnVictims[i]];
						map.Erase(key);
						key = keys.m_ChurnKeys[i];
						map.FindOrInsert(key) = static_cast<u32>(i);
					}

					g_Sink = g_Sink + map.Size();
				}
			);
		}

		return row;
	}

	void MeasureMaps()
	{
		std::printf
		(
			"u64 -> u32 maps, ns per operation (churn: per erase+insert pair), median of %u samples\n",
			SAMPLE_COUNT
		);

		std::printf
		(
			"%10s %-8s %10s %10s %10s %10s\n",
			"entries",
			"map",
			"insert",
			"hit",
			"miss",
			"churn"
		);

		std::mt19937_64 random(RANDOM_SEED);

		for (const u32 size : MAP_SIZES)
		{
			MapKeys keys;
			keys.m_Keys.resize(size);
			keys.m_Misses.resize(size);

			for (u32 i = 0; i < size; ++i)
			{
				keys.m_Keys[i] = random();
				keys.m_Misses[i] = random();
			}

			keys.m_Lookups = keys.m_Keys;
			std::shuffle(keys.m_Lookups.begin(), keys.m_Lookups.end(), random);
			keys.m_ChurnVictims.resize(static_cast<u64>(SAMPLE_COUNT) * CHURN_STEPS);
			keys.m_ChurnKeys.resize(keys.m_ChurnVictims.size());

			for (u64 i = 0; i < keys.m_ChurnVictims.size(); ++i)
			{
				keys.m_ChurnVictims[i] = static_cast<u32>(random() % size);
				keys.m_ChurnKeys[i] = random();
			}

			const auto print = [size](const char* name, const MapRow& row)
			{
				std::printf
				(
					"%10u %-8s %10.2f %10.2f %10.2f %10.2f\n",
					size,
					name,
					row.m_Insert,
					row.m_Hit,
					row.m_Miss,
					row.m_Churn
				);
			};

			print("FlatMap", MeasureMap<core::FlatMap<u64, u32>>(keys));
			print("linear", MeasureMap<LinearMap>(keys));
			print("robin", MeasureMap<RobinMap>(keys));
#if CONTAINER_BENCH_HAS_SSE2
			print("swiss", MeasureMap<SwissMap>(keys));
#endif
		}
	}

	// ------------------------------------------------------------------------------------ SlotTable: live-slot bitset
	constexpr u32 SLOT_CAPACITY = 1u << 20;
	constexpr u32 SLOT_CHURN_OPERATIONS = 4000000;
	constexpr u32 OCCUPANCY_PERCENTS[] = { 10, 50, 90 };
	constexpr u32 PERCENT = 100;
	constexpr u32 POOL_CAPACITIES[] = { 4096, 65536 };

	// The table before the bitset: the same rows and free list, nothing else.
	struct LifoTable
	{
		std::vector<core::SlotRow> m_Rows;
		u32 m_FreeHead = core::SLOT_INDEX_NONE;
		u32 m_Count = 0;
	};

	void InitLifoTable(LifoTable& table, u32 capacity)
	{
		table.m_Rows.assign(capacity, core::SlotRow{});
		table.m_FreeHead = core::SLOT_INDEX_NONE;

		for (u32 i = capacity; i > 0; --i)
		{
			table.m_Rows[i - 1].m_NextFreeOrState = table.m_FreeHead;
			table.m_FreeHead = i - 1;
		}
	}

	CONTAINER_BENCH_NOINLINE u32 AllocateLifo(LifoTable& table)
	{
		const u32 slot = table.m_FreeHead;

		if (slot == core::SLOT_INDEX_NONE)
		{
			return core::SLOT_INDEX_NONE;
		}

		table.m_FreeHead = table.m_Rows[slot].m_NextFreeOrState;
		table.m_Rows[slot].m_NextFreeOrState = core::SLOT_STATE_IN_USE;
		++table.m_Count;

		return slot;
	}

	CONTAINER_BENCH_NOINLINE bool FreeLifo(LifoTable& table, u32 slot, u32 generation)
	{
		if (slot >= table.m_Rows.size() ||
			table.m_Rows[slot].m_NextFreeOrState != core::SLOT_STATE_IN_USE ||
			table.m_Rows[slot].m_Generation != generation)
		{
			return false;
		}

		core::SlotRow& row = table.m_Rows[slot];

		row.m_Generation = generation + 1 == 0 ? 1 : generation + 1;
		row.m_NextFreeOrState = table.m_FreeHead;
		table.m_FreeHead = slot;
		--table.m_Count;

		return true;
	}

	// Leaves `live` slots in use, chosen at random and freed in random order (the free list then hands slots out
	// scattered); returns the live slots.
	template <typename Allocate, typename Free>
	std::vector<u32> FillThenThin(
		u32 capacity,
		u32 live,
		std::mt19937& random,
		Allocate allocate,
		Free free
	)
	{
		for (u32 i = 0; i < capacity; ++i)
		{
			allocate();
		}

		std::vector<u32> order(capacity);

		for (u32 i = 0; i < capacity; ++i)
		{
			order[i] = i;
		}

		std::shuffle(order.begin(), order.end(), random);

		for (u32 i = 0; i < capacity - live; ++i)
		{
			free(order[i]);
		}

		return std::vector<u32>(order.begin() + (capacity - live), order.end());
	}

	void MeasureSlots()
	{
		std::printf
		(
			"\nSlotTable free list alone vs free list + live bitset, %u slots, ns per free+allocate pair (churn) and per live slot (visit), median of %u samples\n",
			SLOT_CAPACITY,
			SAMPLE_COUNT
		);

		std::printf
		(
			"%7s %12s %12s %14s %14s %14s\n",
			"in use",
			"churn lifo",
			"churn hybrid",
			"visit rows",
			"visit ForEach",
			"visit Next"
		);

		for (const u32 percent : OCCUPANCY_PERCENTS)
		{
			const u32 live = SLOT_CAPACITY / PERCENT * percent;
			std::mt19937 random(RANDOM_SEED + percent);
			std::vector<u32> victims(SLOT_CHURN_OPERATIONS);

			for (u32& victim : victims)
			{
				victim = static_cast<u32>(random() % live);
			}

			LifoTable lifo;
			InitLifoTable(lifo, SLOT_CAPACITY);
			std::mt19937 lifoOrder(RANDOM_SEED);
			std::vector<u32> lifoLive = FillThenThin
			(
				SLOT_CAPACITY,
				live,
				lifoOrder,
				[&]
				{
					return AllocateLifo(lifo);
				},
				[&](u32 slot)
				{
					FreeLifo(lifo, slot, lifo.m_Rows[slot].m_Generation);
				}
			);

			core::SlotTable table = core::CreateSlotTable(SLOT_CAPACITY, core::HeapAllocator());
			std::mt19937 tableOrder(RANDOM_SEED);
			std::vector<u32> tableLive = FillThenThin
			(
				SLOT_CAPACITY,
				live,
				tableOrder,
				[&]
				{
					return core::AllocateSlot(table);
				},
				[&](u32 slot)
				{
					core::FreeSlot(table, slot, core::GetSlotGeneration(table, slot));
				}
			);

			// churn: free a random live slot, allocate one, keep the occupancy
			const f64 churnLifo = MedianNanosecondsPerOperation
			(
				SLOT_CHURN_OPERATIONS,
				[&](u32)
				{
					for (const u32 victim : victims)
					{
						u32& slot = lifoLive[victim];
						FreeLifo(lifo, slot, lifo.m_Rows[slot].m_Generation);
						slot = AllocateLifo(lifo);
					}
				}
			);

			const f64 churnHybrid = MedianNanosecondsPerOperation
			(
				SLOT_CHURN_OPERATIONS,
				[&](u32)
				{
					for (const u32 victim : victims)
					{
						u32& slot = tableLive[victim];
						core::FreeSlot(table, slot, core::GetSlotGeneration(table, slot));
						slot = core::AllocateSlot(table);
					}
				}
			);

			// visit every slot in use: Graph.cpp's IsSlotInUse loop over every row, against the bitset
			const f64 visitRows = MedianNanosecondsPerOperation
			(
				live,
				[&](u32)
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

			const f64 visitForEach = MedianNanosecondsPerOperation
			(
				live,
				[&](u32)
				{
					u64 sum = 0;
					core::ForEachLiveSlot
					(
						table,
						[&sum](u32 slot)
						{
							sum += slot;
						}
					);

					g_Sink = g_Sink + sum;
				}
			);

			const f64 visitNext = MedianNanosecondsPerOperation
			(
				live,
				[&](u32)
				{
					u64 sum = 0;

					for (u32 slot = core::NextLiveSlot(table, 0); slot != core::SLOT_INDEX_NONE;
						 slot = core::NextLiveSlot(table, slot + 1))
					{
						sum += slot;
					}

					g_Sink = g_Sink + sum;
				}
			);

			std::printf
			(
				"%6u%% %12.2f %12.2f %14.2f %14.2f %14.2f\n",
				percent,
				churnLifo,
				churnHybrid,
				visitRows,
				visitForEach,
				visitNext
			);

			core::DestroySlotTable(table);
		}
	}

	// A HandlePool item of the size the graph and render tables keep per slot.
	struct PoolItem
	{
		f32 m_Position[3] = {};
		u32 m_Flags = 0;
	};

	void MeasureHandlePools()
	{
		std::printf
		(
			"\nHandlePool<16-byte item>: sum a field of every live item, ns per live item (median of %u samples)\n",
			SAMPLE_COUNT
		);

		std::printf("%9s %7s %14s %14s\n", "capacity", "in use", "visit rows", "visit ForEach");

		for (const u32 capacity : POOL_CAPACITIES)
		{
			for (const u32 percent : OCCUPANCY_PERCENTS)
			{
				const u32 live = capacity / PERCENT * percent;
				core::HandlePool<PoolItem> pool =
					core::CreateHandlePool<PoolItem>(capacity, core::HeapAllocator());

				std::vector<core::Handle<PoolItem>> handles;

				for (u32 i = 0; i < capacity; ++i)
				{
					handles.push_back(core::AllocateHandle
					(
						pool,
						PoolItem{
							.m_Position = { 1.0f, 2.0f, 3.0f },
							.m_Flags = i,
						}
					));
				}

				std::mt19937 random(RANDOM_SEED + capacity + percent);
				std::shuffle(handles.begin(), handles.end(), random);

				for (u32 i = 0; i < capacity - live; ++i)
				{
					core::FreeHandle(pool, handles[i]);
				}

				const u32 repeats = std::max(1u, TARGET_OPERATIONS / std::max(live, 1u));
				const u64 operations = static_cast<u64>(repeats) * live;
				const f64 visitRows = MedianNanosecondsPerOperation
				(
					operations,
					[&](u32)
					{
						u64 sum = 0;

						for (u32 r = 0; r < repeats; ++r)
						{
							for (u32 slot = 0; slot < pool.m_Slots.m_Capacity; ++slot)
							{
								if (core::IsSlotInUse(pool.m_Slots, slot))
								{
									sum += pool.m_Items[slot].m_Flags;
								}
							}
						}

						g_Sink = g_Sink + sum;
					}
				);

				const f64 visitForEach = MedianNanosecondsPerOperation
				(
					operations,
					[&](u32)
					{
						u64 sum = 0;

						for (u32 r = 0; r < repeats; ++r)
						{
							core::ForEachLiveSlot
							(
								pool.m_Slots,
								[&](u32 slot)
								{
									sum += pool.m_Items[slot].m_Flags;
								}
							);
						}

						g_Sink = g_Sink + sum;
					}
				);

				std::printf
				(
					"%9u %6u%% %14.2f %14.2f\n",
					capacity,
					percent,
					visitRows,
					visitForEach
				);

				core::DestroyHandlePool(pool);
			}
		}
	}
} // namespace

int main()
{
	MeasureMaps();
	MeasureSlots();
	MeasureHandlePools();

	return 0;
}
