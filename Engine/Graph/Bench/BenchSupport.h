// Engine/Graph/Bench/BenchSupport.h
// What the graph benchmarks share: the number lists of their command lines and a cold start for the topological order.
// Paradigm: DOD. Free functions over text and the public graph tables; no state.
// Used by GraphBench.cpp, GraphParallelBench.cpp and Tests/SupportTests.cpp.
#pragma once

#include <charconv>
#include <string_view>
#include <system_error>
#include <vector>

#include "Graph/Graph.h"

namespace graph::bench
{
	// Reads "1000,10000" into `out`. False, with `out` empty, unless the whole text is whole numbers from 1 to the
	// largest u32 separated by single commas.
	[[nodiscard]] inline bool ParseCountList(std::string_view text, std::vector<u32>& out)
	{
		out.clear();
		const char* cursor = text.data();
		const char* const end = text.data() + text.size();
		while (true)
		{
			u32 count = 0;
			const std::from_chars_result result = std::from_chars(cursor, end, count);
			if (result.ec != std::errc{} || count == 0)
			{
				break;
			}
			out.push_back(count);
			if (result.ptr == end)
			{
				return true;
			}
			if (*result.ptr != ',')
			{
				break;
			}
			cursor = result.ptr + 1;
		}
		out.clear();
		return false;
	}

	// Marks the topology as changed without changing it: the next TopologicalOrder is a cold Kahn rebuild of a graph
	// that keeps its size, so every row of a table measures the same graph.
	inline void InvalidateTopologicalOrder(Graph& graph)
	{
		++graph.m_StructureVersion;
	}
} // namespace graph::bench
