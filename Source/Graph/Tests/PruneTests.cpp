// Source/Graph/Tests/PruneTests.cpp
// The graph's undo history has a step limit and a byte limit: pruning releases the rows only a forgotten change kept,
// and keeps every row a surviving change can still bring back.
#include "doctest/doctest.h"

#include "Graph/Graph.h"

namespace
{
	using graph::Error;
	using graph::NodeHandle;

	graph::Graph MakeLimitedGraph(u32 stepLimit)
	{
		graph::GraphDesc desc;
		desc.m_NodeCapacity = 8;
		graph::Graph g = graph::CreateGraph(desc);
		undo::SetStepLimit(g.m_History, stepLimit);

		return g;
	}

	NodeHandle Add(graph::Graph& g)
	{
		NodeHandle node;
		REQUIRE(graph::AddNode(g, graph::NodeDesc{}, &node) == Error::NONE);

		return node;
	}
} // namespace

TEST_CASE("GraphHistoryHasTheDefaultStepLimit")
{
	graph::Graph g = graph::CreateGraph(graph::GraphDesc{});
	CHECK(g.m_History.m_StepLimit == undo::DEFAULT_STEP_LIMIT);
	graph::DestroyGraph(g);
}

TEST_CASE("PruningWaitsForSomeStepsPastTheLimit")
{
	constexpr u32 LIMIT = 16;
	constexpr u32 MOST_STEPS = LIMIT + LIMIT / 8; // besides the root
	graph::Graph g = MakeLimitedGraph(LIMIT);
	const NodeHandle node = Add(g); // edit 1

	for (u32 edit = 2; edit <= 3 * LIMIT; ++edit)
	{
		REQUIRE(graph::SetNodeParameter(g, node, static_cast<f32>(edit)) == Error::NONE);
		CHECK(undo::StepCount(g.m_History) - 1 <= MOST_STEPS);

		if (edit == MOST_STEPS)
		{
			CHECK(undo::StepCount(g.m_History) - 1 == MOST_STEPS); // past the limit, not pruned yet
		}

		if (edit == MOST_STEPS + 1)
		{
			CHECK(undo::StepCount(g.m_History) - 1 == LIMIT); // pruned down to the limit
		}
	}

	graph::DestroyGraph(g);
}

TEST_CASE("GraphHistoryIsPrunedPastItsByteLimit")
{
	constexpr u32 EDITS_BELOW_THE_LIMIT = 8;
	constexpr u32 EDIT_COUNT = 40;
	// far more steps than this test makes
	graph::Graph g = MakeLimitedGraph(undo::DEFAULT_STEP_LIMIT);

	const NodeHandle node = Add(g); // edit 1

	for (u32 edit = 2; edit <= EDITS_BELOW_THE_LIMIT; ++edit)
	{
		REQUIRE(graph::SetNodeParameter(g, node, static_cast<f32>(edit)) == Error::NONE);
	}

	undo::SetByteLimit(g.m_History, undo::HistoryBytes(g.m_History));

	for (u32 edit = EDITS_BELOW_THE_LIMIT + 1; edit <= EDIT_COUNT; ++edit)
	{
		REQUIRE(graph::SetNodeParameter(g, node, static_cast<f32>(edit)) == Error::NONE);
		CHECK(undo::HistoryBytes(g.m_History) <= g.m_History.m_ByteLimit);
	}

	CHECK(undo::StepCount(g.m_History) - 1 < EDIT_COUNT);
	CHECK(graph::Undo(g) == Error::NONE);
	graph::DestroyGraph(g);
}

TEST_CASE("PruningReleasesTheRowOfAForgottenRemoval")
{
	graph::Graph g = MakeLimitedGraph(1);
	const NodeHandle kept = Add(g);
	const NodeHandle removed = Add(g);
	REQUIRE(graph::RemoveNode(g, removed) == Error::NONE);
	REQUIRE(graph::SetNodeParameter(g, kept, 1.0f) == Error::NONE); // the removal becomes the root
	CHECK(g.m_History.m_Steps.size() == 2);
	const NodeHandle reused = Add(g);
	CHECK(reused.m_Index == removed.m_Index);
	CHECK(!graph::IsValid(g, removed));
	graph::DestroyGraph(g);
}

TEST_CASE("PruningAnAddKeepsTheRowALaterRemovalCanRestore")
{
	graph::Graph g = MakeLimitedGraph(1);
	const NodeHandle node = Add(g);
	REQUIRE(graph::RemoveNode(g, node) == Error::NONE); // the add becomes the root and is forgotten
	CHECK(g.m_History.m_Steps.size() == 2);
	REQUIRE(graph::Undo(g) == Error::NONE);
	CHECK(graph::IsValid(g, node));
	graph::DestroyGraph(g);
}

TEST_CASE("PruningABranchKeepsTheRowTheCurrentBranchRemoved")
{
	graph::Graph g = MakeLimitedGraph(undo::DEFAULT_STEP_LIMIT);
	const NodeHandle kept = Add(g);
	const NodeHandle node = Add(g);
	REQUIRE(graph::RemoveNode(g, node) == Error::NONE); // first branch
	REQUIRE(graph::Undo(g) == Error::NONE);
	REQUIRE(graph::SetNodeParameter(g, kept, 1.0f) == Error::NONE); // second branch
	undo::SetStepLimit(g.m_History, 1);
	// drops the first branch, keeps this removal
	REQUIRE(graph::RemoveNode(g, node) == Error::NONE);

	REQUIRE(graph::Undo(g) == Error::NONE);
	CHECK(graph::IsValid(g, node));
	graph::DestroyGraph(g);
}
