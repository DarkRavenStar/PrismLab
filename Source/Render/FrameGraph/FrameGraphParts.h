// Source/Render/FrameGraph/FrameGraphParts.h
// What the source files of the frame graph's compile share: its temporaries, the lists of what a pass reads and writes, the
// functions that report a failed compile, and the steps that have files of their own. Users of the frame graph include
// FrameGraph.h. The collectors run at least once per pass and compile, so they are inline.
//
// USAGE:
//   render::CompileState state(graph, pool, frame);   // CompileFrameGraph reserves its lists before the first step
//   if (!render::CheckHandles(state))                 // the steps in the order CompileFrameGraph calls them
//   {
//       return false;                                 // the diagnostics of the graph say why
//   }
//
// Who calls it: FrameGraph.cpp, FrameGraphBarriers.cpp, FrameGraphChecks.cpp, FrameGraphReport.cpp.

#pragma once

#include "FrameGraph.h"

#include "Core/Allocator.h"
#include "Core/Array.h"
#include "Core/BasicTypes.h"

namespace render
{
	inline bool SameTexture(render::FrameGraphTexture a, render::FrameGraphTexture b)
	{
		return a.m_Index == b.m_Index;
	}

	// One texture into a list of the two collectors below. CompileFrameGraph reserves its lists for the largest
	// pass, so nothing allocates there; BuildDebugView's list grows, and out of memory only leaves a texture out
	// of the debug view, which is why the result is ignored.
	inline void AddCollectedTexture(core::Array<render::FrameGraphTexture>& list, render::FrameGraphTexture texture)
	{
		MARK_UNUSED(core::Push(list, texture));
	}

	// Textures a pass reads (their contents matter to it).
	inline void CollectReadTextures
	(
		const render::FrameGraph& graph,
		const render::FrameGraphPassRecord& pass,
		core::Array<render::FrameGraphTexture>& out
	)
	{
		core::Clear(out);

		for (const render::FrameGraphTexture t : render::GetRows(graph.m_PassSampledTextures, pass.m_SampledTextures))
		{
			AddCollectedTexture(out, t);
		}

		for (const render::FrameGraphTexture t : render::GetRows(graph.m_PassStorageReadTextures, pass.m_StorageReadTextures))
		{
			AddCollectedTexture(out, t);
		}

		for (const render::FrameGraphAttachment& c : render::GetRows(graph.m_PassColorAttachments, pass.m_ColorAttachments))
		{
			if (c.m_Desc.m_KeepsContents)
			{
				AddCollectedTexture(out, c.m_Texture);
			}
		}

		const render::FrameGraphAttachment& depthAttachment = pass.m_DepthAttachment;
		const bool hasDepthTexture = IsValid(depthAttachment.m_Texture);

		if (hasDepthTexture && depthAttachment.m_Desc.m_KeepsContents)
		{
			AddCollectedTexture(out, depthAttachment.m_Texture);
		}

		if (IsValid(pass.m_ReadbackSource))
		{
			AddCollectedTexture(out, pass.m_ReadbackSource);
		}
	}

	// Textures a pass writes.
	inline void CollectWrittenTextures
	(
		const render::FrameGraph& graph,
		const render::FrameGraphPassRecord& pass,
		core::Array<render::FrameGraphTexture>& out
	)
	{
		core::Clear(out);

		for (const render::FrameGraphAttachment& c : render::GetRows(graph.m_PassColorAttachments, pass.m_ColorAttachments))
		{
			AddCollectedTexture(out, c.m_Texture);

			// the resolve at the end of the pass writes its target
			if (IsValid(c.m_Desc.m_ResolveTarget))
			{
				AddCollectedTexture(out, c.m_Desc.m_ResolveTarget);
			}
		}

		const render::FrameGraphAttachment& depthAttachment = pass.m_DepthAttachment;

		if (IsValid(depthAttachment.m_Texture))
		{
			AddCollectedTexture(out, depthAttachment.m_Texture);

			// a depth resolve writes its target too
			const render::FrameGraphTexture depthResolve = depthAttachment.m_Desc.m_ResolveTarget;

			if (IsValid(depthResolve))
			{
				AddCollectedTexture(out, depthResolve);
			}
		}

		for (const render::FrameGraphTexture t : render::GetRows(graph.m_PassStorageWriteTextures, pass.m_StorageWriteTextures))
		{
			AddCollectedTexture(out, t);
		}
	}

	// The first and the newest pass that writes a resource, while validation walks the surviving passes in order; -1 = none so
	// far. A pass notes its writes before its reads are checked. An earlier pass wrote the resource when m_FirstWriter is
	// before the current pass; the current pass writes it when m_LastWriter is the current pass.
	struct ResourceWriters
	{
		i32 m_FirstWriter = -1;
		i32 m_LastWriter = -1;
	};

	// The graph and the temporaries of one compile, all on `frame` (the per-frame arena in AllocatorMode::PASSED). Every
	// list is reserved once (ReserveCompileScratch), so nothing grows inside the phases below.
	struct CompileState
	{
		CompileState(render::FrameGraph& graph, render::FrameGraphPool& pool, core::Allocator frame)
			: m_Graph(graph)
			, m_Pool(pool)
			, m_Frame(frame)
			, m_PassCount(static_cast<u32>(graph.m_Passes.size()))
			, m_TextureCount(static_cast<u32>(graph.m_Textures.size()))
			, m_OperationCount(graph.m_Stats.m_CompileOperationCount)
			, m_Reads(frame)
			, m_Writes(frame)
			, m_IsTextureWanted(frame)
			, m_TextureWriters(frame)
			, m_BufferWriters(frame)
			, m_LastReadingCompiledPass(frame)
			, m_Transients(frame)
		{
		}

		render::FrameGraph& m_Graph;
		render::FrameGraphPool& m_Pool;
		core::Allocator m_Frame;
		u32 m_PassCount;
		u32 m_TextureCount;
		// Every look compile takes at a pass's resource rows is counted (the pass itself once, plus each row), so that a
		// search through all passes or all slots shows up in FrameGraphStats::m_CompileOperationCount.
		u64& m_OperationCount;
		core::Array<render::FrameGraphTexture> m_Reads;
		core::Array<render::FrameGraphTexture> m_Writes;
		core::Array<u8> m_IsTextureWanted; // culling: a needed pass reads the texture
		core::Array<ResourceWriters> m_TextureWriters;
		core::Array<ResourceWriters> m_BufferWriters;
		// per texture, -1 = no surviving pass reads it
		core::Array<i32> m_LastReadingCompiledPass;
		core::Array<u32> m_Transients;
	};

	// The textures a pass reads, into s.m_Reads (counted as compile operations).
	inline void CollectReads(CompileState& s, const render::FrameGraphPassRecord& pass)
	{
		CollectReadTextures(s.m_Graph, pass, s.m_Reads);
		s.m_OperationCount += 1 + s.m_Reads.m_Count;
	}

	// The textures a pass writes, into s.m_Writes (counted as compile operations).
	inline void CollectWrites(CompileState& s, const render::FrameGraphPassRecord& pass)
	{
		CollectWrittenTextures(s.m_Graph, pass, s.m_Writes);
		s.m_OperationCount += 1 + s.m_Writes.m_Count;
	}

	// Adds a row to the diagnostics of the graph; the message is formatted like std::printf (FrameGraph.cpp).
	void AddDiagnostic
	(
		render::FrameGraph& graph,
		render::FrameGraphDiagnostic::Code code,
		const char* pass,
		const char* texture,
		const char* format,
		...
	);

	// Ends a compile that ran out of memory: one diagnostic, and the error count (FrameGraph.cpp).
	void FailCompile(render::FrameGraph& graph, const char* message);

	// Step 0 (FrameGraphChecks.cpp): false when a pass uses a handle that is not in the graph.
	bool CheckHandles(CompileState& s);

	// Step 2 (FrameGraphChecks.cpp): false when a pass reads what no earlier pass wrote, or what it writes itself.
	bool ValidatePassOrder(CompileState& s);

	// Step 7 (FrameGraphBarriers.cpp): fills FrameGraph::m_Barriers; false when the frame allocator is out of memory.
	bool PlanBarriers(CompileState& s);

	// Step 8 (FrameGraphBarriers.cpp): fills FrameGraph::m_Transitions; false when `frame` is out of memory.
	bool PlanTransitions(render::FrameGraph& graph, core::Allocator frame);
} // namespace render
