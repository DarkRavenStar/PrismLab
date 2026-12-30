// Source/Render/Tests/FrameGraphInvariantTests.cpp
// Host-free tests of frame graph aliasing barriers, state/merge invariants and combined random graphs.

#include <algorithm>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Render/FrameGraph/FrameGraph.h"

namespace rg = render;

namespace
{
	constexpr u32 TEXTURE_WIDTH = 128;
	constexpr u32 TEXTURE_HEIGHT = 64;
	constexpr u64 R32F_BYTES = static_cast<u64>(TEXTURE_WIDTH) * TEXTURE_HEIGHT * 4;
	constexpr u64 RGBA8_BYTES = static_cast<u64>(TEXTURE_WIDTH) * TEXTURE_HEIGHT * 4;
	constexpr u64 RGBA16F_BYTES = static_cast<u64>(TEXTURE_WIDTH) * TEXTURE_HEIGHT * 8;
	constexpr u64 ALIAS_ALIGNMENT = 4096ull;
	constexpr u64 DEFAULT_BUFFER_SIZE = 256;

	constexpr u32 INVARIANT_GRAPH_COUNT = 250;
	constexpr u32 INVARIANT_GRAPH_SEED = 20261222;
	constexpr u32 INVARIANT_MAX_IMPORTED_TEXTURES = 3;
	constexpr u32 INVARIANT_MAX_IMPORTED_BUFFERS = 2;
	constexpr u32 INVARIANT_MAX_PASSES = 14;
	constexpr u32 INVARIANT_MAX_READS = 2;
	constexpr u32 INVARIANT_NAME_CAPACITY = 64;

	constexpr u32 COMBINED_GRAPH_COUNT = 200;
	constexpr u32 COMBINED_GRAPH_SEED = 20261223;
	constexpr u32 COMBINED_MAX_IMPORTED = 3;
	constexpr u32 COMBINED_MAX_PASSES = 16;
	constexpr u32 COMBINED_MAX_READS = 2;
	constexpr u32 COMBINED_NAME_CAPACITY = 80;
	constexpr u32 COMBINED_FORMAT_COUNT = 3;

	constexpr u32 DISJOINT_SLOT_COUNT = 200;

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

	void NoExecute(const rg::FrameGraphPassContext&) {}

	u64 FormatBytes(rg::TextureFormat format)
	{
		if (format == rg::TextureFormat::RGBA16F)
		{
			return RGBA16F_BYTES;
		}

		if (format == rg::TextureFormat::R32F)
		{
			return R32F_BYTES;
		}

		return RGBA8_BYTES;
	}

	rg::TextureFormat PickTextureFormat(u32 index)
	{
		if (index == 1)
		{
			return rg::TextureFormat::RGBA16F;
		}

		if (index == 2)
		{
			return rg::TextureFormat::R32F;
		}

		return rg::TextureFormat::RGBA8;
	}

	void UpdateStateModel(rg::ResourceState& state, const rg::ResourceState& after, bool isBuffer)
	{
		if (rg::HasWriteAccess(after.m_Access))
		{
			state = after;

			return;
		}

		state.m_Stages = state.m_Stages | after.m_Stages;
		state.m_Access = state.m_Access | after.m_Access;

		if (!isBuffer)
		{
			state.m_Layout = after.m_Layout;
		}
	}

	bool AccumulateReferenceOverlap
	(
		const rg::FrameGraphAliasingPlan& plan,
		const std::vector<u64>& slotBytes,
		const std::vector<i32>& lastPass,
		const std::vector<rg::ResourceState>& slotState,
		const std::vector<u8>& slotHasState,
		u32 slot,
		i32 compiledPass,
		rg::ResourceState& aliasBefore
	)
	{
		const u64 begin = plan.m_Offsets[slot];
		const u64 end = begin + slotBytes[slot];
		bool hasOverlap = false;

		for (u32 other = 0; other < slotBytes.size(); ++other)
		{
			if (slotHasState[other] == 0)
			{
				continue;
			}

			const bool isSame = other == slot;
			const bool isCross = !isSame &&
				lastPass[other] < compiledPass &&
				plan.m_IsPlaced[other] != 0 &&
				plan.m_Offsets[other] < end &&
				begin < plan.m_Offsets[other] + slotBytes[other];

			if (isSame || isCross)
			{
				aliasBefore.m_Stages = aliasBefore.m_Stages | slotState[other].m_Stages;
				aliasBefore.m_Access = aliasBefore.m_Access | slotState[other].m_Access;
				hasOverlap = true;
			}
		}

		return hasOverlap;
	}

	void GatherReferencePassBarriers
	(
		const rg::FrameGraph& graph,
		const rg::FrameGraphAliasingPlan& plan,
		const std::vector<u64>& slotBytes,
		const std::vector<i32>& lastPass,
		const std::vector<rg::ResourceState>& slotState,
		const std::vector<u8>& slotHasState,
		u32 compiledPass,
		std::vector<rg::FrameGraphAliasBarrier>& expected
	)
	{
		const rg::FrameGraphCompiledPass& group = graph.m_CompiledPasses[compiledPass];
		const u32 endRow =
			std::min<u32>(group.m_FirstTransition + group.m_TransitionCount, static_cast<u32>(graph.m_Transitions.size()));

		rg::ResourceState aliasBefore;
		rg::ResourceState aliasAfter;

		for (u32 row = group.m_FirstTransition; row < endRow; ++row)
		{
			const rg::FrameGraphTransition& tr = graph.m_Transitions[row];

			if (tr.m_IsBuffer || tr.m_Resource >= graph.m_Textures.size())
			{
				continue;
			}

			const rg::FrameGraphTextureRecord& tex = graph.m_Textures[tr.m_Resource];

			if (tex.m_PoolSlot < 0 ||
				static_cast<size_t>(tex.m_PoolSlot) >= slotBytes.size() ||
				tex.m_FirstCompiledPass != static_cast<i32>(compiledPass))
			{
				continue;
			}

			const u32 slot = static_cast<u32>(tex.m_PoolSlot);

			if (plan.m_IsPlaced[slot] != 0 &&
				AccumulateReferenceOverlap
				(
					plan,
					slotBytes,
					lastPass,
					slotState,
					slotHasState,
					slot,
					static_cast<i32>(compiledPass),
					aliasBefore
				))
			{
				aliasAfter.m_Stages = aliasAfter.m_Stages | tr.m_After.m_Stages;
				aliasAfter.m_Access = aliasAfter.m_Access | tr.m_After.m_Access;
			}
		}

		if (aliasBefore.m_Stages != rg::PipelineStageFlags::NONE &&
			aliasAfter.m_Stages != rg::PipelineStageFlags::NONE)
		{
			expected.push_back
			(
				{
					.m_CompiledPass = compiledPass,
					.m_Before = aliasBefore,
					.m_After = aliasAfter,
				}
			);
		}
	}

	// Brute-force reference for PlanAliasingBarriers: scans every slot in [0, slotCount) for each first-use transition.
	std::vector<rg::FrameGraphAliasBarrier> ComputeReferenceAliasBarriers
	(
		const rg::FrameGraph& graph,
		const rg::FrameGraphAliasingPlan& plan,
		const std::vector<u64>& slotBytes
	)
	{
		std::vector<rg::FrameGraphAliasBarrier> expected;
		const size_t slotCount = slotBytes.size();
		std::vector<i32> lastPass(slotCount, -1);

		for (const rg::FrameGraphTextureRecord& record : graph.m_Textures)
		{
			if (record.m_PoolSlot >= 0 && static_cast<size_t>(record.m_PoolSlot) < slotCount && record.m_FirstCompiledPass >= 0)
			{
				const size_t slot = static_cast<size_t>(record.m_PoolSlot);
				lastPass[slot] = std::max(lastPass[slot], record.m_LastCompiledPass);
			}
		}

		std::vector<rg::ResourceState> slotState(slotCount);
		std::vector<u8> slotHasState(slotCount, 0);

		for (u32 p = 0; p < graph.m_CompiledPasses.size(); ++p)
		{
			GatherReferencePassBarriers(graph, plan, slotBytes, lastPass, slotState, slotHasState, p, expected);
			const rg::FrameGraphCompiledPass& group = graph.m_CompiledPasses[p];
			const u32 endRow =
				std::min<u32>(group.m_FirstTransition + group.m_TransitionCount, static_cast<u32>(graph.m_Transitions.size()));

			for (u32 row = group.m_FirstTransition; row < endRow; ++row)
			{
				const rg::FrameGraphTransition& tr = graph.m_Transitions[row];

				if (tr.m_IsBuffer || tr.m_Resource >= graph.m_Textures.size())
				{
					continue;
				}

				const i32 slot = graph.m_Textures[tr.m_Resource].m_PoolSlot;

				if (slot >= 0 && static_cast<size_t>(slot) < slotCount && plan.m_IsPlaced[slot] != 0)
				{
					slotHasState[static_cast<size_t>(slot)] = 1;
					UpdateStateModel(slotState[static_cast<size_t>(slot)], tr.m_After, false);
				}
			}
		}

		return expected;
	}

	bool HasRawBarrier(const rg::FrameGraph& graph, bool isBuffer, u32 resource, u32 fromPass, u32 toPass)
	{
		for (const rg::FrameGraphBarrier& barrier : graph.m_Barriers)
		{
			if (barrier.m_IsBuffer == isBuffer &&
				barrier.m_Resource == resource &&
				barrier.m_FromCompiledPass == fromPass &&
				barrier.m_ToCompiledPass == toPass &&
				barrier.m_Hazard == rg::FrameGraphHazard::READ_AFTER_WRITE)
			{
				return true;
			}
		}

		return false;
	}

	bool ContainsTexture(std::span<const rg::FrameGraphTexture> list, rg::FrameGraphTexture target)
	{
		for (const rg::FrameGraphTexture texture : list)
		{
			if (texture.m_Index == target.m_Index)
			{
				return true;
			}
		}

		return false;
	}

	bool ContainsBuffer(std::span<const rg::FrameGraphBuffer> list, rg::FrameGraphBuffer target)
	{
		for (const rg::FrameGraphBuffer buffer : list)
		{
			if (buffer.m_Index == target.m_Index)
			{
				return true;
			}
		}

		return false;
	}

	bool PassesHaveBufferHazard
	(
		const rg::FrameGraph& graph,
		const rg::FrameGraphPassRecord& earlier,
		const rg::FrameGraphPassRecord& later
	)
	{
		const std::span<const rg::FrameGraphBuffer> earlierReads = rg::GetRows(graph.m_PassReadBuffers, earlier.m_ReadBuffers);

		const std::span<const rg::FrameGraphBuffer> earlierWrites =
			rg::GetRows(graph.m_PassWriteBuffers, earlier.m_WriteBuffers);

		const std::span<const rg::FrameGraphBuffer> laterReads = rg::GetRows(graph.m_PassReadBuffers, later.m_ReadBuffers);

		const std::span<const rg::FrameGraphBuffer> laterWrites = rg::GetRows(graph.m_PassWriteBuffers, later.m_WriteBuffers);

		for (const rg::FrameGraphBuffer b : laterReads)
		{
			if (ContainsBuffer(earlierWrites, b))
			{
				return true;
			}
		}

		for (const rg::FrameGraphBuffer b : laterWrites)
		{
			if (ContainsBuffer(earlierReads, b) || ContainsBuffer(earlierWrites, b))
			{
				return true;
			}
		}

		return false;
	}

	void CheckPassReadAfterWrite
	(
		const rg::FrameGraph& graph,
		const rg::FrameGraphPassRecord& pass,
		const std::vector<i32>& lastTextureWriter,
		const std::vector<i32>& lastBufferWriter
	)
	{
		const i32 compiled = pass.m_CompiledPass;
		const u32 toPass = static_cast<u32>(compiled);

		for (const rg::FrameGraphTexture t : rg::GetRows(graph.m_PassSampledTextures, pass.m_SampledTextures))
		{
			const i32 writer = lastTextureWriter[t.m_Index];

			if (writer >= 0 && writer != compiled)
			{
				CHECK(HasRawBarrier(graph, false, t.m_Index, static_cast<u32>(writer), toPass));
			}
		}

		for (const rg::FrameGraphAttachment& c : rg::GetRows(graph.m_PassColorAttachments, pass.m_ColorAttachments))
		{
			const i32 writer = lastTextureWriter[c.m_Texture.m_Index];

			if (c.m_Desc.m_KeepsContents && writer >= 0 && writer != compiled)
			{
				CHECK(HasRawBarrier(graph, false, c.m_Texture.m_Index, static_cast<u32>(writer), toPass));
			}
		}

		if (rg::IsValid(pass.m_ReadbackSource))
		{
			const i32 writer = lastTextureWriter[pass.m_ReadbackSource.m_Index];

			if (writer >= 0 && writer != compiled)
			{
				CHECK(HasRawBarrier(graph, false, pass.m_ReadbackSource.m_Index, static_cast<u32>(writer), toPass));
			}
		}

		for (const rg::FrameGraphBuffer b : rg::GetRows(graph.m_PassReadBuffers, pass.m_ReadBuffers))
		{
			const i32 writer = lastBufferWriter[b.m_Index];

			if (writer >= 0 && writer != compiled)
			{
				CHECK(HasRawBarrier(graph, true, b.m_Index, static_cast<u32>(writer), toPass));
			}
		}
	}

	// Checks read-after-write barrier coverage for every surviving pass against a linear timeline model.
	void CheckReadAfterWriteInvariants(const rg::FrameGraph& graph)
	{
		std::vector<i32> lastTextureWriter(graph.m_Textures.size(), -1);
		std::vector<i32> lastBufferWriter(graph.m_Buffers.size(), -1);

		for (const rg::FrameGraphPassRecord& pass : graph.m_Passes)
		{
			if (pass.m_IsCulled)
			{
				continue;
			}

			CheckPassReadAfterWrite(graph, pass, lastTextureWriter, lastBufferWriter);

			for (const rg::FrameGraphAttachment& c : rg::GetRows(graph.m_PassColorAttachments, pass.m_ColorAttachments))
			{
				lastTextureWriter[c.m_Texture.m_Index] = pass.m_CompiledPass;
			}

			for (const rg::FrameGraphBuffer b : rg::GetRows(graph.m_PassWriteBuffers, pass.m_WriteBuffers))
			{
				lastBufferWriter[b.m_Index] = pass.m_CompiledPass;
			}
		}
	}

	std::vector<i32> ComputeLastReaderCompiledPass(const rg::FrameGraph& graph)
	{
		std::vector<i32> lastReaderPass(graph.m_Textures.size(), -1);

		for (const rg::FrameGraphPassRecord& pass : graph.m_Passes)
		{
			if (pass.m_IsCulled)
			{
				continue;
			}

			for (const rg::FrameGraphTexture t : rg::GetRows(graph.m_PassSampledTextures, pass.m_SampledTextures))
			{
				lastReaderPass[t.m_Index] = std::max(lastReaderPass[t.m_Index], pass.m_CompiledPass);
			}

			for (const rg::FrameGraphAttachment& c : rg::GetRows(graph.m_PassColorAttachments, pass.m_ColorAttachments))
			{
				if (c.m_Desc.m_KeepsContents)
				{
					lastReaderPass[c.m_Texture.m_Index] = std::max(lastReaderPass[c.m_Texture.m_Index], pass.m_CompiledPass);
				}
			}

			if (rg::IsValid(pass.m_ReadbackSource))
			{
				lastReaderPass[pass.m_ReadbackSource.m_Index] =
					std::max(lastReaderPass[pass.m_ReadbackSource.m_Index], pass.m_CompiledPass);
			}
		}

		return lastReaderPass;
	}

	void CheckMergedGroupSync(const rg::FrameGraph& graph, const rg::FrameGraphCompiledPass& group)
	{
		const std::span<const u32> declared = rg::GetRows(graph.m_CompiledDeclaredPasses, group.m_DeclaredPasses);
		const std::span<const rg::FrameGraphTexture> groupSampled =
			rg::GetRows(graph.m_CompiledSampledTextures, group.m_SampledTextures);

		for (size_t a = 0; a < declared.size(); ++a)
		{
			const rg::FrameGraphPassRecord& passA = graph.m_Passes[declared[a]];

			for (const rg::FrameGraphTexture sampled : rg::GetRows(graph.m_PassSampledTextures, passA.m_SampledTextures))
			{
				CHECK(ContainsTexture(groupSampled, sampled));
			}

			for (size_t b = a + 1; b < declared.size(); ++b)
			{
				CHECK(!PassesHaveBufferHazard(graph, passA, graph.m_Passes[declared[b]]));
			}
		}
	}

	// Checks merged group sync, LOAD definedness, DONT_CARE store safety and readback lifetime invariants.
	void CheckMergeLoadStoreAndReadbackInvariants(const rg::FrameGraph& graph)
	{
		const i32 lastCompiledPass = static_cast<i32>(graph.m_CompiledPasses.size()) - 1;
		std::vector<bool> hasDefinedContent(graph.m_Textures.size(), false);

		for (size_t t = 0; t < graph.m_Textures.size(); ++t)
		{
			hasDefinedContent[t] = graph.m_Textures[t].m_IsImported && graph.m_Textures[t].m_HasContent;
		}

		const std::vector<i32> lastReaderPass = ComputeLastReaderCompiledPass(graph);

		for (u32 g = 0; g < graph.m_CompiledPasses.size(); ++g)
		{
			const rg::FrameGraphCompiledPass& group = graph.m_CompiledPasses[g];

			if (group.m_Type == rg::FrameGraphPassType::COPY && rg::IsValid(group.m_ReadbackSource))
			{
				CHECK(graph.m_Textures[group.m_ReadbackSource.m_Index].m_LastCompiledPass == lastCompiledPass);
			}

			if (group.m_Type != rg::FrameGraphPassType::RENDER)
			{
				continue;
			}

			CheckMergedGroupSync(graph, group);

			for (const rg::FrameGraphAttachmentPlan& attachment :
				 rg::GetRows(graph.m_CompiledColorAttachments, group.m_ColorAttachments))
			{
				const u32 texIndex = attachment.m_Texture.m_Index;

				if (attachment.m_LoadOp == rg::LoadOp::LOAD)
				{
					CHECK(hasDefinedContent[texIndex]);
				}

				const bool neededLater = graph.m_Textures[texIndex].m_IsOutput ||
					graph.m_Textures[texIndex].m_IsImported ||
					lastReaderPass[texIndex] > static_cast<i32>(g);

				if (neededLater)
				{
					CHECK(attachment.m_StoreOp == rg::StoreOp::STORE);
				}

				hasDefinedContent[texIndex] = attachment.m_StoreOp == rg::StoreOp::STORE;
			}
		}
	}

	void CheckAliasingPlanAndBarriers
	(
		const rg::FrameGraph& graph,
		const rg::FrameGraphPool& pool,
		const rg::FrameGraphAliasingPlan& plan,
		const std::vector<u64>& slotBytes,
		const std::vector<u64>& slotAlignments,
		const std::vector<rg::FrameGraphAliasBarrier>& barriers
	)
	{
		const size_t slotCount = pool.m_Slots.size();
		std::vector<i32> firstPass(slotCount, -1);
		std::vector<i32> lastPass(slotCount, -1);

		for (const rg::FrameGraphTextureRecord& record : graph.m_Textures)
		{
			if (record.m_PoolSlot < 0 || static_cast<size_t>(record.m_PoolSlot) >= slotCount || record.m_FirstCompiledPass < 0)
			{
				continue;
			}

			const size_t slot = static_cast<size_t>(record.m_PoolSlot);
			firstPass[slot] =
				firstPass[slot] < 0
					? record.m_FirstCompiledPass
					: std::min(firstPass[slot], record.m_FirstCompiledPass);

			lastPass[slot] = std::max(lastPass[slot], record.m_LastCompiledPass);
		}

		for (size_t a = 0; a < slotCount; ++a)
		{
			if (plan.m_IsPlaced[a] == 0)
			{
				continue;
			}

			CHECK(plan.m_Offsets[a] % slotAlignments[a] == 0);
			CHECK(plan.m_Offsets[a] + slotBytes[a] <= plan.m_TotalBytes);

			for (size_t b = a + 1; b < slotCount; ++b)
			{
				if (plan.m_IsPlaced[b] == 0)
				{
					continue;
				}

				const bool aliveTogether = firstPass[a] <= lastPass[b] && firstPass[b] <= lastPass[a];
				const bool bytesOverlap = plan.m_Offsets[a] < plan.m_Offsets[b] + slotBytes[b] &&
					plan.m_Offsets[b] < plan.m_Offsets[a] + slotBytes[a];

				CHECK(!(aliveTogether && bytesOverlap));
			}
		}

		const std::vector<rg::FrameGraphAliasBarrier> expectedBarriers = ComputeReferenceAliasBarriers(graph, plan, slotBytes);

		REQUIRE(barriers.size() == expectedBarriers.size());

		for (size_t i = 0; i < barriers.size(); ++i)
		{
			CHECK(barriers[i].m_CompiledPass == expectedBarriers[i].m_CompiledPass);
			CHECK(barriers[i].m_Before == expectedBarriers[i].m_Before);
			CHECK(barriers[i].m_After == expectedBarriers[i].m_After);
		}
	}

	std::vector<u32> CollectReadableIndices(const std::vector<bool>& hasData)
	{
		std::vector<u32> readable;

		for (u32 i = 0; i < hasData.size(); ++i)
		{
			if (hasData[i])
			{
				readable.push_back(i);
			}
		}

		return readable;
	}

	std::vector<u32> PickDistinctReads(std::mt19937& random, const std::vector<u32>& readable, u32 maxReads, u32 excludedIndex)
	{
		std::vector<u32> chosen;
		const u32 count = static_cast<u32>(random() % (maxReads + 1));

		for (u32 r = 0; r < count && !readable.empty(); ++r)
		{
			const u32 candidate = readable[static_cast<u32>(random() % readable.size())];
			const bool duplicate = std::find(chosen.begin(), chosen.end(), candidate) != chosen.end();

			if (candidate != excludedIndex && !duplicate)
			{
				chosen.push_back(candidate);
			}
		}

		return chosen;
	}

	void BuildRandomInvariantGraph(rg::FrameGraph& graph, u32 seed)
	{
		std::mt19937 random(seed);
		const auto pick = [&](u32 limit)
		{
			return static_cast<u32>(random() % limit);
		};

		rg::ResetFrameGraph(graph);
		std::vector<std::string> names;
		names.reserve(INVARIANT_NAME_CAPACITY);
		const auto nameOf = [&](const char* prefix, u32 index)
		{
			names.push_back(prefix + std::to_string(index));

			return names.back().c_str();
		};

		std::vector<rg::FrameGraphTexture> textures;
		std::vector<bool> textureHasData;
		const u32 importedCount = 1 + pick(INVARIANT_MAX_IMPORTED_TEXTURES);

		for (u32 i = 0; i < importedCount; ++i)
		{
			const bool hasContent = pick(2) == 0;
			textures.push_back(rg::ImportTexture(graph, MakeTextureDesc(nameOf("Imp", i)), hasContent, 10 + i));
			textureHasData.push_back(hasContent);

			if (i == 0 || pick(3) != 0)
			{
				rg::MarkOutput(graph, textures.back());
			}
		}

		std::vector<rg::FrameGraphBuffer> buffers;
		std::vector<bool> bufferHasData;
		const u32 bufferCount = 1 + pick(INVARIANT_MAX_IMPORTED_BUFFERS);

		for (u32 i = 0; i < bufferCount; ++i)
		{
			const bool hasContent = pick(2) == 0;
			buffers.push_back
			(
				rg::ImportBuffer(graph, { .m_DebugName = nameOf("Buf", i), .m_Size = DEFAULT_BUFFER_SIZE }, hasContent, 50 + i)
			);

			bufferHasData.push_back(hasContent);
		}

		const u32 passCount = 2 + pick(INVARIANT_MAX_PASSES);
		i32 previousRenderTarget = -1;

		for (u32 p = 0; p < passCount; ++p)
		{
			const std::vector<u32> readable = CollectReadableIndices(textureHasData);
			const u32 passChoice = pick(10);

			if (passChoice == 0 && !readable.empty())
			{
				const u32 target = readable[pick(static_cast<u32>(readable.size()))];
				rg::AddPass
				(
					graph,
					nameOf("Copy", p),
					[&](rg::FrameGraphPassBuilder& b)
					{
						rg::ReadbackTexture(b, textures[target]);
					},
					NoExecute
				);

				previousRenderTarget = -1;

				continue;
			}

			if (passChoice == 1)
			{
				const u32 writeBuf = pick(bufferCount);
				const bool readOtherBuf = bufferCount > 1 && pick(2) == 0;
				const u32 readBuf = (writeBuf + 1) % bufferCount;
				rg::AddPass
				(
					graph,
					nameOf("Compute", p),
					[&](rg::FrameGraphPassBuilder& b)
					{
						rg::SetPassType(b, rg::FrameGraphPassType::COMPUTE);
						rg::WriteBuffer(b, buffers[writeBuf]);

						if (readOtherBuf && bufferHasData[readBuf])
						{
							rg::ReadBuffer(b, buffers[readBuf]);
						}

						if (!readable.empty() && pick(2) == 0)
						{
							rg::SampleTexture(b, textures[readable[pick(static_cast<u32>(readable.size()))]]);
						}
					},
					NoExecute
				);

				bufferHasData[writeBuf] = true;
				previousRenderTarget = -1;

				continue;
			}

			const bool tryMerge = previousRenderTarget >= 0 && pick(3) == 0;
			const bool createTransient = !tryMerge && pick(2) == 0;
			const u32 writeIndex = tryMerge
				? static_cast<u32>(previousRenderTarget)
				: (createTransient ? static_cast<u32>(textures.size()) : pick(static_cast<u32>(textures.size())));

			const bool canLoad = writeIndex < textures.size() && textureHasData[writeIndex];
			const bool keepsContents = tryMerge || (canLoad && pick(2) == 0);
			const bool hasClear = !keepsContents && pick(2) == 0;
			const std::vector<u32> sampled = PickDistinctReads(random, readable, INVARIANT_MAX_READS, writeIndex);
			const u32 bufChoice = pick(4);
			const u32 chosenBuf = pick(bufferCount);

			rg::AddPass
			(
				graph,
				nameOf("Render", p),
				[&](rg::FrameGraphPassBuilder& b)
				{
					if (createTransient)
					{
						textures.push_back(rg::CreateTransientTexture(b, MakeTextureDesc(nameOf("Tr", p))));
						textureHasData.push_back(false);
					}

					for (const u32 s : sampled)
					{
						rg::SampleTexture(b, textures[s]);
					}

					if (bufChoice == 1 && bufferHasData[chosenBuf])
					{
						rg::ReadBuffer(b, buffers[chosenBuf]);
					}
					else if (bufChoice == 2)
					{
						rg::WriteBuffer(b, buffers[chosenBuf]);
					}

					rg::WriteColorAttachment
					(
						b,
						textures[writeIndex],
						{
							.m_KeepsContents = keepsContents,
							.m_HasClear = hasClear,
						}
					);
				},
				NoExecute
			);

			textureHasData[writeIndex] = true;

			if (bufChoice == 2)
			{
				bufferHasData[chosenBuf] = true;
			}

			previousRenderTarget = static_cast<i32>(writeIndex);
		}
	}

	struct CombinedPassSpec
	{
		u32 m_Write = 0;
		std::vector<u32> m_Reads;
		bool m_IsReadback = false;
		u32 m_ReadbackTarget = 0;
	};

	struct CombinedGraphModel
	{
		std::vector<rg::FrameGraphTexture> m_Textures;
		std::vector<bool> m_IsOutput;
		std::vector<bool> m_IsTransient;
		std::vector<CombinedPassSpec> m_Specs;
	};

	CombinedGraphModel BuildRandomCombinedGraph(rg::FrameGraph& graph, u32 seed)
	{
		std::mt19937 random(seed);
		const auto pick = [&](u32 limit)
		{
			return static_cast<u32>(random() % limit);
		};

		rg::ResetFrameGraph(graph);
		std::vector<std::string> names;
		names.reserve(COMBINED_NAME_CAPACITY);
		const auto nameOf = [&](const char* prefix, u32 index)
		{
			names.push_back(prefix + std::to_string(index));

			return names.back().c_str();
		};

		CombinedGraphModel model;
		std::vector<bool> hasData;
		const u32 importedCount = 1 + pick(COMBINED_MAX_IMPORTED);

		for (u32 i = 0; i < importedCount; ++i)
		{
			const rg::TextureFormat format = PickTextureFormat(pick(COMBINED_FORMAT_COUNT));
			const bool hasContent = pick(2) == 0;
			model.m_Textures.push_back(rg::ImportTexture(graph, MakeTextureDesc(nameOf("Imp", i), format), hasContent, 100 + i)
			);

			const bool markedOutput = pick(3) != 0;

			if (markedOutput)
			{
				rg::MarkOutput(graph, model.m_Textures.back());
			}

			model.m_IsOutput.push_back(markedOutput);
			model.m_IsTransient.push_back(false);
			hasData.push_back(hasContent);
		}

		const u32 passCount = 2 + pick(COMBINED_MAX_PASSES);

		for (u32 p = 0; p < passCount; ++p)
		{
			const std::vector<u32> readable = CollectReadableIndices(hasData);
			CombinedPassSpec spec;

			if (pick(8) == 0 && !readable.empty())
			{
				spec.m_IsReadback = true;
				spec.m_ReadbackTarget = readable[pick(static_cast<u32>(readable.size()))];
				rg::AddPass
				(
					graph,
					nameOf("Readback", p),
					[&](rg::FrameGraphPassBuilder& b)
					{
						rg::ReadbackTexture(b, model.m_Textures[spec.m_ReadbackTarget]);
					},
					NoExecute
				);

				model.m_Specs.push_back(spec);

				continue;
			}

			const bool isNewTransient = pick(2) == 0;
			spec.m_Write =
				isNewTransient
					? static_cast<u32>(model.m_Textures.size())
					: pick(static_cast<u32>(model.m_Textures.size()));

			spec.m_Reads = PickDistinctReads(random, readable, COMBINED_MAX_READS, spec.m_Write);
			const rg::TextureFormat format = PickTextureFormat(pick(COMBINED_FORMAT_COUNT));
			const bool markTransientOutput = isNewTransient && pick(6) == 0;

			rg::AddPass
			(
				graph,
				nameOf("Pass", p),
				[&](rg::FrameGraphPassBuilder& b)
				{
					for (const u32 r : spec.m_Reads)
					{
						rg::SampleTexture(b, model.m_Textures[r]);
					}

					if (isNewTransient)
					{
						model.m_Textures.push_back(rg::CreateTransientTexture(b, MakeTextureDesc(nameOf("Tr", p), format)));

						model.m_IsOutput.push_back(markTransientOutput);
						model.m_IsTransient.push_back(true);
						hasData.push_back(false);

						if (markTransientOutput)
						{
							rg::MarkOutput(graph, model.m_Textures.back());
						}
					}

					rg::WriteColorAttachment(b, model.m_Textures[spec.m_Write], { .m_HasClear = true });
				},
				NoExecute
			);

			hasData[spec.m_Write] = true;
			model.m_Specs.push_back(spec);
		}

		return model;
	}

	u32 CheckCombinedCullingAndLifetimes(const rg::FrameGraph& graph, const CombinedGraphModel& model)
	{
		const u32 passCount = static_cast<u32>(model.m_Specs.size());
		std::vector<bool> wanted(model.m_Textures.size(), false);
		std::vector<bool> live(passCount, false);
		u32 expectedCulled = 0;

		for (u32 p = passCount; p-- > 0;)
		{
			const CombinedPassSpec& spec = model.m_Specs[p];

			if (spec.m_IsReadback)
			{
				live[p] = true;
				wanted[spec.m_ReadbackTarget] = true;

				continue;
			}

			live[p] = model.m_IsOutput[spec.m_Write] || wanted[spec.m_Write];

			if (!live[p])
			{
				++expectedCulled;

				continue;
			}

			for (const u32 r : spec.m_Reads)
			{
				wanted[r] = true;
			}
		}

		CHECK(graph.m_Stats.m_CulledPassCount == expectedCulled);

		for (u32 p = 0; p < passCount; ++p)
		{
			CHECK(graph.m_Passes[p].m_IsCulled == !live[p]);
		}

		const i32 lastCompiledPass = static_cast<i32>(graph.m_CompiledPasses.size()) - 1;

		for (size_t t = 0; t < model.m_Textures.size(); ++t)
		{
			const rg::FrameGraphTextureRecord& record = graph.m_Textures[model.m_Textures[t].m_Index];

			if (record.m_IsOutput && record.m_FirstCompiledPass >= 0)
			{
				CHECK(record.m_LastCompiledPass == lastCompiledPass);
			}
		}

		for (size_t a = 0; a < model.m_Textures.size(); ++a)
		{
			const rg::FrameGraphTextureRecord& recA = graph.m_Textures[model.m_Textures[a].m_Index];

			if (!model.m_IsTransient[a] || recA.m_PoolSlot < 0)
			{
				continue;
			}

			for (size_t b = a + 1; b < model.m_Textures.size(); ++b)
			{
				const rg::FrameGraphTextureRecord& recB = graph.m_Textures[model.m_Textures[b].m_Index];

				if (model.m_IsTransient[b] && recB.m_PoolSlot == recA.m_PoolSlot)
				{
					const bool disjoint = recA.m_LastCompiledPass < recB.m_FirstCompiledPass ||
						recB.m_LastCompiledPass < recA.m_FirstCompiledPass;

					CHECK(disjoint);
				}
			}
		}

		return expectedCulled;
	}
} // namespace

// Prefix-max overlap pruning in PlanAliasingBarriers must match the full-scan reference across partial overlaps,
// multi-owner chains, same-slot reuse and large disjoint slot sets, while reusing scratch cleanly.
TEST_CASE("PlanAliasingBarriersPrefixScanMatchesBruteForceAndReusesScratch")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture output = rg::ImportTexture(graph, MakeTextureDesc("Output"), false, 1);
	rg::MarkOutput(graph, output);
	rg::FrameGraphTexture bigEarly;
	rg::FrameGraphTexture smallFirst;
	rg::FrameGraphTexture smallSecond;
	rg::FrameGraphTexture reusedSameSlot;
	rg::FrameGraphTexture disjointTail;

	rg::AddPass
	(
		graph,
		"WriteBig",
		[&](rg::FrameGraphPassBuilder& b)
		{
			bigEarly = rg::CreateTransientTexture(b, MakeTextureDesc("Big", rg::TextureFormat::RGBA16F));
			rg::WriteColorAttachment(b, bigEarly, { .m_HasClear = true });
		},
		NoExecute
	);

	rg::AddPass
	(
		graph,
		"ReadBig",
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SampleTexture(b, bigEarly);
			rg::WriteColorAttachment(b, output, { .m_HasClear = true });
		},
		NoExecute
	);

	rg::AddPass
	(
		graph,
		"WritePair",
		[&](rg::FrameGraphPassBuilder& b)
		{
			smallFirst = rg::CreateTransientTexture(b, MakeTextureDesc("SmallA", rg::TextureFormat::RGBA8));
			smallSecond = rg::CreateTransientTexture(b, MakeTextureDesc("SmallB", rg::TextureFormat::R32F));
			rg::WriteColorAttachment(b, smallFirst, { .m_HasClear = true });
			rg::WriteColorAttachment(b, smallSecond, { .m_HasClear = true });
		},
		NoExecute
	);

	rg::AddPass
	(
		graph,
		"ReadPair",
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SetPassType(b, rg::FrameGraphPassType::COMPUTE);
			rg::SampleTexture(b, smallFirst);
			rg::SampleTexture(b, smallSecond);
			rg::MarkSideEffect(b);
		},
		NoExecute
	);

	rg::AddPass
	(
		graph,
		"WriteReuse",
		[&](rg::FrameGraphPassBuilder& b)
		{
			reusedSameSlot = rg::CreateTransientTexture(b, MakeTextureDesc("Reused", rg::TextureFormat::RGBA8));
			disjointTail = rg::CreateTransientTexture(b, MakeTextureDesc("Tail", rg::TextureFormat::RGBA16F));
			rg::WriteColorAttachment(b, reusedSameSlot, { .m_HasClear = true });
			rg::WriteColorAttachment(b, disjointTail, { .m_HasClear = true });
		},
		NoExecute
	);

	rg::AddPass
	(
		graph,
		"ReadReuse",
		[&](rg::FrameGraphPassBuilder& b)
		{
			rg::SampleTexture(b, reusedSameSlot);
			rg::SampleTexture(b, disjointTail);
			rg::WriteColorAttachment(b, output, {});
		},
		NoExecute
	);

	REQUIRE(rg::CompileFrameGraph(graph, pool));
	std::vector<u64> slotBytes(pool.m_Slots.size(), 0);
	std::vector<u64> slotAlignments(pool.m_Slots.size(), ALIAS_ALIGNMENT);

	for (size_t s = 0; s < pool.m_Slots.size(); ++s)
	{
		slotBytes[s] = FormatBytes(pool.m_Slots[s].m_Desc.m_Format);
	}

	rg::FrameGraphAliasingPlan plan;
	rg::FrameGraphAliasingScratch scratch;
	rg::PlanAliasing(graph, slotBytes, slotAlignments, plan, scratch);

	std::vector<rg::FrameGraphAliasBarrier> firstRun;
	std::vector<rg::FrameGraphAliasBarrier> secondRun;
	rg::PlanAliasingBarriers(graph, plan, slotBytes, scratch, firstRun);
	rg::PlanAliasingBarriers(graph, plan, slotBytes, scratch, secondRun);

	CHECK(!scratch.m_PlacedMaxEnd.empty());
	REQUIRE(firstRun.size() == secondRun.size());

	for (size_t i = 0; i < firstRun.size(); ++i)
	{
		CHECK(firstRun[i].m_CompiledPass == secondRun[i].m_CompiledPass);
		CHECK(firstRun[i].m_Before == secondRun[i].m_Before);
		CHECK(firstRun[i].m_After == secondRun[i].m_After);
	}

	CheckAliasingPlanAndBarriers(graph, pool, plan, slotBytes, slotAlignments, firstRun);

	// Disjoint slots alive together: prefix-max binary search skips all earlier non-overlapping slots.
	rg::FrameGraph disjointGraph;
	rg::FrameGraphPool disjointPool;
	rg::ResetFrameGraph(disjointGraph);
	const rg::FrameGraphTexture disjointOut = rg::ImportTexture(disjointGraph, MakeTextureDesc("Out"), false, 2);
	rg::MarkOutput(disjointGraph, disjointOut);
	std::vector<rg::FrameGraphTexture> textures(DISJOINT_SLOT_COUNT);

	for (u32 i = 0; i < DISJOINT_SLOT_COUNT; ++i)
	{
		rg::AddPass
		(
			disjointGraph,
			"Write",
			[&, i](rg::FrameGraphPassBuilder& b)
			{
				textures[i] = rg::CreateTransientTexture(b, MakeTextureDesc("T"));
				rg::WriteColorAttachment(b, textures[i], { .m_HasClear = true });
			},
			NoExecute
		);
	}

	rg::AddPass
	(
		disjointGraph,
		"ConsumeAll",
		[&](rg::FrameGraphPassBuilder& b)
		{
			for (const rg::FrameGraphTexture t : textures)
			{
				rg::SampleTexture(b, t);
			}

			rg::WriteColorAttachment(b, disjointOut, { .m_HasClear = true });
		},
		NoExecute
	);

	REQUIRE(rg::CompileFrameGraph(disjointGraph, disjointPool));
	const std::vector<u64> disjointBytes(disjointPool.m_Slots.size(), RGBA8_BYTES);
	const std::vector<u64> disjointAlign(disjointPool.m_Slots.size(), ALIAS_ALIGNMENT);
	rg::PlanAliasing(disjointGraph, disjointBytes, disjointAlign, plan, scratch);
	rg::PlanAliasingBarriers(disjointGraph, plan, disjointBytes, scratch, firstRun);
	CHECK(firstRun.empty());
	CHECK(scratch.m_PlacedMaxEnd.size() == DISJOINT_SLOT_COUNT);
}

// Reference-model property tests over random graphs: RAW barrier coverage, merged-group sync preservation,
// defined LOAD attachments, DONT_CARE store safety and readback lifetimes to frame end.
TEST_CASE("RandomGraphsHoldStateAndMergeInvariantsAgainstReference")
{
	u32 totalMergedPasses = 0;
	u32 totalReadbackPasses = 0;

	for (u32 graphIndex = 0; graphIndex < INVARIANT_GRAPH_COUNT; ++graphIndex)
	{
		INFO("invariant graph ", graphIndex);
		rg::FrameGraph graph;
		rg::FrameGraphPool pool;
		BuildRandomInvariantGraph(graph, INVARIANT_GRAPH_SEED + graphIndex);
		REQUIRE(rg::CompileFrameGraph(graph, pool));
		totalMergedPasses += graph.m_Stats.m_MergedPassCount;
		totalReadbackPasses += graph.m_Stats.m_CopyPassCount;
		CheckReadAfterWriteInvariants(graph);
		CheckMergeLoadStoreAndReadbackInvariants(graph);
	}

	CHECK(totalMergedPasses > 0);
	CHECK(totalReadbackPasses > 0);
}

// Combined random graphs exercising multiple writers, culling, imported resources, output lifetimes,
// pool slot reuse, and cross-slot memory aliasing with handoff barriers across multiple texture formats.
TEST_CASE("RandomGraphsCombineWritersCullingImportsOutputsAndAliasing")
{
	u32 totalCulledPasses = 0;
	u32 totalAliasedGraphs = 0;
	u32 totalAliasBarriers = 0;

	for (u32 graphIndex = 0; graphIndex < COMBINED_GRAPH_COUNT; ++graphIndex)
	{
		INFO("combined graph ", graphIndex);
		rg::FrameGraph graph;
		rg::FrameGraphPool pool;
		const CombinedGraphModel model = BuildRandomCombinedGraph(graph, COMBINED_GRAPH_SEED + graphIndex);
		REQUIRE(rg::CompileFrameGraph(graph, pool));
		totalCulledPasses += CheckCombinedCullingAndLifetimes(graph, model);

		std::vector<u64> slotBytes(pool.m_Slots.size(), 0);
		std::vector<u64> slotAlignments(pool.m_Slots.size(), ALIAS_ALIGNMENT);

		for (size_t s = 0; s < pool.m_Slots.size(); ++s)
		{
			slotBytes[s] = FormatBytes(pool.m_Slots[s].m_Desc.m_Format);
		}

		const rg::FrameGraphAliasingPlan plan = rg::PlanAliasing(graph, slotBytes, slotAlignments);
		std::vector<rg::FrameGraphAliasBarrier> barriers;
		rg::PlanAliasingBarriers(graph, plan, slotBytes, barriers);

		if (plan.m_TotalBytes < plan.m_UnaliasedBytes)
		{
			++totalAliasedGraphs;
		}

		totalAliasBarriers += static_cast<u32>(barriers.size());
		CheckAliasingPlanAndBarriers(graph, pool, plan, slotBytes, slotAlignments, barriers);
	}

	CHECK(totalCulledPasses > 0);
	CHECK(totalAliasedGraphs > 0);
	CHECK(totalAliasBarriers > 0);
}
