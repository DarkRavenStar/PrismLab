// source/render/tests/GraphMaterialPipelinesTests.cpp
// Host-free tests of the graph-material pipeline swap: a rebuild that fails keeps the last good pipelines, its blob is not
// rebuilt every frame, and a later good blob replaces the set and hands the old one back for destruction.
#include <render/GraphMaterialPipelines.h>
#include <test/TestFramework.h>

using namespace render;

namespace
{
// Handles as the device would return them; generation 0 is the null handle.
GraphMaterialPipelines MakeSet(u32 firstIndex, u64 blobHash, bool hasBothSides = true)
{
    GraphMaterialPipelines set;
    set.m_FragmentShader = { .m_Index = firstIndex, .m_Generation = 1 };
    set.m_Pipeline = { .m_Index = firstIndex + 1, .m_Generation = 1 };
    set.m_PipelineBothSides = hasBothSides ? GraphicsPipelineHandle{ .m_Index = firstIndex + 2, .m_Generation = 1 } : GraphicsPipelineHandle{};
    set.m_BlobHash = blobHash;
    return set;
}

constexpr u64 GOOD_BLOB = 0x1111;
constexpr u64 BAD_BLOB = 0x2222;
constexpr u64 NEXT_GOOD_BLOB = 0x3333;
}  // namespace

TEST_CASE(FailedGraphPipelineRebuildKeepsTheLastGoodSet)
{
    GraphMaterialPipelines current;
    u64 failedBlobHash = 0;
    GraphMaterialPipelines retired;

    // First good blob: nothing in use yet, so it is built and taken.
    TEST_CHECK(ShouldBuildGraphMaterialPipelines(current, failedBlobHash, GOOD_BLOB));
    const GraphMaterialPipelines good = MakeSet(10, GOOD_BLOB);
    TEST_CHECK(SwapGraphMaterialPipelines(current, good, failedBlobHash, retired));
    TEST_CHECK(current.m_Pipeline == good.m_Pipeline && current.m_BlobHash == GOOD_BLOB);
    TEST_CHECK(!IsComplete(retired));  // nothing was in use before: nothing to destroy
    TEST_CHECK(!ShouldBuildGraphMaterialPipelines(current, failedBlobHash, GOOD_BLOB));  // already drawing with it

    // An edit compiles, but the double-sided pipeline cannot be made: the good set stays, the partial one is retired.
    TEST_CHECK(ShouldBuildGraphMaterialPipelines(current, failedBlobHash, BAD_BLOB));
    const GraphMaterialPipelines partial = MakeSet(20, BAD_BLOB, false);
    TEST_CHECK(!SwapGraphMaterialPipelines(current, partial, failedBlobHash, retired));
    TEST_CHECK(current.m_Pipeline == good.m_Pipeline && current.m_PipelineBothSides == good.m_PipelineBothSides);
    TEST_CHECK(current.m_FragmentShader == good.m_FragmentShader && current.m_BlobHash == GOOD_BLOB);
    TEST_CHECK(retired.m_Pipeline == partial.m_Pipeline && retired.m_FragmentShader == partial.m_FragmentShader);
    TEST_CHECK(failedBlobHash == BAD_BLOB);
    // The next frame sees the same compiled blob: it is not rebuilt.
    TEST_CHECK(!ShouldBuildGraphMaterialPipelines(current, failedBlobHash, BAD_BLOB));

    // A later good edit replaces the set and hands the old one back for destruction.
    TEST_CHECK(ShouldBuildGraphMaterialPipelines(current, failedBlobHash, NEXT_GOOD_BLOB));
    const GraphMaterialPipelines next = MakeSet(30, NEXT_GOOD_BLOB);
    TEST_CHECK(SwapGraphMaterialPipelines(current, next, failedBlobHash, retired));
    TEST_CHECK(current.m_Pipeline == next.m_Pipeline && current.m_BlobHash == NEXT_GOOD_BLOB);
    TEST_CHECK(retired.m_Pipeline == good.m_Pipeline && retired.m_PipelineBothSides == good.m_PipelineBothSides);
    TEST_CHECK(failedBlobHash == 0);
}
