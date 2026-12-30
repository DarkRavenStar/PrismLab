// Source/Render/FrameGraph/FrameGraphBarriers.cpp
// Frame graph: the usage table, what each compiled pass needs of a resource, the planned transitions and the barrier plan.

#include "FrameGraph.h"
#include "FrameGraphParts.h"

#include "Core/Array.h"
#include "Core/Assert.h"

// ------------------------------------------------------------------------------------------------ the usage table
// One row per FrameGraphUsage, in enum order: the stages that touch the resource, how, and the texture layout it must be in.
// This is the only place a use turns into synchronization; the planned transitions (compile step 8) and every backend read it.
// Usage to layout and access is kept as one table, not a switch, so every row can be read and tested at once.
namespace
{
	struct UsageRow
	{
		render::FrameGraphUsage m_Usage;
		const char* m_Name;
		render::ResourceState m_State;
	};

	constexpr render::PipelineStageFlags DEPTH_TEST_STAGES =
		render::PipelineStageFlags::EARLY_FRAGMENT_TESTS | render::PipelineStageFlags::LATE_FRAGMENT_TESTS;
	constexpr render::PipelineStageFlags DRAW_SHADER_STAGES =
		render::PipelineStageFlags::VERTEX_SHADER | render::PipelineStageFlags::FRAGMENT_SHADER;

	constexpr UsageRow USAGE_TABLE[] =
	{
		{
			.m_Usage = render::FrameGraphUsage::COLOR_ATTACHMENT_WRITE,
			.m_Name = "colour attachment write",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
				.m_Access = render::AccessFlags::COLOR_ATTACHMENT_WRITE,
				.m_Layout = render::TextureLayout::COLOR_ATTACHMENT,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::COLOR_ATTACHMENT_READ_WRITE,
			.m_Name = "colour attachment read-write",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
				.m_Access = render::AccessFlags::COLOR_ATTACHMENT_READ | render::AccessFlags::COLOR_ATTACHMENT_WRITE,
				.m_Layout = render::TextureLayout::COLOR_ATTACHMENT,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::DEPTH_ATTACHMENT,
			.m_Name = "depth attachment",
			.m_State =
			{
				.m_Stages = DEPTH_TEST_STAGES,
				.m_Access = render::AccessFlags::DEPTH_ATTACHMENT_READ | render::AccessFlags::DEPTH_ATTACHMENT_WRITE,
				.m_Layout = render::TextureLayout::DEPTH_ATTACHMENT,
			},
		},
		{
			// Vulkan runs every multisample resolve, colour or depth, in the colour attachment output stage with colour
			// attachment access (renderpass chapter, "multisample resolve operations"): the late depth test stage and depth write are
			// added so the barrier covers either reading.
			.m_Usage = render::FrameGraphUsage::DEPTH_RESOLVE_WRITE,
			.m_Name = "depth resolve write",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT | render::PipelineStageFlags::LATE_FRAGMENT_TESTS,
				.m_Access = render::AccessFlags::COLOR_ATTACHMENT_WRITE | render::AccessFlags::DEPTH_ATTACHMENT_WRITE,
				.m_Layout = render::TextureLayout::DEPTH_ATTACHMENT,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::SAMPLED_IN_RENDER,
			.m_Name = "sampled in render",
			.m_State =
			{
				.m_Stages = DRAW_SHADER_STAGES,
				.m_Access = render::AccessFlags::SHADER_SAMPLED_READ,
				.m_Layout = render::TextureLayout::SHADER_READ,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::SAMPLED_IN_COMPUTE,
			.m_Name = "sampled in compute",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Access = render::AccessFlags::SHADER_SAMPLED_READ,
				.m_Layout = render::TextureLayout::SHADER_READ,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::STORAGE_READ,
			.m_Name = "storage read",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Access = render::AccessFlags::SHADER_STORAGE_READ,
				.m_Layout = render::TextureLayout::STORAGE,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::STORAGE_WRITE,
			.m_Name = "storage write",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Access = render::AccessFlags::SHADER_STORAGE_WRITE,
				.m_Layout = render::TextureLayout::STORAGE,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::READBACK,
			.m_Name = "readback",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COPY,
				.m_Access = render::AccessFlags::TRANSFER_READ,
				.m_Layout = render::TextureLayout::TRANSFER_SOURCE,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::TEXTURE_WRITE_IN_TRANSFER,
			.m_Name = "texture write in transfer",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COPY,
				.m_Access = render::AccessFlags::TRANSFER_WRITE,
				.m_Layout = render::TextureLayout::EXTERNAL,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_READ_IN_RENDER,
			.m_Name = "buffer read in render",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::DRAW_INDIRECT | render::PipelineStageFlags::VERTEX_INPUT | DRAW_SHADER_STAGES,
				.m_Access = render::AccessFlags::INDIRECT_COMMAND_READ | render::AccessFlags::INDEX_READ | render::AccessFlags::VERTEX_ATTRIBUTE_READ |
				            render::AccessFlags::UNIFORM_READ | render::AccessFlags::SHADER_STORAGE_READ,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_WRITE_IN_RENDER,
			.m_Name = "buffer write in render",
			.m_State =
			{
				.m_Stages = DRAW_SHADER_STAGES,
				.m_Access = render::AccessFlags::SHADER_STORAGE_READ | render::AccessFlags::SHADER_STORAGE_WRITE,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_READ_IN_COMPUTE,
			.m_Name = "buffer read in compute",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::DRAW_INDIRECT | render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Access = render::AccessFlags::INDIRECT_COMMAND_READ | render::AccessFlags::UNIFORM_READ | render::AccessFlags::SHADER_STORAGE_READ,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_WRITE_IN_COMPUTE,
			.m_Name = "buffer write in compute",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Access = render::AccessFlags::SHADER_STORAGE_READ | render::AccessFlags::SHADER_STORAGE_WRITE,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_READ_IN_TRANSFER,
			.m_Name = "buffer read in transfer",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COPY,
				.m_Access = render::AccessFlags::TRANSFER_READ,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_WRITE_IN_TRANSFER,
			.m_Name = "buffer write in transfer",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COPY,
				.m_Access = render::AccessFlags::TRANSFER_WRITE,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
	};
	static_assert
	(
		sizeof USAGE_TABLE / sizeof USAGE_TABLE[0] == render::FRAME_GRAPH_USAGE_COUNT,
		"one usage table row per FrameGraphUsage"
	);

	constexpr bool IsUsageTableInEnumOrder()
	{
		for (u32 i = 0; i < render::FRAME_GRAPH_USAGE_COUNT; ++i)
		{
			if (static_cast<u32>(USAGE_TABLE[i].m_Usage) != i)
			{
				return false;
			}
		}

		return true;
	}

	static_assert(IsUsageTableInEnumOrder(), "usage table rows are in FrameGraphUsage order");
} // namespace

namespace
{
	// ------------------------------------------------------------------------------------------------ planned transitions
	// What one compiled pass needs of one resource: the combined state of all its uses there, and whether the old contents can be
	// thrown away (an attachment the pass clears or overwrites).
	struct ResourceNeed
	{
		bool m_IsBuffer = false;
		u32 m_Resource = 0;
		render::ResourceState m_State;
		bool m_IsDiscard = false;
	};

	// Where a resource stands while the passes are walked in order.
	//   m_Current: the union of every use since the last write, the write included, and the layout it is in now; it is the "before"
	//              of the next transition (a later write waits for all of those reads, a later read for that write);
	//   m_SyncedRead*: the read stages and accesses a transition has already made the last write visible to; a read inside them
	//              needs no new transition.
	struct ResourceTrack
	{
		render::ResourceState m_Current;
		render::PipelineStageFlags m_SyncedReadStages = render::PipelineStageFlags::NONE;
		render::AccessFlags m_SyncedReadAccess = render::AccessFlags::NONE;
	};

	bool Covers(render::PipelineStageFlags have, render::PipelineStageFlags want)
	{
		return (static_cast<u32>(want) & ~static_cast<u32>(have)) == 0;
	}

	bool Covers(render::AccessFlags have, render::AccessFlags want)
	{
		return (static_cast<u32>(want) & ~static_cast<u32>(have)) == 0;
	}

	render::FrameGraphUsage SampledUsage(render::FrameGraphPassType type)
	{
		return type == render::FrameGraphPassType::RENDER
			? render::FrameGraphUsage::SAMPLED_IN_RENDER
			: render::FrameGraphUsage::SAMPLED_IN_COMPUTE;
	}

	render::FrameGraphUsage BufferReadUsage(render::FrameGraphPassType type)
	{
		switch (type)
		{
			case render::FrameGraphPassType::RENDER: return render::FrameGraphUsage::BUFFER_READ_IN_RENDER;
			case render::FrameGraphPassType::COMPUTE: return render::FrameGraphUsage::BUFFER_READ_IN_COMPUTE;
			case render::FrameGraphPassType::COPY:
			case render::FrameGraphPassType::TRANSFER: return render::FrameGraphUsage::BUFFER_READ_IN_TRANSFER;
		}

		return render::FrameGraphUsage::BUFFER_READ_IN_COMPUTE;
	}

	render::FrameGraphUsage BufferWriteUsage(render::FrameGraphPassType type)
	{
		switch (type)
		{
			case render::FrameGraphPassType::RENDER: return render::FrameGraphUsage::BUFFER_WRITE_IN_RENDER;
			case render::FrameGraphPassType::COMPUTE: return render::FrameGraphUsage::BUFFER_WRITE_IN_COMPUTE;
			case render::FrameGraphPassType::COPY:
			case render::FrameGraphPassType::TRANSFER: return render::FrameGraphUsage::BUFFER_WRITE_IN_TRANSFER;
		}

		return render::FrameGraphUsage::BUFFER_WRITE_IN_COMPUTE;
	}

	// Adds one use to the needs of the compiled pass. Two uses of one resource combine: the stages and accesses add up; two
	// different layouts can only be a sample and a storage use of one texture in a compute pass, which share the storage layout.
	bool AddNeed(core::Array<ResourceNeed>& needs, bool isBuffer, u32 resource, render::FrameGraphUsage usage, bool isDiscard)
	{
		const render::ResourceState state = render::GetUsageState(usage);

		for (ResourceNeed& need : needs)
		{
			const bool isSameResource = need.m_IsBuffer == isBuffer && need.m_Resource == resource;

			if (!isSameResource)
			{
				continue;
			}

			need.m_State.m_Stages = need.m_State.m_Stages | state.m_Stages;
			need.m_State.m_Access = need.m_State.m_Access | state.m_Access;

			if (need.m_State.m_Layout != state.m_Layout)
			{
				need.m_State.m_Layout = render::TextureLayout::STORAGE;
			}

			need.m_IsDiscard &= isDiscard;

			return true;
		}

		return core::Push
		(
			needs,
			{
				.m_IsBuffer = isBuffer,
				.m_Resource = resource,
				.m_State = state,
				.m_IsDiscard = isDiscard,
			}
		);
	}

	// Whether the compiled pass starts `texture` without loading it (a clear or a don't-care load).
	static bool IsDiscardedAttachment
	(
		const render::FrameGraph& graph,
		const render::FrameGraphCompiledPass& compiledPass,
		render::FrameGraphTexture texture
	)
	{
		for (const render::FrameGraphAttachmentPlan& attachment :
			 render::GetRows(graph.m_CompiledColorAttachments, compiledPass.m_ColorAttachments))
		{
			if (SameTexture(attachment.m_Texture, texture))
			{
				return attachment.m_LoadOp != render::LoadOp::LOAD;
			}
		}

		const bool isDepthTexture = SameTexture(compiledPass.m_DepthAttachment.m_Texture, texture);

		if (compiledPass.m_HasDepth && isDepthTexture)
		{
			return compiledPass.m_DepthAttachment.m_LoadOp != render::LoadOp::LOAD;
		}

		return false;
	}

	// The uses of the colour and depth attachments of one declared pass, with the resolve targets they write.
	// False when `needs` is out of memory.
	static bool CollectAttachmentNeeds
	(
		const render::FrameGraph& graph,
		const render::FrameGraphCompiledPass& compiledPass,
		const render::FrameGraphPassRecord& pass,
		core::Array<ResourceNeed>& needs
	)
	{
		bool isOk = true;

		for (const render::FrameGraphAttachment& color : render::GetRows(graph.m_PassColorAttachments, pass.m_ColorAttachments))
		{
			const render::FrameGraphUsage usage = color.m_Desc.m_KeepsContents
				? render::FrameGraphUsage::COLOR_ATTACHMENT_READ_WRITE
				: render::FrameGraphUsage::COLOR_ATTACHMENT_WRITE;
			isOk &= AddNeed
			(
				needs,
				false,
				color.m_Texture.m_Index,
				usage,
				IsDiscardedAttachment(graph, compiledPass, color.m_Texture)
			);

			// The resolve writes every pixel of its target as a colour attachment write: the old contents go.
			if (IsValid(color.m_Desc.m_ResolveTarget))
			{
				const u32 target = color.m_Desc.m_ResolveTarget.m_Index;
				isOk &= AddNeed(needs, false, target, render::FrameGraphUsage::COLOR_ATTACHMENT_WRITE, true);
			}
		}

		const render::FrameGraphAttachment& depthAttachment = pass.m_DepthAttachment;

		if (!IsValid(depthAttachment.m_Texture))
		{
			return isOk;
		}

		isOk &= AddNeed
		(
			needs,
			false,
			depthAttachment.m_Texture.m_Index,
			render::FrameGraphUsage::DEPTH_ATTACHMENT,
			IsDiscardedAttachment(graph, compiledPass, depthAttachment.m_Texture)
		);

		// The depth resolve writes every pixel of its target: the old contents go.
		const render::FrameGraphTexture depthResolve = depthAttachment.m_Desc.m_ResolveTarget;

		if (IsValid(depthResolve))
		{
			isOk &= AddNeed(needs, false, depthResolve.m_Index, render::FrameGraphUsage::DEPTH_RESOLVE_WRITE, true);
		}

		return isOk;
	}

	// Every use of a resource by the declared passes of one compiled pass, combined per resource. False when `needs` is out of memory.
	bool CollectNeeds
	(
		const render::FrameGraph& graph,
		const render::FrameGraphCompiledPass& compiledPass,
		core::Array<ResourceNeed>& needs
	)
	{
		core::Clear(needs);
		bool isOk = true;

		for (const u32 passIndex : render::GetRows(graph.m_CompiledDeclaredPasses, compiledPass.m_DeclaredPasses))
		{
			const render::FrameGraphPassRecord& pass = graph.m_Passes[passIndex];

			isOk &= CollectAttachmentNeeds(graph, compiledPass, pass, needs);

			for (const render::FrameGraphTexture texture : render::GetRows(graph.m_PassSampledTextures, pass.m_SampledTextures))
			{
				isOk &= AddNeed(needs, false, texture.m_Index, SampledUsage(pass.m_Type), false);
			}

			for (const render::FrameGraphTexture texture :
				 render::GetRows(graph.m_PassStorageReadTextures, pass.m_StorageReadTextures))
			{
				isOk &= AddNeed(needs, false, texture.m_Index, render::FrameGraphUsage::STORAGE_READ, false);
			}

			for (const render::FrameGraphTexture texture :
				 render::GetRows(graph.m_PassStorageWriteTextures, pass.m_StorageWriteTextures))
			{
				const render::FrameGraphUsage usage = pass.m_Type == render::FrameGraphPassType::TRANSFER
					? render::FrameGraphUsage::TEXTURE_WRITE_IN_TRANSFER
					: render::FrameGraphUsage::STORAGE_WRITE;
				isOk &= AddNeed(needs, false, texture.m_Index, usage, false);
			}

			if (IsValid(pass.m_ReadbackSource))
			{
				isOk &= AddNeed(needs, false, pass.m_ReadbackSource.m_Index, render::FrameGraphUsage::READBACK, false);
			}

			for (const render::FrameGraphBuffer buffer : render::GetRows(graph.m_PassReadBuffers, pass.m_ReadBuffers))
			{
				isOk &= AddNeed(needs, true, buffer.m_Index, BufferReadUsage(pass.m_Type), false);
			}

			for (const render::FrameGraphBuffer buffer : render::GetRows(graph.m_PassWriteBuffers, pass.m_WriteBuffers))
			{
				isOk &= AddNeed(needs, true, buffer.m_Index, BufferWriteUsage(pass.m_Type), false);
			}
		}

		return isOk;
	}

	// Moves one resource to what a pass needs. It records a transition in these cases:
	//   * the pass writes (it must wait for every earlier read and write: write after read, write after write);
	//   * the layout changes, or the pass throws the contents away;
	//   * the pass reads at a stage or with an access that no transition since the last write has covered (read after write).
	// A read already covered (a second sample at the same stage) records nothing.
	void MoveTo(render::FrameGraph& graph, ResourceTrack& track, const ResourceNeed& need)
	{
		const render::ResourceState& next = need.m_State;
		const bool isWrite = render::HasWriteAccess(next.m_Access);
		const bool isLayoutChange = !need.m_IsBuffer && (next.m_Layout != track.m_Current.m_Layout || need.m_IsDiscard);

		const bool areStagesCovered = Covers(track.m_SyncedReadStages, next.m_Stages);
		const bool isAccessCovered = Covers(track.m_SyncedReadAccess, next.m_Access);
		const bool isCoveredRead = areStagesCovered && isAccessCovered;

		if (isWrite || isLayoutChange || !isCoveredRead)
		{
			render::ResourceState before = track.m_Current;

			if (need.m_IsDiscard)
			{
				before.m_Layout = render::TextureLayout::UNDEFINED;
			}

			graph.m_Transitions.push_back
			(
				{
					.m_IsBuffer = need.m_IsBuffer,
					.m_Resource = need.m_Resource,
					.m_Before = before,
					.m_After = next,
				}
			);
		}

		if (isWrite)
		{
			track.m_Current = next;
			track.m_SyncedReadStages = render::PipelineStageFlags::NONE;
			track.m_SyncedReadAccess = render::AccessFlags::NONE;

			return;
		}

		// A layout change writes the texture: only the stages of its own transition have seen it.
		if (isLayoutChange)
		{
			track.m_SyncedReadStages = render::PipelineStageFlags::NONE;
			track.m_SyncedReadAccess = render::AccessFlags::NONE;
		}

		track.m_Current.m_Stages = track.m_Current.m_Stages | next.m_Stages;
		track.m_Current.m_Access = track.m_Current.m_Access | next.m_Access;
		track.m_Current.m_Layout = next.m_Layout;
		track.m_SyncedReadStages = track.m_SyncedReadStages | next.m_Stages;
		track.m_SyncedReadAccess = track.m_SyncedReadAccess | next.m_Access;
	}

	bool ReserveTransitionScratch
	(
		core::Array<ResourceTrack>& textureTracks,
		core::Array<ResourceTrack>& bufferTracks,
		core::Array<ResourceNeed>& needs,
		size_t textureCount,
		size_t bufferCount
	)
	{
		const bool hasTextureTracks = core::SetCount(textureTracks, textureCount);

		if (!hasTextureTracks)
		{
			return false;
		}

		const bool hasBufferTracks = core::SetCount(bufferTracks, bufferCount);

		if (!hasBufferTracks)
		{
			return false;
		}

		const bool hasNeeds = core::Reserve(needs, textureCount + bufferCount);

		return hasNeeds;
	}

	constexpr u32 NO_READER = 0xFFFFFFFFu;

	// One read of a resource since its last write (a link of the list in BarrierPlanner::m_ReaderNodes).
	struct ReaderNode
	{
		u32 m_CompiledPass = 0;
		u32 m_Next = NO_READER;
	};

	// Per resource while barriers are planned: its last writer and the readers since.
	struct PlannerResourceState
	{
		i32 m_LastWriter = -1;
		u32 m_FirstReader = NO_READER;
		u32 m_LastReader = NO_READER;
	};

	// The temporaries of barrier planning. The readers since a write are a singly linked list over `m_ReaderNodes` (in the
	// frame arena), in the order they read.
	struct BarrierPlanner
	{
		explicit BarrierPlanner(core::Allocator frame)
			: m_TextureStates(frame)
			, m_BufferStates(frame)
			, m_ReaderNodes(frame)
		{
		}

		core::Array<PlannerResourceState> m_TextureStates;
		core::Array<PlannerResourceState> m_BufferStates;
		core::Array<ReaderNode> m_ReaderNodes;
		bool m_IsMemoryAvailable = true;
	};

	// Records a barrier from compiled pass `from` to `to` when they differ (passes merged into one render pass share memory).
	void AddHazardBarrier
	(
		render::FrameGraph& graph,
		bool isBuffer,
		u32 resource,
		i32 from,
		i32 to,
		render::FrameGraphHazard hazard
	)
	{
		if (from >= 0 && from != to)
		{
			graph.m_Barriers.push_back
			(
				{
					.m_IsBuffer = isBuffer,
					.m_Resource = resource,
					.m_FromCompiledPass = static_cast<u32>(from),
					.m_ToCompiledPass = static_cast<u32>(to),
					.m_Hazard = hazard,
				}
			);
		}
	}

	// A read: a barrier after the last write, and the reader joins the list of readers since.
	void NoteResourceRead
	(
		render::FrameGraph& graph,
		BarrierPlanner& planner,
		PlannerResourceState& state,
		bool isBuffer,
		u32 resource,
		i32 compiledPass
	)
	{
		AddHazardBarrier
		(
			graph,
			isBuffer,
			resource,
			state.m_LastWriter,
			compiledPass,
			render::FrameGraphHazard::READ_AFTER_WRITE
		);

		if (!core::Push(planner.m_ReaderNodes, { .m_CompiledPass = static_cast<u32>(compiledPass), .m_Next = NO_READER }))
		{
			planner.m_IsMemoryAvailable = false;

			return;
		}

		const u32 node = static_cast<u32>(planner.m_ReaderNodes.m_Count - 1);

		if (state.m_FirstReader == NO_READER)
		{
			state.m_FirstReader = node;
		}
		else
		{
			planner.m_ReaderNodes[state.m_LastReader].m_Next = node;
		}

		state.m_LastReader = node;
	}

	// A write: a barrier after every reader since the last write (or after that write when nobody read), then it is the last write.
	void NoteResourceWrite
	(
		render::FrameGraph& graph,
		BarrierPlanner& planner,
		PlannerResourceState& state,
		bool isBuffer,
		u32 resource,
		i32 compiledPass
	)
	{
		for (u32 node = state.m_FirstReader; node != NO_READER; node = planner.m_ReaderNodes[node].m_Next)
		{
			AddHazardBarrier
			(
				graph,
				isBuffer,
				resource,
				static_cast<i32>(planner.m_ReaderNodes[node].m_CompiledPass),
				compiledPass,
				render::FrameGraphHazard::WRITE_AFTER_READ
			);
		}

		if (state.m_FirstReader == NO_READER)
		{
			AddHazardBarrier
			(
				graph,
				isBuffer,
				resource,
				state.m_LastWriter,
				compiledPass,
				render::FrameGraphHazard::WRITE_AFTER_WRITE
			);
		}

		state.m_LastWriter = compiledPass;
		state.m_FirstReader = NO_READER;
		state.m_LastReader = NO_READER;
	}

	// Notes one access of a resource in compiled pass `compiledPass`.
	void NoteAccess
	(
		render::FrameGraph& graph,
		BarrierPlanner& planner,
		bool isBuffer,
		u32 resource,
		i32 compiledPass,
		bool isWrite
	)
	{
		core::Array<PlannerResourceState>& states = isBuffer ? planner.m_BufferStates : planner.m_TextureStates;
		CORE_ASSERT_MESSAGE(resource < states.m_Count, "a noted resource must have a state row");

		PlannerResourceState& state = states[resource];

		if (isWrite)
		{
			NoteResourceWrite(graph, planner, state, isBuffer, resource, compiledPass);
		}
		else
		{
			NoteResourceRead(graph, planner, state, isBuffer, resource, compiledPass);
		}
	}

	// The reader nodes the surviving passes can add: one per read row.
	size_t CountMaxReaders(const render::CompileState& s)
	{
		size_t maxReaderCount = 0;

		for (u32 i = 0; i < s.m_PassCount; ++i)
		{
			const render::FrameGraphPassRecord& p = s.m_Graph.m_Passes[i];

			if (p.m_IsCulled)
			{
				continue;
			}

			maxReaderCount += p.m_SampledTextures.m_Count + p.m_StorageReadTextures.m_Count + p.m_ColorAttachments.m_Count +
				(IsValid(p.m_DepthAttachment.m_Texture) ? 1u : 0u) + p.m_ReadBuffers.m_Count;
		}

		return maxReaderCount;
	}

	// Notes every read and then every write of one surviving pass.
	void NotePassAccesses(render::CompileState& s, BarrierPlanner& planner, const render::FrameGraphPassRecord& p)
	{
		render::FrameGraph& graph = s.m_Graph;
		CollectReads(s, p);
		s.m_OperationCount += static_cast<u64>(p.m_ReadBuffers.m_Count) + p.m_WriteBuffers.m_Count;

		for (const render::FrameGraphTexture t : s.m_Reads)
		{
			NoteAccess(graph, planner, false, t.m_Index, p.m_CompiledPass, false);
		}

		for (const render::FrameGraphBuffer b : render::GetRows(graph.m_PassReadBuffers, p.m_ReadBuffers))
		{
			NoteAccess(graph, planner, true, b.m_Index, p.m_CompiledPass, false);
		}

		CollectWrites(s, p);

		for (const render::FrameGraphTexture t : s.m_Writes)
		{
			NoteAccess(graph, planner, false, t.m_Index, p.m_CompiledPass, true);
		}

		for (const render::FrameGraphBuffer b : render::GetRows(graph.m_PassWriteBuffers, p.m_WriteBuffers))
		{
			NoteAccess(graph, planner, true, b.m_Index, p.m_CompiledPass, true);
		}
	}

	bool ReserveBarrierPlannerScratch(BarrierPlanner& planner, size_t textureCount, size_t bufferCount, size_t maxReaderCount)
	{
		const bool hasTextureStates = core::SetCount(planner.m_TextureStates, textureCount, PlannerResourceState{});

		if (!hasTextureStates)
		{
			return false;
		}

		const bool hasBufferStates = core::SetCount(planner.m_BufferStates, bufferCount, PlannerResourceState{});

		if (!hasBufferStates)
		{
			return false;
		}

		const bool hasReaderNodes = core::Reserve(planner.m_ReaderNodes, maxReaderCount);

		return hasReaderNodes;
	}
} // namespace

namespace render
{
	render::ResourceState GetUsageState(render::FrameGraphUsage usage)
	{
		const u32 index = static_cast<u32>(usage);

		return index < render::FRAME_GRAPH_USAGE_COUNT ? USAGE_TABLE[index].m_State : render::ResourceState{};
	}

	const char* UsageName(render::FrameGraphUsage usage)
	{
		const u32 index = static_cast<u32>(usage);

		return index < render::FRAME_GRAPH_USAGE_COUNT ? USAGE_TABLE[index].m_Name : "?";
	}

	// False when `frame` is out of memory.
	bool PlanTransitions(render::FrameGraph& graph, core::Allocator frame)
	{
		graph.m_Transitions.clear();
		core::Array<ResourceTrack> textureTracks(frame);
		core::Array<ResourceTrack> bufferTracks(frame);
		core::Array<ResourceNeed> needs(frame);

		// A compiled pass needs each resource once (uses of one resource combine), so the resource count bounds `needs`.
		const bool isReserved =
			ReserveTransitionScratch(textureTracks, bufferTracks, needs, graph.m_Textures.size(), graph.m_Buffers.size());

		if (!isReserved)
		{
			return false;
		}

		for (size_t t = 0; t < graph.m_Textures.size(); ++t)
		{
			textureTracks[t].m_Current = graph.m_Textures[t].m_IsImported
				? render::FRAME_GRAPH_IMPORTED_ENTRY_STATE
				: render::FRAME_GRAPH_TRANSIENT_ENTRY_STATE;
		}

		for (ResourceTrack& track : bufferTracks)
		{
			track.m_Current = render::FRAME_GRAPH_IMPORTED_ENTRY_STATE;
			track.m_Current.m_Layout = render::TextureLayout::UNDEFINED;
		}

		for (render::FrameGraphCompiledPass& compiledPass : graph.m_CompiledPasses)
		{
			compiledPass.m_FirstTransition = static_cast<u32>(graph.m_Transitions.size());

			if (!CollectNeeds(graph, compiledPass, needs))
			{
				return false;
			}

			for (const ResourceNeed& need : needs)
			{
				MoveTo(graph, need.m_IsBuffer
					? bufferTracks[need.m_Resource]
					: textureTracks[need.m_Resource], need);
			}

			compiledPass.m_TransitionCount = static_cast<u32>(graph.m_Transitions.size()) - compiledPass.m_FirstTransition;
		}

		// Imported resources leave the frame in their outside state, so code after the graph (and the next frame) finds them where
		// it expects: a texture back in its outside layout, a written buffer visible to anything recorded afterwards.
		graph.m_FirstExitTransition = static_cast<u32>(graph.m_Transitions.size());

		for (u32 t = 0; t < graph.m_Textures.size(); ++t)
		{
			const render::FrameGraphTextureRecord& texture = graph.m_Textures[t];
			const render::ResourceState& current = textureTracks[t].m_Current;

			const bool hasWriteAccess = render::HasWriteAccess(current.m_Access);
			const bool isChangedFromExternal = current.m_Layout != render::TextureLayout::EXTERNAL || hasWriteAccess;

			if (texture.m_IsImported && texture.m_FirstCompiledPass >= 0 && isChangedFromExternal)
			{
				graph.m_Transitions.push_back
				(
					{
						.m_IsBuffer = false,
						.m_Resource = t,
						.m_Before = current,
						.m_After = render::FRAME_GRAPH_IMPORTED_EXIT_STATE,
					}
				);
			}
		}

		for (u32 b = 0; b < graph.m_Buffers.size(); ++b)
		{
			const render::ResourceState& current = bufferTracks[b].m_Current;

			const bool hasWriteAccess = render::HasWriteAccess(current.m_Access);

			if (graph.m_Buffers[b].m_FirstCompiledPass >= 0 && hasWriteAccess)
			{
				render::ResourceState bufferExit = render::FRAME_GRAPH_IMPORTED_EXIT_STATE;
				bufferExit.m_Layout = render::TextureLayout::UNDEFINED;
				graph.m_Transitions.push_back
				(
					{
						.m_IsBuffer = true,
						.m_Resource = b,
						.m_Before = current,
						.m_After = bufferExit,
					}
				);
			}
		}

		graph.m_Stats.m_TransitionCount = static_cast<u32>(graph.m_Transitions.size());

		return true;
	}

	// 7. barriers: walk the passes in order, remember per resource its last writer and the readers since, and record a barrier
	//    for every hazard (only between different compiled passes: passes merged into one render pass share their memory)
	bool PlanBarriers(CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;
		const size_t maxReaderCount = CountMaxReaders(s);
		BarrierPlanner planner(s.m_Frame);
		const bool isPlannerReserved =
			ReserveBarrierPlannerScratch(planner, s.m_TextureCount, graph.m_Buffers.size(), maxReaderCount);

		if (!isPlannerReserved)
		{
			FailCompile(graph, "out of frame memory while compiling");

			return false;
		}

		for (u32 i = 0; i < s.m_PassCount; ++i)
		{
			const render::FrameGraphPassRecord& p = graph.m_Passes[i];

			if (p.m_IsCulled)
			{
				continue;
			}

			NotePassAccesses(s, planner, p);
		}

		if (!planner.m_IsMemoryAvailable)
		{
			FailCompile(graph, "out of frame memory while planning barriers");

			return false;
		}

		graph.m_Stats.m_BarrierCount = static_cast<u32>(graph.m_Barriers.size());

		return true;
	}
} // namespace render
