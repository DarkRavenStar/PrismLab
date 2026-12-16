// Source/Render/Tests/FrameGraphTests.cpp
// Host-free tests of the frame graph planning: culling, read-before-write validation, pass merging, load / store ops,
// attachment bytes, pool aliasing and reuse across frames, the debug view, the usage table and the planned transitions.
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

#include "doctest/doctest.h"

#include "Core/Arena.h"
#include "Render/FrameGraph/FrameGraph.h"

using namespace render;

namespace
{
#if !defined(PRISMLAB_THREAD_SANITIZER_BUILD)
	// Counts the global heap allocations of this test executable while m_IsCounting is set. The replaced operator new
	// below forwards to malloc, so every other test behaves as before; only the frame-graph allocation test turns counting on.
	// The test binary runs its cases on one thread, so a plain counter would do, atomics only keep a stray thread from tearing it.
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
		memory = std::aligned_alloc
		(
			alignment,
			((size == 0 ? 1 : size) + alignment - 1) / alignment * alignment
		);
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
#endif

	constexpr u32 TEXTURE_WIDTH = 256;
	constexpr u32 TEXTURE_HEIGHT = 128;
	constexpr u64 RGBA8_BYTES = static_cast<u64>(TEXTURE_WIDTH) * TEXTURE_HEIGHT * 4;
	constexpr u64 RGBA16F_BYTES = static_cast<u64>(TEXTURE_WIDTH) * TEXTURE_HEIGHT * 8;

	FrameGraphTextureDesc MakeTextureDesc(
		const char* name,
		TextureFormat format = TextureFormat::RGBA8
	)
	{
		return
		{
			.m_DebugName = name,
			.m_Width = TEXTURE_WIDTH,
			.m_Height = TEXTURE_HEIGHT,
			.m_Format = format,
		};
	}

	const FrameGraphDiagnostic* FindDiagnostic(
		const FrameGraph& graph,
		FrameGraphDiagnostic::Code code
	)
	{
		for (const FrameGraphDiagnostic& d : graph.m_Diagnostics)
		{
			if (d.m_Code == code)
			{
				return &d;
			}
		}

		return nullptr;
	}

	// The material preview of the renderer: one forward pass into an imported colour target with a transient depth, then a readback.
	void BuildPreviewGraph(FrameGraph& graph, bool hasReadback)
	{
		ResetFrameGraph(graph);
		const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Preview"), false, 7);
		MarkOutput(graph, target);
		AddPass
		(
			graph,
			"Forward",
			[&](FrameGraphPassBuilder& builder)
			{
				WriteColorAttachment(builder, target, { .m_HasClear = true });
				const FrameGraphTexture depth =
					CreateTransientTexture(builder, MakeTextureDesc("Depth", TextureFormat::D32F));

				WriteDepthAttachment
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
			[](const FrameGraphPassContext&)
			{
			}
		);

		if (hasReadback)
		{
			AddPass
			(
				graph,
				"Readback",
				[&](FrameGraphPassBuilder& builder)
				{
					ReadbackTexture(builder, target);
				},
				[](const FrameGraphPassContext&)
				{
				}
			);
		}
	}
} // namespace

// Not under ThreadSanitizer, whose runtime defines these (Cmake/Sanitizers.cmake); the test that counts is left out too.
#if !defined(PRISMLAB_THREAD_SANITIZER_BUILD)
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
#endif

TEST_CASE("PreviewIsOneRenderPassAndStoresOnlyTheColour")
{
	FrameGraph graph;
	FrameGraphPool pool;
	BuildPreviewGraph(graph, true);
	REQUIRE(CompileFrameGraph(graph, pool));
	const FrameGraphStats& stats = graph.m_Stats;
	CHECK((stats.m_DeclaredPassCount == 2 && stats.m_CulledPassCount == 0));
	CHECK((stats.m_RenderPassCount == 1 && stats.m_CopyPassCount == 1));
	// Colour: cleared (no load), stored. Depth: cleared, never read later, so it stays in tile memory: no traffic.
	CHECK(stats.m_AttachmentBytes == RGBA8_BYTES);
	const FrameGraphCompiledPass& group = graph.m_CompiledPasses[0];
	REQUIRE((group.m_ColorAttachments.m_Count == 1 && group.m_HasDepth));
	CHECK
	(
		(graph.m_CompiledColorAttachments[group.m_ColorAttachments.m_First].m_LoadOp ==
			 LoadOp::CLEAR &&
		 graph.m_CompiledColorAttachments[group.m_ColorAttachments.m_First].m_StoreOp ==
			 StoreOp::STORE)
	);

	CHECK
	(
		(group.m_DepthAttachment.m_LoadOp == LoadOp::CLEAR &&
		 group.m_DepthAttachment.m_StoreOp == StoreOp::DONT_CARE)
	);

	CHECK((group.m_Width == TEXTURE_WIDTH && group.m_Height == TEXTURE_HEIGHT));
	CHECK((stats.m_TransientTextureCount == 1 && stats.m_UsedPoolSlotCount == 1));
}

TEST_CASE("UnusedPassesAndTheirProducersAreCulled")
{
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	FrameGraphTexture ao;
	FrameGraphTexture debug;
	AddPass
	(
		graph,
		"Depth",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment
			(
				builder,
				CreateTransientTexture(builder, MakeTextureDesc("DepthColour")),
				{ .m_HasClear = true }
			);
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"Ssao",
		[&](FrameGraphPassBuilder& builder)
		{
			ao = CreateTransientTexture(builder, MakeTextureDesc("Ao"));
			WriteColorAttachment(builder, ao, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"DebugView",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, ao);
			debug = CreateTransientTexture(builder, MakeTextureDesc("Debug"));
			WriteColorAttachment(builder, debug, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"Main",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment(builder, target, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(CompileFrameGraph(graph, pool));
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
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	FrameGraphTexture hdr;
	AddPass
	(
		graph,
		"Scene",
		[&](FrameGraphPassBuilder& builder)
		{
			hdr = CreateTransientTexture(builder, MakeTextureDesc("Hdr", TextureFormat::RGBA16F));
			WriteColorAttachment(builder, hdr, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"Tonemap",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, hdr);
			WriteColorAttachment(builder, target, {});
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	CHECK((graph.m_Stats.m_CulledPassCount == 0 && graph.m_Stats.m_RenderPassCount == 2));
	// Scene: hdr cleared and stored (Tonemap samples it). Tonemap: target overwritten (no load), stored (output).
	CHECK(graph.m_Stats.m_AttachmentBytes == RGBA16F_BYTES + RGBA8_BYTES);
	CHECK
	(
		GetRows(graph.m_CompiledColorAttachments, graph.m_CompiledPasses[0].m_ColorAttachments)[0]
			.m_StoreOp == StoreOp::STORE
	);

	CHECK
	(
		GetRows(graph.m_CompiledColorAttachments, graph.m_CompiledPasses[1].m_ColorAttachments)[0]
			.m_LoadOp == LoadOp::DONT_CARE
	);
}

TEST_CASE("ReadBeforeWriteIsAnError")
{
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	FrameGraphTexture blur;
	// The reader is declared before the writer: declaration order is the timeline, so this reads nothing.
	AddPass
	(
		graph,
		"Compose",
		[&](FrameGraphPassBuilder& builder)
		{
			blur = CreateTransientTexture(builder, MakeTextureDesc("Blur"));
			WriteColorAttachment(builder, target, {});
			SampleTexture(builder, blur);
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"Blur",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment(builder, blur, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	CHECK(!CompileFrameGraph(graph, pool));
	const FrameGraphDiagnostic* diagnostic =
		FindDiagnostic(graph, FrameGraphDiagnostic::Code::READ_BEFORE_WRITE);

	REQUIRE(diagnostic != nullptr);
	CHECK
	(
		(std::strcmp(diagnostic->m_PassName, "Compose") == 0 &&
		 std::strcmp(diagnostic->m_TextureName, "Blur") == 0)
	);

	CHECK(graph.m_Stats.m_ErrorCount >= 1);
}

TEST_CASE("LoadingATextureNobodyWroteIsAnError")
{
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	// no content before the frame
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	AddPass
	(
		graph,
		"Overlay",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment(builder, target, { .m_KeepsContents = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	CHECK(!CompileFrameGraph(graph, pool));
	CHECK(FindDiagnostic(graph, FrameGraphDiagnostic::Code::READ_BEFORE_WRITE) != nullptr);

	ResetFrameGraph(graph);
	// a persistent target that keeps its pixels
	const FrameGraphTexture persistent = ImportTexture(graph, MakeTextureDesc("Target"), true, 0);
	MarkOutput(graph, persistent);
	AddPass
	(
		graph,
		"Overlay",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment(builder, persistent, { .m_KeepsContents = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	CHECK(CompileFrameGraph(graph, pool));
	CHECK
	(
		GetRows(graph.m_CompiledColorAttachments, graph.m_CompiledPasses[0].m_ColorAttachments)[0]
			.m_LoadOp == LoadOp::LOAD
	);

	CHECK(graph.m_Stats.m_AttachmentBytes == 2 * RGBA8_BYTES); // loaded and stored
}

TEST_CASE("SamplingWhatThePassWritesIsAFeedbackLoop")
{
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), true, 0);
	MarkOutput(graph, target);
	AddPass
	(
		graph,
		"Smear",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, target);
			WriteColorAttachment(builder, target, {});
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	CHECK(!CompileFrameGraph(graph, pool));
	CHECK(FindDiagnostic(graph, FrameGraphDiagnostic::Code::FEEDBACK_LOOP) != nullptr);
}

TEST_CASE("AdjacentPassesWithTheSameAttachmentsMerge")
{
	const auto build = [](FrameGraph& graph, bool secondClears, bool secondSamples)
	{
		ResetFrameGraph(graph);
		const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
		MarkOutput(graph, target);
		FrameGraphTexture depth;
		AddPass
		(
			graph,
			"Opaque",
			[&](FrameGraphPassBuilder& builder)
			{
				WriteColorAttachment(builder, target, { .m_HasClear = true });
				depth =
					CreateTransientTexture(builder, MakeTextureDesc("Depth", TextureFormat::D32F));

				WriteDepthAttachment(builder, depth, { .m_HasClear = true });
			},
			[](const FrameGraphPassContext&)
			{
			}
		);

		AddPass
		(
			graph,
			"Overlay",
			[&](FrameGraphPassBuilder& builder)
			{
				WriteColorAttachment
				(
					builder,
					target,
					{ .m_KeepsContents = !secondClears, .m_HasClear = secondClears }
				);

				WriteDepthAttachment(builder, depth, { .m_KeepsContents = true });

				if (secondSamples)
				{
					SampleTexture(builder, target);
				}
			},
			[](const FrameGraphPassContext&)
			{
			}
		);
	};

	FrameGraph graph;
	FrameGraphPool pool;
	build(graph, false, false);
	REQUIRE(CompileFrameGraph(graph, pool));
	CHECK((graph.m_Stats.m_RenderPassCount == 1 && graph.m_Stats.m_MergedPassCount == 1));
	CHECK(graph.m_CompiledPasses[0].m_DeclaredPasses.m_Count == 2);
	// One render pass: the colour is cleared once and stored once, the depth never leaves tile memory.
	CHECK(graph.m_Stats.m_AttachmentBytes == RGBA8_BYTES);

	build(graph, true, false); // the second pass clears: it cannot continue the first one
	REQUIRE(CompileFrameGraph(graph, pool));
	CHECK((graph.m_Stats.m_RenderPassCount == 2 && graph.m_Stats.m_MergedPassCount == 0));

	// the second pass samples the attachment: the first must be finished and stored
	build(graph, false, true);

	CHECK(!CompileFrameGraph(graph, pool)); // sampling and writing one texture is a feedback loop
	CHECK(FindDiagnostic(graph, FrameGraphDiagnostic::Code::FEEDBACK_LOOP) != nullptr);
}

TEST_CASE("TransientsWithDisjointLifetimesShareAPoolSlot")
{
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	FrameGraphTexture a;
	FrameGraphTexture b;
	FrameGraphTexture c;
	AddPass
	(
		graph,
		"P1",
		[&](FrameGraphPassBuilder& builder)
		{
			a = CreateTransientTexture(builder, MakeTextureDesc("A"));
			WriteColorAttachment(builder, a, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"P2",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, a);
			b = CreateTransientTexture(builder, MakeTextureDesc("B"));
			WriteColorAttachment(builder, b, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"P3",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, b);
			c = CreateTransientTexture(builder, MakeTextureDesc("C"));
			WriteColorAttachment(builder, c, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"P4",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, c);
			WriteColorAttachment(builder, target, {});
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	CHECK(graph.m_Stats.m_TransientTextureCount == 3);
	CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2); // A and C never live at the same time
	CHECK
	(
		(graph.m_Stats.m_PoolBytesUsed == 2 * RGBA8_BYTES &&
		 graph.m_Stats.m_TransientBytes == 3 * RGBA8_BYTES)
	);

	CHECK(graph.m_Textures[a.m_Index].m_PoolSlot == graph.m_Textures[c.m_Index].m_PoolSlot);
	CHECK(graph.m_Textures[a.m_Index].m_PoolSlot != graph.m_Textures[b.m_Index].m_PoolSlot);
}

TEST_CASE("AReadbackSourceIsNeverAliasedByALaterPass")
{
	// The copy to the CPU runs in EndFrame, after every pass: a later transient of the same size and format must not take
	// over the readback source's slot, or its pixels would reach the CPU instead.
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	FrameGraphTexture readBack;
	FrameGraphTexture later;
	AddPass
	(
		graph,
		"Draw",
		[&](FrameGraphPassBuilder& builder)
		{
			readBack = CreateTransientTexture(builder, MakeTextureDesc("ReadBack"));
			WriteColorAttachment(builder, readBack, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"Readback",
		[&](FrameGraphPassBuilder& builder)
		{
			ReadbackTexture(builder, readBack);
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"Later",
		[&](FrameGraphPassBuilder& builder)
		{
			later = CreateTransientTexture(builder, MakeTextureDesc("Later"));
			WriteColorAttachment(builder, later, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"Final",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, later);
			WriteColorAttachment(builder, target, {});
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	const FrameGraphTextureRecord& readBackRecord = graph.m_Textures[readBack.m_Index];
	CHECK(readBackRecord.m_LastCompiledPass == static_cast<i32>(graph.m_CompiledPasses.size()) - 1);
	CHECK(readBackRecord.m_PoolSlot != graph.m_Textures[later.m_Index].m_PoolSlot);
	CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2);
}

TEST_CASE("AnOutputTransientIsNeverAliasedByALaterPass")
{
	// An output is wanted after the last pass: a later transient of the same size and format must not take over its slot.
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	FrameGraphTexture kept;
	FrameGraphTexture later;
	AddPass
	(
		graph,
		"Draw",
		[&](FrameGraphPassBuilder& builder)
		{
			kept = CreateTransientTexture(builder, MakeTextureDesc("Kept"));
			WriteColorAttachment(builder, kept, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	MarkOutput(graph, kept);
	AddPass
	(
		graph,
		"Later",
		[&](FrameGraphPassBuilder& builder)
		{
			later = CreateTransientTexture(builder, MakeTextureDesc("Later"));
			WriteColorAttachment(builder, later, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"Final",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, later);
			WriteColorAttachment(builder, target, {});
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	const FrameGraphTextureRecord& keptRecord = graph.m_Textures[kept.m_Index];
	CHECK(keptRecord.m_LastCompiledPass == static_cast<i32>(graph.m_CompiledPasses.size()) - 1);
	CHECK(keptRecord.m_PoolSlot != graph.m_Textures[later.m_Index].m_PoolSlot);
	CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2);
}

TEST_CASE("ACopyPassWithoutASourceFailsCompile")
{
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	AddPass
	(
		graph,
		"Readback",
		[](FrameGraphPassBuilder& builder)
		{
			ReadbackTexture(builder, FrameGraphTexture{});
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	CHECK_FALSE(CompileFrameGraph(graph, pool));
	CHECK(FindDiagnostic(graph, FrameGraphDiagnostic::Code::INVALID_TEXTURE_HANDLE) != nullptr);
}

TEST_CASE("ADeclarationAfterTheNextPassBeganFailsCompile")
{
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphBuffer rows = ImportBuffer(graph, { .m_DebugName = "Rows" }, true, 1);
	FrameGraphPassBuilder first = BeginPass(graph, "First");
	MarkSideEffect(first);
	FrameGraphPassBuilder second = BeginPass(graph, "Second");
	MarkSideEffect(second);
	ReadBuffer(first, rows);
	CHECK(graph.m_PassReadBuffers.empty()); // the late row is dropped, not given to another pass
	CHECK_FALSE(CompileFrameGraph(graph, pool));
	const FrameGraphDiagnostic* diagnostic =
		FindDiagnostic(graph, FrameGraphDiagnostic::Code::DECLARATION_OUTSIDE_SETUP);

	REQUIRE(diagnostic != nullptr);
	CHECK(std::strcmp(diagnostic->m_PassName, "First") == 0);
}

TEST_CASE("DifferentFormatsOrSizesDoNotShareASlot")
{
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	FrameGraphTexture a;
	FrameGraphTexture b;
	AddPass
	(
		graph,
		"P1",
		[&](FrameGraphPassBuilder& builder)
		{
			a = CreateTransientTexture(builder, MakeTextureDesc("A"));
			WriteColorAttachment(builder, a, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"P2",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, a);
			b = CreateTransientTexture(builder, MakeTextureDesc("B", TextureFormat::RGBA16F));
			WriteColorAttachment(builder, b, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"P3",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, b);
			WriteColorAttachment(builder, target, {});
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2);
}

// A -> B -> C -> target, each sampled by the next pass only: A and C are never alive at the same time, so the aliasing plan
// lets them share bytes, while B overlaps both in time and must sit apart from each.
TEST_CASE("AliasingSharesMemoryBetweenDisjointLifetimesOnly")
{
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	FrameGraphTexture a;
	FrameGraphTexture b;
	FrameGraphTexture c;
	AddPass
	(
		graph,
		"P1",
		[&](FrameGraphPassBuilder& builder)
		{
			a = CreateTransientTexture(builder, MakeTextureDesc("A"));
			WriteColorAttachment(builder, a, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"P2",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, a);
			b = CreateTransientTexture(builder, MakeTextureDesc("B", TextureFormat::RGBA16F));
			WriteColorAttachment(builder, b, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"P3",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, b);
			c = CreateTransientTexture(builder, MakeTextureDesc("C", TextureFormat::RGBA32F));
			WriteColorAttachment(builder, c, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"P4",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, c);
			WriteColorAttachment(builder, target, {});
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	REQUIRE(pool.m_Slots.size() == 3);
	const auto slotOf = [&](FrameGraphTexture texture)
	{
		return static_cast<size_t>(graph.m_Textures[texture.m_Index].m_PoolSlot);
	};

	std::vector<u64> bytes(pool.m_Slots.size());

	for (size_t slot = 0; slot < pool.m_Slots.size(); ++slot)
	{
		bytes[slot] = TextureBytes(pool.m_Slots[slot].m_Desc);
	}

	const std::vector<u64> alignments(pool.m_Slots.size(), 256);
	const FrameGraphAliasingPlan plan = PlanAliasing(graph, bytes, alignments);
	const auto overlaps = [&](size_t x, size_t y)
	{
		return plan.m_Offsets[x] < plan.m_Offsets[y] + bytes[y] &&
			plan.m_Offsets[y] < plan.m_Offsets[x] + bytes[x];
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
	FrameGraph graph;
	FrameGraphPool pool;
	BuildPreviewGraph(graph, false);
	REQUIRE(CompileFrameGraph(graph, pool));
	CHECK(pool.m_Slots.size() == 1);

	for (int frame = 0; frame < 5; ++frame)
	{
		BuildPreviewGraph(graph, false);
		REQUIRE(CompileFrameGraph(graph, pool));
		// the same slot every frame: no growth
		CHECK((pool.m_Slots.size() == 1 && graph.m_Textures[1].m_PoolSlot == 0));
	}

	// A frame without the depth (its pass culled) leaves the slot idle; it is released after FRAME_GRAPH_POOL_IDLE_FRAMES.
	for (u32 frame = 0; frame <= FRAME_GRAPH_POOL_IDLE_FRAMES + 1; ++frame)
	{
		ResetFrameGraph(graph);
		const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Preview"), false, 0);
		MarkOutput(graph, target);
		AddPass
		(
			graph,
			"Clear",
			[&](FrameGraphPassBuilder& builder)
			{
				WriteColorAttachment(builder, target, { .m_HasClear = true });
			},
			[](const FrameGraphPassContext&)
			{
			}
		);

		REQUIRE(CompileFrameGraph(graph, pool));
	}

	const std::vector<u32> released = TrimPool(pool);
	REQUIRE(released.size() == 1);
	CHECK((released[0] == 0 && !pool.m_Slots[0].m_IsAlive));
	// A new transient takes over the released slot instead of growing the pool.
	BuildPreviewGraph(graph, false);
	REQUIRE(CompileFrameGraph(graph, pool));
	CHECK((pool.m_Slots.size() == 1 && pool.m_Slots[0].m_IsAlive));
}

TEST_CASE("TheDebugViewListsPassesResourcesAndLifetimes")
{
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	FrameGraphTexture a;
	FrameGraphTexture b;
	FrameGraphTexture c;
	AddPass
	(
		graph,
		"P1",
		[&](FrameGraphPassBuilder& builder)
		{
			a = CreateTransientTexture(builder, MakeTextureDesc("A"));
			WriteColorAttachment(builder, a, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"P2",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, a);
			b = CreateTransientTexture(builder, MakeTextureDesc("B"));
			WriteColorAttachment(builder, b, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"P3",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, b);
			c = CreateTransientTexture(builder, MakeTextureDesc("C"));
			WriteColorAttachment(builder, c, { .m_HasClear = true });
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"P4",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, c);
			WriteColorAttachment(builder, target, {});
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	AddPass
	(
		graph,
		"Unused",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment
			(
				builder,
				CreateTransientTexture(builder, MakeTextureDesc("Nothing")),
				{ .m_HasClear = true }
			);
		},
		[](const FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	const FrameGraphDebugView view = BuildDebugView(graph);
	REQUIRE
	(
		(view.m_Passes.size() == 5 && view.m_Textures.size() == 5 &&
		 view.m_CompiledPasses.size() == 4)
	);

	CHECK((view.m_Passes[4].m_Name == "Unused" && view.m_Passes[4].m_IsCulled));
	CHECK
	(
		(view.m_Passes[1].m_Reads.size() == 1 && view.m_Passes[1].m_Reads[0] == "A" &&
		 view.m_Passes[1].m_Writes[0] == "B")
	);

	const FrameGraphDebugTexture& textureA = view.m_Textures[1];
	CHECK
	(
		(textureA.m_Name == "A" && textureA.m_FirstCompiledPass == 0 &&
		 textureA.m_LastCompiledPass == 1 && !textureA.m_IsImported)
	);

	REQUIRE(textureA.m_SharesSlotWith.size() == 1);
	CHECK(textureA.m_SharesSlotWith[0] == "C");
	CHECK((view.m_Textures[0].m_IsImported && view.m_Textures[0].m_IsOutput));
	CHECK(view.m_Textures[4].m_FirstCompiledPass == -1); // "Nothing": its only user was culled
	const std::string text = DescribeFrameGraph(graph);
	CHECK((text.find("Unused") != std::string::npos && text.find("CULLED") != std::string::npos));
	CHECK(text.find("shares with C") != std::string::npos);
	CHECK(text.find("1 culled") != std::string::npos);
}

// The plan hash tells a UI whether the view it holds is current: equal for the same declarations, rebuilt every frame
// or not, and different when something the view shows differs.
TEST_CASE("FrameGraphPlanHashFollowsTheDebugView")
{
	FrameGraphPool pool;
	FrameGraph graph;
	BuildPreviewGraph(graph, true);
	REQUIRE(CompileFrameGraph(graph, pool));
	const u64 withReadback = HashFrameGraphPlan(graph);

	BuildPreviewGraph(graph, true);
	REQUIRE(CompileFrameGraph(graph, pool));
	CHECK(HashFrameGraphPlan(graph) == withReadback);

	graph.m_Textures[0].m_ExternalHandle += 1; // the view does not show it
	CHECK(HashFrameGraphPlan(graph) == withReadback);

	graph.m_Textures[0].m_Desc.m_Width += 1;
	CHECK(HashFrameGraphPlan(graph) != withReadback);
	graph.m_Textures[0].m_Desc.m_Width -= 1;

	graph.m_Textures[0].m_Desc.m_DebugName = "Renamed";
	CHECK(HashFrameGraphPlan(graph) != withReadback);

	BuildPreviewGraph(graph, false);
	REQUIRE(CompileFrameGraph(graph, pool));
	CHECK(HashFrameGraphPlan(graph) != withReadback);
}

// ------------------------------------------------------------------------------------------------ planned transitions
namespace
{
	using Stage = PipelineStageFlags;
	using Access = AccessFlags;
	using Layout = TextureLayout;

	// Hand-written states, spelled out (not read from the usage table) so the tests check the table as well as the walk.
	constexpr ResourceState ENTRY_DISCARDED =
	{ .m_Stages = Stage::ALL_COMMANDS,
												.m_Access = Access::MEMORY_WRITE,
												.m_Layout = Layout::UNDEFINED };
	constexpr ResourceState IMPORTED_ENTRY =
	{ .m_Stages = Stage::ALL_COMMANDS,
											   .m_Access = Access::MEMORY_WRITE,
											   .m_Layout = Layout::EXTERNAL };
	constexpr ResourceState EXIT =
	{ .m_Stages = Stage::ALL_COMMANDS,
									 .m_Access = Access::MEMORY_READ | Access::MEMORY_WRITE,
									 .m_Layout = Layout::EXTERNAL };
	constexpr ResourceState BUFFER_EXIT =
	{ .m_Stages = Stage::ALL_COMMANDS,
											.m_Access = Access::MEMORY_READ | Access::MEMORY_WRITE,
											.m_Layout = Layout::UNDEFINED };
	constexpr ResourceState DEPTH_TEST =
	{
		.m_Stages = Stage::EARLY_FRAGMENT_TESTS | Stage::LATE_FRAGMENT_TESTS,
		.m_Access = Access::DEPTH_ATTACHMENT_READ |
		Access::DEPTH_ATTACHMENT_WRITE,
		.m_Layout = Layout::DEPTH_ATTACHMENT,
	};
	constexpr ResourceState COLOR_WRITE =
	{ .m_Stages = Stage::COLOR_ATTACHMENT_OUTPUT,
											.m_Access = Access::COLOR_ATTACHMENT_WRITE,
											.m_Layout = Layout::COLOR_ATTACHMENT };
	constexpr ResourceState SAMPLED_BY_COMPUTE =
	{ .m_Stages = Stage::COMPUTE_SHADER,
												   .m_Access = Access::SHADER_SAMPLED_READ,
												   .m_Layout = Layout::SHADER_READ };
	constexpr ResourceState SAMPLED_BY_DRAW =
	{ .m_Stages =
													Stage::VERTEX_SHADER | Stage::FRAGMENT_SHADER,
												.m_Access = Access::SHADER_SAMPLED_READ,
												.m_Layout = Layout::SHADER_READ };
	constexpr ResourceState STORAGE_WRITTEN =
	{ .m_Stages = Stage::COMPUTE_SHADER,
												.m_Access = Access::SHADER_STORAGE_WRITE,
												.m_Layout = Layout::STORAGE };
	constexpr Stage DRAW_READ_STAGES =
		Stage::DRAW_INDIRECT | Stage::VERTEX_INPUT | Stage::VERTEX_SHADER | Stage::FRAGMENT_SHADER;
	constexpr Access DRAW_READ_ACCESS = Access::INDIRECT_COMMAND_READ | Access::INDEX_READ |
		Access::VERTEX_ATTRIBUTE_READ | Access::UNIFORM_READ | Access::SHADER_STORAGE_READ;
	constexpr ResourceState BUFFER_READ_BY_DRAW =
	{ .m_Stages = DRAW_READ_STAGES,
													.m_Access = DRAW_READ_ACCESS,
													.m_Layout = Layout::UNDEFINED };
	constexpr ResourceState BUFFER_WRITTEN_BY_COMPUTE =
	{ .m_Stages = Stage::COMPUTE_SHADER,
														  .m_Access = Access::SHADER_STORAGE_READ |
															  Access::SHADER_STORAGE_WRITE,
														  .m_Layout = Layout::UNDEFINED };

	struct ExpectedTransition
	{
		i32 m_CompiledPass = 0; // -1 = an exit transition
		bool m_IsBuffer = false;
		u32 m_Resource = 0;
		ResourceState m_Before;
		ResourceState m_After;
	};

	// The compiled pass a transition row belongs to, -1 for the exit rows.
	i32 CompiledPassOfRow(const FrameGraph& graph, u32 row)
	{
		for (u32 g = 0; g < graph.m_CompiledPasses.size(); ++g)
		{
			const FrameGraphCompiledPass& compiledPass = graph.m_CompiledPasses[g];

			if (row >= compiledPass.m_FirstTransition &&
				row < compiledPass.m_FirstTransition + compiledPass.m_TransitionCount)
			{
				return static_cast<i32>(g);
			}
		}

		return -1;
	}

	void CheckTransitions(
		const FrameGraph& graph,
		const ExpectedTransition* expected,
		u32 expectedCount
	)
	{
		REQUIRE(graph.m_Transitions.size() == expectedCount);

		for (u32 row = 0; row < expectedCount; ++row)
		{
			const FrameGraphTransition& have = graph.m_Transitions[row];
			const ExpectedTransition& want = expected[row];
			CHECK_MESSAGE
			(
				CompiledPassOfRow(graph, row) == want.m_CompiledPass,
				"transition row in the wrong compiled pass"
			);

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
	for (u32 u = 0; u < FRAME_GRAPH_USAGE_COUNT; ++u)
	{
		const FrameGraphUsage usage = static_cast<FrameGraphUsage>(u);
		const ResourceState state = GetUsageState(usage);
		CHECK((state.m_Stages != PipelineStageFlags::NONE && state.m_Access != AccessFlags::NONE));
		CHECK(std::string(UsageName(usage)) != "?");
	}

	CHECK(GetUsageState(FrameGraphUsage::DEPTH_ATTACHMENT) == DEPTH_TEST);
	CHECK(GetUsageState(FrameGraphUsage::COLOR_ATTACHMENT_WRITE) == COLOR_WRITE);
	CHECK(GetUsageState(FrameGraphUsage::SAMPLED_IN_COMPUTE) == SAMPLED_BY_COMPUTE);
	CHECK(GetUsageState(FrameGraphUsage::SAMPLED_IN_RENDER) == SAMPLED_BY_DRAW);
	CHECK(GetUsageState(FrameGraphUsage::STORAGE_WRITE) == STORAGE_WRITTEN);
	CHECK(GetUsageState(FrameGraphUsage::BUFFER_READ_IN_RENDER) == BUFFER_READ_BY_DRAW);
	CHECK(GetUsageState(FrameGraphUsage::BUFFER_WRITE_IN_COMPUTE) == BUFFER_WRITTEN_BY_COMPUTE);
	const ResourceState readback = GetUsageState(FrameGraphUsage::READBACK);
	CHECK
	(
		(readback.m_Stages == PipelineStageFlags::COPY &&
		 readback.m_Access == AccessFlags::TRANSFER_READ)
	);

	CHECK(readback.m_Layout == TextureLayout::TRANSFER_SOURCE);
}

TEST_CASE("DepthPrepassHizAndLightingGetTheirPlannedTransitions")
{
	// A depth prepass, a two-level Hi-Z build in compute, an occlusion cull that rewrites the indirect arguments the prepass
	// drew with, and a lighting pass that loads the depth, samples a shadow map and draws with the new arguments.
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 1);
	const FrameGraphTexture shadow =
		ImportTexture(graph, MakeTextureDesc("Shadow", TextureFormat::D16), true, 2);

	const FrameGraphBuffer arguments =
		ImportBuffer(graph, { .m_DebugName = "DrawArguments", .m_Size = 256 }, true, 3);

	MarkOutput(graph, target);
	FrameGraphTexture depth;
	FrameGraphTexture hiz0;
	FrameGraphTexture hiz1;
	const auto noExecute = [](const FrameGraphPassContext&)
	{
	};

	AddPass
	(
		graph,
		"DepthPrepass",
		[&](FrameGraphPassBuilder& builder)
		{
			depth = CreateTransientTexture(builder, MakeTextureDesc("Depth", TextureFormat::D32F));
			WriteDepthAttachment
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

			ReadBuffer(builder, arguments);
		},
		noExecute
	);

	AddPass
	(
		graph,
		"HizLevel0",
		[&](FrameGraphPassBuilder& builder)
		{
			SetPassType(builder, FrameGraphPassType::COMPUTE);
			SampleTexture(builder, depth);
			hiz0 = CreateTransientTexture(builder, MakeTextureDesc("Hiz0", TextureFormat::R32F));
			WriteStorageTexture(builder, hiz0);
		},
		noExecute
	);

	AddPass
	(
		graph,
		"HizLevel1",
		[&](FrameGraphPassBuilder& builder)
		{
			SetPassType(builder, FrameGraphPassType::COMPUTE);
			SampleTexture(builder, hiz0);
			hiz1 = CreateTransientTexture(builder, MakeTextureDesc("Hiz1", TextureFormat::R32F));
			WriteStorageTexture(builder, hiz1);
		},
		noExecute
	);

	AddPass
	(
		graph,
		"OcclusionCull",
		[&](FrameGraphPassBuilder& builder)
		{
			SetPassType(builder, FrameGraphPassType::COMPUTE);
			SampleTexture(builder, hiz1);
			WriteBuffer(builder, arguments);
		},
		noExecute
	);

	AddPass
	(
		graph,
		"Lighting",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment(builder, target, { .m_HasClear = true });
			WriteDepthAttachment(builder, depth, { .m_KeepsContents = true });
			SampleTexture(builder, shadow);
			ReadBuffer(builder, arguments);
		},
		noExecute
	);

	REQUIRE(CompileFrameGraph(graph, pool));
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
		{ .m_CompiledPass = 0,
		  .m_IsBuffer = false,
		  .m_Resource = d,
		  .m_Before = ENTRY_DISCARDED,
		  .m_After = DEPTH_TEST },
		{ .m_CompiledPass = 0,
		  .m_IsBuffer = true,
		  .m_Resource = a,
		  .m_Before = ENTRY_DISCARDED,
		  .m_After = BUFFER_READ_BY_DRAW },
		// 1 HizLevel0: read after write of the depth, which changes from attachment to shader-read layout.
		{ .m_CompiledPass = 1,
		  .m_IsBuffer = false,
		  .m_Resource = d,
		  .m_Before = DEPTH_TEST,
		  .m_After = SAMPLED_BY_COMPUTE },
		{ .m_CompiledPass = 1,
		  .m_IsBuffer = false,
		  .m_Resource = h0,
		  .m_Before = ENTRY_DISCARDED,
		  .m_After = STORAGE_WRITTEN },
		// 2 HizLevel1: each level is read after the pass before wrote it.
		{ .m_CompiledPass = 2,
		  .m_IsBuffer = false,
		  .m_Resource = h0,
		  .m_Before = STORAGE_WRITTEN,
		  .m_After = SAMPLED_BY_COMPUTE },
		{ .m_CompiledPass = 2,
		  .m_IsBuffer = false,
		  .m_Resource = h1,
		  .m_Before = ENTRY_DISCARDED,
		  .m_After = STORAGE_WRITTEN },
		// 3 OcclusionCull: the arguments are rewritten after the prepass read them (write after read: the "before" holds
		//   every use since the last write, the entry included).
		{ .m_CompiledPass = 3,
		  .m_IsBuffer = false,
		  .m_Resource = h1,
		  .m_Before = STORAGE_WRITTEN,
		  .m_After = SAMPLED_BY_COMPUTE },
		{ .m_CompiledPass = 3,
		  .m_IsBuffer = true,
		  .m_Resource = a,
		  .m_Before =
		  { .m_Stages = Stage::ALL_COMMANDS | DRAW_READ_STAGES,
						.m_Access = Access::MEMORY_WRITE | DRAW_READ_ACCESS,
						.m_Layout = Layout::UNDEFINED },
		  .m_After = BUFFER_WRITTEN_BY_COMPUTE },
		// 4 Lighting: the target is cleared, the depth goes back to an attachment (write after the Hi-Z read), the shadow map
		//   leaves its outside layout, the draw reads the arguments the cull wrote.
		{ .m_CompiledPass = 4,
		  .m_IsBuffer = false,
		  .m_Resource = t,
		  .m_Before = ENTRY_DISCARDED,
		  .m_After = COLOR_WRITE },
		{ .m_CompiledPass = 4,
		  .m_IsBuffer = false,
		  .m_Resource = d,
		  .m_Before =
		  { .m_Stages = Stage::EARLY_FRAGMENT_TESTS | Stage::LATE_FRAGMENT_TESTS |
							Stage::COMPUTE_SHADER,
						.m_Access = Access::DEPTH_ATTACHMENT_READ | Access::DEPTH_ATTACHMENT_WRITE |
							Access::SHADER_SAMPLED_READ,
						.m_Layout = Layout::SHADER_READ },
		  .m_After = DEPTH_TEST },
		{ .m_CompiledPass = 4,
		  .m_IsBuffer = false,
		  .m_Resource = s,
		  .m_Before = IMPORTED_ENTRY,
		  .m_After = SAMPLED_BY_DRAW },
		{ .m_CompiledPass = 4,
		  .m_IsBuffer = true,
		  .m_Resource = a,
		  .m_Before = BUFFER_WRITTEN_BY_COMPUTE,
		  .m_After = BUFFER_READ_BY_DRAW },
		// Exit: the imported textures go back to their outside layout; the written buffer is made visible to what follows.
		{ .m_CompiledPass = -1,
		  .m_IsBuffer = false,
		  .m_Resource = t,
		  .m_Before = COLOR_WRITE,
		  .m_After = EXIT },
		{ .m_CompiledPass = -1,
		  .m_IsBuffer = false,
		  .m_Resource = s,
		  .m_Before =
		  { .m_Stages =
							Stage::ALL_COMMANDS | Stage::VERTEX_SHADER | Stage::FRAGMENT_SHADER,
						.m_Access = Access::MEMORY_WRITE | Access::SHADER_SAMPLED_READ,
						.m_Layout = Layout::SHADER_READ },
		  .m_After = EXIT },
		{ .m_CompiledPass = -1,
		  .m_IsBuffer = true,
		  .m_Resource = a,
		  .m_Before =
		  { .m_Stages = Stage::COMPUTE_SHADER | DRAW_READ_STAGES,
						.m_Access = Access::SHADER_STORAGE_WRITE | DRAW_READ_ACCESS,
						.m_Layout = Layout::UNDEFINED },
		  .m_After = BUFFER_EXIT },
	};

	CheckTransitions(graph, expected, sizeof expected / sizeof expected[0]);
	CHECK(graph.m_FirstExitTransition == 12);
	CHECK(graph.m_Stats.m_TransitionCount == sizeof expected / sizeof expected[0]);
	const std::string text = DescribeFrameGraph(graph);
	CHECK(text.find("transition group 1 texture Depth: depth attachment") != std::string::npos);
	CHECK(text.find("transition exit texture Target") != std::string::npos);
	CHECK(text.find("15 transitions") != std::string::npos);
	// Compiling again gives the same rows, not twice as many.
	REQUIRE(CompileFrameGraph(graph, pool));
	CheckTransitions(graph, expected, sizeof expected / sizeof expected[0]);
}

TEST_CASE("AReadAlreadyCoveredRecordsNoTransition")
{
	// Two compute passes sample what a render pass drew: the first read needs the transition, the second is covered by it.
	// A later read at another stage (a fragment shader) is not, and gets its own.
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 1);
	const FrameGraphBuffer result =
		ImportBuffer(graph, { .m_DebugName = "Result", .m_Size = 64 }, false, 2);

	MarkOutput(graph, target);
	FrameGraphTexture color;
	const auto noExecute = [](const FrameGraphPassContext&)
	{
	};

	AddPass
	(
		graph,
		"Draw",
		[&](FrameGraphPassBuilder& builder)
		{
			color = CreateTransientTexture(builder, MakeTextureDesc("Color"));
			WriteColorAttachment(builder, color, { .m_HasClear = true });
		},
		noExecute
	);

	for (const char* name : { "ReduceA", "ReduceB" })
	{
		AddPass
		(
			graph,
			name,
			[&](FrameGraphPassBuilder& builder)
			{
				SetPassType(builder, FrameGraphPassType::COMPUTE);
				SampleTexture(builder, color);
				WriteBuffer(builder, result);
			},
			noExecute
		);
	}

	AddPass
	(
		graph,
		"Compose",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment(builder, target, { .m_HasClear = true });
			SampleTexture(builder, color);
		},
		noExecute
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	REQUIRE(graph.m_CompiledPasses.size() == 4);
	const u32 c = color.m_Index;
	const u32 r = result.m_Index;
	const u32 t = target.m_Index;
	const ExpectedTransition expected[] =
	{
		{ .m_CompiledPass = 0,
		  .m_IsBuffer = false,
		  .m_Resource = c,
		  .m_Before = ENTRY_DISCARDED,
		  .m_After = COLOR_WRITE },
		{ .m_CompiledPass = 1,
		  .m_IsBuffer = false,
		  .m_Resource = c,
		  .m_Before = COLOR_WRITE,
		  .m_After = SAMPLED_BY_COMPUTE },
		{
			.m_CompiledPass = 1,
			.m_IsBuffer = true,
			.m_Resource = r,
			.m_Before =
			{ .m_Stages = Stage::ALL_COMMANDS,
						  .m_Access = Access::MEMORY_WRITE,
						  .m_Layout = Layout::UNDEFINED },
			.m_After = BUFFER_WRITTEN_BY_COMPUTE,
		},
		// ReduceB: the colour read is covered; only the buffer (write after write) needs a transition.
		{ .m_CompiledPass = 2,
		  .m_IsBuffer = true,
		  .m_Resource = r,
		  .m_Before = BUFFER_WRITTEN_BY_COMPUTE,
		  .m_After = BUFFER_WRITTEN_BY_COMPUTE },
		{ .m_CompiledPass = 3,
		  .m_IsBuffer = false,
		  .m_Resource = t,
		  .m_Before = ENTRY_DISCARDED,
		  .m_After = COLOR_WRITE },
		// Compose samples in a fragment shader: the compute read did not cover that stage.
		{ .m_CompiledPass = 3,
		  .m_IsBuffer = false,
		  .m_Resource = c,
		  .m_Before =
		  { .m_Stages = Stage::COLOR_ATTACHMENT_OUTPUT | Stage::COMPUTE_SHADER,
						.m_Access = Access::COLOR_ATTACHMENT_WRITE | Access::SHADER_SAMPLED_READ,
						.m_Layout = Layout::SHADER_READ },
		  .m_After = SAMPLED_BY_DRAW },
		{ .m_CompiledPass = -1,
		  .m_IsBuffer = false,
		  .m_Resource = t,
		  .m_Before = COLOR_WRITE,
		  .m_After = EXIT },
		{ .m_CompiledPass = -1,
		  .m_IsBuffer = true,
		  .m_Resource = r,
		  .m_Before = BUFFER_WRITTEN_BY_COMPUTE,
		  .m_After = BUFFER_EXIT },
	};

	CheckTransitions(graph, expected, sizeof expected / sizeof expected[0]);
	CHECK(graph.m_CompiledPasses[2].m_TransitionCount == 1);
}

TEST_CASE("MergedPassesShareOneSetOfTransitions")
{
	// Two passes merged into one render pass: their attachment needs combine (the second keeps the contents, so the merged
	// pass reads and writes the colour), and the transitions come once, before the merged pass.
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), true, 1);
	MarkOutput(graph, target);
	const auto noExecute = [](const FrameGraphPassContext&)
	{
	};

	AddPass
	(
		graph,
		"Opaque",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment(builder, target, { .m_KeepsContents = true });
		},
		noExecute
	);

	AddPass
	(
		graph,
		"Transparent",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment(builder, target, { .m_KeepsContents = true });
		},
		noExecute
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	REQUIRE(graph.m_CompiledPasses.size() == 1);
	const ResourceState colorReadWrite =
	{ .m_Stages = Stage::COLOR_ATTACHMENT_OUTPUT,
										   .m_Access = Access::COLOR_ATTACHMENT_READ |
											   Access::COLOR_ATTACHMENT_WRITE,
										   .m_Layout = Layout::COLOR_ATTACHMENT };

	const ExpectedTransition expected[] =
	{
		{ .m_CompiledPass = 0,
		  .m_IsBuffer = false,
		  .m_Resource = target.m_Index,
		  .m_Before = IMPORTED_ENTRY,
		  .m_After = colorReadWrite }, // loaded: the outside layout is kept, not discarded
		{ .m_CompiledPass = -1,
		  .m_IsBuffer = false,
		  .m_Resource = target.m_Index,
		  .m_Before = colorReadWrite,
		  .m_After = EXIT },
	};

	CheckTransitions(graph, expected, sizeof expected / sizeof expected[0]);
}

TEST_CASE("EveryEarlierWriterOfAReadTextureSurvives")
{
	// Two passes write the texture before it is sampled: both stay, not only the newer one. A pass that writes it after the
	// last read is of no use to anyone.
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	FrameGraphTexture shared;
	const auto noExecute = [](const FrameGraphPassContext&)
	{
	};

	AddPass
	(
		graph,
		"First",
		[&](FrameGraphPassBuilder& builder)
		{
			shared = CreateTransientTexture(builder, MakeTextureDesc("Shared"));
			WriteColorAttachment(builder, shared, { .m_HasClear = true });
		},
		noExecute
	);

	AddPass
	(
		graph,
		"Second",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment(builder, shared, { .m_HasClear = true });
		},
		noExecute
	);

	AddPass
	(
		graph,
		"Compose",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, shared);
			WriteColorAttachment(builder, target, {});
		},
		noExecute
	);

	AddPass
	(
		graph,
		"TooLate",
		[&](FrameGraphPassBuilder& builder)
		{
			WriteColorAttachment(builder, shared, { .m_HasClear = true });
		},
		noExecute
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	CHECK(!graph.m_Passes[0].m_IsCulled);
	CHECK(!graph.m_Passes[1].m_IsCulled);
	CHECK(!graph.m_Passes[2].m_IsCulled);
	CHECK(graph.m_Passes[3].m_IsCulled);
}

TEST_CASE("FreePoolSlotsAreTakenLowestIndexFirst")
{
	FrameGraph graph;
	FrameGraphPool pool;
	const auto noExecute = [](const FrameGraphPassContext&)
	{
	};

	// Frame 1: three textures alive together fill slots 0, 1 and 2.
	ResetFrameGraph(graph);
	const FrameGraphTexture firstTarget = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, firstTarget);
	FrameGraphTexture together[3];

	for (FrameGraphTexture& texture : together)
	{
		AddPass
		(
			graph,
			"Draw",
			[&](FrameGraphPassBuilder& builder)
			{
				texture = CreateTransientTexture(builder, MakeTextureDesc("Together"));
				WriteColorAttachment(builder, texture, { .m_HasClear = true });
			},
			noExecute
		);
	}

	AddPass
	(
		graph,
		"Compose",
		[&](FrameGraphPassBuilder& builder)
		{
			for (const FrameGraphTexture texture : together)
			{
				SampleTexture(builder, texture);
			}

			WriteColorAttachment(builder, firstTarget, {});
		},
		noExecute
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	REQUIRE(pool.m_Slots.size() == 3);

	for (u32 i = 0; i < 3; ++i)
	{
		CHECK(graph.m_Textures[together[i].m_Index].m_PoolSlot == static_cast<i32>(i));
	}

	// Frame 2: a chain A -> B -> C -> D. A is free again when C starts and B when D starts, and each takes the lowest free
	// slot: A 0, B 1, C 0 (0 and 2 are free), D 1. The wider texture matches no slot and grows the pool.
	ResetFrameGraph(graph);
	const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
	MarkOutput(graph, target);
	FrameGraphTexture chain[4];
	FrameGraphTexture wide;

	for (u32 i = 0; i < 4; ++i)
	{
		AddPass
		(
			graph,
			"Chain",
			[&](FrameGraphPassBuilder& builder)
			{
				if (i > 0)
				{
					SampleTexture(builder, chain[i - 1]);
				}

				chain[i] = CreateTransientTexture(builder, MakeTextureDesc("Link"));
				WriteColorAttachment(builder, chain[i], { .m_HasClear = true });
			},
			noExecute
		);
	}

	AddPass
	(
		graph,
		"Widen",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, chain[3]);
			wide = CreateTransientTexture(builder, MakeTextureDesc("Wide", TextureFormat::RGBA16F));
			WriteColorAttachment(builder, wide, { .m_HasClear = true });
		},
		noExecute
	);

	AddPass
	(
		graph,
		"Present",
		[&](FrameGraphPassBuilder& builder)
		{
			SampleTexture(builder, wide);
			WriteColorAttachment(builder, target, {});
		},
		noExecute
	);

	REQUIRE(CompileFrameGraph(graph, pool));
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
	void BuildScaleGraph(FrameGraph& graph, std::vector<FrameGraphTexture>& transients)
	{
		ResetFrameGraph(graph);
		transients.assign(SCALE_TRANSIENT_COUNT, FrameGraphTexture{});
		const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
		MarkOutput(graph, target);
		std::vector<FrameGraphBuffer> buffers(SCALE_BUFFER_COUNT);

		for (FrameGraphBuffer& buffer : buffers)
		{
			buffer = ImportBuffer(graph, { .m_DebugName = "Table", .m_Size = 64 }, true, 0);
		}

		const auto noExecute = [](const FrameGraphPassContext&)
		{
		};

		for (u32 i = 0; i < SCALE_TRANSIENT_COUNT; ++i)
		{
			AddPass
			(
				graph,
				"Link",
				[&](FrameGraphPassBuilder& builder)
				{
					if (i > 0)
					{
						SampleTexture(builder, transients[i - 1]);
					}

					ReadBuffer(builder, buffers[i]);
					transients[i] = CreateTransientTexture(builder, MakeTextureDesc("Link"));
					WriteColorAttachment(builder, transients[i], { .m_HasClear = true });
				},
				noExecute
			);
		}

		AddPass
		(
			graph,
			"Gather",
			[&](FrameGraphPassBuilder& builder)
			{
				for (const FrameGraphTexture texture : transients)
				{
					SampleTexture(builder, texture);
				}

				ReadBuffer(builder, buffers[SCALE_BUFFER_COUNT - 1]);
				WriteColorAttachment(builder, target, {});
			},
			noExecute
		);
	}
} // namespace

TEST_CASE("CompileWorkGrowsWithTheDeclarationsNotTheirSquare")
{
	FrameGraph graph;
	FrameGraphPool pool;
	std::vector<FrameGraphTexture> transients;

	// The first frame grows the pool, the second finds every slot there and takes them from the free lists.
	for (u32 frame = 0; frame < 2; ++frame)
	{
		BuildScaleGraph(graph, transients);
		REQUIRE(CompileFrameGraph(graph, pool));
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
	FrameGraph graph;
	FrameGraphPool pool;

	// Frame 1 grows every persistent array (graph rows, pool slots, storage pages); it may allocate.
	BuildPreviewGraph(graph, true);
	REQUIRE(CompileFrameGraph(graph, pool, frame));
	core::ResetArena(frameArena);

	// Frame 2 is identical: nothing may reach the heap between ResetFrameGraph and the end of CompileFrameGraph.
	g_HeapCounter.m_Count.store(0);
	g_HeapCounter.m_IsCounting.store(true);
	BuildPreviewGraph(graph, true); // starts with ResetFrameGraph
	const bool isCompiled = CompileFrameGraph(graph, pool, frame);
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
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture output = ImportTexture(graph, MakeTextureDesc("Output"), false, 1);
	MarkOutput(graph, output);
	FrameGraphTexture first;
	FrameGraphTexture second;
	const auto noExecute = [](const FrameGraphPassContext&)
	{
	};

	// Pass 0 writes `first` (RGBA8, 256x256); pass 1 samples `first` and writes `second` (RGBA16F, 256x256, different slot).
	// Wait: to keep `first` and `second` strictly disjoint in compiled-pass lifetimes so they alias in memory,
	// pass 1 writes a bridge to `output`, pass 2 writes `second`, and pass 3 samples `second` into `output`.
	AddPass
	(
		graph,
		"WriteFirst",
		[&](FrameGraphPassBuilder& b)
		{
			first = CreateTransientTexture(b, MakeTextureDesc("First", TextureFormat::RGBA8));
			WriteColorAttachment(b, first, { .m_HasClear = true });
		},
		noExecute
	);

	AddPass
	(
		graph,
		"ConsumeFirst",
		[&](FrameGraphPassBuilder& b)
		{
			SampleTexture(b, first);
			WriteColorAttachment(b, output, { .m_HasClear = true });
		},
		noExecute
	);

	AddPass
	(
		graph,
		"WriteSecond",
		[&](FrameGraphPassBuilder& b)
		{
			second = CreateTransientTexture(b, MakeTextureDesc("Second", TextureFormat::RGBA16F));
			WriteColorAttachment(b, second, { .m_HasClear = true });
		},
		noExecute
	);

	AddPass
	(
		graph,
		"ConsumeSecond",
		[&](FrameGraphPassBuilder& b)
		{
			SampleTexture(b, second);
			WriteColorAttachment(b, output, {});
		},
		noExecute
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	REQUIRE(pool.m_Slots.size() == 2);
	const std::vector<u64> slotBytes = { RGBA8_BYTES, RGBA16F_BYTES };
	const std::vector<u64> slotAlignments = { 4096ull, 4096ull };
	const FrameGraphAliasingPlan plan = PlanAliasing(graph, slotBytes, slotAlignments);
	REQUIRE(plan.m_Offsets[0] == 0);
	REQUIRE(plan.m_Offsets[1] == 0);

	std::vector<FrameGraphAliasBarrier> barriers;
	PlanAliasingBarriers(graph, plan, slotBytes, barriers);
	REQUIRE(barriers.size() == 1);
	CHECK(barriers[0].m_CompiledPass == 2);
	CHECK(HasFlag(barriers[0].m_Before.m_Stages, PipelineStageFlags::FRAGMENT_SHADER));
	CHECK(HasFlag(barriers[0].m_Before.m_Access, AccessFlags::SHADER_SAMPLED_READ));
	CHECK(HasFlag(barriers[0].m_After.m_Stages, PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT));
	CHECK(HasFlag(barriers[0].m_After.m_Access, AccessFlags::COLOR_ATTACHMENT_WRITE));
}

// Early BeginRenderPass failure aborts later compiled groups; prefix exit transitions must reflect only the
// transitions already recorded and must omit untouched imported resources.
TEST_CASE("PlanPrefixExitTransitionsMatchesRecordedPrefixOnEarlyFailure")
{
	FrameGraph graph;
	FrameGraphPool pool;
	ResetFrameGraph(graph);
	const FrameGraphTexture texA = ImportTexture(graph, MakeTextureDesc("TexA"), false, 1);
	const FrameGraphTexture texB = ImportTexture(graph, MakeTextureDesc("TexB"), false, 2);
	const FrameGraphBuffer buf =
		ImportBuffer(graph, { .m_DebugName = "Buf", .m_Size = 256 }, false, 3);

	MarkOutput(graph, texA);
	MarkOutput(graph, texB);
	const auto noExecute = [](const FrameGraphPassContext&)
	{
	};

	// Group 0: writes texA (COLOR_ATTACHMENT).
	AddPass
	(
		graph,
		"Pass0",
		[&](FrameGraphPassBuilder& b)
		{
			WriteColorAttachment(b, texA, { .m_HasClear = true });
		},
		noExecute
	);

	// Group 1: samples texA (SHADER_READ) and writes texB (COLOR_ATTACHMENT).
	AddPass
	(
		graph,
		"Pass1",
		[&](FrameGraphPassBuilder& b)
		{
			SampleTexture(b, texA);
			WriteColorAttachment(b, texB, { .m_HasClear = true });
		},
		noExecute
	);

	// Group 2 (compute): writes buf.
	AddPass
	(
		graph,
		"Pass2",
		[&](FrameGraphPassBuilder& b)
		{
			SetPassType(b, FrameGraphPassType::COMPUTE);
			WriteBuffer(b, buf);
			MarkSideEffect(b);
		},
		noExecute
	);

	REQUIRE(CompileFrameGraph(graph, pool));
	REQUIRE(graph.m_CompiledPasses.size() == 3);

	std::vector<FrameGraphTransition> prefix;

	// Failure on group 0 (after group 0's entry transitions were recorded): only texA needs exit from COLOR_ATTACHMENT.
	PlanPrefixExitTransitions(graph, 1, prefix);
	REQUIRE(prefix.size() == 1);
	CHECK(!prefix[0].m_IsBuffer);
	CHECK(prefix[0].m_Resource == texA.m_Index);
	CHECK(prefix[0].m_Before.m_Layout == TextureLayout::COLOR_ATTACHMENT);
	CHECK(prefix[0].m_After == FRAME_GRAPH_IMPORTED_EXIT_STATE);

	// Failure on group 1: texA is in SHADER_READ, texB is in COLOR_ATTACHMENT, buf untouched.
	PlanPrefixExitTransitions(graph, 2, prefix);
	REQUIRE(prefix.size() == 2);
	CHECK(prefix[0].m_Resource == texA.m_Index);
	CHECK(prefix[0].m_Before.m_Layout == TextureLayout::SHADER_READ);
	CHECK(prefix[1].m_Resource == texB.m_Index);
	CHECK(prefix[1].m_Before.m_Layout == TextureLayout::COLOR_ATTACHMENT);

	// Full prefix (3 groups): matches the compiled graph's exit transitions (texA, texB, buf).
	PlanPrefixExitTransitions(graph, 3, prefix);
	const u32 fullExitCount =
		static_cast<u32>(graph.m_Transitions.size()) - graph.m_FirstExitTransition;
	REQUIRE(prefix.size() == fullExitCount);
	CHECK(prefix[2].m_IsBuffer);
	CHECK(prefix[2].m_Resource == buf.m_Index);
}
