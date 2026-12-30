// Source/Core/Bench/ContainerPatternBench.cpp
// Not a CTest test: compares the container patterns of the frame paths of Source/, std containers against the engine's own.
//
// Purpose:
//   - All are measured in one program, so the allocator and the layout are the only differences.
//   - Shows whether the passed-down allocator or our container is faster in each pattern, and by how much.
//   - Run the Release build: EngineCoreContainerPatternBench.
//
// Patterns:
//   1. Temporary rows: a local vector filled once and dropped.
//      That is most of the local container declarations in Render, Scene, Graph, UI, Undo and Reflect.
//      Compared: std::vector with and without reserve, core::Array on the CRT heap, on mimalloc, core::StdVector on the arena.
//      Also core::Array on an arena that is reset each iteration (with and without Reserve).
//   2. A persistent vector refilled every frame: std::vector against core::Array, both keeping their capacity.
//   3. Lists of lists (children, adjacency): std::vector<std::vector<u32>> against one offsets array and one flat array.
//
//   4. Key lookups: std::map, std::unordered_map, core::FlatMap, and a sorted vector with binary search, for insert, hit, miss.
//   5. Short text: std::string against a stack buffer, for a 12 and a 40 character label.
//
// Numbers:
//   - Every number is nanoseconds per element or operation.
//   - It is the median of SAMPLE_COUNT samples after one warm-up sample.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "Core/Allocator.h"
#include "Core/Arena.h"
#include "Core/Array.h"
#include "Core/FlatMap.h"
#include "Core/StdAllocator.h"

namespace
{
	constexpr u32 SAMPLE_COUNT = 9;
	constexpr u64 TARGET_ELEMENTS_PER_SAMPLE = 8'000'000; // so a small n repeats and a large n runs once
	constexpr u64 ARENA_BYTES = 512ull * 1024 * 1024;
	constexpr u32 RANDOM_SEED = 7;
	constexpr u32 CHILDREN_PER_NODE = 4;
	constexpr u64 SHORT_LABEL_LENGTH = 12;
	constexpr u64 LONG_LABEL_LENGTH = 40;
	constexpr u64 LABEL_BUFFER_BYTES = 64;

	volatile u64 g_Sink = 0;

	struct Row16
	{
		f32 x;
		f32 y;
		f32 z;
		f32 w;
	};

	struct Row64
	{
		f32 values[16];
	};

	template <typename T>
	T MakeRow(u64 index)
	{
		T row{};

		if constexpr (std::is_same_v<T, u32>)
		{
			row = static_cast<u32>(index * 2654435761u);
		}
		else
		{
			std::memset(&row, static_cast<int>(index & 0x7f), sizeof(T));
		}

		return row;
	}

	template <typename T>
	u64 Touch(const T& row)
	{
		u64 first = 0;

		if constexpr (std::is_same_v<T, u32>)
		{
			first = row;
		}
		else
		{
			u8 firstByte = 0;
			std::memcpy(&firstByte, &row, 1);
			first = firstByte;
		}

		return first;
	}

	template <typename Work>
	f64 MedianNanoseconds(u64 operations, Work work)
	{
		f64 samples[SAMPLE_COUNT] = {};

		work(); // warm-up

		for (u32 i = 0; i < SAMPLE_COUNT; ++i)
		{
			const auto start = std::chrono::steady_clock::now();
			work();
			const auto stop = std::chrono::steady_clock::now();
			samples[i] = std::chrono::duration<f64, std::nano>(stop - start).count() / static_cast<f64>(operations);
		}

		std::sort(samples, samples + SAMPLE_COUNT);

		return samples[SAMPLE_COUNT / 2];
	}

	u64 RepeatsFor(u64 elements)
	{
		return std::max<u64>(1, TARGET_ELEMENTS_PER_SAMPLE / elements);
	}

	// ---- 1. temporary rows ------------------------------------------------------------------------------------------

	template <typename T>
	void TemporaryRowsFor(const char* typeName, core::Arena& arena)
	{
		const core::Allocator arenaAllocator = core::ArenaAllocator(arena);
		const core::Allocator crt = core::CrtHeapAllocator();
		const core::Allocator mimalloc = core::HeapAllocator();

		std::printf
		(
			"\n  element %s (%zu bytes): ns per element to build the vector, sum it and drop it\n",
			typeName,
			sizeof(T)
		);

		std::printf
		(
			"%10s %12s %12s %12s %12s %12s %12s %12s\n",
			"count",
			"std",
			"std+reserve",
			"Array crt",
			"Array mimal",
			"Array arena",
			"Arr arena+res",
			"StdVec arena"
		);

		for (const u64 count : { 8ull, 64ull, 1024ull, 16384ull, 262144ull })
		{
			const u64 repeats = RepeatsFor(count);
			const u64 operations = repeats * count;
			u64 total = 0;

			const f64 stdPush = MedianNanoseconds
			(
				operations,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						std::vector<T> rows;

						for (u64 i = 0; i < count; ++i)
						{
							rows.push_back(MakeRow<T>(i));
						}

						for (const T& row : rows)
						{
							total += Touch(row);
						}
					}
				}
			);

			const f64 stdReserve = MedianNanoseconds
			(
				operations,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						std::vector<T> rows;
						rows.reserve(count);

						for (u64 i = 0; i < count; ++i)
						{
							rows.push_back(MakeRow<T>(i));
						}

						for (const T& row : rows)
						{
							total += Touch(row);
						}
					}
				}
			);

			const auto arrayPush = [&](core::Allocator allocator, bool reserve)
			{
				return MedianNanoseconds
				(
					operations,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							core::ArenaScope scope(arena);
							core::Array<T> rows(allocator);

							if (reserve)
							{
								if (!core::Reserve(rows, count))
								{
									return;
								}
							}

							for (u64 i = 0; i < count; ++i)
							{
								if (!core::Push(rows, MakeRow<T>(i)))
								{
									return;
								}
							}

							for (const T& row : rows)
							{
								total += Touch(row);
							}
						}
					}
				);
			};

			const f64 arrayCrt = arrayPush(crt, false);
			const f64 arrayMimalloc = arrayPush(mimalloc, false);
			const f64 arrayArena = arrayPush(arenaAllocator, false);
			const f64 arrayArenaReserve = arrayPush(arenaAllocator, true);
			const f64 stdVectorArena = MedianNanoseconds
			(
				operations,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						core::ArenaScope scope(arena);
						core::StdVector<T> rows{ core::StdAllocator<T>(arenaAllocator) };

						for (u64 i = 0; i < count; ++i)
						{
							rows.push_back(MakeRow<T>(i));
						}

						for (const T& row : rows)
						{
							total += Touch(row);
						}
					}
				}
			);

			g_Sink = g_Sink + total;
			std::printf
			(
				"%10llu %12.2f %12.2f %12.2f %12.2f %12.2f %12.2f %12.2f\n",
				static_cast<unsigned long long>(count),
				stdPush,
				stdReserve,
				arrayCrt,
				arrayMimalloc,
				arrayArena,
				arrayArenaReserve,
				stdVectorArena
			);
		}
	}

	// ---- 2. persistent vector refilled every frame ------------------------------------------------------------------

	void PersistentRows()
	{
		const core::Allocator mimalloc = core::HeapAllocator();

		std::printf("\n  persistent u32 rows refilled each frame (capacity kept): ns per element\n");
		std::printf("%10s %12s %12s\n", "count", "std", "Array");

		for (const u64 count : { 64ull, 1024ull, 16384ull, 262144ull })
		{
			const u64 repeats = RepeatsFor(count);
			const u64 operations = repeats * count;
			u64 total = 0;
			std::vector<u32> stdRows;
			core::Array<u32> arrayRows(mimalloc);
			stdRows.reserve(count);

			if (!core::Reserve(arrayRows, count))
			{
				return;
			}

			const f64 stdTime = MedianNanoseconds
			(
				operations,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						stdRows.clear();

						for (u64 i = 0; i < count; ++i)
						{
							stdRows.push_back(MakeRow<u32>(i));
						}

						total += stdRows.back();
					}
				}
			);

			const f64 arrayTime = MedianNanoseconds
			(
				operations,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						core::Clear(arrayRows);

						for (u64 i = 0; i < count; ++i)
						{
							core::PushReserved(arrayRows, MakeRow<u32>(i));
						}

						total += arrayRows.m_Items[arrayRows.m_Count - 1];
					}
				}
			);

			g_Sink = g_Sink + total;
			std::printf("%10llu %12.2f %12.2f\n", static_cast<unsigned long long>(count), stdTime, arrayTime);
		}
	}

	// ---- 3. lists of lists ------------------------------------------------------------------------------------------

	void ListsOfLists(core::Arena& arena)
	{
		const core::Allocator arenaAllocator = core::ArenaAllocator(arena);

		std::printf("\n  %u children per node, build then visit every child: ns per child\n", CHILDREN_PER_NODE);
		std::printf("%10s %16s %16s %16s\n", "nodes", "vector<vector>", "offsets+flat", "visit v<v> / flat");

		for (const u64 nodes : { 256ull, 4096ull, 65536ull })
		{
			const u64 children = nodes * CHILDREN_PER_NODE;
			const u64 repeats = RepeatsFor(children);
			u64 total = 0;

			const f64 nested = MedianNanoseconds
			(
				repeats * children,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						std::vector<std::vector<u32>> lists(nodes);

						for (u64 c = 0; c < children; ++c)
						{
							lists[(c * 7) % nodes].push_back(static_cast<u32>(c));
						}

						for (const std::vector<u32>& list : lists)
						{
							for (u32 child : list)
							{
								total += child;
							}
						}
					}
				}
			);

			const f64 flat = MedianNanoseconds
			(
				repeats * children,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						core::ArenaScope scope(arena);
						core::Array<u32> offsets(arenaAllocator);
						core::Array<u32> items(arenaAllocator);
						core::Array<u32> cursor(arenaAllocator);

						if (!core::SetCount(offsets, nodes + 1, 0u) ||
							!core::SetCount(items, children, 0u) ||
							!core::SetCount(cursor, nodes, 0u))
						{
							return;
						}

						for (u64 c = 0; c < children; ++c)
						{
							++offsets[(c * 7) % nodes + 1];
						}

						for (u64 n = 0; n < nodes; ++n)
						{
							offsets[n + 1] += offsets[n];
							cursor[n] = offsets[n];
						}

						for (u64 c = 0; c < children; ++c)
						{
							items[cursor[(c * 7) % nodes]++] = static_cast<u32>(c);
						}

						for (u64 n = 0; n < nodes; ++n)
						{
							for (u32 i = offsets[n]; i < offsets[n + 1]; ++i)
							{
								total += items[i];
							}
						}
					}
				}
			);

			// visit only: the same data already built
			std::vector<std::vector<u32>> builtNested(nodes);
			std::vector<u32> builtOffsets(nodes + 1, 0);
			std::vector<u32> builtItems(children);

			for (u64 c = 0; c < children; ++c)
			{
				builtNested[(c * 7) % nodes].push_back(static_cast<u32>(c));
				++builtOffsets[(c * 7) % nodes + 1];
			}

			for (u64 n = 0; n < nodes; ++n)
			{
				builtOffsets[n + 1] += builtOffsets[n];
			}

			std::vector<u32> builtCursor(builtOffsets.begin(), builtOffsets.end() - 1);

			for (u64 c = 0; c < children; ++c)
			{
				builtItems[builtCursor[(c * 7) % nodes]++] = static_cast<u32>(c);
			}

			const f64 visitNested = MedianNanoseconds
			(
				repeats * children,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						for (const std::vector<u32>& list : builtNested)
						{
							for (u32 child : list)
							{
								total += child;
							}
						}
					}
				}
			);

			const f64 visitFlat = MedianNanoseconds
			(
				repeats * children,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						for (u64 n = 0; n < nodes; ++n)
						{
							for (u32 i = builtOffsets[n]; i < builtOffsets[n + 1]; ++i)
							{
								total += builtItems[i];
							}
						}
					}
				}
			);

			g_Sink = g_Sink + total;
			std::printf
			(
				"%10llu %16.2f %16.2f %9.2f/%6.2f\n",
				static_cast<unsigned long long>(nodes),
				nested,
				flat,
				visitNested,
				visitFlat
			);
		}
	}

	// ---- 4. key lookups ---------------------------------------------------------------------------------------------

	void KeyLookups()
	{
		std::printf("\n  u64 -> u32 lookups, ns per operation (insert fills an empty map to n; hit and miss are shuffled)\n");
		std::printf("%8s %-14s %10s %10s %10s\n", "entries", "map", "insert", "hit", "miss");

		std::mt19937_64 random(RANDOM_SEED);

		for (const u64 count : { 64ull, 4096ull, 262144ull })
		{
			std::vector<u64> keys(count);
			std::vector<u64> misses(count);

			for (u64 i = 0; i < count; ++i)
			{
				keys[i] = (random() << 1) | 1;
				misses[i] = random() << 1;
			}

			std::vector<u64> lookups = keys;
			std::shuffle(lookups.begin(), lookups.end(), random);
			const u64 repeats = RepeatsFor(count);
			u64 total = 0;

			const auto row = [&](const char* name, f64 insert, f64 hit, f64 miss)
			{
				std::printf
				(
					"%8llu %-14s %10.2f %10.2f %10.2f\n",
					static_cast<unsigned long long>(count),
					name,
					insert,
					hit,
					miss
				);
			};

			{
				std::map<u64, u32> map;
				const f64 insert = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							std::map<u64, u32> fresh;

							for (u64 i = 0; i < count; ++i)
							{
								fresh[keys[i]] = static_cast<u32>(i);
							}

							total += fresh.size();
						}
					}
				);

				for (u64 i = 0; i < count; ++i)
				{
					map[keys[i]] = static_cast<u32>(i);
				}

				const f64 hit = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							for (u64 key : lookups)
							{
								total += map.find(key)->second;
							}
						}
					}
				);

				const f64 miss = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							for (u64 key : misses)
							{
								total += map.find(key) == map.end();
							}
						}
					}
				);

				row("std::map", insert, hit, miss);
			}
			{
				std::unordered_map<u64, u32> map;
				const f64 insert = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							std::unordered_map<u64, u32> fresh;

							for (u64 i = 0; i < count; ++i)
							{
								fresh[keys[i]] = static_cast<u32>(i);
							}

							total += fresh.size();
						}
					}
				);

				for (u64 i = 0; i < count; ++i)
				{
					map[keys[i]] = static_cast<u32>(i);
				}

				const f64 hit = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							for (u64 key : lookups)
							{
								total += map.find(key)->second;
							}
						}
					}
				);

				const f64 miss = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							for (u64 key : misses)
							{
								total += map.find(key) == map.end();
							}
						}
					}
				);

				row("std::unordered", insert, hit, miss);
			}
			{
				core::FlatMap<u64, u32> map;
				const f64 insert = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							core::FlatMap<u64, u32> fresh;

							for (u64 i = 0; i < count; ++i)
							{
								fresh.FindOrInsert(keys[i]) = static_cast<u32>(i);
							}

							total += fresh.Size();
						}
					}
				);

				for (u64 i = 0; i < count; ++i)
				{
					map.FindOrInsert(keys[i]) = static_cast<u32>(i);
				}

				const f64 hit = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							for (u64 key : lookups)
							{
								total += *map.Find(key);
							}
						}
					}
				);

				const f64 miss = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							for (u64 key : misses)
							{
								total += map.Find(key) == nullptr;
							}
						}
					}
				);

				row("core::FlatMap", insert, hit, miss);
			}
			{
				struct Entry
				{
					u64 m_Key;
					u32 m_Value;
				};

				std::vector<Entry> sorted;
				const f64 insert = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							std::vector<Entry> fresh;
							fresh.reserve(count);

							for (u64 i = 0; i < count; ++i)
							{
								fresh.push_back({ keys[i], static_cast<u32>(i) });
							}

							std::sort
							(
								fresh.begin(),
								fresh.end(),
								[](const Entry& a, const Entry& b) { return a.m_Key < b.m_Key; }
							);

							total += fresh.size();
						}
					}
				);

				for (u64 i = 0; i < count; ++i)
				{
					sorted.push_back({ keys[i], static_cast<u32>(i) });
				}

				std::sort
				(
					sorted.begin(),
					sorted.end(),
					[](const Entry& a, const Entry& b) { return a.m_Key < b.m_Key; }
				);

				const auto find = [&](u64 key)
				{
					return std::lower_bound
					(
						sorted.begin(),
						sorted.end(),
						key,
						[](const Entry& e, u64 k) { return e.m_Key < k; }
					);
				};

				const f64 hit = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							for (u64 key : lookups)
							{
								total += find(key)->m_Value;
							}
						}
					}
				);

				const f64 miss = MedianNanoseconds
				(
					repeats * count,
					[&]()
					{
						for (u64 r = 0; r < repeats; ++r)
						{
							for (u64 key : misses)
							{
								total += find(key) == sorted.end();
							}
						}
					}
				);

				row("sorted vector", insert, hit, miss);
			}
			g_Sink = g_Sink + total;
		}
	}

	// ---- 5. short text ----------------------------------------------------------------------------------------------

	void ShortText()
	{
		std::printf("\n  one label built and read, ns per label\n");
		std::printf("%8s %14s %14s %14s\n", "length", "std::string", "+reserve", "stack buffer");

		for (const u64 length : { SHORT_LABEL_LENGTH, LONG_LABEL_LENGTH })
		{
			const u64 repeats = 1'000'000;
			u64 total = 0;
			const std::string piece(length - 4, 'x');

			const f64 plain = MedianNanoseconds
			(
				repeats,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						std::string label = piece;
						label += std::to_string(r % 1000);
						total += label.size() + static_cast<u8>(label[1]);
					}
				}
			);

			const f64 reserved = MedianNanoseconds
			(
				repeats,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						std::string label;
						label.reserve(length + 1);
						label += piece;
						label += std::to_string(r % 1000);
						total += label.size() + static_cast<u8>(label[1]);
					}
				}
			);

			const f64 stack = MedianNanoseconds
			(
				repeats,
				[&]()
				{
					for (u64 r = 0; r < repeats; ++r)
					{
						char label[LABEL_BUFFER_BYTES];
						const int written =
							std::snprintf(label, sizeof(label), "%s%u", piece.c_str(), static_cast<u32>(r % 1000));

						total += static_cast<u64>(written) + static_cast<u8>(label[1]);
					}
				}
			);

			g_Sink = g_Sink + total;
			std::printf("%8llu %14.2f %14.2f %14.2f\n", static_cast<unsigned long long>(length), plain, reserved, stack);
		}
	}
} // namespace

int main()
{
	core::Arena arena = core::CreateVirtualArena(ARENA_BYTES);

	if (!arena.m_Base)
	{
		std::printf("no arena\n");

		return 1;
	}

	std::printf
	(
		"container patterns, ns per element or operation, median of %u samples (std::vector uses global new: the CRT heap)\n",
		SAMPLE_COUNT
	);

	std::printf("\n1. temporary rows\n");
	TemporaryRowsFor<u32>("u32", arena);
	TemporaryRowsFor<Row16>("Row16", arena);
	TemporaryRowsFor<Row64>("Row64", arena);
	std::printf("\n2. persistent rows\n");
	PersistentRows();
	std::printf("\n3. lists of lists\n");
	ListsOfLists(arena);
	std::printf("\n4. key lookups\n");
	KeyLookups();
	std::printf("\n5. short text\n");
	ShortText();
	std::printf("\nsink %llu\n", static_cast<unsigned long long>(g_Sink));
	core::DestroyArena(arena);

	return 0;
}
