// Source/Render/Tests/FrameGraphComputeTests.cpp
// Host-free tests of the frame graph's compute and transfer passes: buffers as graph resources, storage textures, culling of
// compute passes, read-before-write for buffers, and the derived barriers (read after write, write after read, write after
// write).

#include <cstring>
#include <string>

#include "doctest/doctest.h"

#include "Render/FrameGraph/FrameGraph.h"

namespace rg = render;

namespace
{
	constexpr u32 TEXTURE_WIDTH = 256;
	constexpr u32 TEXTURE_HEIGHT = 128;
	constexpr u64 BUFFER_BYTES = 64;

	rg::FrameGraphTextureDesc MakeTextureDesc(const char* name, rg::TextureFormat format = rg::TextureFormat::RGBA8)
	{
		return
		{
			.m_DebugName = name,
			.m_Width = TEXTURE_WIDTH,
			.m_Height = TEXTURE_HEIGHT,
			.m_Format = format,
		};
	}

	void Nothing(const rg::FrameGraphPassContext&) {}

	bool HasBarrier(const rg::FrameGraph& graph, bool isBuffer, const char* name, u32 from, u32 to, rg::FrameGraphHazard hazard)
	{
		for (const rg::FrameGraphBarrier& barrier : graph.m_Barriers)
		{
			const std::string& resourceName = barrier.m_IsBuffer
				? graph.m_Buffers[barrier.m_Resource].m_Desc.m_DebugName
																 : graph.m_Textures[barrier.m_Resource].m_Desc.m_DebugName;

			if (barrier.m_IsBuffer == isBuffer && resourceName == name && barrier.m_FromCompiledPass == from &&
				barrier.m_ToCompiledPass == to && barrier.m_Hazard == hazard)
			{
				return true;
			}
		}

		return false;
	}
} // namespace

// The Hi-Z frame: a forward pass, a pyramid of two levels built by compute passes from its depth, a compute culling pass that
// reads the pyramid and writes draw arguments, and a second forward pass that loads what the first drew and reads the
// arguments.
TEST_CASE("HizFrameDerivesOrderBarriersAndAttachmentOps")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Preview"), false, 1);
	rg::MarkOutput(graph, target);
	const rg::FrameGraphBuffer arguments = rg::ImportBuffer(graph, { .m_DebugName = "Args", .m_Size = BUFFER_BYTES }, false, 2);

	const rg::FrameGraphBuffer history = rg::ImportBuffer(graph, { .m_DebugName = "History", .m_Size = BUFFER_BYTES }, true, 3);

	rg::FrameGraphTexture depth;
	rg::FrameGraphTexture level0;
	rg::FrameGraphTexture level1;
	rg::AddPass
	(
		graph,
		"Forward1",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
			depth = rg::CreateTransientTexture(builder, MakeTextureDesc("Depth", rg::TextureFormat::D32F));
			rg::WriteDepthAttachment(builder, depth, { .m_HasClear = true });
		},
		Nothing
	);

	rg::AddPass
	(
		graph,
		"HizLevel0",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
			rg::SampleTexture(builder, depth);
			level0 = rg::CreateTransientTexture(builder, MakeTextureDesc("Level0", rg::TextureFormat::R32F));

			rg::WriteStorageTexture(builder, level0);
		},
		Nothing
	);

	rg::AddPass
	(
		graph,
		"HizLevel1",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
			rg::SampleTexture(builder, level0);
			level1 = rg::CreateTransientTexture(builder, MakeTextureDesc("Level1", rg::TextureFormat::R32F));

			rg::WriteStorageTexture(builder, level1);
		},
		Nothing
	);

	rg::AddPass
	(
		graph,
		"Cull2",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
			rg::ReadBuffer(builder, history);
			rg::SampleTexture(builder, level1);
			rg::WriteBuffer(builder, arguments);
		},
		Nothing
	);

	rg::AddPass
	(
		graph,
		"Forward2",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_KeepsContents = true });
			rg::WriteDepthAttachment(builder, depth, { .m_KeepsContents = true });
			rg::ReadBuffer(builder, arguments);
		},
		Nothing
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	const rg::FrameGraphStats& stats = graph.m_Stats;
	CHECK((stats.m_DeclaredPassCount == 5 && stats.m_CulledPassCount == 0));
	CHECK((stats.m_RenderPassCount == 2 && stats.m_ComputePassCount == 3 && stats.m_MergedPassCount == 0));

	REQUIRE(graph.m_CompiledPasses.size() == 5);
	CHECK(graph.m_CompiledPasses[1].m_Type == rg::FrameGraphPassType::COMPUTE);
	// Depth: the first pass stores it (the pyramid reads it), the second one loads it.
	CHECK(graph.m_CompiledPasses[0].m_DepthAttachment.m_StoreOp == rg::StoreOp::STORE);
	CHECK(graph.m_CompiledPasses[4].m_DepthAttachment.m_LoadOp == rg::LoadOp::LOAD);
	CHECK
	(
		rg::GetRows(graph.m_CompiledColorAttachments, graph.m_CompiledPasses[4].m_ColorAttachments)[0].m_LoadOp ==
		rg::LoadOp::LOAD
	);

	// The barriers the order needs: read after write along the chain, and the draw arguments from the culling pass to the draw.
	CHECK(HasBarrier(graph, false, "Depth", 0, 1, rg::FrameGraphHazard::READ_AFTER_WRITE));
	CHECK(HasBarrier(graph, false, "Level0", 1, 2, rg::FrameGraphHazard::READ_AFTER_WRITE));
	CHECK(HasBarrier(graph, false, "Level1", 2, 3, rg::FrameGraphHazard::READ_AFTER_WRITE));
	CHECK(HasBarrier(graph, true, "Args", 3, 4, rg::FrameGraphHazard::READ_AFTER_WRITE));
	CHECK(HasBarrier(graph, false, "Preview", 0, 4, rg::FrameGraphHazard::READ_AFTER_WRITE));
	CHECK((stats.m_BarrierCount == graph.m_Barriers.size() && stats.m_BufferCount == 2));
	const std::string text = rg::DescribeFrameGraph(graph);
	CHECK((text.find("compute") != std::string::npos && text.find("barrier") != std::string::npos));
	const rg::FrameGraphDebugView view = rg::BuildDebugView(graph);
	CHECK((view.m_Passes[1].m_Type == rg::FrameGraphPassType::COMPUTE && view.m_Buffers.size() == 2));
}

TEST_CASE("ComputePassesAreCulledUnlessTheyWriteSomethingThatLives")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	const rg::FrameGraphBuffer table = rg::ImportBuffer(graph, { .m_DebugName = "Table", .m_Size = BUFFER_BYTES }, true, 5);

	rg::AddPass
	(
		graph,
		"Scratch",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
			const rg::FrameGraphTexture unused =
				rg::CreateTransientTexture(builder, MakeTextureDesc("Unused", rg::TextureFormat::R32F));

			rg::WriteStorageTexture(builder, unused);
		},
		Nothing
	);

	rg::AddPass
	(
		graph,
		"Update",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
			rg::WriteBuffer(builder, table);
		},
		Nothing
	);

	rg::AddPass
	(
		graph,
		"Draw",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
		},
		Nothing
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Passes[0].m_IsCulled); // a storage texture nobody reads
	CHECK(!graph.m_Passes[1].m_IsCulled); // an imported buffer outlives the frame
	CHECK((graph.m_Stats.m_ComputePassCount == 1 && graph.m_Stats.m_CulledPassCount == 1));
}

TEST_CASE("BufferReadBeforeWriteIsAnErrorUnlessItHasContent")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphBuffer empty = rg::ImportBuffer(graph, { .m_DebugName = "Empty", .m_Size = BUFFER_BYTES }, false, 1);

	const rg::FrameGraphBuffer filled = rg::ImportBuffer(graph, { .m_DebugName = "Filled", .m_Size = BUFFER_BYTES }, true, 2);

	const rg::FrameGraphBuffer out = rg::ImportBuffer(graph, { .m_DebugName = "Out", .m_Size = BUFFER_BYTES }, false, 3);

	rg::AddPass
	(
		graph,
		"Reader",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
			rg::ReadBuffer(builder, empty);
			rg::ReadBuffer(builder, filled);
			rg::WriteBuffer(builder, out);
		},
		Nothing
	);

	CHECK(!rg::CompileFrameGraph(graph, pool));
	REQUIRE(graph.m_Diagnostics.size() == 1);
	CHECK(graph.m_Diagnostics[0].m_Code == rg::FrameGraphDiagnostic::Code::READ_BEFORE_WRITE);
	CHECK(std::strstr(graph.m_Diagnostics[0].m_Message, "Empty") != nullptr);
}

TEST_CASE("ReadsBeforeAWriteOwnTheWriteAfterRead")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphBuffer history = rg::ImportBuffer(graph, { .m_DebugName = "History", .m_Size = BUFFER_BYTES }, true, 1);

	for (const char* name : { "ReadsA", "ReadsB" })
	{
		rg::AddPass
		(
			graph,
			name,
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
				rg::ReadBuffer(builder, history);
				rg::MarkSideEffect(builder);
			},
			Nothing
		);
	}

	rg::AddPass
	(
		graph,
		"Writes",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
			rg::WriteBuffer(builder, history);
		},
		Nothing
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(HasBarrier(graph, true, "History", 0, 2, rg::FrameGraphHazard::WRITE_AFTER_READ));
	CHECK(HasBarrier(graph, true, "History", 1, 2, rg::FrameGraphHazard::WRITE_AFTER_READ));
	CHECK(graph.m_Barriers.size() == 2);
}

TEST_CASE("ASampledTextureThatTheSamePassStorageWritesIsAFeedbackLoop")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	rg::AddPass
	(
		graph,
		"Loop",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
			rg::MarkSideEffect(builder);
			const rg::FrameGraphTexture level =
				rg::CreateTransientTexture(builder, MakeTextureDesc("Level", rg::TextureFormat::R32F));

			rg::WriteStorageTexture(builder, level);
			rg::SampleTexture(builder, level);
		},
		Nothing
	);

	CHECK(!rg::CompileFrameGraph(graph, pool));
	// (the same sample is also a read before any earlier pass wrote the level)
	bool hasFeedbackLoop = false;

	for (const rg::FrameGraphDiagnostic& diagnostic : graph.m_Diagnostics)
	{
		hasFeedbackLoop |= diagnostic.m_Code == rg::FrameGraphDiagnostic::Code::FEEDBACK_LOOP;
	}

	CHECK(hasFeedbackLoop);
}

// A layout change is a write of its own: a read stage that an earlier transition covered has to wait for the new one too.
TEST_CASE("AReadAfterALayoutChangeIsTransitionedAlsoWhenItsStageWasCoveredBefore")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	rg::FrameGraphTexture level;
	rg::AddPass
	(
		graph,
		"Writes",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			level = rg::CreateTransientTexture(builder, MakeTextureDesc("Level"));
			rg::WriteColorAttachment(builder, level, { .m_HasClear = true });
		},
		Nothing
	);

	const auto addReader = [&](const char* name, rg::FrameGraphPassType type, bool isStorage)
	{
		rg::AddPass
		(
			graph,
			name,
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::SetPassType(builder, type);
				rg::MarkSideEffect(builder);

				if (isStorage)
				{
					rg::ReadStorageTexture(builder, level);
				}
				else
				{
					rg::SampleTexture(builder, level);
				}
			},
			Nothing
		);
	};

	addReader("ComputeSamples", rg::FrameGraphPassType::COMPUTE, false);
	addReader("ComputeReadsStorage", rg::FrameGraphPassType::COMPUTE, true);
	addReader("RenderSamples", rg::FrameGraphPassType::RENDER, false); // back to the sampled layout, for the draw stages only
	addReader("ComputeSamplesAgain", rg::FrameGraphPassType::COMPUTE, false);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	REQUIRE(graph.m_CompiledPasses.size() == 5);

	for (const rg::FrameGraphCompiledPass& compiledPass : graph.m_CompiledPasses)
	{
		CHECK(compiledPass.m_TransitionCount == 1);
	}

	REQUIRE(graph.m_CompiledPasses[4].m_TransitionCount == 1);
	const rg::FrameGraphTransition& last = graph.m_Transitions[graph.m_CompiledPasses[4].m_FirstTransition];
	CHECK(last.m_Before.m_Layout == rg::TextureLayout::SHADER_READ);
	CHECK(last.m_After.m_Stages == rg::PipelineStageFlags::COMPUTE_SHADER);
}
