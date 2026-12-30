// Source/Render/FrameGraph/FrameGraphReport.cpp
// Frame graph: the names of its values, the number of a plan, the debug view and the plan as text.

#include <cstdio>
#include <cstring>
#include <span>
#include <utility>

#include "FrameGraph.h"
#include "FrameGraphParts.h"

#include "Core/Allocator.h"
#include "Core/Array.h"
#include "Core/Hash.h"

namespace
{
	// The steps of HashFrameGraphPlan: each folds a run of values into `hash`.
	u64 HashNumbers(std::span<const u64> values, u64 hash)
	{
		return core::HashBytes64(values.data(), values.size_bytes(), hash);
	}

	u64 HashName(const char* name, u64 hash)
	{
		// the terminator keeps two names apart
		return core::HashBytes64(name, std::strlen(name) + 1, hash);
	}

	// Rows that are one index each (texture and buffer handles, pass indices), with their count.
	template <typename Row>
	u64 HashIndexRows(std::span<const Row> rows, u64 hash)
	{
		static_assert(sizeof(Row) == sizeof(u32), "a row with more members needs a hash of its own");
		const u64 count[] = { rows.size() };

		return core::HashBytes64(rows.data(), rows.size_bytes(), HashNumbers(count, hash));
	}

	// Appends the debug name of every other texture that shares the pool slot of texture `index`.
	void AppendSlotSharers(const render::FrameGraph& graph, size_t index, std::vector<std::string>& sharers)
	{
		const i32 poolSlot = graph.m_Textures[index].m_PoolSlot;

		for (size_t j = 0; j < graph.m_Textures.size(); ++j)
		{
			if (j != index && graph.m_Textures[j].m_PoolSlot == poolSlot)
			{
				sharers.push_back(graph.m_Textures[j].m_Desc.m_DebugName);
			}
		}
	}
} // namespace

namespace render
{
	const char* LoadOpName(render::LoadOp op)
	{
		switch (op)
		{
			case render::LoadOp::LOAD: return "LOAD";
			case render::LoadOp::CLEAR: return "CLEAR";
			case render::LoadOp::DONT_CARE: return "DONT_CARE";
		}

		return "?";
	}

	const char* StoreOpName(render::StoreOp op)
	{
		return op == render::StoreOp::STORE ? "STORE" : "DONT_CARE";
	}

	const char* PassTypeName(render::FrameGraphPassType type)
	{
		switch (type)
		{
			case render::FrameGraphPassType::RENDER: return "render pass";
			case render::FrameGraphPassType::COPY: return "copy";
			case render::FrameGraphPassType::COMPUTE: return "compute";
			case render::FrameGraphPassType::TRANSFER: return "transfer";
		}

		return "?";
	}

	const char* HazardName(render::FrameGraphHazard hazard)
	{
		switch (hazard)
		{
			case render::FrameGraphHazard::READ_AFTER_WRITE: return "RAW";
			case render::FrameGraphHazard::WRITE_AFTER_READ: return "WAR";
			case render::FrameGraphHazard::WRITE_AFTER_WRITE: return "WAW";
		}

		return "?";
	}

	const char* TextureLayoutName(render::TextureLayout layout)
	{
		switch (layout)
		{
			case render::TextureLayout::UNDEFINED: return "undefined";
			case render::TextureLayout::EXTERNAL: return "external";
			case render::TextureLayout::COLOR_ATTACHMENT: return "colour attachment";
			case render::TextureLayout::DEPTH_ATTACHMENT: return "depth attachment";
			case render::TextureLayout::SHADER_READ: return "shader read";
			case render::TextureLayout::STORAGE: return "storage";
			case render::TextureLayout::TRANSFER_SOURCE: return "transfer source";
			case render::TextureLayout::TRANSFER_DESTINATION: return "transfer destination";
		}

		return "?";
	}

	// ------------------------------------------------------------------------------------------------ looking at it
	// The steps of HashFrameGraphPlan, in the order it folds them.
	static u64 HashPlanCounts(const render::FrameGraph& graph)
	{
		const FrameGraphStats& stats = graph.m_Stats;
		const u64 planValues[] =
		{
			graph.m_Passes.size(),
			graph.m_Textures.size(),
			graph.m_Buffers.size(),
			graph.m_Barriers.size(),
			graph.m_CompiledPasses.size(),
			graph.m_Diagnostics.size(),
			stats.m_DeclaredPassCount,
			stats.m_CulledPassCount,
			stats.m_RenderPassCount,
			stats.m_CopyPassCount,
			stats.m_ComputePassCount,
			stats.m_TransferPassCount,
			stats.m_BufferCount,
			stats.m_BarrierCount,
			stats.m_TransitionCount,
			stats.m_MergedPassCount,
			stats.m_AttachmentBytes,
			stats.m_TransientTextureCount,
			stats.m_TransientBytes,
			stats.m_UsedPoolSlotCount,
			stats.m_PoolBytesUsed,
			stats.m_ErrorCount,
		};

		return HashNumbers(planValues, 0);
	}

	static u64 HashDiagnostics(const render::FrameGraph& graph, u64 hash)
	{
		for (const render::FrameGraphDiagnostic& diagnostic : graph.m_Diagnostics)
		{
			const u64 code[] = { static_cast<u64>(diagnostic.m_Code) };
			hash = HashNumbers(code, hash);
			hash = HashName(diagnostic.m_PassName, hash);
			hash = HashName(diagnostic.m_TextureName, hash);
			hash = HashName(diagnostic.m_Message, hash);
		}

		return hash;
	}

	static u64 HashPassRecord(const render::FrameGraph& graph, const render::FrameGraphPassRecord& pass, u64 hash)
	{
		hash = HashName(pass.m_Name, hash);
		const u64 passValues[] =
		{
			static_cast<u64>(pass.m_Type),
			pass.m_IsCulled,
			static_cast<u64>(pass.m_CompiledPass),
			pass.m_ColorAttachments.m_Count,
			pass.m_DepthAttachment.m_Texture.m_Index,
			pass.m_DepthAttachment.m_Desc.m_KeepsContents,
			pass.m_DepthAttachment.m_Desc.m_ResolveTarget.m_Index,
			static_cast<u64>(pass.m_DepthAttachment.m_Desc.m_ResolveMode),
			pass.m_ReadbackSource.m_Index,
		};

		hash = HashNumbers(passValues, hash);

		for (const render::FrameGraphAttachment& attachment :
			 render::GetRows(graph.m_PassColorAttachments, pass.m_ColorAttachments))
		{
			// A kept attachment is listed among the reads of the pass.
			const u64 attachmentValues[] =
			{
				attachment.m_Texture.m_Index,
				attachment.m_Desc.m_KeepsContents,
				attachment.m_Desc.m_ResolveTarget.m_Index,
				static_cast<u64>(attachment.m_Desc.m_ResolveMode),
			};

			hash = HashNumbers(attachmentValues, hash);
		}

		hash = HashIndexRows(render::GetRows(graph.m_PassSampledTextures, pass.m_SampledTextures), hash);

		hash = HashIndexRows(render::GetRows(graph.m_PassStorageReadTextures, pass.m_StorageReadTextures), hash);

		hash = HashIndexRows(render::GetRows(graph.m_PassStorageWriteTextures, pass.m_StorageWriteTextures), hash);

		hash = HashIndexRows(render::GetRows(graph.m_PassReadBuffers, pass.m_ReadBuffers), hash);

		return HashIndexRows(render::GetRows(graph.m_PassWriteBuffers, pass.m_WriteBuffers), hash);
	}

	static u64 HashTextureRecords(const render::FrameGraph& graph, u64 hash)
	{
		for (const render::FrameGraphTextureRecord& texture : graph.m_Textures)
		{
			hash = HashName(texture.m_Desc.m_DebugName, hash);
			const u64 textureValues[] =
			{
				texture.m_Desc.m_Width,
				texture.m_Desc.m_Height,
				static_cast<u64>(texture.m_Desc.m_Format),
				texture.m_Desc.m_SampleCount,
				texture.m_Desc.m_IsComputeWritable,
				texture.m_IsImported,
				texture.m_IsOutput,
				static_cast<u64>(texture.m_FirstCompiledPass),
				static_cast<u64>(texture.m_LastCompiledPass),
				static_cast<u64>(texture.m_PoolSlot),
			};

			hash = HashNumbers(textureValues, hash);
		}

		return hash;
	}

	static u64 HashBufferRecords(const render::FrameGraph& graph, u64 hash)
	{
		for (const render::FrameGraphBufferRecord& buffer : graph.m_Buffers)
		{
			hash = HashName(buffer.m_Desc.m_DebugName, hash);
			const u64 bufferValues[] =
			{
				buffer.m_Desc.m_Size,
				buffer.m_HasContent,
				static_cast<u64>(buffer.m_FirstCompiledPass),
				static_cast<u64>(buffer.m_LastCompiledPass),
			};

			hash = HashNumbers(bufferValues, hash);
		}

		return hash;
	}

	static u64 HashBarriers(const render::FrameGraph& graph, u64 hash)
	{
		for (const FrameGraphBarrier& barrier : graph.m_Barriers)
		{
			const u64 barrierValues[] =
			{
				barrier.m_IsBuffer,
				barrier.m_Resource,
				barrier.m_FromCompiledPass,
				barrier.m_ToCompiledPass,
				static_cast<u64>(barrier.m_Hazard),
			};

			hash = HashNumbers(barrierValues, hash);
		}

		return hash;
	}

	static u64 HashAttachmentPlan(const render::FrameGraphAttachmentPlan& attachment, u64 hash)
	{
		const u64 attachmentValues[] =
		{
			attachment.m_Texture.m_Index,
			static_cast<u64>(attachment.m_LoadOp),
			static_cast<u64>(attachment.m_StoreOp),
			attachment.m_ResolveTarget.m_Index,
			static_cast<u64>(attachment.m_ResolveMode),
		};

		return HashNumbers(attachmentValues, hash);
	}

	static u64 HashCompiledPass(const render::FrameGraph& graph, const render::FrameGraphCompiledPass& compiledPass, u64 hash)
	{
		const u64 compiledValues[] =
		{
			static_cast<u64>(compiledPass.m_Type),
			compiledPass.m_ColorAttachments.m_Count,
			compiledPass.m_HasDepth,
		};

		hash = HashNumbers(compiledValues, hash);
		hash = HashIndexRows(render::GetRows(graph.m_CompiledDeclaredPasses, compiledPass.m_DeclaredPasses), hash);

		for (const render::FrameGraphAttachmentPlan& attachment :
			 render::GetRows(graph.m_CompiledColorAttachments, compiledPass.m_ColorAttachments))
		{
			hash = HashAttachmentPlan(attachment, hash);
		}

		if (compiledPass.m_HasDepth)
		{
			hash = HashAttachmentPlan(compiledPass.m_DepthAttachment, hash);
		}

		return hash;
	}

	u64 HashFrameGraphPlan(const render::FrameGraph& graph)
	{
		u64 hash = HashPlanCounts(graph);
		hash = HashDiagnostics(graph, hash);

		for (const render::FrameGraphPassRecord& pass : graph.m_Passes)
		{
			hash = HashPassRecord(graph, pass, hash);
		}

		hash = HashTextureRecords(graph, hash);
		hash = HashBufferRecords(graph, hash);
		hash = HashBarriers(graph, hash);

		for (const render::FrameGraphCompiledPass& compiledPass : graph.m_CompiledPasses)
		{
			hash = HashCompiledPass(graph, compiledPass, hash);
		}

		return hash;
	}

	// The steps of BuildDebugView.
	static void AppendDebugDiagnostics(const render::FrameGraph& graph, FrameGraphDebugView& view)
	{
		view.m_Diagnostics.reserve(graph.m_Diagnostics.size());

		for (const render::FrameGraphDiagnostic& d : graph.m_Diagnostics)
		{
			view.m_Diagnostics.push_back
			(
				{
					.m_Code = d.m_Code,
					.m_PassName = d.m_PassName,
					.m_TextureName = d.m_TextureName,
					.m_Message = d.m_Message,
				}
			);
		}
	}

	// The debug names of the textures in `list`, appended to `names`.
	static void AppendTextureNames
	(
		const render::FrameGraph& graph,
		const core::Array<render::FrameGraphTexture>& list,
		std::vector<std::string>& names
	)
	{
		for (const render::FrameGraphTexture textureRecord : list)
		{
			if (textureRecord.m_Index < graph.m_Textures.size())
			{
				names.push_back(graph.m_Textures[textureRecord.m_Index].m_Desc.m_DebugName);
			}
		}
	}

	// The debug names of the buffers in `rows`, appended to `names`.
	static void AppendBufferNames
	(
		const render::FrameGraph& graph,
		std::span<const render::FrameGraphBuffer> rows,
		std::vector<std::string>& names
	)
	{
		for (const render::FrameGraphBuffer bufferRecord : rows)
		{
			if (bufferRecord.m_Index < graph.m_Buffers.size())
			{
				names.push_back(graph.m_Buffers[bufferRecord.m_Index].m_Desc.m_DebugName);
			}
		}
	}

	static FrameGraphDebugPass BuildDebugPass
	(
		const render::FrameGraph& graph,
		const render::FrameGraphPassRecord& passRecord,
		core::Array<render::FrameGraphTexture>& list
	)
	{
		FrameGraphDebugPass debugPass;
		debugPass.m_Name = passRecord.m_Name;
		debugPass.m_Type = passRecord.m_Type;
		debugPass.m_IsCulled = passRecord.m_IsCulled;
		debugPass.m_CompiledPass = passRecord.m_CompiledPass;

		const size_t compiledPassCount = graph.m_CompiledPasses.size();
		const bool hasCompiledPass =
			passRecord.m_CompiledPass >= 0 && static_cast<size_t>(passRecord.m_CompiledPass) < compiledPassCount;

		if (hasCompiledPass)
		{
			const size_t compiledPassIndex = static_cast<size_t>(passRecord.m_CompiledPass);
			const render::FrameGraphCompiledPass& compiledPass = graph.m_CompiledPasses[compiledPassIndex];
			const u32 firstDeclaredPass = graph.m_CompiledDeclaredPasses[compiledPass.m_DeclaredPasses.m_First];
			debugPass.m_IsMergedIntoEarlier = firstDeclaredPass != static_cast<u32>(&passRecord - graph.m_Passes.data());
		}

		CollectWrittenTextures(graph, passRecord, list);
		AppendTextureNames(graph, list, debugPass.m_Writes);
		AppendBufferNames(graph, render::GetRows(graph.m_PassWriteBuffers, passRecord.m_WriteBuffers), debugPass.m_Writes);

		CollectReadTextures(graph, passRecord, list);
		AppendTextureNames(graph, list, debugPass.m_Reads);
		AppendBufferNames(graph, render::GetRows(graph.m_PassReadBuffers, passRecord.m_ReadBuffers), debugPass.m_Reads);

		return debugPass;
	}

	static void AppendDebugTextures(const render::FrameGraph& graph, FrameGraphDebugView& view)
	{
		for (size_t i = 0; i < graph.m_Textures.size(); ++i)
		{
			const render::FrameGraphTextureRecord& textureRecord = graph.m_Textures[i];
			FrameGraphDebugTexture r;
			r.m_Name = textureRecord.m_Desc.m_DebugName;
			r.m_Width = textureRecord.m_Desc.m_Width;
			r.m_Height = textureRecord.m_Desc.m_Height;
			r.m_Format = textureRecord.m_Desc.m_Format;
			r.m_SampleCount = textureRecord.m_Desc.m_SampleCount;
			r.m_Bytes = TextureBytes(textureRecord.m_Desc);
			r.m_IsImported = textureRecord.m_IsImported;
			r.m_IsOutput = textureRecord.m_IsOutput;
			r.m_FirstCompiledPass = textureRecord.m_FirstCompiledPass;
			r.m_LastCompiledPass = textureRecord.m_LastCompiledPass;
			r.m_PoolSlot = textureRecord.m_PoolSlot;

			if (textureRecord.m_PoolSlot >= 0)
			{
				AppendSlotSharers(graph, i, r.m_SharesSlotWith);
			}

			view.m_Textures.push_back(std::move(r));
		}
	}

	static void AppendDebugBuffersAndBarriers(const render::FrameGraph& graph, FrameGraphDebugView& view)
	{
		for (const render::FrameGraphBufferRecord& bufferRecord : graph.m_Buffers)
		{
			view.m_Buffers.push_back
			(
				{
					.m_Name = bufferRecord.m_Desc.m_DebugName,
					.m_Size = bufferRecord.m_Desc.m_Size,
					.m_HasContent = bufferRecord.m_HasContent,
					.m_FirstCompiledPass = bufferRecord.m_FirstCompiledPass,
					.m_LastCompiledPass = bufferRecord.m_LastCompiledPass,
				}
			);
		}

		for (const FrameGraphBarrier& barrier : graph.m_Barriers)
		{
			const std::string& name = barrier.m_IsBuffer
				? graph.m_Buffers[barrier.m_Resource].m_Desc.m_DebugName
				: graph.m_Textures[barrier.m_Resource].m_Desc.m_DebugName;
			view.m_Barriers.push_back
			(
				{
					.m_ResourceName = name,
					.m_IsBuffer = barrier.m_IsBuffer,
					.m_FromCompiledPass = barrier.m_FromCompiledPass,
					.m_ToCompiledPass = barrier.m_ToCompiledPass,
					.m_Hazard = barrier.m_Hazard,
				}
			);
		}
	}

	static void AddDebugAttachment
	(
		const render::FrameGraph& graph,
		const render::FrameGraphAttachmentPlan& a,
		FrameGraphDebugCompiledPass& debugCompiledPass
	)
	{
		const render::FrameGraphTextureRecord& textureRecord = graph.m_Textures[a.m_Texture.m_Index];
		const u64 bytes = TextureBytes(textureRecord.m_Desc);
		debugCompiledPass.m_Attachments.push_back
		(
			{
				.m_TextureName = textureRecord.m_Desc.m_DebugName,
				.m_LoadOp = a.m_LoadOp,
				.m_StoreOp = a.m_StoreOp,
				.m_Bytes = (a.m_LoadOp == render::LoadOp::LOAD ? bytes : 0) +
				(a.m_StoreOp == render::StoreOp::STORE ? bytes : 0),
			}
		);
	}

	static FrameGraphDebugCompiledPass BuildDebugCompiledPass
	(
		const render::FrameGraph& graph,
		const render::FrameGraphCompiledPass& compiledPass
	)
	{
		FrameGraphDebugCompiledPass debugCompiledPass;
		debugCompiledPass.m_Type = compiledPass.m_Type;

		for (const u32 passRecord : render::GetRows(graph.m_CompiledDeclaredPasses, compiledPass.m_DeclaredPasses))
		{
			debugCompiledPass.m_PassNames.push_back(graph.m_Passes[passRecord].m_Name);
		}

		for (const render::FrameGraphAttachmentPlan& c :
			 render::GetRows(graph.m_CompiledColorAttachments, compiledPass.m_ColorAttachments))
		{
			AddDebugAttachment(graph, c, debugCompiledPass);
		}

		if (compiledPass.m_HasDepth)
		{
			AddDebugAttachment(graph, compiledPass.m_DepthAttachment, debugCompiledPass);
		}

		return debugCompiledPass;
	}

	FrameGraphDebugView BuildDebugView(const render::FrameGraph& graph)
	{
		FrameGraphDebugView view;
		view.m_Stats = graph.m_Stats;
		AppendDebugDiagnostics(graph, view);
		core::Array<render::FrameGraphTexture> list(core::HeapAllocator());

		for (const render::FrameGraphPassRecord& passRecord : graph.m_Passes)
		{
			view.m_Passes.push_back(BuildDebugPass(graph, passRecord, list));
		}

		AppendDebugTextures(graph, view);
		AppendDebugBuffersAndBarriers(graph, view);

		for (const render::FrameGraphCompiledPass& compiledPass : graph.m_CompiledPasses)
		{
			view.m_CompiledPasses.push_back(BuildDebugCompiledPass(graph, compiledPass));
		}

		return view;
	}

	// The steps of DescribeFrameGraph: each appends its lines to `out`.
	static void DescribePasses(const FrameGraphDebugView& view, std::string& out)
	{
		char line[320];

		for (const FrameGraphDebugPass& p : view.m_Passes)
		{
			std::snprintf
			(
				line,
				sizeof line,
				"pass %-14s %s%s",
				p.m_Name.c_str(),
				p.m_IsCulled ? "CULLED" : "run   ",
				p.m_IsMergedIntoEarlier ? " (merged)" : ""
			);

			out += line;

			if (!p.m_IsCulled && p.m_CompiledPass >= 0)
			{
				std::snprintf
				(
					line,
					sizeof line,
					" %s %d",
					PassTypeName(view.m_CompiledPasses[static_cast<size_t>(p.m_CompiledPass)].m_Type),
					p.m_CompiledPass
				);

				out += line;
			}

			out += "  writes:";

			for (const std::string& w : p.m_Writes)
			{
				out += " " + w;
			}

			out += "  reads:";

			for (const std::string& r : p.m_Reads)
			{
				out += " " + r;
			}

			out += "\n";
		}
	}

	static void DescribeCompiledPasses(const FrameGraphDebugView& view, std::string& out)
	{
		char line[320];

		for (size_t g = 0; g < view.m_CompiledPasses.size(); ++g)
		{
			const FrameGraphDebugCompiledPass& group = view.m_CompiledPasses[g];
			std::snprintf(line, sizeof line, "%s %zu:", PassTypeName(group.m_Type), g);
			out += line;

			for (const FrameGraphDebugCompiledPass::Attachment& a : group.m_Attachments)
			{
				std::snprintf
				(
					line,
					sizeof line,
					" [%s load %s store %s %llu B]",
					a.m_TextureName.c_str(),
					LoadOpName(a.m_LoadOp),
					StoreOpName(a.m_StoreOp),
					static_cast<unsigned long long>(a.m_Bytes)
				);

				out += line;
			}

			out += "\n";
		}
	}

	static void DescribeResources(const FrameGraphDebugView& view, std::string& out)
	{
		char line[320];

		for (const FrameGraphDebugTexture& r : view.m_Textures)
		{
			std::snprintf
			(
				line,
				sizeof line,
				"texture %-12s %ux%u %-7s %s groups [%d..%d] slot %d",
				r.m_Name.c_str(),
				r.m_Width,
				r.m_Height,
				TextureFormatName(r.m_Format),
				r.m_IsImported ? "imported " : "transient",
				r.m_FirstCompiledPass,
				r.m_LastCompiledPass,
				r.m_PoolSlot
			);

			out += line;

			if (r.m_SampleCount > render::SINGLE_SAMPLE)
			{
				out += " samples " + std::to_string(r.m_SampleCount);
			}

			for (const std::string& other : r.m_SharesSlotWith)
			{
				out += " shares with " + other;
			}

			out += "\n";
		}

		for (const FrameGraphDebugBuffer& b : view.m_Buffers)
		{
			std::snprintf
			(
				line,
				sizeof line,
				"buffer  %-12s %llu B  groups [%d..%d]%s\n",
				b.m_Name.c_str(),
				static_cast<unsigned long long>(b.m_Size),
				b.m_FirstCompiledPass,
				b.m_LastCompiledPass,
				b.m_HasContent ? "  has content" : ""
			);

			out += line;
		}

		for (const FrameGraphDebugBarrier& b : view.m_Barriers)
		{
			std::snprintf
			(
				line,
				sizeof line,
				"barrier %s %s: group %u -> %u (%s)\n",
				b.m_IsBuffer ? "buffer " : "texture",
				b.m_ResourceName.c_str(),
				b.m_FromCompiledPass,
				b.m_ToCompiledPass,
				HazardName(b.m_Hazard)
			);

			out += line;
		}
	}

	// The compiled pass whose transition rows hold `row`, or -1 for an exit transition.
	static i32 FindTransitionGroup(const render::FrameGraph& graph, u32 row)
	{
		for (u32 g = 0; g < graph.m_CompiledPasses.size(); ++g)
		{
			const render::FrameGraphCompiledPass& compiledPass = graph.m_CompiledPasses[g];

			if (row >= compiledPass.m_FirstTransition && row < compiledPass.m_FirstTransition + compiledPass.m_TransitionCount)
			{
				return static_cast<i32>(g);
			}
		}

		return -1;
	}

	static void DescribeTransitions(const render::FrameGraph& graph, std::string& out)
	{
		char line[320];

		for (u32 row = 0; row < graph.m_Transitions.size(); ++row)
		{
			const FrameGraphTransition& transition = graph.m_Transitions[row];
			const i32 group = FindTransitionGroup(graph, row); // -1 = an exit transition

			const std::string& name = transition.m_IsBuffer
				? graph.m_Buffers[transition.m_Resource].m_Desc.m_DebugName
				: graph.m_Textures[transition.m_Resource].m_Desc.m_DebugName;
			char where[32] = "exit";

			if (group >= 0)
			{
				std::snprintf(where, sizeof where, "group %d", group);
			}

			std::snprintf
			(
				line,
				sizeof line,
				"transition %s %s %s: %s (stages 0x%x, access 0x%x) -> %s (stages 0x%x, access 0x%x)\n",
				where,
				transition.m_IsBuffer ? "buffer " : "texture",
				name.c_str(),
				TextureLayoutName(transition.m_Before.m_Layout),
				static_cast<u32>(transition.m_Before.m_Stages),
				static_cast<u32>(transition.m_Before.m_Access),
				TextureLayoutName(transition.m_After.m_Layout),
				static_cast<u32>(transition.m_After.m_Stages),
				static_cast<u32>(transition.m_After.m_Access)
			);

			out += line;
		}
	}

	static void DescribeStats(const FrameGraphStats& stats, std::string& out)
	{
		char line[320];
		std::snprintf
		(
			line,
			sizeof line,
			"%u passes (%u culled, %u merged) -> %u render passes + %u copies + %u compute + %u transfer, %u barriers, "
			"%u transitions, "
			"attachment traffic %llu B, transient %llu B -> pool %llu B in %u slots, %u errors\n",
			stats.m_DeclaredPassCount,
			stats.m_CulledPassCount,
			stats.m_MergedPassCount,
			stats.m_RenderPassCount,
			stats.m_CopyPassCount,
			stats.m_ComputePassCount,
			stats.m_TransferPassCount,
			stats.m_BarrierCount,
			stats.m_TransitionCount,
			static_cast<unsigned long long>(stats.m_AttachmentBytes),
			static_cast<unsigned long long>(stats.m_TransientBytes),
			static_cast<unsigned long long>(stats.m_PoolBytesUsed),
			stats.m_UsedPoolSlotCount,
			stats.m_ErrorCount
		);

		out += line;
	}

	std::string DescribeFrameGraph(const render::FrameGraph& graph)
	{
		const FrameGraphDebugView view = BuildDebugView(graph);
		std::string out;
		DescribePasses(view, out);
		DescribeCompiledPasses(view, out);
		DescribeResources(view, out);
		DescribeTransitions(graph, out);
		DescribeStats(view.m_Stats, out);

		for (const FrameGraphDebugDiagnostic& d : view.m_Diagnostics)
		{
			out += "ERROR: " + d.m_Message + "\n";
		}

		return out;
	}
} // namespace render
