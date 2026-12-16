// Source/Render/Tests/GraphMaterialPipelinesTests.cpp
// Host-free tests of the graph-material pipeline swap: a rebuild that fails keeps the last good pipelines, and a later
// good set replaces them and hands the old one back for destruction.

#include "doctest/doctest.h"

#include "Render/GraphMaterialPipelines.h"

namespace
{
	// Handles as the device would return them; generation 0 is the null handle.
	render::GraphMaterialPipelines MakeSet(u32 firstIndex, u64 blobHash, bool hasBothSides = true)
	{
		render::GraphMaterialPipelines set;
		set.m_FragmentShader = { .m_Index = firstIndex, .m_Generation = 1 };
		set.m_Pipeline = { .m_Index = firstIndex + 1, .m_Generation = 1 };
		set.m_PipelineBothSides = hasBothSides ? render::GraphicsPipelineHandle{ .m_Index = firstIndex + 2, .m_Generation = 1 }
											   : render::GraphicsPipelineHandle{};
		set.m_BlobHash = blobHash;

		return set;
	}

	constexpr u64 GOOD_BLOB = 0x1111;
	constexpr u64 BAD_BLOB = 0x2222;
	constexpr u64 NEXT_GOOD_BLOB = 0x3333;
} // namespace

TEST_CASE("FailedGraphPipelineRebuildKeepsTheLastGoodSet")
{
	render::GraphMaterialPipelines current;
	render::GraphMaterialPipelines retired;

	// First good set: nothing in use yet, so it is taken.
	const render::GraphMaterialPipelines good = MakeSet(10, GOOD_BLOB);
	CHECK(render::SwapGraphMaterialPipelines(current, good, retired));
	CHECK((current.m_Pipeline == good.m_Pipeline && current.m_BlobHash == GOOD_BLOB));
	CHECK(!render::IsComplete(retired)); // nothing was in use before: nothing to destroy

	// An edit compiles, but the double-sided pipeline cannot be made: the good set stays, the partial one is retired.
	const render::GraphMaterialPipelines partial = MakeSet(20, BAD_BLOB, false);
	CHECK(!render::SwapGraphMaterialPipelines(current, partial, retired));
	CHECK((current.m_Pipeline == good.m_Pipeline &&
		current.m_PipelineBothSides == good.m_PipelineBothSides));

	CHECK((current.m_FragmentShader == good.m_FragmentShader && current.m_BlobHash == GOOD_BLOB));
	CHECK((retired.m_Pipeline == partial.m_Pipeline &&
		retired.m_FragmentShader == partial.m_FragmentShader));

	// A later good edit replaces the set and hands the old one back for destruction.
	const render::GraphMaterialPipelines next = MakeSet(30, NEXT_GOOD_BLOB);
	CHECK(render::SwapGraphMaterialPipelines(current, next, retired));
	CHECK((current.m_Pipeline == next.m_Pipeline && current.m_BlobHash == NEXT_GOOD_BLOB));
	CHECK((retired.m_Pipeline == good.m_Pipeline &&
		retired.m_PipelineBothSides == good.m_PipelineBothSides));
}
