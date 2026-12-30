// Source/Render/Tests/FrameGraphMultisampleTests.cpp
// Host-free tests of multisampled attachments in the frame graph: the resolve plan of a forward pass, the store ops and bytes
// of samples that are only resolved, the resolve as a write (culling, order, transitions), the sample count rules
// (SAMPLE_COUNT_MISMATCH), pool slots kept apart by sample count, and the MAX depth resolve (Hi-Z under MSAA).

#include "doctest/doctest.h"

#include "Render/FrameGraph/FrameGraph.h"

namespace rg = render;

namespace
{
	constexpr u32 TEXTURE_WIDTH = 64;
	constexpr u32 TEXTURE_HEIGHT = 32;
	constexpr u32 MULTISAMPLE_COUNT = rg::DEFAULT_VIEW_SAMPLE_COUNT;
	// RGBA8 and D32F both hold 4 bytes per sample
	constexpr u64 SINGLE_SAMPLE_BYTES = static_cast<u64>(TEXTURE_WIDTH) * TEXTURE_HEIGHT * 4;
	constexpr u64 IMPORTED_TARGET_HANDLE = 7; // any external handle; nothing is created
	constexpr const char* TARGET_NAME = "Target";
	constexpr const char* COLOR_NAME = "ColorMultisample";
	constexpr const char* DEPTH_NAME = "Depth";
	constexpr const char* FORWARD_PASS_NAME = "Forward";
	constexpr const char* LATER_PASS_NAME = "Later";

	rg::FrameGraphTextureDesc MakeDesc(const char* name, rg::TextureFormat format, u32 sampleCount)
	{
		return
		{
			.m_DebugName = name,
			.m_Width = TEXTURE_WIDTH,
			.m_Height = TEXTURE_HEIGHT,
			.m_Format = format,
			.m_SampleCount = sampleCount,
		};
	}

	bool HasDiagnostic(const rg::FrameGraph& graph, rg::FrameGraphDiagnostic::Code code)
	{
		for (const rg::FrameGraphDiagnostic& d : graph.m_Diagnostics)
		{
			if (d.m_Code == code)
			{
				return true;
			}
		}

		return false;
	}

	// The single-sample picture the frame hands on (the renderer's colour target).
	rg::FrameGraphTexture ImportOutput(rg::FrameGraph& graph, u32 sampleCount)
	{
		const rg::FrameGraphTextureDesc desc = MakeDesc(TARGET_NAME, rg::TextureFormat::RGBA8, sampleCount);
		const rg::FrameGraphTexture target = rg::ImportTexture(graph, desc, false, IMPORTED_TARGET_HANDLE);
		rg::MarkOutput(graph, target);

		return target;
	}

	// The renderer's forward pass with MSAA: a transient multisampled colour, cleared and resolved into `resolveTarget`, and a
	// transient depth of `depthSamples` (another count than the colour's breaks a rule). Returns the colour.
	rg::FrameGraphTexture AddForwardPass
	(
		rg::FrameGraph& graph,
		rg::FrameGraphTexture resolveTarget,
		u32 colorSamples,
		u32 depthSamples
	)
	{
		rg::FrameGraphTexture color;

		rg::AddPass
		(
			graph,
			FORWARD_PASS_NAME,
			[&](rg::FrameGraphPassBuilder& builder)
			{
				color = rg::CreateTransientTexture(builder, MakeDesc(COLOR_NAME, rg::TextureFormat::RGBA8, colorSamples));
				rg::WriteColorAttachment
				(
					builder,
					color,
					{
						.m_HasClear = true,
						.m_ResolveTarget = resolveTarget,
					}
				);

				const rg::FrameGraphTexture depth =
					rg::CreateTransientTexture(builder, MakeDesc(DEPTH_NAME, rg::TextureFormat::D32F, depthSamples));

				rg::WriteDepthAttachment(builder, depth, { .m_HasClear = true });
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		return color;
	}

	// The planned transition of `texture` before compiled pass `compiledPass`, or null.
	const rg::FrameGraphTransition* FindTransition(const rg::FrameGraph& graph, u32 compiledPass, rg::FrameGraphTexture texture)
	{
		const rg::FrameGraphCompiledPass& pass = graph.m_CompiledPasses[compiledPass];

		for (u32 row = pass.m_FirstTransition; row < pass.m_FirstTransition + pass.m_TransitionCount; ++row)
		{
			const rg::FrameGraphTransition& transition = graph.m_Transitions[row];
			const bool isTexture = !transition.m_IsBuffer && transition.m_Resource == texture.m_Index;

			if (isTexture)
			{
				return &transition;
			}
		}

		return nullptr;
	}
} // namespace

TEST_CASE("AMultisampledColourIsResolvedIntoItsTargetAndItsSamplesStayInTileMemory")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture target = ImportOutput(graph, rg::SINGLE_SAMPLE);
	const rg::FrameGraphTexture color = AddForwardPass(graph, target, MULTISAMPLE_COUNT, MULTISAMPLE_COUNT);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Diagnostics.empty());
	// the pass writes the output only through its resolve, and is kept for it
	CHECK(graph.m_Stats.m_CulledPassCount == 0);
	REQUIRE(graph.m_CompiledPasses.size() == 1);
	const rg::FrameGraphCompiledPass& group = graph.m_CompiledPasses[0];
	REQUIRE((group.m_ColorAttachments.m_Count == 1 && group.m_HasDepth));
	const rg::FrameGraphAttachmentPlan& plan = graph.m_CompiledColorAttachments[group.m_ColorAttachments.m_First];
	CHECK(plan.m_Texture.m_Index == color.m_Index);
	CHECK(plan.m_ResolveTarget.m_Index == target.m_Index);
	CHECK(plan.m_LoadOp == rg::LoadOp::CLEAR);
	// No later pass loads the samples: neither the colour's nor the depth's are stored, only the resolved picture is written.
	CHECK(plan.m_StoreOp == rg::StoreOp::DONT_CARE);
	CHECK(group.m_DepthAttachment.m_StoreOp == rg::StoreOp::DONT_CARE);
	CHECK(graph.m_Stats.m_AttachmentBytes == SINGLE_SAMPLE_BYTES);
	// every sample counts in the transient bytes: colour and depth at MULTISAMPLE_COUNT samples
	CHECK(graph.m_Stats.m_TransientBytes == 2 * MULTISAMPLE_COUNT * SINGLE_SAMPLE_BYTES);
	// The resolve target is a colour attachment write of the pass, and its old pixels are not needed.
	const rg::FrameGraphTransition* transition = FindTransition(graph, 0, target);
	REQUIRE(transition != nullptr);
	CHECK(transition->m_After.m_Layout == rg::TextureLayout::COLOR_ATTACHMENT);
}

TEST_CASE("AResolvedTargetIsReadAfterTheResolvingRenderPassEnds")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture output = ImportOutput(graph, rg::SINGLE_SAMPLE);
	rg::FrameGraphTexture resolved;

	rg::AddPass
	(
		graph,
		FORWARD_PASS_NAME,
		[&](rg::FrameGraphPassBuilder& builder)
		{
			resolved = rg::CreateTransientTexture(builder, MakeDesc(TARGET_NAME, rg::TextureFormat::RGBA8, rg::SINGLE_SAMPLE));
			const rg::FrameGraphTexture color =
				rg::CreateTransientTexture(builder, MakeDesc(COLOR_NAME, rg::TextureFormat::RGBA8, MULTISAMPLE_COUNT));

			rg::WriteColorAttachment
			(
				builder,
				color,
				{
					.m_HasClear = true,
					.m_ResolveTarget = resolved,
				}
			);
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		LATER_PASS_NAME,
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, resolved);
			rg::WriteColorAttachment(builder, output, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Diagnostics.empty());
	// both kept (the resolve feeds the later pass), and never merged: the resolved picture exists only after the first ends
	CHECK(graph.m_Stats.m_CulledPassCount == 0);
	CHECK(graph.m_Stats.m_RenderPassCount == 2);
	// the multisampled colour and the resolved picture are alive together and differ in sample count: two pool slots
	CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2);
	const rg::FrameGraphTransition* transition = FindTransition(graph, 1, resolved);
	REQUIRE(transition != nullptr);
	CHECK(transition->m_Before.m_Layout == rg::TextureLayout::COLOR_ATTACHMENT);
	CHECK(transition->m_After.m_Layout == rg::TextureLayout::SHADER_READ);
}

TEST_CASE("PassesOnOneMultisampledColourThatResolveIntoDifferentTargetsAreNotMerged")
{
	// Both passes draw into the same multisampled colour and the later one keeps what the first drew, so only the resolve
	// keeps them apart: a merged render pass would resolve once, into one target (CanMergeIntoPass, same resolve target).
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture firstTarget = ImportOutput(graph, rg::SINGLE_SAMPLE);
	const rg::FrameGraphTexture secondTarget = ImportOutput(graph, rg::SINGLE_SAMPLE);
	rg::FrameGraphTexture color;

	rg::AddPass
	(
		graph,
		FORWARD_PASS_NAME,
		[&](rg::FrameGraphPassBuilder& builder)
		{
			color = rg::CreateTransientTexture(builder, MakeDesc(COLOR_NAME, rg::TextureFormat::RGBA8, MULTISAMPLE_COUNT));
			rg::WriteColorAttachment
			(
				builder,
				color,
				{
					.m_HasClear = true,
					.m_ResolveTarget = firstTarget,
				}
			);
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		LATER_PASS_NAME,
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::WriteColorAttachment
			(
				builder,
				color,
				{
					.m_KeepsContents = true,
					.m_ResolveTarget = secondTarget,
				}
			);
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Diagnostics.empty());
	CHECK(graph.m_Stats.m_CulledPassCount == 0);
	CHECK(graph.m_Stats.m_RenderPassCount == 2);
	CHECK(graph.m_Stats.m_MergedPassCount == 0);
}

TEST_CASE("ALaterPassThatSamplesTheFirstPassesResolveTargetIsNotMerged")
{
	// The later pass draws on into the first pass's multisampled colour and samples the picture the first pass resolved,
	// which exists only after that render pass has ended. Two CanMergeIntoPass rules keep them apart: the resolve targets
	// differ, and a pass that samples an earlier resolve target is never merged into it. Resolving into the sampled texture
	// as well (so that only the second rule applies) is a FEEDBACK_LOOP, refused before merging is considered.
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture output = ImportOutput(graph, rg::SINGLE_SAMPLE);
	rg::FrameGraphTexture color;
	rg::FrameGraphTexture resolved;

	rg::AddPass
	(
		graph,
		FORWARD_PASS_NAME,
		[&](rg::FrameGraphPassBuilder& builder)
		{
			resolved = rg::CreateTransientTexture(builder, MakeDesc(TARGET_NAME, rg::TextureFormat::RGBA8, rg::SINGLE_SAMPLE));
			color = rg::CreateTransientTexture(builder, MakeDesc(COLOR_NAME, rg::TextureFormat::RGBA8, MULTISAMPLE_COUNT));
			rg::WriteColorAttachment
			(
				builder,
				color,
				{
					.m_HasClear = true,
					.m_ResolveTarget = resolved,
				}
			);
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		LATER_PASS_NAME,
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, resolved);
			rg::WriteColorAttachment
			(
				builder,
				color,
				{
					.m_KeepsContents = true,
					.m_ResolveTarget = output,
				}
			);
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Diagnostics.empty());
	CHECK(graph.m_Stats.m_CulledPassCount == 0);
	CHECK(graph.m_Stats.m_RenderPassCount == 2);
	CHECK(graph.m_Stats.m_MergedPassCount == 0);
	// the later render pass reads the resolved picture as a shader input, after the first has written it
	const rg::FrameGraphTransition* transition = FindTransition(graph, 1, resolved);
	REQUIRE(transition != nullptr);
	CHECK(transition->m_Before.m_Layout == rg::TextureLayout::COLOR_ATTACHMENT);
	CHECK(transition->m_After.m_Layout == rg::TextureLayout::SHADER_READ);
}

TEST_CASE("AResolvedTargetCanBeReadBack")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture target = ImportOutput(graph, rg::SINGLE_SAMPLE);
	AddForwardPass(graph, target, MULTISAMPLE_COUNT, MULTISAMPLE_COUNT);

	rg::AddPass
	(
		graph,
		LATER_PASS_NAME,
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::ReadbackTexture(builder, target);
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Diagnostics.empty());
	CHECK((graph.m_Stats.m_RenderPassCount == 1 && graph.m_Stats.m_CopyPassCount == 1));
}

TEST_CASE("AResolveIntoAMultisampledTargetIsRefused")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture target = ImportOutput(graph, MULTISAMPLE_COUNT);
	AddForwardPass(graph, target, MULTISAMPLE_COUNT, MULTISAMPLE_COUNT);
	CHECK_FALSE(rg::CompileFrameGraph(graph, pool));
	CHECK(HasDiagnostic(graph, rg::FrameGraphDiagnostic::Code::SAMPLE_COUNT_MISMATCH));
}

TEST_CASE("AResolveFromASingleSampleColourIsRefused")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture target = ImportOutput(graph, rg::SINGLE_SAMPLE);
	AddForwardPass(graph, target, rg::SINGLE_SAMPLE, rg::SINGLE_SAMPLE);
	CHECK_FALSE(rg::CompileFrameGraph(graph, pool));
	CHECK(HasDiagnostic(graph, rg::FrameGraphDiagnostic::Code::SAMPLE_COUNT_MISMATCH));
}

TEST_CASE("TheAttachmentsOfAPassShareOneSampleCount")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture target = ImportOutput(graph, rg::SINGLE_SAMPLE);
	AddForwardPass(graph, target, MULTISAMPLE_COUNT, rg::SINGLE_SAMPLE);
	CHECK_FALSE(rg::CompileFrameGraph(graph, pool));
	CHECK(HasDiagnostic(graph, rg::FrameGraphDiagnostic::Code::SAMPLE_COUNT_MISMATCH));
}

TEST_CASE("AMultisampledTextureIsNeverSampled")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture target = ImportOutput(graph, rg::SINGLE_SAMPLE);
	const rg::FrameGraphTexture output = ImportOutput(graph, rg::SINGLE_SAMPLE);
	const rg::FrameGraphTexture color = AddForwardPass(graph, target, MULTISAMPLE_COUNT, MULTISAMPLE_COUNT);

	rg::AddPass
	(
		graph,
		LATER_PASS_NAME,
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, color);
			rg::WriteColorAttachment(builder, output, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	CHECK_FALSE(rg::CompileFrameGraph(graph, pool));
	CHECK(HasDiagnostic(graph, rg::FrameGraphDiagnostic::Code::SAMPLE_COUNT_MISMATCH));
}

TEST_CASE("PoolSlotsAreNotSharedAcrossSampleCounts")
{
	// Two transients of one size and format that never live at the same time share a slot only when their sample counts
	// match: a 4-sample image is another texture (and four times the memory) of the same size.
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture output = ImportOutput(graph, rg::SINGLE_SAMPLE);
	const rg::FrameGraphTexture resolved = ImportOutput(graph, rg::SINGLE_SAMPLE);
	rg::FrameGraphTexture single;

	rg::AddPass
	(
		graph,
		FORWARD_PASS_NAME,
		[&](rg::FrameGraphPassBuilder& builder)
		{
			single = rg::CreateTransientTexture(builder, MakeDesc(COLOR_NAME, rg::TextureFormat::RGBA8, rg::SINGLE_SAMPLE));
			rg::WriteColorAttachment(builder, single, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	rg::AddPass
	(
		graph,
		LATER_PASS_NAME,
		[&](rg::FrameGraphPassBuilder& builder)
		{
			rg::SampleTexture(builder, single);
			rg::WriteColorAttachment(builder, output, { .m_HasClear = true });
		},
		[](const rg::FrameGraphPassContext&)
		{
		}
	);

	// after the single-sample texture's last use: a multisampled one of the same size and format
	const rg::FrameGraphTexture multisampled = AddForwardPass(graph, resolved, MULTISAMPLE_COUNT, MULTISAMPLE_COUNT);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Diagnostics.empty());
	CHECK(graph.m_Textures[single.m_Index].m_PoolSlot != graph.m_Textures[multisampled.m_Index].m_PoolSlot);
	CHECK(pool.m_Slots[graph.m_Textures[multisampled.m_Index].m_PoolSlot].m_Desc.m_SampleCount == MULTISAMPLE_COUNT);
}

namespace
{
	constexpr const char* RESOLVED_DEPTH_NAME = "DepthResolved";

	// How the first forward pass of DepthResolvePasses resolves its multisampled depth.
	struct DepthResolveSetup
	{
		u32 m_TargetSamples = rg::SINGLE_SAMPLE;
		rg::TextureFormat m_TargetFormat = rg::TextureFormat::D32F;
		rg::ResolveMode m_DepthMode = rg::ResolveMode::MAX;
		rg::ResolveMode m_ColorMode = rg::ResolveMode::AVERAGE;
	};

	struct DepthResolvePasses
	{
		rg::FrameGraphTexture m_Depth;
		rg::FrameGraphTexture m_ResolvedDepth;
	};

	// The renderer's two-phase occlusion frame under MSAA, cut down: the first forward pass clears a multisampled colour and
	// depth, resolves the colour into `target` and the depth into a single-sample depth; the second samples that depth (the
	// Hi-Z build in the renderer) and draws on into both multisampled attachments, loading them.
	DepthResolvePasses AddDepthResolvePasses
	(
		rg::FrameGraph& graph,
		rg::FrameGraphTexture target,
		const DepthResolveSetup& setup
	)
	{
		DepthResolvePasses passes;
		rg::FrameGraphTexture color;

		rg::AddPass
		(
			graph,
			FORWARD_PASS_NAME,
			[&](rg::FrameGraphPassBuilder& builder)
			{
				color = rg::CreateTransientTexture(builder, MakeDesc(COLOR_NAME, rg::TextureFormat::RGBA8, MULTISAMPLE_COUNT));
				rg::WriteColorAttachment
				(
					builder,
					color,
					{
						.m_HasClear = true,
						.m_ResolveTarget = target,
						.m_ResolveMode = setup.m_ColorMode,
					}
				);

				passes.m_Depth =
					rg::CreateTransientTexture(builder, MakeDesc(DEPTH_NAME, rg::TextureFormat::D32F, MULTISAMPLE_COUNT));

				const rg::FrameGraphTextureDesc resolvedDesc =
					MakeDesc(RESOLVED_DEPTH_NAME, setup.m_TargetFormat, setup.m_TargetSamples);

				passes.m_ResolvedDepth = rg::CreateTransientTexture(builder, resolvedDesc);
				rg::WriteDepthAttachment
				(
					builder,
					passes.m_Depth,
					{
						.m_HasClear = true,
						.m_ResolveTarget = passes.m_ResolvedDepth,
						.m_ResolveMode = setup.m_DepthMode,
					}
				);
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		rg::AddPass
		(
			graph,
			LATER_PASS_NAME,
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::SampleTexture(builder, passes.m_ResolvedDepth);
				rg::WriteColorAttachment
				(
					builder,
					color,
					{
						.m_KeepsContents = true,
						.m_ResolveTarget = target,
					}
				);

				rg::WriteDepthAttachment(builder, passes.m_Depth, { .m_KeepsContents = true });
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		return passes;
	}
} // namespace

TEST_CASE("AMultisampledDepthIsResolvedWithMaxIntoTheDepthALaterPassSamples")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture target = ImportOutput(graph, rg::SINGLE_SAMPLE);
	const DepthResolvePasses passes = AddDepthResolvePasses(graph, target, {});
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	CHECK(graph.m_Diagnostics.empty());
	// The second pass samples the resolved depth, which exists only after the first render pass has ended: never merged.
	CHECK(graph.m_Stats.m_CulledPassCount == 0);
	CHECK(graph.m_Stats.m_RenderPassCount == 2);
	CHECK(graph.m_Stats.m_MergedPassCount == 0);
	REQUIRE(graph.m_CompiledPasses.size() == 2);
	const rg::FrameGraphAttachmentPlan& first = graph.m_CompiledPasses[0].m_DepthAttachment;
	CHECK(first.m_ResolveTarget.m_Index == passes.m_ResolvedDepth.m_Index);
	CHECK(first.m_ResolveMode == rg::ResolveMode::MAX);
	// the second pass loads the samples, so the first stores them; the second resolves nothing
	CHECK(first.m_StoreOp == rg::StoreOp::STORE);
	const rg::FrameGraphAttachmentPlan& second = graph.m_CompiledPasses[1].m_DepthAttachment;
	CHECK(second.m_LoadOp == rg::LoadOp::LOAD);
	CHECK_FALSE(rg::IsValid(second.m_ResolveTarget));
	// The resolve target is written in the depth layout, in the colour attachment output stage (where Vulkan resolves),
	// its old pixels not needed; the later pass samples it.
	const rg::FrameGraphTransition* write = FindTransition(graph, 0, passes.m_ResolvedDepth);
	REQUIRE(write != nullptr);
	CHECK(write->m_Before.m_Layout == rg::TextureLayout::UNDEFINED);
	CHECK(write->m_After.m_Layout == rg::TextureLayout::DEPTH_ATTACHMENT);
	CHECK(rg::HasFlag(write->m_After.m_Stages, rg::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT));
	CHECK(rg::HasFlag(write->m_After.m_Access, rg::AccessFlags::COLOR_ATTACHMENT_WRITE));
	const rg::FrameGraphTransition* read = FindTransition(graph, 1, passes.m_ResolvedDepth);
	REQUIRE(read != nullptr);
	CHECK(read->m_Before.m_Layout == rg::TextureLayout::DEPTH_ATTACHMENT);
	CHECK(read->m_After.m_Layout == rg::TextureLayout::SHADER_READ);
	// the resolved depth is a single-sample texture in its own slot, apart from the multisampled depth
	const i32 resolvedSlot = graph.m_Textures[passes.m_ResolvedDepth.m_Index].m_PoolSlot;
	REQUIRE(resolvedSlot >= 0);
	CHECK(resolvedSlot != graph.m_Textures[passes.m_Depth.m_Index].m_PoolSlot);
	CHECK(pool.m_Slots[static_cast<size_t>(resolvedSlot)].m_Desc.m_SampleCount == rg::SINGLE_SAMPLE);
}

TEST_CASE("ADepthResolveThatIsNotMaxIsRefused")
{
	// An average of depths is no surface at all: a depth resolve keeps the farthest sample.
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture target = ImportOutput(graph, rg::SINGLE_SAMPLE);
	AddDepthResolvePasses(graph, target, { .m_DepthMode = rg::ResolveMode::AVERAGE });
	CHECK_FALSE(rg::CompileFrameGraph(graph, pool));
	CHECK(HasDiagnostic(graph, rg::FrameGraphDiagnostic::Code::SAMPLE_COUNT_MISMATCH));
}

TEST_CASE("AColourResolveThatIsNotAnAverageIsRefused")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture target = ImportOutput(graph, rg::SINGLE_SAMPLE);
	AddDepthResolvePasses(graph, target, { .m_ColorMode = rg::ResolveMode::MAX });
	CHECK_FALSE(rg::CompileFrameGraph(graph, pool));
	CHECK(HasDiagnostic(graph, rg::FrameGraphDiagnostic::Code::SAMPLE_COUNT_MISMATCH));
}

TEST_CASE("ADepthResolveIntoAMultisampledTargetIsRefused")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture target = ImportOutput(graph, rg::SINGLE_SAMPLE);
	AddDepthResolvePasses(graph, target, { .m_TargetSamples = MULTISAMPLE_COUNT });
	CHECK_FALSE(rg::CompileFrameGraph(graph, pool));
	CHECK(HasDiagnostic(graph, rg::FrameGraphDiagnostic::Code::SAMPLE_COUNT_MISMATCH));
}

TEST_CASE("ADepthResolveIntoAnotherFormatIsRefused")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	const rg::FrameGraphTexture target = ImportOutput(graph, rg::SINGLE_SAMPLE);
	AddDepthResolvePasses(graph, target, { .m_TargetFormat = rg::TextureFormat::R32F });
	CHECK_FALSE(rg::CompileFrameGraph(graph, pool));
	CHECK(HasDiagnostic(graph, rg::FrameGraphDiagnostic::Code::SAMPLE_COUNT_MISMATCH));
}
