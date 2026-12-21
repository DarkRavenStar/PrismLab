// Source/Render/Tests/FrameGraphTests.cpp
// Host-free tests of the frame graph planning: culling, read-before-write validation, pass merging, load / store ops,
// attachment bytes, pool aliasing and reuse across frames, the debug view, the usage table and the planned transitions.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <new>
#include <random>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Arena.h"
#include "Render/FrameGraph/FrameGraph.h"

// Not under ThreadSanitizer, whose runtime defines the allocation functions (Cmake/Sanitizers.cmake); the test that counts is
// left out too.
#if !defined(PRISMLAB_THREAD_SANITIZER_BUILD)
#include "HeapAllocationCounting.h" // shared with ViewerDrawListAllocationTests
#endif

namespace rg = render;

namespace
{
	constexpr u32 TEXTURE_WIDTH = 256;
	constexpr u32 TEXTURE_HEIGHT = 128;
	constexpr u64 RGBA8_BYTES = static_cast<u64>(TEXTURE_WIDTH) * TEXTURE_HEIGHT * 4;
	constexpr u64 RGBA16F_BYTES = static_cast<u64>(TEXTURE_WIDTH) * TEXTURE_HEIGHT * 8;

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

	const rg::FrameGraphDiagnostic* FindDiagnostic(const rg::FrameGraph& graph, rg::FrameGraphDiagnostic::Code code)
	{
		for (const rg::FrameGraphDiagnostic& d : graph.m_Diagnostics)
		{
			if (d.m_Code == code)
			{
				return &d;
			}
		}

		return nullptr;
	}

	// The material preview of the renderer: one forward pass into an imported colour target with a transient depth, then a
	// readback.
	void BuildPreviewGraph(rg::FrameGraph& graph, bool hasReadback)
	{
		rg::ResetFrameGraph(graph);
		const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Preview"), false, 7);
		rg::MarkOutput(graph, target);
		rg::AddPass
		(
			graph,
			"Forward",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
				const rg::FrameGraphTexture depth =
					rg::CreateTransientTexture(builder, MakeTextureDesc("Depth", rg::TextureFormat::D32F));

				rg::WriteDepthAttachment
				(
					builder,
					depth,
					{
						.m_HasClear = true,
						.m_ClearValue =
						{
							{ 1.0f },
						},
					}
				);
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		if (hasReadback)
		{
			rg::AddPass
			(
				graph,
				"Readback",
				[&](rg::FrameGraphPassBuilder& builder)
				{
					rg::ReadbackTexture(builder, target);
				},
				[](const rg::FrameGraphPassContext&)
				{
				}
			);
		}
	}

	constexpr const char* WRITE_FIRST_PASS = "WriteFirst";
	constexpr const char* CONSUME_FIRST_PASS = "ConsumeFirst";
	constexpr const char* WRITE_SECOND_PASS = "WriteSecond";
	constexpr const char* CONSUME_SECOND_PASS = "ConsumeSecond";
	constexpr const char* WRITE_THIRD_PASS = "WriteThird";
	constexpr const char* CONSUME_THIRD_PASS = "ConsumeThird";
	constexpr const char* WRITE_EARLY_PASS = "WriteEarly";
	constexpr const char* CONSUME_EARLY_PASS = "ConsumeEarly";
	constexpr const char* WRITE_MIDDLE_PASS = "WriteMiddle";
	constexpr const char* CONSUME_MIDDLE_PASS = "ConsumeMiddle";
	constexpr const char* WRITE_LATE_PASS = "WriteLate";
	constexpr const char* CONSUME_LATE_PASS = "ConsumeLate";
	constexpr const char* WRITE_PASS = "Write";
	constexpr const char* READ_ALL_PASS = "ReadAll";
} // namespace

TEST_CASE("PreviewIsOneRenderPassAndStoresOnlyTheColour")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	BuildPreviewGraph(graph, true);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	const rg::FrameGraphStats& stats = graph.m_Stats;
	CHECK((stats.m_DeclaredPassCount == 2 && stats.m_CulledPassCount == 0));
	CHECK((stats.m_RenderPassCount == 1 && stats.m_CopyPassCount == 1));
	// Colour: cleared (no load), stored. Depth: cleared, never read later, so it stays in tile memory: no traffic.
	CHECK(stats.m_AttachmentBytes == RGBA8_BYTES);
	const rg::FrameGraphCompiledPass& group = graph.m_CompiledPasses[0];
	REQUIRE((group.m_ColorAttachments.m_Count == 1 && group.m_HasDepth));
	CHECK
	(
		(graph.m_CompiledColorAttachments[group.m_ColorAttachments.m_First].m_LoadOp == rg::LoadOp::CLEAR &&
		 graph.m_CompiledColorAttachments[group.m_ColorAttachments.m_First].m_StoreOp == rg::StoreOp::STORE)
	);

	CHECK((group.m_DepthAttachment.m_LoadOp == rg::LoadOp::CLEAR &&
		group.m_DepthAttachment.m_StoreOp == rg::StoreOp::DONT_CARE)
	);

	CHECK((group.m_Width == TEXTURE_WIDTH && group.m_Height == TEXTURE_HEIGHT));
	CHECK((stats.m_TransientTextureCount == 1 && stats.m_UsedPoolSlotCount == 1));
}

TEST_CASE("UnusedPassesAndTheirProducersAreCulled")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture ao;
	rg::FrameGraphTexture debug;
	rg::AddPass
	(
		graph,
		"Depth",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment
			(
				builder,
				rg::CreateTransientTexture(builder, MakeTextureDesc("DepthColour")),
				{ .m_HasClear = true }
			);
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"Ssao",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			ao = rg::CreateTransientTexture(builder, MakeTextureDesc("Ao"));
			rg::WriteColorAttachment(builder, ao, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"DebugView",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, ao);
			debug = rg::CreateTransientTexture(builder, MakeTextureDesc("Debug"));
			rg::WriteColorAttachment(builder, debug, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"Main",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	// only Main contributes
	CHECK((graph.m_Stats.m_DeclaredPassCount == 4 && graph.m_Stats.m_CulledPassCount == 3));

	CHECK
	(
		(graph.m_Stats.m_RenderPassCount == 1 && graph.m_Stats.m_TransientTextureCount == 0 &&
		 graph.m_Stats.m_UsedPoolSlotCount == 0)
	);
}

TEST_CASE("AProducerOfAnOutputsInputSurvives")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture hdr;
	rg::AddPass
	(
		graph,
		"Scene",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			hdr = rg::CreateTransientTexture(builder, MakeTextureDesc("Hdr", rg::TextureFormat::RGBA16F));
			rg::WriteColorAttachment(builder, hdr, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"Tonemap",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, hdr);
			rg::WriteColorAttachment(builder, target, {});
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK((graph.m_Stats.m_CulledPassCount == 0 && graph.m_Stats.m_RenderPassCount == 2));
	// Scene: hdr cleared and stored (Tonemap samples it). Tonemap: target overwritten (no load), stored (output).
	CHECK(graph.m_Stats.m_AttachmentBytes == RGBA16F_BYTES + RGBA8_BYTES);
	CHECK
	(
		rg::GetRows(graph.m_CompiledColorAttachments, graph.m_CompiledPasses[0].m_ColorAttachments)[0].m_StoreOp ==
		rg::StoreOp::STORE
	);

	CHECK
	(
		rg::GetRows(graph.m_CompiledColorAttachments, graph.m_CompiledPasses[1].m_ColorAttachments)[0].m_LoadOp ==
		rg::LoadOp::DONT_CARE
	);
}

TEST_CASE("ReadBeforeWriteIsAnError")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture blur;
	// The reader is declared before the writer: declaration order is the timeline, so this reads nothing.
	rg::AddPass
	(
		graph,
		"Compose",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			blur = rg::CreateTransientTexture(builder, MakeTextureDesc("Blur"));
			rg::WriteColorAttachment(builder, target, {});
			rg::SampleTexture(builder, blur);
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"Blur",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, blur, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	CHECK(!rg::CompileFrameGraph(graph, pool));
	const rg::FrameGraphDiagnostic* diagnostic = FindDiagnostic(graph, rg::FrameGraphDiagnostic::Code::READ_BEFORE_WRITE);

	REQUIRE(diagnostic != nullptr);
	CHECK((std::strcmp(diagnostic->m_PassName, "Compose") == 0 &&
		std::strcmp(diagnostic->m_TextureName, "Blur") == 0));

	CHECK(graph.m_Stats.m_ErrorCount >= 1);
}

TEST_CASE("LoadingATextureNobodyWroteIsAnError")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	// no content before the frame
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::AddPass
	(
		graph,
		"Overlay",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_KeepsContents = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	CHECK(!rg::CompileFrameGraph(graph, pool));
	CHECK(FindDiagnostic(graph, rg::FrameGraphDiagnostic::Code::READ_BEFORE_WRITE) != nullptr);

	rg::ResetFrameGraph(graph);
	// a persistent target that keeps its pixels
	const rg::FrameGraphTexture persistent = rg::ImportTexture(graph, MakeTextureDesc("Target"), true, 0);
	rg::MarkOutput(graph, persistent);
	rg::AddPass
	(
		graph,
		"Overlay",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, persistent, { .m_KeepsContents = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	CHECK(rg::CompileFrameGraph(graph, pool));
	CHECK
	(
		rg::GetRows(graph.m_CompiledColorAttachments, graph.m_CompiledPasses[0].m_ColorAttachments)[0].m_LoadOp ==
		rg::LoadOp::LOAD
	);

	CHECK(graph.m_Stats.m_AttachmentBytes == 2 * RGBA8_BYTES); // loaded and stored
}

TEST_CASE("SamplingWhatThePassWritesIsAFeedbackLoop")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), true, 0);
	rg::MarkOutput(graph, target);
	rg::AddPass
	(
		graph,
		"Smear",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, target);
			rg::WriteColorAttachment(builder, target, {});
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	CHECK(!rg::CompileFrameGraph(graph, pool));
	CHECK(FindDiagnostic(graph, rg::FrameGraphDiagnostic::Code::FEEDBACK_LOOP) != nullptr);
}

TEST_CASE("AdjacentPassesWithTheSameAttachmentsMerge")
{
	const auto build = [](rg::FrameGraph& graph, bool secondClears, bool secondSamples)
	{
		rg::ResetFrameGraph(graph);
		const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
		rg::MarkOutput(graph, target);
		rg::FrameGraphTexture depth;
		rg::AddPass
		(
			graph,
			"Opaque",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
				depth = rg::CreateTransientTexture(builder, MakeTextureDesc("Depth", rg::TextureFormat::D32F));

				rg::WriteDepthAttachment(builder, depth, { .m_HasClear = true });
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		rg::AddPass
		(
			graph,
			"Overlay",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::WriteColorAttachment(builder, target, { .m_KeepsContents = !secondClears, .m_HasClear = secondClears });

				rg::WriteDepthAttachment(builder, depth, { .m_KeepsContents = true });

				if (secondSamples)
				{
					rg::SampleTexture(builder, target);
				}
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);
	};

	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	build(graph, false, false);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK((graph.m_Stats.m_RenderPassCount == 1 && graph.m_Stats.m_MergedPassCount == 1));
	CHECK(graph.m_CompiledPasses[0].m_DeclaredPasses.m_Count == 2);
	// One render pass: the colour is cleared once and stored once, the depth never leaves tile memory.
	CHECK(graph.m_Stats.m_AttachmentBytes == RGBA8_BYTES);

	build(graph, true, false); // the second pass clears: it cannot continue the first one
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK((graph.m_Stats.m_RenderPassCount == 2 && graph.m_Stats.m_MergedPassCount == 0));

	// the second pass samples the attachment: the first must be finished and stored
	build(graph, false, true);

	CHECK(!rg::CompileFrameGraph(graph, pool)); // sampling and writing one texture is a feedback loop
	CHECK(FindDiagnostic(graph, rg::FrameGraphDiagnostic::Code::FEEDBACK_LOOP) != nullptr);
}

TEST_CASE("TransientsWithDisjointLifetimesShareAPoolSlot")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture a;
	rg::FrameGraphTexture b;
	rg::FrameGraphTexture c;
	rg::AddPass
	(
		graph,
		"P1",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			a = rg::CreateTransientTexture(builder, MakeTextureDesc("A"));
			rg::WriteColorAttachment(builder, a, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"P2",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, a);
			b = rg::CreateTransientTexture(builder, MakeTextureDesc("B"));
			rg::WriteColorAttachment(builder, b, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"P3",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, b);
			c = rg::CreateTransientTexture(builder, MakeTextureDesc("C"));
			rg::WriteColorAttachment(builder, c, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"P4",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, c);
			rg::WriteColorAttachment(builder, target, {});
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Stats.m_TransientTextureCount == 3);
	CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2); // A and C never live at the same time
	CHECK((graph.m_Stats.m_PoolBytesUsed == 2 * RGBA8_BYTES &&
		graph.m_Stats.m_TransientBytes == 3 * RGBA8_BYTES));

	CHECK(graph.m_Textures[a.m_Index].m_PoolSlot == graph.m_Textures[c.m_Index].m_PoolSlot);
	CHECK(graph.m_Textures[a.m_Index].m_PoolSlot != graph.m_Textures[b.m_Index].m_PoolSlot);
}

TEST_CASE("AReadbackSourceIsNeverAliasedByALaterPass")
{
	// The copy to the CPU runs in EndFrame, after every pass: a later transient of the same size and format must not take
	// over the readback source's slot, or its pixels would reach the CPU instead.
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture readBack;
	rg::FrameGraphTexture later;
	rg::AddPass
	(
		graph,
		"Draw",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			readBack = rg::CreateTransientTexture(builder, MakeTextureDesc("ReadBack"));
			rg::WriteColorAttachment(builder, readBack, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"Readback",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::ReadbackTexture(builder, readBack);
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"Later",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			later = rg::CreateTransientTexture(builder, MakeTextureDesc("Later"));
			rg::WriteColorAttachment(builder, later, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"Final",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, later);
			rg::WriteColorAttachment(builder, target, {});
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	const rg::FrameGraphTextureRecord& readBackRecord = graph.m_Textures[readBack.m_Index];
	CHECK(readBackRecord.m_LastCompiledPass == static_cast<i32>(graph.m_CompiledPasses.size()) - 1);
	CHECK(readBackRecord.m_PoolSlot != graph.m_Textures[later.m_Index].m_PoolSlot);
	CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2);
}

TEST_CASE("AnOutputTransientIsNeverAliasedByALaterPass")
{
	// An output is wanted after the last pass: a later transient of the same size and format must not take over its slot.
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture kept;
	rg::FrameGraphTexture later;
	rg::AddPass
	(
		graph,
		"Draw",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			kept = rg::CreateTransientTexture(builder, MakeTextureDesc("Kept"));
			rg::WriteColorAttachment(builder, kept, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::MarkOutput(graph, kept);
	rg::AddPass
	(
		graph,
		"Later",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			later = rg::CreateTransientTexture(builder, MakeTextureDesc("Later"));
			rg::WriteColorAttachment(builder, later, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"Final",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, later);
			rg::WriteColorAttachment(builder, target, {});
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	const rg::FrameGraphTextureRecord& keptRecord = graph.m_Textures[kept.m_Index];
	CHECK(keptRecord.m_LastCompiledPass == static_cast<i32>(graph.m_CompiledPasses.size()) - 1);
	CHECK(keptRecord.m_PoolSlot != graph.m_Textures[later.m_Index].m_PoolSlot);
	CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2);
}

TEST_CASE("ACopyPassWithoutASourceFailsCompile")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	rg::AddPass
	(
		graph,
		"Readback",
		[](rg::FrameGraphPassBuilder& builder)
		{
			rg::ReadbackTexture(builder, rg::FrameGraphTexture{});
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	CHECK_FALSE(rg::CompileFrameGraph(graph, pool));
	CHECK(FindDiagnostic(graph, rg::FrameGraphDiagnostic::Code::INVALID_TEXTURE_HANDLE) != nullptr);
}

TEST_CASE("ADeclarationAfterTheNextPassBeganFailsCompile")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphBuffer rows = rg::ImportBuffer(graph, { .m_DebugName = "Rows" }, true, 1);
	rg::FrameGraphPassBuilder first = rg::BeginPass(graph, "First");
	rg::MarkSideEffect(first);
	rg::FrameGraphPassBuilder second = rg::BeginPass(graph, "Second");
	rg::MarkSideEffect(second);
	rg::ReadBuffer(first, rows);
	CHECK(graph.m_PassReadBuffers.empty()); // the late row is dropped, not given to another pass
	CHECK_FALSE(rg::CompileFrameGraph(graph, pool));
	const rg::FrameGraphDiagnostic* diagnostic =
		FindDiagnostic(graph, rg::FrameGraphDiagnostic::Code::DECLARATION_OUTSIDE_SETUP);

	REQUIRE(diagnostic != nullptr);
	CHECK(std::strcmp(diagnostic->m_PassName, "First") == 0);
}

TEST_CASE("RenderPassesWithABufferHazardAreNotMerged")
{
	// Two passes with the same attachments would merge; the second reading, or writing, a buffer the first wrote needs a barrier
	// between them, which a merged render pass cannot record.
	enum class SecondUse
	{
		NONE,
		READS_BUFFER,
		WRITES_BUFFER,
	};

	const auto build = [](rg::FrameGraph& graph, SecondUse secondUse)
	{
		rg::ResetFrameGraph(graph);
		const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 7);
		const rg::FrameGraphBuffer rows = rg::ImportBuffer(graph, { .m_DebugName = "Rows" }, true, 1);
		rg::MarkOutput(graph, target);
		rg::AddPass
		(
			graph,
			"First",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
				rg::WriteBuffer(builder, rows);
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		rg::AddPass
		(
			graph,
			"Second",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::WriteColorAttachment(builder, target, { .m_KeepsContents = true });

				if (secondUse == SecondUse::READS_BUFFER)
				{
					rg::ReadBuffer(builder, rows);
				}

				if (secondUse == SecondUse::WRITES_BUFFER)
				{
					rg::WriteBuffer(builder, rows);
				}
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);
	};

	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	build(graph, SecondUse::NONE);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK((graph.m_Stats.m_RenderPassCount == 1 && graph.m_Stats.m_MergedPassCount == 1));

	build(graph, SecondUse::READS_BUFFER);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK((graph.m_Stats.m_RenderPassCount == 2 && graph.m_Stats.m_MergedPassCount == 0));

	build(graph, SecondUse::WRITES_BUFFER);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK((graph.m_Stats.m_RenderPassCount == 2 && graph.m_Stats.m_MergedPassCount == 0));
}

TEST_CASE("StorageDestructorsRunInReverseRegistrationOrder")
{
	static std::vector<int> destroyedOrder;
	destroyedOrder.clear();
	rg::FrameGraph graph;
	int first = 1;
	int second = 2;
	int third = 3;
	const auto destroy = [](void* object)
	{
		destroyedOrder.push_back(*static_cast<int*>(object));
	};

	// the callbacks are plain function pointers: a captureless lambda converts
	for (int* object : { &first, &second, &third })
	{
		void* memory = rg::AllocateFrameGraphStorage(graph, sizeof(int), alignof(int), destroy);
		REQUIRE(memory != nullptr);
		*static_cast<int*>(memory) = *object;
	}

	rg::ResetFrameGraph(graph);
	REQUIRE(destroyedOrder.size() == 3);
	CHECK(destroyedOrder[0] == 3);
	CHECK(destroyedOrder[1] == 2);
	CHECK(destroyedOrder[2] == 1);
}

TEST_CASE("TheSinglePassSettersOfAnOlderBuilderAreDroppedAndReported")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture depth = rg::ImportTexture(graph, MakeTextureDesc("Depth"), false, 0);
	rg::FrameGraphPassBuilder first = rg::BeginPass(graph, "First");
	rg::MarkSideEffect(first);
	rg::FrameGraphPassBuilder second = rg::BeginPass(graph, "Second");
	rg::MarkSideEffect(second);
	rg::SetPassType(first, rg::FrameGraphPassType::COMPUTE);
	rg::WriteDepthAttachment(first, depth, { .m_HasClear = true });
	rg::ReadbackTexture(first, depth);
	// none of the late calls reached the first pass: it keeps its type, has no depth and no readback source
	CHECK(graph.m_Passes[0].m_Type == rg::FrameGraphPassType::RENDER);
	CHECK_FALSE(rg::IsValid(graph.m_Passes[0].m_DepthAttachment.m_Texture));
	CHECK_FALSE(rg::IsValid(graph.m_Passes[0].m_ReadbackSource));
	CHECK(graph.m_Passes[0].m_HasLateDeclaration);
	CHECK_FALSE(rg::CompileFrameGraph(graph, pool));
	CHECK(FindDiagnostic(graph, rg::FrameGraphDiagnostic::Code::DECLARATION_OUTSIDE_SETUP) != nullptr);
}

TEST_CASE("DifferentFormatsOrSizesDoNotShareASlot")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture a;
	rg::FrameGraphTexture b;
	rg::AddPass
	(
		graph,
		"P1",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			a = rg::CreateTransientTexture(builder, MakeTextureDesc("A"));
			rg::WriteColorAttachment(builder, a, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"P2",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, a);
			b = rg::CreateTransientTexture(builder, MakeTextureDesc("B", rg::TextureFormat::RGBA16F));
			rg::WriteColorAttachment(builder, b, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"P3",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, b);
			rg::WriteColorAttachment(builder, target, {});
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2);
}

TEST_CASE("AComputeWritableTextureNeverSharesASlotWithAPlainOne")
{
	// A is dead before B is made and both have the same size and format: only the declared storage usage keeps them apart.
	const auto build = [](rg::FrameGraph& graph, bool isSecondComputeWritable)
	{
		rg::ResetFrameGraph(graph);
		const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
		rg::MarkOutput(graph, target);
		rg::FrameGraphTexture a;
		rg::FrameGraphTexture b;
		rg::AddPass
		(
			graph,
			"P1",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				a = rg::CreateTransientTexture(builder, MakeTextureDesc("A", rg::TextureFormat::R32F));
				rg::WriteColorAttachment(builder, a, { .m_HasClear = true });
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		rg::AddPass
		(
			graph,
			"P2",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::SampleTexture(builder, a);
				rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		rg::AddPass
		(
			graph,
			"P3",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::FrameGraphTextureDesc desc = MakeTextureDesc("B", rg::TextureFormat::R32F);
				desc.m_IsComputeWritable = isSecondComputeWritable;
				b = rg::CreateTransientTexture(builder, desc);
				rg::WriteColorAttachment(builder, b, { .m_HasClear = true });
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		rg::AddPass
		(
			graph,
			"P4",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::SampleTexture(builder, b);
				rg::WriteColorAttachment(builder, target, { .m_KeepsContents = true });
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);
	};

	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	build(graph, false);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Stats.m_UsedPoolSlotCount == 1);

	build(graph, true);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2);
}

// Reference model of the aliasing plan: slots largest first, each at the lowest aligned offset among 0 and the ends of
// the slots placed before it that are alive at the same time and do not collide with any of them (candidate by candidate).
namespace
{
	constexpr u32 ALIASING_TRIAL_COUNT = 300;
	constexpr u32 ALIASING_MAX_SLOTS = 12;
	constexpr i32 ALIASING_LAST_PASS = 9;
	constexpr u64 ALIASING_UNIT_BYTES = 256;
	constexpr u64 ALIASING_ALIGNMENTS[] = { 1, 64, 256, 4096 };

	u32 NextRandom(u32& state)
	{
		state = state * 1664525u + 1013904223u;

		return state >> 8;
	}

	std::vector<u64> ReferenceOffsets(
		const std::vector<u64>& bytes,
		const std::vector<u64>& alignments,
		const std::vector<i32>& first,
		const std::vector<i32>& last
	)
	{
		std::vector<u32> order;
		std::vector<u64> offsets(bytes.size(), 0);

		for (u32 slot = 0; slot < bytes.size(); ++slot)
		{
			order.push_back(slot);
		}

		std::sort
		(
			order.begin(),
			order.end(),
			[&](u32 a, u32 b)
			{
				return bytes[a] != bytes[b] ? bytes[a] > bytes[b] : a < b;
			}
		);

		std::vector<u32> placed;

		for (const u32 slot : order)
		{
			std::vector<u64> candidates = { 0 };
			std::vector<u32> alive;

			for (const u32 other : placed)
			{
				if (first[slot] <= last[other] && first[other] <= last[slot])
				{
					alive.push_back(other);
					candidates.push_back(offsets[other] + bytes[other]);
				}
			}

			std::sort(candidates.begin(), candidates.end());

			for (const u64 candidate : candidates)
			{
				const u64 offset = (candidate + alignments[slot] - 1) / alignments[slot] * alignments[slot];
				bool isFree = true;

				for (const u32 other : alive)
				{
					isFree &= !(offset < offsets[other] + bytes[other] && offsets[other] < offset + bytes[slot]);
				}

				if (isFree)
				{
					offsets[slot] = offset;
					break;
				}
			}

			placed.push_back(slot);
		}

		return offsets;
	}
} // namespace

// What one random render pass declares: -1 = nothing.
namespace
{
	constexpr u32 MERGE_TRIAL_COUNT = 200;
	constexpr u32 MERGE_MAX_PASSES = 10;
	constexpr u32 MERGE_TEXTURE_COUNT = 3;
	constexpr u32 MERGE_BUFFER_COUNT = 2;

	struct RandomPassSpec
	{
		i32 m_Color = 0;
		bool m_KeepsContents = false;
		i32 m_Sampled = -1;
		i32 m_ReadBuffer = -1;
		i32 m_WriteBuffer = -1;
	};

	// The merge rule written out again: the pass continues the group when it has the group's colour target, keeps what was drawn,
	// does not sample that target and has no buffer hazard with any pass already in the group.
	bool ReferenceCanMerge(const std::vector<RandomPassSpec>& specs, const std::vector<u32>& group, const RandomPassSpec& pass)
	{
		const RandomPassSpec& first = specs[group.front()];
		bool canMerge = pass.m_Color == first.m_Color && pass.m_KeepsContents && pass.m_Sampled != first.m_Color;

		for (const u32 member : group)
		{
			const RandomPassSpec& earlier = specs[member];
			const bool readsWritten = pass.m_ReadBuffer >= 0 && pass.m_ReadBuffer == earlier.m_WriteBuffer;
			const bool writesRead = pass.m_WriteBuffer >= 0 && pass.m_WriteBuffer == earlier.m_ReadBuffer;
			const bool writesWritten = pass.m_WriteBuffer >= 0 && pass.m_WriteBuffer == earlier.m_WriteBuffer;

			canMerge &= !readsWritten && !writesRead && !writesWritten;
		}

		return canMerge;
	}
} // namespace

TEST_CASE("RenderPassGroupsMatchTheMergeReferenceModelOnRandomPasses")
{
	u32 state = 777;

	for (u32 trial = 0; trial < MERGE_TRIAL_COUNT; ++trial)
	{
		const u32 passCount = 1 + NextRandom(state) % MERGE_MAX_PASSES;
		std::vector<RandomPassSpec> specs(passCount);
		rg::FrameGraph graph;
		rg::FrameGraphPool pool;
		rg::ResetFrameGraph(graph);
		rg::FrameGraphTexture textures[MERGE_TEXTURE_COUNT];
		rg::FrameGraphBuffer buffers[MERGE_BUFFER_COUNT];

		for (u32 t = 0; t < MERGE_TEXTURE_COUNT; ++t)
		{
			textures[t] = rg::ImportTexture(graph, MakeTextureDesc("Target"), true, t + 1);
			rg::MarkOutput(graph, textures[t]);
		}

		for (u32 b = 0; b < MERGE_BUFFER_COUNT; ++b)
		{
			buffers[b] = rg::ImportBuffer(graph, { .m_DebugName = "Rows" }, true, b + 1);
		}

		for (RandomPassSpec& spec : specs)
		{
			spec.m_Color = static_cast<i32>(NextRandom(state) % 2); // few targets, so equal ones are common
			spec.m_KeepsContents = NextRandom(state) % 4 != 0;
			spec.m_Sampled = NextRandom(state) % 3 == 0 ? static_cast<i32>(NextRandom(state) % MERGE_TEXTURE_COUNT) : -1;
			spec.m_Sampled = spec.m_Sampled == spec.m_Color ? -1 : spec.m_Sampled; // sampling the own target is a feedback loop
			const u32 bufferUse = NextRandom(state) % 4;
			spec.m_ReadBuffer =
				bufferUse == 1 || bufferUse == 3 ? static_cast<i32>(NextRandom(state) % MERGE_BUFFER_COUNT) : -1;
			spec.m_WriteBuffer =
				bufferUse == 2 || bufferUse == 3 ? static_cast<i32>(NextRandom(state) % MERGE_BUFFER_COUNT) : -1;
			// read and write: a feedback loop
			spec.m_WriteBuffer = spec.m_WriteBuffer == spec.m_ReadBuffer ? -1 : spec.m_WriteBuffer;

			rg::AddPass
			(
				graph,
				"Pass",
				[&](rg::FrameGraphPassBuilder& builder)
				{
					rg::WriteColorAttachment
					(
						builder,
						textures[spec.m_Color],
						{ .m_KeepsContents = spec.m_KeepsContents, .m_HasClear = !spec.m_KeepsContents }
					);

					if (spec.m_Sampled >= 0)
					{
						rg::SampleTexture(builder, textures[spec.m_Sampled]);
					}

					if (spec.m_ReadBuffer >= 0)
					{
						rg::ReadBuffer(builder, buffers[spec.m_ReadBuffer]);
					}

					if (spec.m_WriteBuffer >= 0)
					{
						rg::WriteBuffer(builder, buffers[spec.m_WriteBuffer]);
					}
				},
				[](const rg::FrameGraphPassContext&)
				{
				}
			);
		}

		REQUIRE(rg::CompileFrameGraph(graph, pool));

		// the reference grouping of the passes in declaration order
		std::vector<std::vector<u32>> expectedGroups;

		for (u32 i = 0; i < passCount; ++i)
		{
			if (!expectedGroups.empty() && ReferenceCanMerge(specs, expectedGroups.back(), specs[i]))
			{
				expectedGroups.back().push_back(i);
			}
			else
			{
				expectedGroups.push_back({ i });
			}
		}

		REQUIRE(graph.m_CompiledPasses.size() == expectedGroups.size());

		for (size_t g = 0; g < expectedGroups.size(); ++g)
		{
			const std::span<const u32> declared =
				rg::GetRows(graph.m_CompiledDeclaredPasses, graph.m_CompiledPasses[g].m_DeclaredPasses);

			REQUIRE(declared.size() == expectedGroups[g].size());

			for (size_t k = 0; k < declared.size(); ++k)
			{
				CHECK(declared[k] == expectedGroups[g][k]);
			}
		}
	}
}

TEST_CASE("AliasingPlanMatchesTheReferenceModelOnRandomLifetimes")
{
	u32 state = 12345;

	for (u32 trial = 0; trial < ALIASING_TRIAL_COUNT; ++trial)
	{
		const u32 slotCount = 2 + NextRandom(state) % (ALIASING_MAX_SLOTS - 1);
		std::vector<u64> bytes(slotCount);
		std::vector<u64> alignments(slotCount);
		std::vector<i32> first(slotCount);
		std::vector<i32> last(slotCount);
		rg::FrameGraph graph;

		for (u32 slot = 0; slot < slotCount; ++slot)
		{
			bytes[slot] = (1 + NextRandom(state) % 16) * ALIASING_UNIT_BYTES;
			alignments[slot] = ALIASING_ALIGNMENTS[NextRandom(state) % 4];
			first[slot] = static_cast<i32>(NextRandom(state) % (ALIASING_LAST_PASS + 1));
			last[slot] = first[slot] + static_cast<i32>(NextRandom(state) % (ALIASING_LAST_PASS + 1 - first[slot]));
			rg::FrameGraphTextureRecord record;
			record.m_PoolSlot = static_cast<i32>(slot);
			record.m_FirstCompiledPass = first[slot];
			record.m_LastCompiledPass = last[slot];
			graph.m_Textures.push_back(record);
		}

		const rg::FrameGraphAliasingPlan plan = rg::PlanAliasing(graph, bytes, alignments);
		const std::vector<u64> expected = ReferenceOffsets(bytes, alignments, first, last);
		u64 expectedTotal = 0;

		for (u32 slot = 0; slot < slotCount; ++slot)
		{
			CHECK(plan.m_Offsets[slot] == expected[slot]);
			CHECK(plan.m_Offsets[slot] % alignments[slot] == 0);
			expectedTotal = std::max(expectedTotal, expected[slot] + bytes[slot]);

			for (u32 other = slot + 1; other < slotCount; ++other)
			{
				const bool isAliveTogether = first[slot] <= last[other] && first[other] <= last[slot];
				const bool isOverlapping = plan.m_Offsets[slot] < plan.m_Offsets[other] + bytes[other] &&
					plan.m_Offsets[other] < plan.m_Offsets[slot] + bytes[slot];

				CHECK_FALSE((isAliveTogether && isOverlapping));
			}
		}

		CHECK(plan.m_TotalBytes == expectedTotal);
	}
}

// A -> B -> C -> target, each sampled by the next pass only: A and C are never alive at the same time, so the aliasing plan
// lets them share bytes, while B overlaps both in time and must sit apart from each.
TEST_CASE("AliasingSharesMemoryBetweenDisjointLifetimesOnly")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture a;
	rg::FrameGraphTexture b;
	rg::FrameGraphTexture c;
	rg::AddPass
	(
		graph,
		"P1",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			a = rg::CreateTransientTexture(builder, MakeTextureDesc("A"));
			rg::WriteColorAttachment(builder, a, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"P2",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, a);
			b = rg::CreateTransientTexture(builder, MakeTextureDesc("B", rg::TextureFormat::RGBA16F));
			rg::WriteColorAttachment(builder, b, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"P3",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, b);
			c = rg::CreateTransientTexture(builder, MakeTextureDesc("C", rg::TextureFormat::RGBA32F));
			rg::WriteColorAttachment(builder, c, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"P4",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, c);
			rg::WriteColorAttachment(builder, target, {});
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	REQUIRE(pool.m_Slots.size() == 3);
	const auto slotOf = [&](rg::FrameGraphTexture texture)
	{
		return static_cast<size_t>(graph.m_Textures[texture.m_Index].m_PoolSlot);
	};

	std::vector<u64> bytes(pool.m_Slots.size());

	for (size_t slot = 0; slot < pool.m_Slots.size(); ++slot)
	{
		bytes[slot] = rg::TextureBytes(pool.m_Slots[slot].m_Desc);
	}

	const std::vector<u64> alignments(pool.m_Slots.size(), 256);
	const rg::FrameGraphAliasingPlan plan = rg::PlanAliasing(graph, bytes, alignments);
	const auto overlaps = [&](size_t x, size_t y)
	{
		return plan.m_Offsets[x] < plan.m_Offsets[y] + bytes[y] && plan.m_Offsets[y] < plan.m_Offsets[x] + bytes[x];
	};

	CHECK((plan.m_IsPlaced[slotOf(a)] && plan.m_IsPlaced[slotOf(b)] && plan.m_IsPlaced[slotOf(c)]));
	CHECK(!overlaps(slotOf(a), slotOf(b)));
	CHECK(!overlaps(slotOf(b), slotOf(c)));
	// disjoint lifetimes: the smaller one sits inside the larger one's bytes
	CHECK(overlaps(slotOf(a), slotOf(c)));

	CHECK(plan.m_TotalBytes < plan.m_UnaliasedBytes);
	CHECK(plan.m_TotalBytes == bytes[slotOf(c)] + bytes[slotOf(b)]);

	for (size_t slot = 0; slot < pool.m_Slots.size(); ++slot)
	{
		CHECK(plan.m_Offsets[slot] % 256 == 0);
	}
}

TEST_CASE("ThePoolPersistsAcrossFramesAndTrimsIdleSlots")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	BuildPreviewGraph(graph, false);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(pool.m_Slots.size() == 1);

	for (int frame = 0; frame < 5; ++frame)
	{
		BuildPreviewGraph(graph, false);
		REQUIRE(rg::CompileFrameGraph(graph, pool));
		// the same slot every frame: no growth
		CHECK((pool.m_Slots.size() == 1 && graph.m_Textures[1].m_PoolSlot == 0));
	}

	// A frame without the depth (its pass culled) leaves the slot idle; it is released after FRAME_GRAPH_POOL_IDLE_FRAMES.
	for (u32 frame = 0; frame <= rg::FRAME_GRAPH_POOL_IDLE_FRAMES + 1; ++frame)
	{
		rg::ResetFrameGraph(graph);
		const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Preview"), false, 0);
		rg::MarkOutput(graph, target);
		rg::AddPass
		(
			graph,
			"Clear",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		REQUIRE(rg::CompileFrameGraph(graph, pool));
	}

	const std::vector<u32> released = rg::TrimPool(pool);
	REQUIRE(released.size() == 1);
	CHECK((released[0] == 0 && !pool.m_Slots[0].m_IsAlive));
	// A new transient takes over the released slot instead of growing the pool.
	BuildPreviewGraph(graph, false);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK((pool.m_Slots.size() == 1 && pool.m_Slots[0].m_IsAlive));
}

TEST_CASE("TheDebugViewListsPassesResourcesAndLifetimes")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture a;
	rg::FrameGraphTexture b;
	rg::FrameGraphTexture c;
	rg::AddPass
	(
		graph,
		"P1",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			a = rg::CreateTransientTexture(builder, MakeTextureDesc("A"));
			rg::WriteColorAttachment(builder, a, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"P2",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, a);
			b = rg::CreateTransientTexture(builder, MakeTextureDesc("B"));
			rg::WriteColorAttachment(builder, b, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"P3",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, b);
			c = rg::CreateTransientTexture(builder, MakeTextureDesc("C"));
			rg::WriteColorAttachment(builder, c, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"P4",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, c);
			rg::WriteColorAttachment(builder, target, {});
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		"Unused",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment
			(
				builder,
				rg::CreateTransientTexture(builder, MakeTextureDesc("Nothing")),
				{ .m_HasClear = true }
			);
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	const rg::FrameGraphDebugView view = rg::BuildDebugView(graph);
	REQUIRE((view.m_Passes.size() == 5 && view.m_Textures.size() == 5 && view.m_CompiledPasses.size() == 4));

	CHECK((view.m_Passes[4].m_Name == "Unused" && view.m_Passes[4].m_IsCulled));
	CHECK((view.m_Passes[1].m_Reads.size() == 1 && view.m_Passes[1].m_Reads[0] == "A" && view.m_Passes[1].m_Writes[0] == "B"));

	const rg::FrameGraphDebugTexture& textureA = view.m_Textures[1];
	CHECK
	(
		(textureA.m_Name == "A" && textureA.m_FirstCompiledPass == 0 && textureA.m_LastCompiledPass == 1 &&
		 !textureA.m_IsImported)
	);

	REQUIRE(textureA.m_SharesSlotWith.size() == 1);
	CHECK(textureA.m_SharesSlotWith[0] == "C");
	CHECK((view.m_Textures[0].m_IsImported && view.m_Textures[0].m_IsOutput));
	CHECK(view.m_Textures[4].m_FirstCompiledPass == -1); // "Nothing": its only user was culled
	const std::string text = rg::DescribeFrameGraph(graph);
	CHECK((text.find("Unused") != std::string::npos && text.find("CULLED") != std::string::npos));
	CHECK(text.find("shares with C") != std::string::npos);
	CHECK(text.find("1 culled") != std::string::npos);
}

// The plan hash tells a UI whether the view it holds is current: equal for the same declarations, rebuilt every frame
// or not, and different when something the view shows differs.
TEST_CASE("FrameGraphPlanHashFollowsTheDebugView")
{
	rg::FrameGraphPool pool;
	rg::FrameGraph graph;
	BuildPreviewGraph(graph, true);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	const u64 withReadback = rg::HashFrameGraphPlan(graph);

	BuildPreviewGraph(graph, true);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(rg::HashFrameGraphPlan(graph) == withReadback);

	graph.m_Textures[0].m_ExternalHandle += 1; // the view does not show it
	CHECK(rg::HashFrameGraphPlan(graph) == withReadback);

	graph.m_Textures[0].m_Desc.m_Width += 1;
	CHECK(rg::HashFrameGraphPlan(graph) != withReadback);
	graph.m_Textures[0].m_Desc.m_Width -= 1;

	graph.m_Textures[0].m_Desc.m_DebugName = "Renamed";
	CHECK(rg::HashFrameGraphPlan(graph) != withReadback);

	BuildPreviewGraph(graph, false);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(rg::HashFrameGraphPlan(graph) != withReadback);
}

// ------------------------------------------------------------------------------------------------ planned transitions
namespace
{
	using Stage = rg::PipelineStageFlags;
	using Access = rg::AccessFlags;
	using Layout = rg::TextureLayout;

	// Hand-written states, spelled out (not read from the usage table) so the tests check the table as well as the walk.
	constexpr rg::ResourceState ENTRY_DISCARDED =
	{
		.m_Stages = Stage::ALL_COMMANDS,
		.m_Access = Access::MEMORY_WRITE,
		.m_Layout = Layout::UNDEFINED,
	};
	constexpr rg::ResourceState IMPORTED_ENTRY =
	{
		.m_Stages = Stage::ALL_COMMANDS,
		.m_Access = Access::MEMORY_WRITE,
		.m_Layout = Layout::EXTERNAL,
	};
	constexpr rg::ResourceState EXIT =
	{
		.m_Stages = Stage::ALL_COMMANDS,
		.m_Access = Access::MEMORY_READ | Access::MEMORY_WRITE,
		.m_Layout = Layout::EXTERNAL,
	};
	constexpr rg::ResourceState BUFFER_EXIT =
	{
		.m_Stages = Stage::ALL_COMMANDS,
		.m_Access = Access::MEMORY_READ | Access::MEMORY_WRITE,
		.m_Layout = Layout::UNDEFINED,
	};
	constexpr rg::ResourceState DEPTH_TEST =
	{
		.m_Stages = Stage::EARLY_FRAGMENT_TESTS | Stage::LATE_FRAGMENT_TESTS,
		.m_Access = Access::DEPTH_ATTACHMENT_READ |
		Access::DEPTH_ATTACHMENT_WRITE,
		.m_Layout = Layout::DEPTH_ATTACHMENT,
	};
	constexpr rg::ResourceState COLOR_WRITE =
	{
		.m_Stages = Stage::COLOR_ATTACHMENT_OUTPUT,
		.m_Access = Access::COLOR_ATTACHMENT_WRITE,
		.m_Layout = Layout::COLOR_ATTACHMENT,
	};
	constexpr rg::ResourceState SAMPLED_BY_COMPUTE =
	{
		.m_Stages = Stage::COMPUTE_SHADER,
		.m_Access = Access::SHADER_SAMPLED_READ,
		.m_Layout = Layout::SHADER_READ,
	};
	constexpr rg::ResourceState SAMPLED_BY_DRAW =
	{
		.m_Stages = Stage::VERTEX_SHADER | Stage::FRAGMENT_SHADER,
		.m_Access = Access::SHADER_SAMPLED_READ,
		.m_Layout = Layout::SHADER_READ,
	};
	constexpr rg::ResourceState STORAGE_WRITTEN =
	{
		.m_Stages = Stage::COMPUTE_SHADER,
		.m_Access = Access::SHADER_STORAGE_WRITE,
		.m_Layout = Layout::STORAGE,
	};
	constexpr Stage DRAW_READ_STAGES =
		Stage::DRAW_INDIRECT | Stage::VERTEX_INPUT | Stage::VERTEX_SHADER | Stage::FRAGMENT_SHADER;
	constexpr Access DRAW_READ_ACCESS = Access::INDIRECT_COMMAND_READ | Access::INDEX_READ | Access::VERTEX_ATTRIBUTE_READ |
		Access::UNIFORM_READ | Access::SHADER_STORAGE_READ;
	constexpr rg::ResourceState BUFFER_READ_BY_DRAW =
	{
		.m_Stages = DRAW_READ_STAGES,
		.m_Access = DRAW_READ_ACCESS,
		.m_Layout = Layout::UNDEFINED,
	};
	constexpr rg::ResourceState BUFFER_WRITTEN_BY_COMPUTE =
	{
		.m_Stages = Stage::COMPUTE_SHADER,
		.m_Access = Access::SHADER_STORAGE_READ |
		Access::SHADER_STORAGE_WRITE,
		.m_Layout = Layout::UNDEFINED,
	};

	struct ExpectedTransition
	{
		i32 m_CompiledPass = 0; // -1 = an exit transition
		bool m_IsBuffer = false;
		u32 m_Resource = 0;
		rg::ResourceState m_Before;
		rg::ResourceState m_After;
	};

	// The compiled pass a transition row belongs to, -1 for the exit rows.
	i32 CompiledPassOfRow(const rg::FrameGraph& graph, u32 row)
	{
		for (u32 g = 0; g < graph.m_CompiledPasses.size(); ++g)
		{
			const rg::FrameGraphCompiledPass& compiledPass = graph.m_CompiledPasses[g];

			if (row >= compiledPass.m_FirstTransition && row < compiledPass.m_FirstTransition + compiledPass.m_TransitionCount)
			{
				return static_cast<i32>(g);
			}
		}

		return -1;
	}

	void CheckTransitions(const rg::FrameGraph& graph, const ExpectedTransition* expected, u32 expectedCount)
	{
		REQUIRE(graph.m_Transitions.size() == expectedCount);

		for (u32 row = 0; row < expectedCount; ++row)
		{
			const rg::FrameGraphTransition& have = graph.m_Transitions[row];
			const ExpectedTransition& want = expected[row];
			CHECK_MESSAGE(CompiledPassOfRow(graph, row) == want.m_CompiledPass, "transition row in the wrong compiled pass");

			CHECK_MESSAGE
			(
				(have.m_IsBuffer == want.m_IsBuffer && have.m_Resource == want.m_Resource),
				"transition of the wrong resource"
			);

			CHECK_MESSAGE(have.m_Before == want.m_Before, "transition 'before' state");
			CHECK_MESSAGE(have.m_After == want.m_After, "transition 'after' state");
		}
	}
} // namespace

TEST_CASE("TheUsageTableHasOneRowPerUsage")
{
	for (u32 u = 0; u < rg::FRAME_GRAPH_USAGE_COUNT; ++u)
	{
		const rg::FrameGraphUsage usage = static_cast<rg::FrameGraphUsage>(u);
		const rg::ResourceState state = rg::GetUsageState(usage);
		CHECK((state.m_Stages != rg::PipelineStageFlags::NONE && state.m_Access != rg::AccessFlags::NONE));
		CHECK(std::string(rg::UsageName(usage)) != "?");
	}

	CHECK(rg::GetUsageState(rg::FrameGraphUsage::DEPTH_ATTACHMENT) == DEPTH_TEST);
	CHECK(rg::GetUsageState(rg::FrameGraphUsage::COLOR_ATTACHMENT_WRITE) == COLOR_WRITE);
	CHECK(rg::GetUsageState(rg::FrameGraphUsage::SAMPLED_IN_COMPUTE) == SAMPLED_BY_COMPUTE);
	CHECK(rg::GetUsageState(rg::FrameGraphUsage::SAMPLED_IN_RENDER) == SAMPLED_BY_DRAW);
	CHECK(rg::GetUsageState(rg::FrameGraphUsage::STORAGE_WRITE) == STORAGE_WRITTEN);
	CHECK(rg::GetUsageState(rg::FrameGraphUsage::BUFFER_READ_IN_RENDER) == BUFFER_READ_BY_DRAW);
	CHECK(rg::GetUsageState(rg::FrameGraphUsage::BUFFER_WRITE_IN_COMPUTE) == BUFFER_WRITTEN_BY_COMPUTE);
	const rg::ResourceState readback = rg::GetUsageState(rg::FrameGraphUsage::READBACK);
	CHECK((readback.m_Stages == rg::PipelineStageFlags::COPY &&
		readback.m_Access == rg::AccessFlags::TRANSFER_READ));

	CHECK(readback.m_Layout == rg::TextureLayout::TRANSFER_SOURCE);
}

TEST_CASE("DepthPrepassHizAndLightingGetTheirPlannedTransitions")
{
	// A depth prepass, a two-level Hi-Z build in compute, an occlusion cull that rewrites the indirect arguments the prepass
	// drew with, and a lighting pass that loads the depth, samples a shadow map and draws with the new arguments.
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 1);
	const rg::FrameGraphTexture shadow = rg::ImportTexture(graph, MakeTextureDesc("Shadow", rg::TextureFormat::D16), true, 2);

	const rg::FrameGraphBuffer arguments = rg::ImportBuffer(graph, { .m_DebugName = "DrawArguments", .m_Size = 256 }, true, 3);

	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture depth;
	rg::FrameGraphTexture hiz0;
	rg::FrameGraphTexture hiz1;
	const auto noExecute = [](const rg::FrameGraphPassContext&)
	{
	};

	rg::AddPass
	(
		graph,
		"DepthPrepass",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			depth = rg::CreateTransientTexture(builder, MakeTextureDesc("Depth", rg::TextureFormat::D32F));
			rg::WriteDepthAttachment
			(
				builder,
				depth,
				{
					.m_HasClear = true,
					.m_ClearValue =
					{
						{ 1.0f },
					},
				}
			);

			rg::ReadBuffer(builder, arguments);
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"HizLevel0",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
			rg::SampleTexture(builder, depth);
			hiz0 = rg::CreateTransientTexture(builder, MakeTextureDesc("Hiz0", rg::TextureFormat::R32F));
			rg::WriteStorageTexture(builder, hiz0);
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"HizLevel1",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
			rg::SampleTexture(builder, hiz0);
			hiz1 = rg::CreateTransientTexture(builder, MakeTextureDesc("Hiz1", rg::TextureFormat::R32F));
			rg::WriteStorageTexture(builder, hiz1);
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"OcclusionCull",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
			rg::SampleTexture(builder, hiz1);
			rg::WriteBuffer(builder, arguments);
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"Lighting",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
			rg::WriteDepthAttachment(builder, depth, { .m_KeepsContents = true });
			rg::SampleTexture(builder, shadow);
			rg::ReadBuffer(builder, arguments);
		},
		noExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	REQUIRE(graph.m_CompiledPasses.size() == 5);
	const u32 t = target.m_Index;
	const u32 s = shadow.m_Index;
	const u32 d = depth.m_Index;
	const u32 h0 = hiz0.m_Index;
	const u32 h1 = hiz1.m_Index;
	const u32 a = arguments.m_Index;
	const ExpectedTransition expected[] =
	{
		// 0 DepthPrepass: the depth is cleared (old contents discarded); the arguments come in from outside the frame.
		{
			.m_CompiledPass = 0,
			.m_IsBuffer = false,
			.m_Resource = d,
			.m_Before = ENTRY_DISCARDED,
			.m_After = DEPTH_TEST,
		},
		{
			.m_CompiledPass = 0,
			.m_IsBuffer = true,
			.m_Resource = a,
			.m_Before = ENTRY_DISCARDED,
			.m_After = BUFFER_READ_BY_DRAW,
		},
		// 1 HizLevel0: read after write of the depth, which changes from attachment to shader-read layout.
		{
			.m_CompiledPass = 1,
			.m_IsBuffer = false,
			.m_Resource = d,
			.m_Before = DEPTH_TEST,
			.m_After = SAMPLED_BY_COMPUTE,
		},
		{
			.m_CompiledPass = 1,
			.m_IsBuffer = false,
			.m_Resource = h0,
			.m_Before = ENTRY_DISCARDED,
			.m_After = STORAGE_WRITTEN,
		},
		// 2 HizLevel1: each level is read after the pass before wrote it.
		{
			.m_CompiledPass = 2,
			.m_IsBuffer = false,
			.m_Resource = h0,
			.m_Before = STORAGE_WRITTEN,
			.m_After = SAMPLED_BY_COMPUTE,
		},
		{
			.m_CompiledPass = 2,
			.m_IsBuffer = false,
			.m_Resource = h1,
			.m_Before = ENTRY_DISCARDED,
			.m_After = STORAGE_WRITTEN,
		},
		// 3 OcclusionCull: the arguments are rewritten after the prepass read them (write after read: the "before" holds
		//   every use since the last write, the entry included).
		{
			.m_CompiledPass = 3,
			.m_IsBuffer = false,
			.m_Resource = h1,
			.m_Before = STORAGE_WRITTEN,
			.m_After = SAMPLED_BY_COMPUTE,
		},
		{
			.m_CompiledPass = 3,
			.m_IsBuffer = true,
			.m_Resource = a,
			.m_Before =
			{
				.m_Stages = Stage::ALL_COMMANDS | DRAW_READ_STAGES,
				.m_Access = Access::MEMORY_WRITE | DRAW_READ_ACCESS,
				.m_Layout = Layout::UNDEFINED,
			},
			.m_After = BUFFER_WRITTEN_BY_COMPUTE,
		},
		// 4 Lighting: the target is cleared, the depth goes back to an attachment (write after the Hi-Z read), the shadow map
		//   leaves its outside layout, the draw reads the arguments the cull wrote.
		{
			.m_CompiledPass = 4,
			.m_IsBuffer = false,
			.m_Resource = t,
			.m_Before = ENTRY_DISCARDED,
			.m_After = COLOR_WRITE,
		},
		{
			.m_CompiledPass = 4,
			.m_IsBuffer = false,
			.m_Resource = d,
			.m_Before =
			{
				.m_Stages = Stage::EARLY_FRAGMENT_TESTS | Stage::LATE_FRAGMENT_TESTS | Stage::COMPUTE_SHADER,
				.m_Access =
				Access::DEPTH_ATTACHMENT_READ | Access::DEPTH_ATTACHMENT_WRITE | Access::SHADER_SAMPLED_READ,
				.m_Layout = Layout::SHADER_READ,
			},
			.m_After = DEPTH_TEST,
		},
		{
			.m_CompiledPass = 4,
			.m_IsBuffer = false,
			.m_Resource = s,
			.m_Before = IMPORTED_ENTRY,
			.m_After = SAMPLED_BY_DRAW,
		},
		{
			.m_CompiledPass = 4,
			.m_IsBuffer = true,
			.m_Resource = a,
			.m_Before = BUFFER_WRITTEN_BY_COMPUTE,
			.m_After = BUFFER_READ_BY_DRAW,
		},
		// Exit: the imported textures go back to their outside layout; the written buffer is made visible to what follows.
		{
			.m_CompiledPass = -1,
			.m_IsBuffer = false,
			.m_Resource = t,
			.m_Before = COLOR_WRITE,
			.m_After = EXIT,
		},
		{
			.m_CompiledPass = -1,
			.m_IsBuffer = false,
			.m_Resource = s,
			.m_Before =
			{
				.m_Stages = Stage::ALL_COMMANDS | Stage::VERTEX_SHADER | Stage::FRAGMENT_SHADER,
				.m_Access = Access::MEMORY_WRITE | Access::SHADER_SAMPLED_READ,
				.m_Layout = Layout::SHADER_READ,
			},
			.m_After = EXIT,
		},
		{
			.m_CompiledPass = -1,
			.m_IsBuffer = true,
			.m_Resource = a,
			.m_Before =
			{
				.m_Stages = Stage::COMPUTE_SHADER | DRAW_READ_STAGES,
				.m_Access = Access::SHADER_STORAGE_WRITE | DRAW_READ_ACCESS,
				.m_Layout = Layout::UNDEFINED,
			},
			.m_After = BUFFER_EXIT,
		},
	};

	CheckTransitions(graph, expected, sizeof expected / sizeof expected[0]);
	CHECK(graph.m_FirstExitTransition == 12);
	CHECK(graph.m_Stats.m_TransitionCount == sizeof expected / sizeof expected[0]);
	const std::string text = rg::DescribeFrameGraph(graph);
	CHECK(text.find("transition group 1 texture Depth: depth attachment") != std::string::npos);
	CHECK(text.find("transition exit texture Target") != std::string::npos);
	CHECK(text.find("15 transitions") != std::string::npos);
	// Compiling again gives the same rows, not twice as many.
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CheckTransitions(graph, expected, sizeof expected / sizeof expected[0]);
}

TEST_CASE("AReadAlreadyCoveredRecordsNoTransition")
{
	// Two compute passes sample what a render pass drew: the first read needs the transition, the second is covered by it.
	// A later read at another stage (a fragment shader) is not, and gets its own.
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 1);
	const rg::FrameGraphBuffer result = rg::ImportBuffer(graph, { .m_DebugName = "Result", .m_Size = 64 }, false, 2);

	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture color;
	const auto noExecute = [](const rg::FrameGraphPassContext&)
	{
	};

	rg::AddPass
	(
		graph,
		"Draw",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			color = rg::CreateTransientTexture(builder, MakeTextureDesc("Color"));
			rg::WriteColorAttachment(builder, color, { .m_HasClear = true });
		},
		noExecute
	);

	for (const char* name : { "ReduceA", "ReduceB" })
	{
		rg::AddPass
		(
			graph,
			name,
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
				rg::SampleTexture(builder, color);
				rg::WriteBuffer(builder, result);
			},
			noExecute
		);
	}

	rg::AddPass
	(
		graph,
		"Compose",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_HasClear = true });
			rg::SampleTexture(builder, color);
		},
		noExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	REQUIRE(graph.m_CompiledPasses.size() == 4);
	const u32 c = color.m_Index;
	const u32 r = result.m_Index;
	const u32 t = target.m_Index;
	const ExpectedTransition expected[] =
	{
		{
			.m_CompiledPass = 0,
			.m_IsBuffer = false,
			.m_Resource = c,
			.m_Before = ENTRY_DISCARDED,
			.m_After = COLOR_WRITE,
		},
		{
			.m_CompiledPass = 1,
			.m_IsBuffer = false,
			.m_Resource = c,
			.m_Before = COLOR_WRITE,
			.m_After = SAMPLED_BY_COMPUTE,
		},
		{
			.m_CompiledPass = 1,
			.m_IsBuffer = true,
			.m_Resource = r,
			.m_Before =
			{
				.m_Stages = Stage::ALL_COMMANDS,
				.m_Access = Access::MEMORY_WRITE,
				.m_Layout = Layout::UNDEFINED,
			},
			.m_After = BUFFER_WRITTEN_BY_COMPUTE,
		},
		// ReduceB: the colour read is covered; only the buffer (write after write) needs a transition.
		{
			.m_CompiledPass = 2,
			.m_IsBuffer = true,
			.m_Resource = r,
			.m_Before = BUFFER_WRITTEN_BY_COMPUTE,
			.m_After = BUFFER_WRITTEN_BY_COMPUTE,
		},
		{
			.m_CompiledPass = 3,
			.m_IsBuffer = false,
			.m_Resource = t,
			.m_Before = ENTRY_DISCARDED,
			.m_After = COLOR_WRITE,
		},
		// Compose samples in a fragment shader: the compute read did not cover that stage.
		{
			.m_CompiledPass = 3,
			.m_IsBuffer = false,
			.m_Resource = c,
			.m_Before =
			{
				.m_Stages = Stage::COLOR_ATTACHMENT_OUTPUT | Stage::COMPUTE_SHADER,
				.m_Access = Access::COLOR_ATTACHMENT_WRITE | Access::SHADER_SAMPLED_READ,
				.m_Layout = Layout::SHADER_READ,
			},
			.m_After = SAMPLED_BY_DRAW,
		},
		{
			.m_CompiledPass = -1,
			.m_IsBuffer = false,
			.m_Resource = t,
			.m_Before = COLOR_WRITE,
			.m_After = EXIT,
		},
		{
			.m_CompiledPass = -1,
			.m_IsBuffer = true,
			.m_Resource = r,
			.m_Before = BUFFER_WRITTEN_BY_COMPUTE,
			.m_After = BUFFER_EXIT,
		},
	};

	CheckTransitions(graph, expected, sizeof expected / sizeof expected[0]);
	CHECK(graph.m_CompiledPasses[2].m_TransitionCount == 1);
}

TEST_CASE("MergedPassesShareOneSetOfTransitions")
{
	// Two passes merged into one render pass: their attachment needs combine (the second keeps the contents, so the merged
	// pass reads and writes the colour), and the transitions come once, before the merged pass.
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), true, 1);
	rg::MarkOutput(graph, target);
	const auto noExecute = [](const rg::FrameGraphPassContext&)
	{
	};

	rg::AddPass
	(
		graph,
		"Opaque",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_KeepsContents = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"Transparent",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, target, { .m_KeepsContents = true });
		},
		noExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	REQUIRE(graph.m_CompiledPasses.size() == 1);
	const rg::ResourceState colorReadWrite =
	{
		.m_Stages = Stage::COLOR_ATTACHMENT_OUTPUT,
		.m_Access = Access::COLOR_ATTACHMENT_READ |
		Access::COLOR_ATTACHMENT_WRITE,
		.m_Layout = Layout::COLOR_ATTACHMENT,
	};

	const ExpectedTransition expected[] =
	{
		{
			.m_CompiledPass = 0,
			.m_IsBuffer = false,
			.m_Resource = target.m_Index,
			.m_Before = IMPORTED_ENTRY,
			.m_After = colorReadWrite,
		}, // loaded: the outside layout is kept, not discarded
		{
			.m_CompiledPass = -1,
			.m_IsBuffer = false,
			.m_Resource = target.m_Index,
			.m_Before = colorReadWrite,
			.m_After = EXIT,
		},
	};

	CheckTransitions(graph, expected, sizeof expected / sizeof expected[0]);
}

TEST_CASE("EveryEarlierWriterOfAReadTextureSurvives")
{
	// Two passes write the texture before it is sampled: both stay, not only the newer one. A pass that writes it after the
	// last read is of no use to anyone.
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture shared;
	const auto noExecute = [](const rg::FrameGraphPassContext&)
	{
	};

	rg::AddPass
	(
		graph,
		"First",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			shared = rg::CreateTransientTexture(builder, MakeTextureDesc("Shared"));
			rg::WriteColorAttachment(builder, shared, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"Second",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, shared, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"Compose",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, shared);
			rg::WriteColorAttachment(builder, target, {});
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"TooLate",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment(builder, shared, { .m_HasClear = true });
		},
		noExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(!graph.m_Passes[0].m_IsCulled);
	CHECK(!graph.m_Passes[1].m_IsCulled);
	CHECK(!graph.m_Passes[2].m_IsCulled);
	CHECK(graph.m_Passes[3].m_IsCulled);
}

TEST_CASE("FreePoolSlotsAreTakenLowestIndexFirst")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const auto noExecute = [](const rg::FrameGraphPassContext&)
	{
	};

	// Frame 1: three textures alive together fill slots 0, 1 and 2.
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture firstTarget = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, firstTarget);
	rg::FrameGraphTexture together[3];

	for (rg::FrameGraphTexture& texture : together)
	{
		rg::AddPass
		(
			graph,
			"Draw",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				texture = rg::CreateTransientTexture(builder, MakeTextureDesc("Together"));
				rg::WriteColorAttachment(builder, texture, { .m_HasClear = true });
			},
			noExecute
		);
	}

	rg::AddPass
	(
		graph,
		"Compose",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			for (const rg::FrameGraphTexture texture : together)
			{
				rg::SampleTexture(builder, texture);
			}

			rg::WriteColorAttachment(builder, firstTarget, {});
		},
		noExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	REQUIRE(pool.m_Slots.size() == 3);

	for (u32 i = 0; i < 3; ++i)
	{
		CHECK(graph.m_Textures[together[i].m_Index].m_PoolSlot == static_cast<i32>(i));
	}

	// Frame 2: a chain A -> B -> C -> D. A is free again when C starts and B when D starts, and each takes the lowest free
	// slot: A 0, B 1, C 0 (0 and 2 are free), D 1. The wider texture matches no slot and grows the pool.
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	rg::MarkOutput(graph, target);
	rg::FrameGraphTexture chain[4];
	rg::FrameGraphTexture wide;

	for (u32 i = 0; i < 4; ++i)
	{
		rg::AddPass
		(
			graph,
			"Chain",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				if (i > 0)
				{
					rg::SampleTexture(builder, chain[i - 1]);
				}

				chain[i] = rg::CreateTransientTexture(builder, MakeTextureDesc("Link"));
				rg::WriteColorAttachment(builder, chain[i], { .m_HasClear = true });
			},
			noExecute
		);
	}

	rg::AddPass
	(
		graph,
		"Widen",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, chain[3]);
			wide = rg::CreateTransientTexture(builder, MakeTextureDesc("Wide", rg::TextureFormat::RGBA16F));
			rg::WriteColorAttachment(builder, wide, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"Present",
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, wide);
			rg::WriteColorAttachment(builder, target, {});
		},
		noExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Textures[chain[0].m_Index].m_PoolSlot == 0);
	CHECK(graph.m_Textures[chain[1].m_Index].m_PoolSlot == 1);
	CHECK(graph.m_Textures[chain[2].m_Index].m_PoolSlot == 0);
	CHECK(graph.m_Textures[chain[3].m_Index].m_PoolSlot == 1);
	CHECK(graph.m_Textures[wide.m_Index].m_PoolSlot == 3);
	CHECK(pool.m_Slots.size() == 4);
}

namespace
{
	constexpr u32 SCALE_PASS_COUNT = 500;
	// plus the imported target: 500 textures
	constexpr u32 SCALE_TRANSIENT_COUNT = SCALE_PASS_COUNT - 1;
	constexpr u32 SCALE_BUFFER_COUNT = 500;
	// The graph below declares about 2,000 resource rows over 1,000 resources, and compile counts about 16,000 operations.
	// A compile that searches the earlier passes for each read counts more than 100,000 while culling alone, and one that
	// searches the pool for each transient looks at more than 100,000 slots.
	constexpr u64 SCALE_OPERATION_CEILING = 25'000;

	// A chain of render passes, each sampling what the one before drew, and a last pass that samples every one of them:
	// every pass survives, nothing merges and no two transients can share a slot.
	void BuildScaleGraph(rg::FrameGraph& graph, std::vector<rg::FrameGraphTexture>& transients)
	{
		rg::ResetFrameGraph(graph);
		transients.assign(SCALE_TRANSIENT_COUNT, rg::FrameGraphTexture{});
		const rg::FrameGraphTexture target = rg::ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
		rg::MarkOutput(graph, target);
		std::vector<rg::FrameGraphBuffer> buffers(SCALE_BUFFER_COUNT);

		for (rg::FrameGraphBuffer& buffer : buffers)
		{
			buffer = rg::ImportBuffer(graph, { .m_DebugName = "Table", .m_Size = 64 }, true, 0);
		}

		const auto noExecute = [](const rg::FrameGraphPassContext&)
		{
		};

		for (u32 i = 0; i < SCALE_TRANSIENT_COUNT; ++i)
		{
			rg::AddPass
			(
				graph,
				"Link",
				[&](rg::FrameGraphPassBuilder& builder)
				{
					if (i > 0)
					{
						rg::SampleTexture(builder, transients[i - 1]);
					}

					rg::ReadBuffer(builder, buffers[i]);
					transients[i] = rg::CreateTransientTexture(builder, MakeTextureDesc("Link"));
					rg::WriteColorAttachment(builder, transients[i], { .m_HasClear = true });
				},
				noExecute
			);
		}

		rg::AddPass
		(
			graph,
			"Gather",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				for (const rg::FrameGraphTexture texture : transients)
				{
					rg::SampleTexture(builder, texture);
				}

				rg::ReadBuffer(builder, buffers[SCALE_BUFFER_COUNT - 1]);
				rg::WriteColorAttachment(builder, target, {});
			},
			noExecute
		);
	}
} // namespace

TEST_CASE("CompileWorkGrowsWithTheDeclarationsNotTheirSquare")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	std::vector<rg::FrameGraphTexture> transients;

	// The first frame grows the pool, the second finds every slot there and takes them from the free lists.
	for (u32 frame = 0; frame < 2; ++frame)
	{
		BuildScaleGraph(graph, transients);
		REQUIRE(rg::CompileFrameGraph(graph, pool));
		REQUIRE(graph.m_Passes.size() == SCALE_PASS_COUNT);
		CHECK(graph.m_Stats.m_CulledPassCount == 0);
		CHECK(graph.m_Stats.m_RenderPassCount == SCALE_PASS_COUNT);
		CHECK(graph.m_Stats.m_UsedPoolSlotCount == SCALE_TRANSIENT_COUNT);
		CHECK(pool.m_Slots.size() == SCALE_TRANSIENT_COUNT);

		for (u32 i = 0; i < SCALE_TRANSIENT_COUNT; ++i)
		{
			CHECK(graph.m_Textures[transients[i].m_Index].m_PoolSlot == static_cast<i32>(i));
		}

		CHECK(graph.m_Stats.m_CompileOperationCount >= SCALE_PASS_COUNT);
		CHECK(graph.m_Stats.m_CompileOperationCount <= SCALE_OPERATION_CEILING);
	}
}

#if !defined(PRISMLAB_THREAD_SANITIZER_BUILD)
TEST_CASE("ASteadyFrameDeclaresAndCompilesWithoutHeapAllocations")
{
	// The per-frame arena the real renderer passes down (core::GetFrameAllocator), here over a static buffer so it cannot touch
	// the heap itself.
	static u8 frameMemory[256 * 1024];
	core::Arena frameArena = core::CreateArenaFromBuffer(frameMemory, sizeof(frameMemory));
	const core::Allocator frame = core::ArenaAllocator(frameArena);
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;

	// Frame 1 grows every persistent array (graph rows, pool slots, storage pages); it may allocate.
	BuildPreviewGraph(graph, true);
	REQUIRE(rg::CompileFrameGraph(graph, pool, frame));
	core::ResetArena(frameArena);

	// Frame 2 is identical: nothing may reach the heap between ResetFrameGraph and the end of CompileFrameGraph.
	g_HeapCounter.m_Count.store(0);
	g_HeapCounter.m_IsCounting.store(true);
	BuildPreviewGraph(graph, true); // starts with ResetFrameGraph
	const bool isCompiled = rg::CompileFrameGraph(graph, pool, frame);
	g_HeapCounter.m_IsCounting.store(false);
	CHECK(isCompiled);
	CHECK(g_HeapCounter.m_Count.load() == 0);
	core::DestroyArena(frameArena);
}
#endif

// Two distinct pool slots placed at overlapping offsets inside one aliasing block must produce an explicit
// physical-memory handoff barrier when the later slot begins executing.
TEST_CASE("PlanAliasingBarriersEmitsHandoffForOverlappingPhysicalSlots")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture output = rg::ImportTexture(graph, MakeTextureDesc("Output"), false, 1);
	rg::MarkOutput(graph, output);
	rg::FrameGraphTexture first;
	rg::FrameGraphTexture second;
	const auto noExecute = [](const rg::FrameGraphPassContext&)
	{
	};

	// Pass 0 writes `first`; pass 1 samples it into `output`. Pass 2 writes `second`, and pass 3 samples it into `output`.
	// The transient lifetimes are disjoint so their physical memory can alias.
	rg::AddPass
	(
		graph,
		"WriteFirst",
		[&](rg::FrameGraphPassBuilder& b)
		{
			first = rg::CreateTransientTexture(b, MakeTextureDesc("First", rg::TextureFormat::RGBA8));
			rg::WriteColorAttachment(b, first, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"ConsumeFirst",
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SampleTexture(b, first);
			rg::WriteColorAttachment(b, output, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"WriteSecond",
		[&](rg::FrameGraphPassBuilder& b)
		{
			second = rg::CreateTransientTexture(b, MakeTextureDesc("Second", rg::TextureFormat::RGBA16F));
			rg::WriteColorAttachment(b, second, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		"ConsumeSecond",
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SampleTexture(b, second);
			rg::WriteColorAttachment(b, output, {});
		},
		noExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	REQUIRE(pool.m_Slots.size() == 2);
	const std::vector<u64> slotBytes = { RGBA8_BYTES, RGBA16F_BYTES };
	const std::vector<u64> slotAlignments = { 4096ull, 4096ull };
	const rg::FrameGraphAliasingPlan plan = rg::PlanAliasing(graph, slotBytes, slotAlignments);
	REQUIRE(plan.m_Offsets[0] == 0);
	REQUIRE(plan.m_Offsets[1] == 0);

	std::vector<rg::FrameGraphAliasBarrier> barriers;
	rg::PlanAliasingBarriers(graph, plan, slotBytes, barriers);
	REQUIRE(barriers.size() == 1);
	CHECK(barriers[0].m_CompiledPass == 2);
	CHECK(rg::HasFlag(barriers[0].m_Before.m_Stages, rg::PipelineStageFlags::FRAGMENT_SHADER));
	CHECK(rg::HasFlag(barriers[0].m_Before.m_Access, rg::AccessFlags::SHADER_SAMPLED_READ));
	CHECK(rg::HasFlag(barriers[0].m_After.m_Stages, rg::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT));
	CHECK(rg::HasFlag(barriers[0].m_After.m_Access, rg::AccessFlags::COLOR_ATTACHMENT_WRITE));
}

// Three slots whose bytes overlap are used one after the other: the memory goes A -> B -> C, and C's first pass must wait for
// both earlier owners, not only the nearest one (a handoff could be missed once memory had passed to another
// slot). A is the largest, so the planner places it first at offset 0; B and C then fit inside it.
TEST_CASE("PlanAliasingBarriersWaitsForEveryEarlierOwnerOfTheBytes")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture output = rg::ImportTexture(graph, MakeTextureDesc("Output"), false, 1);
	rg::MarkOutput(graph, output);
	rg::FrameGraphTexture first;
	rg::FrameGraphTexture second;
	rg::FrameGraphTexture third;
	const auto noExecute = [](const rg::FrameGraphPassContext&)
	{
	};

	// Owner 0 is written by a color pass and sampled; owner 1 is written by a color pass and only sampled by a later pass;
	// owner 2 is the last owner. Different formats keep them in three pool slots.
	rg::AddPass
	(
		graph,
		WRITE_FIRST_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			first = rg::CreateTransientTexture(b, MakeTextureDesc("First", rg::TextureFormat::RGBA16F));
			rg::WriteColorAttachment(b, first, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		CONSUME_FIRST_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SampleTexture(b, first);
			rg::WriteColorAttachment(b, output, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		WRITE_SECOND_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			second = rg::CreateTransientTexture(b, MakeTextureDesc("Second", rg::TextureFormat::RGBA8));
			rg::WriteColorAttachment(b, second, { .m_HasClear = true });
		},
		noExecute
	);

	// The second owner is read by compute, the first by a fragment shader: the third owner has to wait for both, and a planner
	// that only looked at the owner before it would miss the fragment read.
	rg::AddPass
	(
		graph,
		CONSUME_SECOND_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SetPassType(b, rg::FrameGraphPassType::COMPUTE);
			rg::ReadStorageTexture(b, second);
			rg::MarkSideEffect(b);
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		WRITE_THIRD_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			third = rg::CreateTransientTexture(b, MakeTextureDesc("Third", rg::TextureFormat::R32F));
			rg::WriteColorAttachment(b, third, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		CONSUME_THIRD_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SampleTexture(b, third);
			rg::WriteColorAttachment(b, output, {});
		},
		noExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	REQUIRE(pool.m_Slots.size() == 3);
	const std::vector<u64> slotBytes = { RGBA16F_BYTES, RGBA8_BYTES, RGBA8_BYTES / 2 };
	const std::vector<u64> slotAlignments = { 4096ull, 4096ull, 4096ull };
	const rg::FrameGraphAliasingPlan plan = rg::PlanAliasing(graph, slotBytes, slotAlignments);
	REQUIRE(plan.m_Offsets[0] == 0);
	REQUIRE(plan.m_Offsets[1] == 0);
	REQUIRE(plan.m_Offsets[2] == 0);

	std::vector<rg::FrameGraphAliasBarrier> barriers;
	rg::PlanAliasingBarriers(graph, plan, slotBytes, barriers);
	REQUIRE(barriers.size() == 2);
	CHECK(barriers[0].m_CompiledPass == 2);
	CHECK(barriers[1].m_CompiledPass == 4);
	// The handoff to the third owner waits for the fragment read of the first owner and the compute read of the second, and
	// nothing it does is allowed to start before the barrier.
	CHECK(rg::HasFlag(barriers[1].m_Before.m_Stages, rg::PipelineStageFlags::FRAGMENT_SHADER));
	CHECK(rg::HasFlag(barriers[1].m_Before.m_Stages, rg::PipelineStageFlags::COMPUTE_SHADER));
	CHECK(rg::HasFlag(barriers[1].m_Before.m_Access, rg::AccessFlags::SHADER_SAMPLED_READ));
	CHECK(rg::HasFlag(barriers[1].m_After.m_Stages, rg::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT));
	CHECK(rg::HasFlag(barriers[1].m_After.m_Access, rg::AccessFlags::COLOR_ATTACHMENT_WRITE));
}

// The same owner twice: slot 0 holds two textures with disjoint passes, so its lifetime is their union and a slot that
// overlaps its bytes cannot be placed between them in time. The planner must keep it apart in time or give it other bytes.
TEST_CASE("PlanAliasingNeverPlacesASlotInsideTheGapOfAReusedSlot")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture output = rg::ImportTexture(graph, MakeTextureDesc("Output"), false, 1);
	rg::MarkOutput(graph, output);
	rg::FrameGraphTexture early;
	rg::FrameGraphTexture middle;
	rg::FrameGraphTexture late;
	const auto noExecute = [](const rg::FrameGraphPassContext&)
	{
	};

	// `early` and `late` have the same description, so they share one slot; `middle` lives in the gap between them.
	rg::AddPass
	(
		graph,
		WRITE_EARLY_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			early = rg::CreateTransientTexture(b, MakeTextureDesc("Early", rg::TextureFormat::RGBA8));
			rg::WriteColorAttachment(b, early, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		CONSUME_EARLY_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SampleTexture(b, early);
			rg::WriteColorAttachment(b, output, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		WRITE_MIDDLE_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			middle = rg::CreateTransientTexture(b, MakeTextureDesc("Middle", rg::TextureFormat::RGBA16F));
			rg::WriteColorAttachment(b, middle, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		CONSUME_MIDDLE_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SampleTexture(b, middle);
			rg::WriteColorAttachment(b, output, {});
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		WRITE_LATE_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			late = rg::CreateTransientTexture(b, MakeTextureDesc("Late", rg::TextureFormat::RGBA8));
			rg::WriteColorAttachment(b, late, { .m_HasClear = true });
		},
		noExecute
	);

	rg::AddPass
	(
		graph,
		CONSUME_LATE_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SampleTexture(b, late);
			rg::WriteColorAttachment(b, output, {});
		},
		noExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	const std::vector<u64> slotBytes(pool.m_Slots.size(), RGBA16F_BYTES);
	const std::vector<u64> slotAlignments(pool.m_Slots.size(), 4096ull);
	const rg::FrameGraphAliasingPlan plan = rg::PlanAliasing(graph, slotBytes, slotAlignments);

	// Whatever the planner chose, no two slots alive in the same compiled passes may share bytes.
	for (u32 a = 0; a < pool.m_Slots.size(); ++a)
	{
		for (u32 b = a + 1; b < pool.m_Slots.size(); ++b)
		{
			i32 firstA = 1 << 30;
			i32 lastA = -1;
			i32 firstB = 1 << 30;
			i32 lastB = -1;

			for (const rg::FrameGraphTextureRecord& record : graph.m_Textures)
			{
				if (record.m_FirstCompiledPass < 0)
				{
					continue;
				}

				if (record.m_PoolSlot == static_cast<i32>(a))
				{
					firstA = std::min(firstA, record.m_FirstCompiledPass);
					lastA = std::max(lastA, record.m_LastCompiledPass);
				}

				if (record.m_PoolSlot == static_cast<i32>(b))
				{
					firstB = std::min(firstB, record.m_FirstCompiledPass);
					lastB = std::max(lastB, record.m_LastCompiledPass);
				}
			}

			const bool isAliveTogether = firstA <= lastB && firstB <= lastA;
			const bool isBytesShared =
				plan.m_Offsets[a] < plan.m_Offsets[b] + slotBytes[b] && plan.m_Offsets[b] < plan.m_Offsets[a] + slotBytes[a];
			CHECK(!(isAliveTogether && isBytesShared));
		}
	}
}

// The alias planner and the handoff planner scan every slot for every slot or transition, so their cost grows with the
// square of the number of slots alive together. A real frame has tens of them; this
// guards the cost at 1500 slots alive at once, far past any frame, so a change that makes it cubic or worse is caught. The
// bound is loose on purpose (seconds, not milliseconds) so a slow or busy machine does not fail it.
TEST_CASE("AliasPlanningStaysCheapWithManySlotsAliveTogether")
{
	constexpr u32 SLOT_COUNT = 1500;
	constexpr f64 MAX_SECONDS = 30.0;
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture output = rg::ImportTexture(graph, MakeTextureDesc("Output"), false, 1);
	rg::MarkOutput(graph, output);
	std::vector<rg::FrameGraphTexture> textures(SLOT_COUNT);
	const auto noExecute = [](const rg::FrameGraphPassContext&)
	{
	};

	// Every pass writes its own texture and none is read before the last pass, so no two share a slot or bytes.
	for (u32 i = 0; i < SLOT_COUNT; ++i)
	{
		rg::AddPass
		(
			graph,
			WRITE_PASS,
			[&, i](rg::FrameGraphPassBuilder& b)
			{
				textures[i] = rg::CreateTransientTexture(b, MakeTextureDesc("T", rg::TextureFormat::RGBA8));
				rg::WriteColorAttachment(b, textures[i], { .m_HasClear = true });
			},
			noExecute
		);
	}

	rg::AddPass
	(
		graph,
		READ_ALL_PASS,
		[&](rg::FrameGraphPassBuilder& b)
		{
			for (const rg::FrameGraphTexture texture : textures)
			{
				rg::SampleTexture(b, texture);
			}

			rg::WriteColorAttachment(b, output, { .m_HasClear = true });
		},
		noExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	REQUIRE(pool.m_Slots.size() == SLOT_COUNT);
	const std::vector<u64> slotBytes(SLOT_COUNT, RGBA8_BYTES);
	const std::vector<u64> slotAlignments(SLOT_COUNT, 4096ull);
	const auto start = std::chrono::steady_clock::now();
	const rg::FrameGraphAliasingPlan plan = rg::PlanAliasing(graph, slotBytes, slotAlignments);
	std::vector<rg::FrameGraphAliasBarrier> barriers;
	rg::PlanAliasingBarriers(graph, plan, slotBytes, barriers);
	const f64 seconds = std::chrono::duration<f64>(std::chrono::steady_clock::now() - start).count();

	CHECK(seconds < MAX_SECONDS);
	CHECK(plan.m_TotalBytes == static_cast<u64>(SLOT_COUNT) * RGBA8_BYTES); // all alive together: nothing aliases
	CHECK(barriers.empty());
	MESSAGE("planned ", SLOT_COUNT, " slots in ", seconds * 1000.0, " ms");
}

// Early BeginRenderPass failure aborts later compiled groups; prefix exit transitions must reflect only the
// transitions already recorded and must omit untouched imported resources.
TEST_CASE("PlanPrefixExitTransitionsMatchesRecordedPrefixOnEarlyFailure")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture texA = rg::ImportTexture(graph, MakeTextureDesc("TexA"), false, 1);
	const rg::FrameGraphTexture texB = rg::ImportTexture(graph, MakeTextureDesc("TexB"), false, 2);
	const rg::FrameGraphBuffer buf = rg::ImportBuffer(graph, { .m_DebugName = "Buf", .m_Size = 256 }, false, 3);

	rg::MarkOutput(graph, texA);
	rg::MarkOutput(graph, texB);
	const auto noExecute = [](const rg::FrameGraphPassContext&)
	{
	};

	// Group 0: writes texA (COLOR_ATTACHMENT).
	rg::AddPass
	(
		graph,
		"Pass0",
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::WriteColorAttachment(b, texA, { .m_HasClear = true });
		},
		noExecute
	);

	// Group 1: samples texA (SHADER_READ) and writes texB (COLOR_ATTACHMENT).
	rg::AddPass
	(
		graph,
		"Pass1",
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SampleTexture(b, texA);
			rg::WriteColorAttachment(b, texB, { .m_HasClear = true });
		},
		noExecute
	);

	// Group 2 (compute): writes buf.
	rg::AddPass
	(
		graph,
		"Pass2",
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SetPassType(b, rg::FrameGraphPassType::COMPUTE);
			rg::WriteBuffer(b, buf);
			rg::MarkSideEffect(b);
		},
		noExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	REQUIRE(graph.m_CompiledPasses.size() == 3);

	std::vector<rg::FrameGraphTransition> prefix;
	rg::FrameGraphAliasingScratch scratch;

	// Failure on group 0 (after group 0's entry transitions were recorded): only texA needs exit from COLOR_ATTACHMENT.
	rg::PlanPrefixExitTransitions(graph, 1, scratch, prefix);
	REQUIRE(prefix.size() == 1);
	CHECK(!prefix[0].m_IsBuffer);
	CHECK(prefix[0].m_Resource == texA.m_Index);
	CHECK(prefix[0].m_Before.m_Layout == rg::TextureLayout::COLOR_ATTACHMENT);
	CHECK(prefix[0].m_After == rg::FRAME_GRAPH_IMPORTED_EXIT_STATE);

	// Failure on group 1: texA is in SHADER_READ, texB is in COLOR_ATTACHMENT, buf untouched.
	rg::PlanPrefixExitTransitions(graph, 2, scratch, prefix);
	REQUIRE(prefix.size() == 2);
	CHECK(prefix[0].m_Resource == texA.m_Index);
	CHECK(prefix[0].m_Before.m_Layout == rg::TextureLayout::SHADER_READ);
	CHECK(prefix[1].m_Resource == texB.m_Index);
	CHECK(prefix[1].m_Before.m_Layout == rg::TextureLayout::COLOR_ATTACHMENT);

	// Full prefix (3 groups): matches the compiled graph's exit transitions (texA, texB, buf).
	rg::PlanPrefixExitTransitions(graph, 3, scratch, prefix);
	const auto* states = scratch.m_SlotStates.data();
	const auto* touched = scratch.m_SlotHasState.data();
	rg::PlanPrefixExitTransitions(graph, 0, scratch, prefix);
	CHECK(prefix.empty());
	CHECK(states == scratch.m_SlotStates.data());
	CHECK(touched == scratch.m_SlotHasState.data());
	rg::PlanPrefixExitTransitions(graph, 3, scratch, prefix);
	const u32 fullExitCount = static_cast<u32>(graph.m_Transitions.size()) - graph.m_FirstExitTransition;
	REQUIRE(prefix.size() == fullExitCount);
	CHECK(prefix[2].m_IsBuffer);
	CHECK(prefix[2].m_Resource == buf.m_Index);
}

// Random graphs of writers, readers and imported outputs: culling, transient use and pool aliasing against a reference
// worked out here from the declarations alone.
namespace
{
	constexpr u32 RANDOM_GRAPH_COUNT = 300;
	constexpr u32 RANDOM_GRAPH_SEED = 20261221;
	constexpr u32 RANDOM_MAX_PASS_COUNT = 16;
	constexpr u32 RANDOM_MAX_IMPORTED_COUNT = 3;
	constexpr u32 RANDOM_MAX_READ_COUNT = 2;
	constexpr u64 RANDOM_IMPORTED_HANDLE_BASE = 100;
	constexpr u32 RANDOM_OUTPUT_ONE_IN = 4; // one imported texture in this many is not an output
	constexpr u32 RANDOM_NEW_TRANSIENT_ONE_IN = 2; // one pass in this many writes a transient of its own
	constexpr u32 RANDOM_NAME_COUNT = 3 * RANDOM_MAX_PASS_COUNT + RANDOM_MAX_IMPORTED_COUNT;

	// One declared pass: the texture it writes and the textures it samples, as indices into the test's texture list.
	struct RandomPassPlan
	{
		u32 m_Write = 0;
		std::vector<u32> m_Reads;
	};
} // namespace

TEST_CASE("RandomGraphsCullAndAliasLikeTheReference")
{
	const auto noExecute = [](const rg::FrameGraphPassContext&)
	{
	};

	for (u32 graphIndex = 0; graphIndex < RANDOM_GRAPH_COUNT; ++graphIndex)
	{
		INFO("random graph ", graphIndex);
		std::mt19937 random(RANDOM_GRAPH_SEED + graphIndex);
		const auto pick = [&](u32 limit)
		{
			return static_cast<u32>(random() % limit);
		};

		rg::FrameGraph graph;
		rg::FrameGraphPool pool;
		rg::ResetFrameGraph(graph);
		std::vector<std::string> names; // reserved once: the names handed to the graph stay where they are
		names.reserve(RANDOM_NAME_COUNT);
		const auto nameOf = [&](const char* prefix, u32 index)
		{
			names.push_back(prefix + std::to_string(index));

			return names.back().c_str();
		};

		std::vector<rg::FrameGraphTexture> textures;
		std::vector<bool> isOutput;
		std::vector<bool> isTransient;
		std::vector<bool> isWritten;
		const u32 importedCount = 1 + pick(RANDOM_MAX_IMPORTED_COUNT);

		for (u32 i = 0; i < importedCount; ++i)
		{
			textures.push_back
			(
				rg::ImportTexture(graph, MakeTextureDesc(nameOf("Imported", i)), false, RANDOM_IMPORTED_HANDLE_BASE + i)
			);

			const bool isMarked = pick(RANDOM_OUTPUT_ONE_IN) != 0;

			if (isMarked)
			{
				rg::MarkOutput(graph, textures.back());
			}

			isOutput.push_back(isMarked);
			isTransient.push_back(false);
			isWritten.push_back(false);
		}

		const u32 passCount = 1 + pick(RANDOM_MAX_PASS_COUNT);
		std::vector<RandomPassPlan> plans;
		std::vector<u32> writtenTextures;

		for (u32 pass = 0; pass < passCount; ++pass)
		{
			RandomPassPlan plan;
			const bool isNewTransient = pick(RANDOM_NEW_TRANSIENT_ONE_IN) == 0;
			plan.m_Write = isNewTransient ? static_cast<u32>(textures.size()) : pick(static_cast<u32>(textures.size()));
			const u32 readCount = pick(RANDOM_MAX_READ_COUNT + 1);

			for (u32 r = 0; r < readCount && !writtenTextures.empty(); ++r)
			{
				const u32 candidate = writtenTextures[pick(static_cast<u32>(writtenTextures.size()))];
				const bool isRepeat = std::find(plan.m_Reads.begin(), plan.m_Reads.end(), candidate) != plan.m_Reads.end();

				// a pass never samples what it writes, and samples a texture once
				if (candidate != plan.m_Write && !isRepeat)
				{
					plan.m_Reads.push_back(candidate);
				}
			}

			rg::AddPass
			(
				graph,
				nameOf("Pass", pass),
				[&](rg::FrameGraphPassBuilder& builder)
				{
					for (const u32 read : plan.m_Reads)
					{
						rg::SampleTexture(builder, textures[read]);
					}

					if (isNewTransient)
					{
						textures.push_back(rg::CreateTransientTexture(builder, MakeTextureDesc(nameOf("Transient", pass))));
						isOutput.push_back(false);
						isTransient.push_back(true);
						isWritten.push_back(false);
					}

					rg::WriteColorAttachment(builder, textures[plan.m_Write], { .m_HasClear = true });
				},
				noExecute
			);

			if (!isWritten[plan.m_Write])
			{
				isWritten[plan.m_Write] = true;
				writtenTextures.push_back(plan.m_Write);
			}

			plans.push_back(plan);
		}

		// The reference: from the last pass to the first, a pass is needed when it writes an output or a texture a needed
		// later pass samples; the textures a needed pass samples are wanted from then on.
		std::vector<bool> isWanted(textures.size(), false);
		std::vector<bool> isLive(passCount, false);
		std::vector<bool> hasLiveUser(textures.size(), false);
		u32 expectedCulledCount = 0;

		for (u32 pass = passCount; pass-- > 0;)
		{
			const RandomPassPlan& plan = plans[pass];
			isLive[pass] = isOutput[plan.m_Write] || isWanted[plan.m_Write];

			if (!isLive[pass])
			{
				++expectedCulledCount;

				continue;
			}

			hasLiveUser[plan.m_Write] = true;

			for (const u32 read : plan.m_Reads)
			{
				isWanted[read] = true;
				hasLiveUser[read] = true;
			}
		}

		REQUIRE(rg::CompileFrameGraph(graph, pool));
		CHECK(graph.m_Stats.m_DeclaredPassCount == passCount);
		CHECK(graph.m_Stats.m_CulledPassCount == expectedCulledCount);

		for (u32 pass = 0; pass < passCount; ++pass)
		{
			CHECK_MESSAGE(graph.m_Passes[pass].m_IsCulled == !isLive[pass], "pass ", pass, " is culled as the reference says");
		}

		// Transients: a slot exactly when a surviving pass uses the texture, and no slot shared by overlapping lifetimes.
		std::vector<u32> usedTransients;

		for (u32 t = 0; t < textures.size(); ++t)
		{
			if (!isTransient[t])
			{
				continue;
			}

			const rg::FrameGraphTextureRecord& record = graph.m_Textures[textures[t].m_Index];

			if (!hasLiveUser[t])
			{
				CHECK(record.m_PoolSlot < 0);

				continue;
			}

			CHECK(record.m_PoolSlot >= 0);
			CHECK(record.m_FirstCompiledPass >= 0);
			CHECK(record.m_LastCompiledPass >= record.m_FirstCompiledPass);
			usedTransients.push_back(t);
		}

		CHECK(graph.m_Stats.m_TransientTextureCount == usedTransients.size());

		for (size_t a = 0; a < usedTransients.size(); ++a)
		{
			for (size_t b = a + 1; b < usedTransients.size(); ++b)
			{
				const rg::FrameGraphTextureRecord& first = graph.m_Textures[textures[usedTransients[a]].m_Index];
				const rg::FrameGraphTextureRecord& second = graph.m_Textures[textures[usedTransients[b]].m_Index];

				if (first.m_PoolSlot == second.m_PoolSlot)
				{
					const bool isDisjoint = first.m_LastCompiledPass < second.m_FirstCompiledPass ||
						second.m_LastCompiledPass < first.m_FirstCompiledPass;

					CHECK_MESSAGE(isDisjoint, "two transients that share a slot are alive at the same time");
				}
			}
		}
	}
}
