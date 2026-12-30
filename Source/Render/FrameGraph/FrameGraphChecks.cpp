// Source/Render/FrameGraph/FrameGraphChecks.cpp
// Frame graph: the checks of a compile: resource handles, sample counts, and that every read comes after a write.

#include <span>

#include "FrameGraph.h"
#include "FrameGraphParts.h"

#include "Core/Array.h"

namespace
{
	void NoteWriter(render::ResourceWriters& writers, i32 pass)
	{
		if (writers.m_FirstWriter < 0)
		{
			writers.m_FirstWriter = pass;
		}

		writers.m_LastWriter = pass;
	}

	bool HasEarlierWriter(const render::ResourceWriters& writers, i32 pass)
	{
		return writers.m_FirstWriter >= 0 && writers.m_FirstWriter < pass;
	}

	// The sample count of a texture of the graph (the caller has checked the handle).
	u32 SampleCountOf(const render::FrameGraph& graph, render::FrameGraphTexture texture)
	{
		return graph.m_Textures[texture.m_Index].m_Desc.m_SampleCount;
	}

	// A resolve from `source` into `target`: multisampled into single-sample of the same format and size.
	bool IsResolvePossible(const render::FrameGraph& graph, render::FrameGraphTexture source, render::FrameGraphTexture target)
	{
		const render::FrameGraphTextureDesc& from = graph.m_Textures[source.m_Index].m_Desc;
		const render::FrameGraphTextureDesc& to = graph.m_Textures[target.m_Index].m_Desc;

		return from.m_SampleCount > render::SINGLE_SAMPLE &&
			to.m_SampleCount == render::SINGLE_SAMPLE &&
			from.m_Format == to.m_Format &&
			from.m_Width == to.m_Width &&
			from.m_Height == to.m_Height;
	}

	// Whether every texture of `list` has one sample.
	bool AreSingleSample(const render::FrameGraph& graph, std::span<const render::FrameGraphTexture> list)
	{
		for (const render::FrameGraphTexture t : list)
		{
			if (SampleCountOf(graph, t) != render::SINGLE_SAMPLE)
			{
				return false;
			}
		}

		return true;
	}

	// Step 0 for one pass whose handles are valid, the sample count rules: the attachments of a pass have one sample count,
	// a resolve goes from multisampled into single-sample of the same format and size, and a multisampled texture is never
	// sampled, read or written as storage, or read back (no backend can). False (with a diagnostic) when one is broken.
	bool CheckPassSampleCounts(render::FrameGraph& graph, const render::FrameGraphPassRecord& p)
	{
		const render::FrameGraphAttachment& depthAttachment = p.m_DepthAttachment;
		const bool hasDepth = IsValid(depthAttachment.m_Texture);
		u32 passSamples = hasDepth ? SampleCountOf(graph, depthAttachment.m_Texture) : 0u;
		bool isValid = true;

		for (const render::FrameGraphAttachment& c : render::GetRows(graph.m_PassColorAttachments, p.m_ColorAttachments))
		{
			const u32 samples = SampleCountOf(graph, c.m_Texture);
			isValid &= passSamples == 0 || samples == passSamples;
			passSamples = samples;
			const bool hasResolve = IsValid(c.m_Desc.m_ResolveTarget);
			isValid &= !hasResolve || IsResolvePossible(graph, c.m_Texture, c.m_Desc.m_ResolveTarget);
			isValid &= !hasResolve || c.m_Desc.m_ResolveMode == render::ResolveMode::AVERAGE;
		}

		// A depth resolve keeps the farthest sample (MAX): an average of depths belongs to no surface.
		const render::FrameGraphTexture depthResolveTarget = depthAttachment.m_Desc.m_ResolveTarget;
		const bool hasDepthResolveTarget = IsValid(depthResolveTarget);
		const bool hasDepthResolve = hasDepth && hasDepthResolveTarget;
		isValid &= !hasDepthResolve || IsResolvePossible(graph, depthAttachment.m_Texture, depthResolveTarget);

		isValid &= !hasDepthResolve || depthAttachment.m_Desc.m_ResolveMode == render::ResolveMode::MAX;

		isValid &= AreSingleSample(graph, render::GetRows(graph.m_PassSampledTextures, p.m_SampledTextures));
		isValid &= AreSingleSample(graph, render::GetRows(graph.m_PassStorageReadTextures, p.m_StorageReadTextures));
		isValid &= AreSingleSample(graph, render::GetRows(graph.m_PassStorageWriteTextures, p.m_StorageWriteTextures));
		const bool hasReadback = IsValid(p.m_ReadbackSource);
		isValid &= !hasReadback || SampleCountOf(graph, p.m_ReadbackSource) == render::SINGLE_SAMPLE;

		if (!isValid)
		{
			constexpr const char* MESSAGE = "sample counts: mixed attachments, a bad resolve, or a multisampled texture read";
			AddDiagnostic(graph, render::FrameGraphDiagnostic::Code::SAMPLE_COUNT_MISMATCH, p.m_Name, "?", "%s", MESSAGE);
		}

		return isValid;
	}

	// Step 0 for one texture list of a pass: a diagnostic for each handle outside the graph; false when there was any.
	bool CheckTextureList
	(
		render::FrameGraph& graph,
		const render::FrameGraphPassRecord& p,
		const core::Array<render::FrameGraphTexture>& list,
		u32 textureCount
	)
	{
		bool areHandlesValid = true;

		for (const render::FrameGraphTexture t : list)
		{
			if (t.m_Index < textureCount)
			{
				continue;
			}

			AddDiagnostic
			(
				graph,
				render::FrameGraphDiagnostic::Code::INVALID_TEXTURE_HANDLE,
				p.m_Name,
				"?",
				"pass uses a texture handle that is not in this frame's graph"
			);

			areHandlesValid = false;
		}

		return areHandlesValid;
	}

	// Step 0 for one pass: late declarations, texture handles out of range, a copy without a source. False when any is found.
	bool CheckPassTextureHandles(render::CompileState& s, const render::FrameGraphPassRecord& p)
	{
		render::FrameGraph& graph = s.m_Graph;
		bool areHandlesValid = true;

		if (p.m_HasLateDeclaration)
		{
			AddDiagnostic
			(
				graph,
				render::FrameGraphDiagnostic::Code::DECLARATION_OUTSIDE_SETUP,
				p.m_Name,
				"?",
				"pass declared a resource after a later pass had begun: declare inside the pass's setup"
			);

			areHandlesValid = false;
		}

		CollectReads(s, p);
		CollectWrites(s, p);

		for (const core::Array<render::FrameGraphTexture>* list : { &s.m_Reads, &s.m_Writes })
		{
			areHandlesValid &= CheckTextureList(graph, p, *list, s.m_TextureCount);
		}

		// A default handle is not in the collected reads, and the copy's size comes from its source: check it here.
		const bool hasReadbackSource = IsValid(p.m_ReadbackSource);

		if (p.m_Type == render::FrameGraphPassType::COPY && !hasReadbackSource)
		{
			AddDiagnostic
			(
				graph,
				render::FrameGraphDiagnostic::Code::INVALID_TEXTURE_HANDLE,
				p.m_Name,
				"?",
				"copy pass has no texture to read back"
			);

			areHandlesValid = false;
		}

		// only with every handle in range: the sample counts are read from the texture rows
		if (areHandlesValid)
		{
			areHandlesValid = CheckPassSampleCounts(graph, p);
		}

		return areHandlesValid;
	}

	// Step 0 for one buffer list of a pass: a diagnostic for each handle outside the graph; false when there was any.
	bool CheckBufferList
	(
		render::FrameGraph& graph,
		const render::FrameGraphPassRecord& p,
		std::span<const render::FrameGraphBuffer> list,
		u32 bufferCount
	)
	{
		bool areHandlesValid = true;

		for (const render::FrameGraphBuffer b : list)
		{
			if (b.m_Index < bufferCount)
			{
				continue;
			}

			AddDiagnostic
			(
				graph,
				render::FrameGraphDiagnostic::Code::INVALID_BUFFER_HANDLE,
				p.m_Name,
				"?",
				"pass uses a buffer handle that is not in this frame's graph"
			);

			areHandlesValid = false;
		}

		return areHandlesValid;
	}

	// Step 0 for the buffers: every handle of every pass must be in the graph.
	bool CheckBufferHandles(render::CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;
		bool areHandlesValid = true;
		const u32 bufferCount = static_cast<u32>(graph.m_Buffers.size());

		for (const render::FrameGraphPassRecord& p : graph.m_Passes)
		{
			const std::span<const render::FrameGraphBuffer> readBuffers =
				render::GetRows(graph.m_PassReadBuffers, p.m_ReadBuffers);

			const std::span<const render::FrameGraphBuffer> writeBuffers =
				render::GetRows(graph.m_PassWriteBuffers, p.m_WriteBuffers);

			s.m_OperationCount += readBuffers.size() + writeBuffers.size();

			for (const std::span<const render::FrameGraphBuffer> list : { readBuffers, writeBuffers })
			{
				areHandlesValid &= CheckBufferList(graph, p, list, bufferCount);
			}
		}

		return areHandlesValid;
	}

	// Step 2 for a pass: notes what it writes, so its reads can be checked against earlier writers.
	void NotePassWriters(render::CompileState& s, const render::FrameGraphPassRecord& p, i32 pass)
	{
		render::FrameGraph& graph = s.m_Graph;
		CollectReads(s, p);
		CollectWrites(s, p);

		for (const render::FrameGraphTexture w : s.m_Writes)
		{
			NoteWriter(s.m_TextureWriters[w.m_Index], pass);
		}

		for (const render::FrameGraphBuffer w : render::GetRows(graph.m_PassWriteBuffers, p.m_WriteBuffers))
		{
			NoteWriter(s.m_BufferWriters[w.m_Index], pass);
		}

		s.m_OperationCount += static_cast<u64>(p.m_ReadBuffers.m_Count) + p.m_WriteBuffers.m_Count;
	}

	// Step 2 for the texture reads of a pass: read-before-write, and sampling what the pass itself writes.
	void CheckTextureReads(render::CompileState& s, const render::FrameGraphPassRecord& p, i32 pass)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (const render::FrameGraphTexture r : s.m_Reads)
		{
			const render::FrameGraphTextureRecord& texture = graph.m_Textures[r.m_Index];
			const bool hasEarlierWriter = HasEarlierWriter(s.m_TextureWriters[r.m_Index], pass);
			const bool written = (texture.m_IsImported && texture.m_HasContent) || hasEarlierWriter;

			if (!written)
			{
				AddDiagnostic
				(
					graph,
					render::FrameGraphDiagnostic::Code::READ_BEFORE_WRITE,
					p.m_Name,
					texture.m_Desc.m_DebugName,
					"'%s' reads '%s' before any pass writes it",
					p.m_Name,
					texture.m_Desc.m_DebugName
				);
			}
		}

		for (const render::FrameGraphTexture t : render::GetRows(graph.m_PassSampledTextures, p.m_SampledTextures))
		{
			if (s.m_TextureWriters[t.m_Index].m_LastWriter == pass)
			{
				AddDiagnostic
				(
					graph,
					render::FrameGraphDiagnostic::Code::FEEDBACK_LOOP,
					p.m_Name,
					graph.m_Textures[t.m_Index].m_Desc.m_DebugName,
					"'%s' samples '%s' while writing it",
					p.m_Name,
					graph.m_Textures[t.m_Index].m_Desc.m_DebugName
				);
			}
		}
	}

	// Step 2 for the buffer reads of a pass: read-before-write, and a render pass that reads what it writes.
	void CheckBufferReads(render::CompileState& s, const render::FrameGraphPassRecord& p, i32 pass)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (const render::FrameGraphBuffer r : render::GetRows(graph.m_PassReadBuffers, p.m_ReadBuffers))
		{
			const render::FrameGraphBufferRecord& buffer = graph.m_Buffers[r.m_Index];
			const bool hasEarlierWriter = HasEarlierWriter(s.m_BufferWriters[r.m_Index], pass);
			const bool written = buffer.m_HasContent || hasEarlierWriter;

			if (!written)
			{
				AddDiagnostic
				(
					graph,
					render::FrameGraphDiagnostic::Code::READ_BEFORE_WRITE,
					p.m_Name,
					buffer.m_Desc.m_DebugName,
					"'%s' reads buffer '%s' before any pass writes it",
					p.m_Name,
					buffer.m_Desc.m_DebugName
				);
			}

			if (s.m_BufferWriters[r.m_Index].m_LastWriter == pass &&
				p.m_Type == render::FrameGraphPassType::RENDER)
			{
				AddDiagnostic
				(
					graph,
					render::FrameGraphDiagnostic::Code::FEEDBACK_LOOP,
					p.m_Name,
					buffer.m_Desc.m_DebugName,
					"render pass '%s' reads and writes buffer '%s'",
					p.m_Name,
					buffer.m_Desc.m_DebugName
				);
			}
		}
	}
} // namespace

namespace render
{
	// 0. declarations and handles; false (error count set) when any handle is bad.
	bool CheckHandles(CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;
		bool areHandlesValid = true;

		for (const render::FrameGraphPassRecord& p : graph.m_Passes)
		{
			areHandlesValid &= CheckPassTextureHandles(s, p);
		}

		areHandlesValid &= CheckBufferHandles(s);

		if (!areHandlesValid)
		{
			graph.m_Stats.m_ErrorCount = static_cast<u32>(graph.m_Diagnostics.size());

			return false;
		}

		return true;
	}

	// 2. validation: read-before-write and feedback loops; false (error count set) when any diagnostic was raised.
	bool ValidatePassOrder(CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (u32 i = 0; i < s.m_PassCount; ++i)
		{
			const render::FrameGraphPassRecord& p = graph.m_Passes[i];

			if (p.m_IsCulled)
			{
				continue;
			}

			const i32 pass = static_cast<i32>(i);
			NotePassWriters(s, p, pass);
			CheckTextureReads(s, p, pass);
			CheckBufferReads(s, p, pass);
		}

		if (!graph.m_Diagnostics.empty())
		{
			graph.m_Stats.m_ErrorCount = static_cast<u32>(graph.m_Diagnostics.size());

			return false;
		}

		return true;
	}
} // namespace render
