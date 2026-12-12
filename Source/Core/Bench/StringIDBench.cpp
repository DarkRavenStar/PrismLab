// Source/Core/Bench/StringIDBench.cpp
// Not a CTest test: core::StringTable (interned StringID) against a core::FlatMap<std::string, u32> name table, the shape the
// importers use today. Measures interning names with repeats, finding them by std::string_view, comparing names for equality
// and copying a list of names. Run the Release build: engine_core_string_id_bench [names] [repeats].
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "Core/FlatMap.h"
#include "Core/StringID.h"

namespace
{
	constexpr u32 DEFAULT_NAME_COUNT = 20000;
	constexpr u32 DEFAULT_REPEATS = 8; // each distinct name is interned this often
	constexpr u32 SAMPLE_COUNT = 7;

	template <typename Work>
	f64 MedianMicroseconds(Work work)
	{
		f64 samples[SAMPLE_COUNT] = {};

		for (f64& sample : samples)
		{
			const auto start = std::chrono::steady_clock::now();
			work();
			sample =
				std::chrono::duration<f64, std::micro>(std::chrono::steady_clock::now() - start)
					.count();
		}

		std::sort(samples, samples + SAMPLE_COUNT);

		return samples[SAMPLE_COUNT / 2];
	}

	volatile u64 g_Sink = 0; // keeps the measured results alive
} // namespace

int main(int argc, char** argv)
{
	const u32 nameCount =
		argc > 1 ? static_cast<u32>(std::strtoul(argv[1], nullptr, 10)) : DEFAULT_NAME_COUNT;
	const u32 repeats =
		argc > 2 ? static_cast<u32>(std::strtoul(argv[2], nullptr, 10)) : DEFAULT_REPEATS;
	// Names like a material graph's: a shared prefix, then a number; longer than the small-string buffer of std::string.
	std::vector<std::string> names;

	for (u32 repeat = 0; repeat < repeats; ++repeat)
	{
		for (u32 i = 0; i < nameCount; ++i)
		{
			names.push_back
			(
				"nodegraph_material/standard_surface_" + std::to_string((i * 7919u) % nameCount)
			);
		}
	}

	const f64 flatInsert = MedianMicroseconds
	(
		[&]
		{
			core::FlatMap<std::string, u32, core::StringHash> table;

			for (const std::string& name : names)
			{
				bool isNew = false;
				u32& id = table.FindOrInsert(name, isNew);

				if (isNew)
				{
					id = static_cast<u32>(table.Size());
				}

				g_Sink = g_Sink + id;
			}
		}
	);

	const f64 internInsert = MedianMicroseconds
	(
		[&]
		{
			core::StringTable table;

			for (const std::string& name : names)
			{
				g_Sink = g_Sink + core::InternStringID(table, name).m_Value;
			}
		}
	);

	core::FlatMap<std::string, u32, core::StringHash> flat;
	core::StringTable interned;
	std::vector<std::string> nameCopies;
	std::vector<core::StringID> ids;

	for (const std::string& name : names)
	{
		bool isNew = false;
		u32& id = flat.FindOrInsert(name, isNew);

		if (isNew)
		{
			id = static_cast<u32>(flat.Size());
		}

		ids.push_back(core::InternStringID(interned, name));
		nameCopies.push_back(name);
	}

	const f64 flatFind = MedianMicroseconds
	(
		[&]
		{
			for (const std::string& name : names)
			{
				g_Sink = g_Sink + *flat.Find(std::string_view(name));
			}
		}
	);

	const f64 internFind = MedianMicroseconds
	(
		[&]
		{
			for (const std::string& name : names)
			{
				g_Sink = g_Sink + core::FindStringID(interned, name).m_Value;
			}
		}
	);

	// Equality of neighbours in the list: what a "same name as before?" check costs.
	const f64 stringEqual = MedianMicroseconds
	(
		[&]
		{
			u64 equal = 0;

			for (size_t i = 1; i < nameCopies.size(); ++i)
			{
				equal += nameCopies[i] == nameCopies[i - 1 - (i % 3 == 0 ? 0 : (i - 1) % 2)];
			}

			g_Sink = g_Sink + equal;
		}
	);

	const f64 idEqual = MedianMicroseconds
	(
		[&]
		{
			u64 equal = 0;

			for (size_t i = 1; i < ids.size(); ++i)
			{
				equal += ids[i] == ids[i - 1 - (i % 3 == 0 ? 0 : (i - 1) % 2)];
			}

			g_Sink = g_Sink + equal;
		}
	);

	const f64 stringCopy = MedianMicroseconds
	(
		[&]
		{
			std::vector<std::string> copy = nameCopies;
			g_Sink = g_Sink + copy.size();
		}
	);

	const f64 idCopy = MedianMicroseconds
	(
		[&]
		{
			std::vector<core::StringID> copy = ids;
			g_Sink = g_Sink + copy.size();
		}
	);

	std::printf
	(
		"%u names x %u repeats, median of %u samples, microseconds:\n",
		nameCount,
		repeats,
		SAMPLE_COUNT
	);

	std::printf
	(
		"  intern     FlatMap<std::string> %10.1f   StringTable %10.1f\n",
		flatInsert,
		internInsert
	);

	std::printf
	(
		"  find       FlatMap<std::string> %10.1f   StringTable %10.1f\n",
		flatFind,
		internFind
	);

	std::printf
	(
		"  equality   std::string          %10.1f   StringID    %10.1f\n",
		stringEqual,
		idEqual
	);

	std::printf
	(
		"  copy list  std::string          %10.1f   StringID    %10.1f\n",
		stringCopy,
		idCopy
	);

	return 0;
}
