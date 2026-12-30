// Source/Material/Tests/MaterialAllocationTests.cpp
// operator new calls of one material recompile (Lower, Optimize, PlaceParameters, EmitHLSL).
//
// What is compiled:
//   - The chain of the material benchmarks.
//   - The editor reruns the recompile on every frame of a value drag (Editor/MaterialDocument.cpp, Update).
//
// What is checked:
//   - The scratch allocator's calls are counted apart (a core::AllocationTracker): they do not go through operator new.
//   - Reused buffers are also checked against a compile into new ones while the graph changes.
//
// Its own executable, because it replaces the global operator new to count.
// Counts only, no timing.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/TrackingAllocator.h"
#include "Material/Compiler.h"
#include "Material/HLSLBackend.h"
#include "Material/IR.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"

namespace
{
	constexpr u32 CHAIN_NODE_COUNT = 200; // the smaller chain of MaterialBench.cpp and AllocatorModesBench.cpp
	constexpr u32 WARM_UP_RUNS = 3; // the reused buffers reach their size
	constexpr u32 COUNTED_RUNS = 3;
	constexpr u32 SHORT_CHAIN_NODE_COUNT = 50; // the chain shrinks to this between two recompiles
	// Regression guards: the counts measured in the msvc Debug build (checked iterators add a block per container;
	// other builds count fewer).
	constexpr u64 FRESH_LOWER_OPTIMIZE_OPERATOR_NEW_LIMIT = 289;
	constexpr u64 RETURNING_EMIT_OPERATOR_NEW_LIMIT = 10;

	// Counts the global heap allocations of this test executable while m_IsCounting is set. The replaced operator new
	// below forwards to the C runtime. Atomics only keep a stray thread from tearing the numbers.
	struct HeapAllocationCounter
	{
		std::atomic<bool> m_IsCounting{ false };
		std::atomic<u64> m_Count{ 0 };
	};

	HeapAllocationCounter g_HeapCounter;

	void* CountedAllocate(std::size_t size, std::size_t alignment)
	{
		if (g_HeapCounter.m_IsCounting.load(std::memory_order_relaxed))
		{
			g_HeapCounter.m_Count.fetch_add(1, std::memory_order_relaxed);
		}

		void* memory = nullptr;
#if defined(_WIN32)
		memory = _aligned_malloc(size == 0 ? 1 : size, alignment);
#else
		memory = std::aligned_alloc(alignment, ((size == 0 ? 1 : size) + alignment - 1) / alignment * alignment);
#endif
		if (memory == nullptr)
		{
			throw std::bad_alloc();
		}

		return memory;
	}

	void CountedFree(void* memory)
	{
#if defined(_WIN32)
		_aligned_free(memory);
#else
		std::free(memory);
#endif
	}

	template <typename Body>
	u64 CountAllocations(Body&& body)
	{
		g_HeapCounter.m_Count.store(0);
		g_HeapCounter.m_IsCounting.store(true);
		body();
		g_HeapCounter.m_IsCounting.store(false);

		return g_HeapCounter.m_Count.load();
	}

	// Adds a node of the catalogue type `type` and links sockets: the two steps every graph below is made of.
	struct GraphBuilder
	{
		graph::Graph& m_Graph;
		const material::NodeCatalog& m_Catalog;
	};

	graph::NodeHandle AddNode(GraphBuilder& builder, const char* type)
	{
		graph::NodeHandle node;
		material::AddMaterialNode(builder.m_Graph, builder.m_Catalog, material::FindNodeType(builder.m_Catalog, type), &node);

		return node;
	}

	void LinkSockets(GraphBuilder& builder, graph::NodeHandle from, u32 output, graph::NodeHandle to, u32 input)
	{
		graph::AddLink
		(
			builder.m_Graph,
			graph::FindSocket(builder.m_Graph, from, graph::Direction::OUTPUT, output),
			graph::FindSocket(builder.m_Graph, to, graph::Direction::INPUT, input),
			nullptr
		);
	}

	// The chain of AllocatorModesBench.cpp: texture and value nodes feeding mixes and maths, then a surface and the output.
	void BuildChain(graph::Graph& g, const material::NodeCatalog& catalog, u32 nodeCount)
	{
		GraphBuilder builder{ .m_Graph = g, .m_Catalog = catalog };
		const graph::NodeHandle uv = AddNode(builder, "TextureCoordinate");
		graph::NodeHandle color = AddNode(builder, "ImageTexture");
		LinkSockets(builder, uv, 0, color, 0);
		graph::NodeHandle scalar = AddNode(builder, "Value");

		for (u32 i = 0; i + 6 < nodeCount; i += 2)
		{
			const graph::NodeHandle mix = AddNode(builder, i % 4 == 0 ? "MixColor" : "MultiplyColor");
			LinkSockets(builder, color, 0, mix, i % 4 == 0 ? 1 : 0);
			color = mix;
			static constexpr const char* const MATH_NODE_NAMES[] = { "Add", "Multiply", "Power" };
			const graph::NodeHandle math = AddNode(builder, MATH_NODE_NAMES[i % 3]);
			LinkSockets(builder, scalar, 0, math, 0);
			scalar = math;
		}

		const graph::NodeHandle clamp = AddNode(builder, "Clamp");
		LinkSockets(builder, scalar, 0, clamp, 0);
		const graph::NodeHandle surface = AddNode(builder, "OpenPbrSurface");
		LinkSockets(builder, color, 0, surface, 0);
		LinkSockets(builder, clamp, 0, surface, 2);
		const graph::NodeHandle output = AddNode(builder, "MaterialOutput");
		LinkSockets(builder, surface, 0, output, 0);
	}

	// Another shape than the chain: the colour goes through one multiply, the roughness through a power and a clamp.
	void BuildBranches(graph::Graph& g, const material::NodeCatalog& catalog)
	{
		GraphBuilder builder{ .m_Graph = g, .m_Catalog = catalog };
		const graph::NodeHandle uv = AddNode(builder, "TextureCoordinate");
		const graph::NodeHandle texture = AddNode(builder, "ImageTexture");
		LinkSockets(builder, uv, 0, texture, 0);
		const graph::NodeHandle tint = AddNode(builder, "MultiplyColor");
		LinkSockets(builder, texture, 0, tint, 0);
		const graph::NodeHandle roughness = AddNode(builder, "Value");
		const graph::NodeHandle power = AddNode(builder, "Power");
		LinkSockets(builder, roughness, 0, power, 0);
		const graph::NodeHandle clamp = AddNode(builder, "Clamp");
		LinkSockets(builder, power, 0, clamp, 0);
		const graph::NodeHandle surface = AddNode(builder, "OpenPbrSurface");
		LinkSockets(builder, tint, 0, surface, 0);
		LinkSockets(builder, clamp, 0, surface, 2);
		const graph::NodeHandle output = AddNode(builder, "MaterialOutput");
		LinkSockets(builder, surface, 0, output, 0);
	}

	// A surface without a MaterialOutput node: Lower fails (NO_OUTPUT).
	void BuildWithoutOutput(graph::Graph& g, const material::NodeCatalog& catalog)
	{
		GraphBuilder builder{ .m_Graph = g, .m_Catalog = catalog };
		const graph::NodeHandle uv = AddNode(builder, "TextureCoordinate");
		const graph::NodeHandle texture = AddNode(builder, "ImageTexture");
		LinkSockets(builder, uv, 0, texture, 0);
		const graph::NodeHandle surface = AddNode(builder, "OpenPbrSurface");
		LinkSockets(builder, texture, 0, surface, 0);
	}

	graph::Graph CreateMaterialGraph()
	{
		return graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules(), .m_ShouldRecordHistory = false });
	}

	void CreateCatalog(material::NodeCatalog& catalog)
	{
		reflect::Registry registry = reflect::MakeRegistry();
		material::RegisterNodeRecords(registry);
		std::string errors;
		REQUIRE(material::BuildNodeCatalog(registry, catalog, &errors));
	}

	struct Chain
	{
		material::NodeCatalog m_Catalog;
		graph::Graph m_Graph;
	};

	void CreateChain(Chain& chain)
	{
		CreateCatalog(chain.m_Catalog);
		chain.m_Graph = CreateMaterialGraph();
		BuildChain(chain.m_Graph, chain.m_Catalog, CHAIN_NODE_COUNT);
	}

	// Everything the editor keeps from one recompile to the next (Editor/MaterialDocument.cpp, Update).
	struct ReusedCompile
	{
		material::IR m_Ir;
		material::IR m_Spare;
		std::vector<material::Diagnostic> m_Diagnostics;
		std::vector<material::ParameterPlace> m_Places;
		std::string m_Hlsl;
		material::SocketDefaults m_Defaults; // kept too: a temporary would build its two vectors on every run
	};

	// One recompile into the kept buffers, as Update does it; false when the graph does not lower.
	bool CompileReused(ReusedCompile& compile, graph::Graph& g, const material::NodeCatalog& catalog, core::Allocator scratch)
	{
		compile.m_Diagnostics.clear();
		const bool isLowered =
			material::Lower(g, catalog, compile.m_Defaults, {}, compile.m_Ir, compile.m_Diagnostics, scratch);

		if (!isLowered)
		{
			return false;
		}

		material::Optimize(compile.m_Ir, compile.m_Spare, scratch);
		material::PlaceParameters(compile.m_Ir, compile.m_Places);
		material::EmitHLSL(compile.m_Ir, {}, compile.m_Places, compile.m_Hlsl);

		return true;
	}

	// The same graph compiled into new buffers through the returning forms: the reference a reused compile must match.
	void CheckSameAsFreshCompile
	(
		const ReusedCompile& compile,
		bool isLowered,
		graph::Graph& g,
		const material::NodeCatalog& catalog
	)
	{
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		const bool isFreshLowered = material::Lower(g, catalog, {}, {}, ir, diagnostics);
		REQUIRE(isLowered == isFreshLowered);
		CHECK(compile.m_Diagnostics.size() == diagnostics.size());

		if (!isFreshLowered)
		{
			return;
		}

		material::Optimize(ir);
		CHECK(material::DumpIR(compile.m_Ir) == material::DumpIR(ir));
		CHECK(compile.m_Places.size() == material::PlaceParameters(ir).size());
		CHECK(compile.m_Hlsl == material::EmitHLSL(ir));
	}
} // namespace

// Replacement global allocation functions (the whole test executable): count, then allocate. The default alignment goes through
// the same path so one release function matches every form.
void* operator new(std::size_t size)
{
	return CountedAllocate(size, alignof(std::max_align_t));
}

void* operator new[](std::size_t size)
{
	return CountedAllocate(size, alignof(std::max_align_t));
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
	return CountedAllocate(size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
	return CountedAllocate(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* memory) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::size_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::size_t) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::size_t, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept
{
	CountedFree(memory);
}

// A fresh IR per run, the shape of AllocatorModesBench.cpp (267 operator new per run at 200 nodes, Release).
TEST_CASE("MaterialLowerAndOptimizeIntoAFreshIRStaysUnderItsOperatorNewCount")
{
	Chain chain;
	CreateChain(chain);
	std::vector<material::Diagnostic> diagnostics;
	u64 most = 0;
	bool isLowered = true;

	for (u32 run = 0; run < WARM_UP_RUNS + COUNTED_RUNS; ++run)
	{
		const u64 count = CountAllocations
		(
			[&]
			{
				material::IR ir;
				isLowered = material::Lower(chain.m_Graph, chain.m_Catalog, {}, {}, ir, diagnostics) && isLowered;
				material::Optimize(ir);
			}
		);

		most = run < WARM_UP_RUNS ? most : std::max(most, count);
	}

	CHECK(isLowered);
	MESSAGE("Lower+Optimize, fresh IR, 200 nodes: ", most, " operator new per run (most of the counted runs)");
	CHECK(most <= FRESH_LOWER_OPTIMIZE_OPERATOR_NEW_LIMIT);
	graph::DestroyGraph(chain.m_Graph);
}

TEST_CASE("MaterialEmitHLSLStaysUnderItsOperatorNewCount")
{
	Chain chain;
	CreateChain(chain);
	std::vector<material::Diagnostic> diagnostics;
	material::IR ir;
	REQUIRE(material::Lower(chain.m_Graph, chain.m_Catalog, {}, {}, ir, diagnostics));
	material::Optimize(ir);
	u64 most = 0;
	std::string hlsl;

	for (u32 run = 0; run < WARM_UP_RUNS + COUNTED_RUNS; ++run)
	{
		const u64 count = CountAllocations
		(
			[&]
			{
				hlsl = material::EmitHLSL(ir);
			}
		);

		most = run < WARM_UP_RUNS ? most : std::max(most, count);
	}

	MESSAGE("EmitHLSL (returning form), 200 nodes, ", ir.Count(), " instructions: ", most, " operator new per run");
	CHECK(most <= RETURNING_EMIT_OPERATOR_NEW_LIMIT);
	graph::DestroyGraph(chain.m_Graph);
}

// The editor's shape: the buffers are kept from one recompile to the next, so a recompile of an unchanged graph calls no
// operator new once their capacities have settled. The scratch allocator is counted apart: its calls are not operator new
// (core::HeapAllocator is mimalloc or the binned heap; the editor passes a scratch arena, Editor/MaterialDocument.cpp).
TEST_CASE("MaterialRecompileIntoReusedBuffersCallsNoOperatorNew")
{
	Chain chain;
	CreateChain(chain);
	ReusedCompile compile;
	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator() };
	const core::Allocator scratch = core::TrackingAllocator(tracker);
	u64 most = 0;
	u64 mostScratchCalls = 0;
	bool isLowered = true;

	for (u32 run = 0; run < WARM_UP_RUNS + COUNTED_RUNS; ++run)
	{
		const u64 scratchCallsBefore = core::GetAllocationStats(tracker).m_AllocationCount;
		const u64 count = CountAllocations
		(
			[&]
			{
				isLowered = CompileReused(compile, chain.m_Graph, chain.m_Catalog, scratch) && isLowered;
			}
		);

		const u64 scratchCalls = core::GetAllocationStats(tracker).m_AllocationCount - scratchCallsBefore;
		most = run < WARM_UP_RUNS ? most : std::max(most, count);
		mostScratchCalls = run < WARM_UP_RUNS ? mostScratchCalls : std::max(mostScratchCalls, scratchCalls);
	}

	CHECK(isLowered);
	MESSAGE("Recompile into reused buffers, 200 nodes: ", most, " operator new, ", mostScratchCalls, " scratch calls per run");

	CHECK(most == 0);
	CHECK(core::GetAllocationStats(tracker).m_LiveCount == 0); // every scratch block was given back
	CheckSameAsFreshCompile(compile, isLowered, chain.m_Graph, chain.m_Catalog);
	graph::DestroyGraph(chain.m_Graph);
}

// The kept buffers across graphs that change: a long chain, a shorter one, another shape, one that does not lower, and the
// long chain again. Each recompile must give what a compile into new buffers gives.
TEST_CASE("MaterialRecompileIntoReusedBuffersFollowsChangingGraphs")
{
	material::NodeCatalog catalog;
	CreateCatalog(catalog);
	graph::Graph longChain = CreateMaterialGraph();
	BuildChain(longChain, catalog, CHAIN_NODE_COUNT);
	graph::Graph shortChain = CreateMaterialGraph();
	BuildChain(shortChain, catalog, SHORT_CHAIN_NODE_COUNT);
	graph::Graph branches = CreateMaterialGraph();
	BuildBranches(branches, catalog);
	graph::Graph broken = CreateMaterialGraph();
	BuildWithoutOutput(broken, catalog);
	graph::Graph* const sequence[] = { &longChain, &shortChain, &branches, &broken, &longChain, &branches };
	ReusedCompile compile;

	for (graph::Graph* g : sequence)
	{
		const bool isLowered = CompileReused(compile, *g, catalog, core::HeapAllocator());
		CheckSameAsFreshCompile(compile, isLowered, *g, catalog);
	}

	CHECK(!CompileReused(compile, broken, catalog, core::HeapAllocator()));
	graph::DestroyGraph(longChain);
	graph::DestroyGraph(shortChain);
	graph::DestroyGraph(branches);
	graph::DestroyGraph(broken);
}

// The spare may be the IR itself: Optimize then compacts through a spare of its own instead of emptying its input.
TEST_CASE("MaterialOptimizeWithTheIRAsItsOwnSpare")
{
	Chain chain;
	CreateChain(chain);
	std::vector<material::Diagnostic> diagnostics;
	material::IR ir;
	REQUIRE(material::Lower(chain.m_Graph, chain.m_Catalog, {}, {}, ir, diagnostics));
	material::IR reference;
	REQUIRE(material::Lower(chain.m_Graph, chain.m_Catalog, {}, {}, reference, diagnostics));
	material::Optimize(ir, ir, core::HeapAllocator());
	material::Optimize(reference);
	REQUIRE(ir.Count() > 0);
	CHECK(material::DumpIR(ir) == material::DumpIR(reference));
	graph::DestroyGraph(chain.m_Graph);
}
