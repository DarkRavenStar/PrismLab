// Source/Material/Bench/RecompileBench.cpp
// What the editor does on every frame of a value drag (Editor/MaterialDocument.cpp, Update):
// Lower, Optimize, PlaceParameters, EmitHLSL
// of one material, timed per recompile on the chain of the other material benchmarks. Two forms:
//   fresh   the returning forms into new buffers (every call builds new vectors and a new string)
//   reused  the forms that write into kept buffers (PRISMLAB_BENCH_REUSED_FORM; only where the library has them)
// Prints median and p95 of the recompile in microseconds per node count. Single thread, heap scratch allocator.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "ChainMaterial.h"

#include "Material/Compiler.h"
#include "Material/HLSLBackend.h"
#include "Material/IR.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"

namespace mat = material;

namespace
{
	constexpr u32 NODE_COUNTS[] = { 20, 200, 2000 };
	constexpr u32 WARM_UP_RUNS = 5;
	constexpr u32 DEFAULT_RUNS = 200;
	constexpr double MICROSECONDS_PER_SECOND = 1e6;
	constexpr double P95_FRACTION = 0.95;

	struct Timing
	{
		double m_MedianMicroseconds = 0.0;
		double m_P95Microseconds = 0.0;
		size_t m_HlslBytes = 0;
	};

	Timing Summarise(std::vector<double>& samples, size_t hlslBytes)
	{
		std::sort(samples.begin(), samples.end());

		return
		{ .m_MedianMicroseconds = samples[samples.size() / 2] * MICROSECONDS_PER_SECOND,
				 .m_P95Microseconds = samples[static_cast<size_t>(static_cast<double>(samples.size() - 1) * P95_FRACTION)] *
					 MICROSECONDS_PER_SECOND,
				 .m_HlslBytes = hlslBytes };
	}

	Timing TimeFresh(graph::Graph& g, const mat::NodeCatalog& catalogue, u32 runs)
	{
		std::vector<double> samples;
		size_t hlslBytes = 0;

		for (u32 run = 0; run < WARM_UP_RUNS + runs; ++run)
		{
			const double start = mat::bench::NowSeconds();
			mat::IR ir;
			std::vector<mat::Diagnostic> diagnostics;

			if (!mat::Lower(g, catalogue, {}, {}, ir, diagnostics))
			{
				return {};
			}

			mat::Optimize(ir);
			const std::vector<mat::ParameterPlace> places = mat::PlaceParameters(ir);
			const std::string text = mat::EmitHLSL(ir, {});
			const double seconds = mat::bench::NowSeconds() - start;
			hlslBytes = text.size() + places.size();

			if (run >= WARM_UP_RUNS)
			{
				samples.push_back(seconds);
			}
		}

		return Summarise(samples, hlslBytes);
	}

#if defined(PRISMLAB_BENCH_REUSED_FORM)
	Timing TimeReused(graph::Graph& g, const mat::NodeCatalog& catalogue, u32 runs)
	{
		std::vector<double> samples;
		mat::IR ir;
		mat::IR spare;
		std::vector<mat::Diagnostic> diagnostics;
		std::vector<mat::ParameterPlace> places;
		std::string text;
		mat::SocketDefaults defaults;

		for (u32 run = 0; run < WARM_UP_RUNS + runs; ++run)
		{
			const double start = mat::bench::NowSeconds();
			diagnostics.clear();

			if (!mat::Lower(g, catalogue, defaults, {}, ir, diagnostics, core::HeapAllocator()))
			{
				return {};
			}

			mat::Optimize(ir, spare, core::HeapAllocator());
			mat::PlaceParameters(ir, places);
			mat::EmitHLSL(ir, {}, places, text);
			const double seconds = mat::bench::NowSeconds() - start;

			if (run >= WARM_UP_RUNS)
			{
				samples.push_back(seconds);
			}
		}

		return Summarise(samples, text.size() + places.size());
	}
#endif
} // namespace

int main(int argc, char** argv)
{
	u32 runs = DEFAULT_RUNS;

	for (int i = 1; i + 1 < argc; ++i)
	{
		if (std::strcmp(argv[i], "--runs") == 0)
		{
			runs = static_cast<u32>(std::max(1, std::atoi(argv[i + 1])));
		}
	}

	reflect::Registry registry = reflect::MakeRegistry();
	mat::RegisterNodeRecords(registry);
	mat::NodeCatalog catalogue;
	std::string errors;

	if (!mat::BuildNodeCatalog(registry, catalogue, &errors))
	{
		std::printf("%s", errors.c_str());

		return 1;
	}

	std::printf("recompile of one material (Lower, Optimize, PlaceParameters, EmitHLSL), %u runs, microseconds\n", runs);
	std::printf("%6s | %-6s | %10s | %10s | %10s\n", "nodes", "form", "median us", "p95 us", "output B");

	for (const u32 nodes : NODE_COUNTS)
	{
		graph::Graph g = graph::CreateGraph({ .m_TypeRules = mat::MakeTypeRules(), .m_ShouldRecordHistory = false });
		mat::bench::BuildChain(g, catalogue, nodes);
		const Timing fresh = TimeFresh(g, catalogue, runs);
		std::printf
		(
			"%6u | %-6s | %10.2f | %10.2f | %10zu\n",
			nodes,
			"fresh",
			fresh.m_MedianMicroseconds,
			fresh.m_P95Microseconds,
			fresh.m_HlslBytes
		);
#if defined(PRISMLAB_BENCH_REUSED_FORM)
		const Timing reused = TimeReused(g, catalogue, runs);
		std::printf
		(
			"%6u | %-6s | %10.2f | %10.2f | %10zu\n",
			nodes,
			"reused",
			reused.m_MedianMicroseconds,
			reused.m_P95Microseconds,
			reused.m_HlslBytes
		);
#endif
		graph::DestroyGraph(g);
	}

	return 0;
}
