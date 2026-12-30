// Source/Render/FrameGraph/FrameGraphExecutor.cpp
// Frame graph execution on the Device command API (native Vulkan or SDL GPU).

#include "FrameGraphExecutor.h"

#include <algorithm>
#include <span>

#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{

	// Marks the pool slot of `texture` as needing memory (an invalid or unknown handle marks nothing).
	void MarkSlotNeedingMemory
	(
		const render::FrameGraph& graph,
		size_t slotCount,
		std::vector<u8>& needsMemory,
		render::FrameGraphTexture texture
	)
	{
		const bool isValidTexture = render::IsValid(texture);
		const bool isKnownTexture = texture.m_Index < graph.m_Textures.size();

		if (!isValidTexture || !isKnownTexture)
		{
			return;
		}

		const i32 slot = graph.m_Textures[texture.m_Index].m_PoolSlot;

		if (slot >= 0 && static_cast<size_t>(slot) < slotCount)
		{
			needsMemory[static_cast<size_t>(slot)] = 1;
		}
	}

	void MarkTextureRows
	(
		const render::FrameGraph& graph,
		size_t slotCount,
		std::vector<u8>& needsMemory,
		std::span<const render::FrameGraphTexture> textures
	)
	{
		for (const render::FrameGraphTexture texture : textures)
		{
			MarkSlotNeedingMemory(graph, slotCount, needsMemory, texture);
		}
	}

	// The textures a declared pass samples, reads from or writes as storage.
	void MarkPassTextures
	(
		const render::FrameGraph& graph,
		size_t slotCount,
		std::vector<u8>& needsMemory,
		const render::FrameGraphPassRecord& pass
	)
	{
		MarkTextureRows(graph, slotCount, needsMemory, render::GetRows(graph.m_PassSampledTextures, pass.m_SampledTextures));

		MarkTextureRows
		(
			graph,
			slotCount,
			needsMemory,
			render::GetRows(graph.m_PassStorageReadTextures, pass.m_StorageReadTextures)
		);

		MarkTextureRows
		(
			graph,
			slotCount,
			needsMemory,
			render::GetRows(graph.m_PassStorageWriteTextures, pass.m_StorageWriteTextures)
		);
	}

	// The textures a compiled pass reads back, samples, or loads, stores or resolves as attachments.
	void MarkGroupTextures
	(
		const render::FrameGraph& graph,
		size_t slotCount,
		std::vector<u8>& needsMemory,
		const render::FrameGraphCompiledPass& group
	)
	{
		MarkSlotNeedingMemory(graph, slotCount, needsMemory, group.m_ReadbackSource);

		MarkTextureRows
		(
			graph,
			slotCount,
			needsMemory,
			render::GetRows(graph.m_CompiledSampledTextures, group.m_SampledTextures)
		);

		for (const render::FrameGraphAttachmentPlan& attachment :
			 render::GetRows(graph.m_CompiledColorAttachments, group.m_ColorAttachments))
		{
			if (attachment.m_LoadOp == render::LoadOp::LOAD ||
				attachment.m_StoreOp == render::StoreOp::STORE)
			{
				MarkSlotNeedingMemory(graph, slotCount, needsMemory, attachment.m_Texture);
			}

			// the resolve writes it to memory (an invalid handle marks nothing)
			MarkSlotNeedingMemory(graph, slotCount, needsMemory, attachment.m_ResolveTarget);
		}

		if (group.m_HasDepth &&
			(group.m_DepthAttachment.m_LoadOp == render::LoadOp::LOAD ||
				group.m_DepthAttachment.m_StoreOp == render::StoreOp::STORE))
		{
			MarkSlotNeedingMemory(graph, slotCount, needsMemory, group.m_DepthAttachment.m_Texture);
		}

		if (group.m_HasDepth)
		{
			// the depth resolve writes it to memory (invalid: nothing)
			MarkSlotNeedingMemory(graph, slotCount, needsMemory, group.m_DepthAttachment.m_ResolveTarget);
		}
	}

	// Pool slots whose contents must exist in memory this frame: loaded, stored, sampled or read back; the rest are transient.
	void FindSlotsNeedingMemory(const render::FrameGraph& graph, size_t slotCount, std::vector<u8>& needsMemory)
	{
		needsMemory.assign(slotCount, 0);

		for (const render::FrameGraphCompiledPass& group : graph.m_CompiledPasses)
		{
			for (const u32 passIndex : render::GetRows(graph.m_CompiledDeclaredPasses, group.m_DeclaredPasses))
			{
				MarkPassTextures(graph, slotCount, needsMemory, graph.m_Passes[passIndex]);
			}

			MarkGroupTextures(graph, slotCount, needsMemory, group);
		}
	}

	constexpr u64 NOT_IN_BLOCK = ~0ull;
	// an aliasing block is reused while it is at most this many times what the frame's plan needs
	constexpr u64 BLOCK_REUSE_MAXIMUM_RATIO = 2;

	// Whether a pool texture made for `have` serves a slot that now wants `want` (names do not count).
	bool IsSameSlotTexture(const render::FrameGraphTextureDesc& have, const render::FrameGraphTextureDesc& want)
	{
		return have.m_Width == want.m_Width &&
			have.m_Height == want.m_Height &&
			have.m_Format == want.m_Format &&
			have.m_SampleCount == want.m_SampleCount &&
			have.m_IsComputeWritable == want.m_IsComputeWritable;
	}

	render::TextureHandle FindGPUTexture
	(
		const render::FrameGraph& graph,
		const render::FrameGraphGPUPool& gpuPool,
		render::FrameGraphTexture texture
	)
	{
		const render::FrameGraphTextureRecord& record = graph.m_Textures[texture.m_Index];

		if (record.m_IsImported)
		{
			return render::UnpackTextureHandle(record.m_ExternalHandle);
		}

		return record.m_PoolSlot >= 0
			? gpuPool.m_Textures[static_cast<size_t>(record.m_PoolSlot)]
			: render::TextureHandle{};
	}

	// Sizes the texture of every pool slot that takes real memory this frame into the scratch (bytes, alignments, descs).
	// Returns the memory types all of them can live in.
	u32 MeasureSlots
	(
		const render::FrameGraph& graph,
		render::FrameGraphPool& pool,
		render::FrameGraphGPUPool& gpuPool,
		render::Device& device,
		const std::vector<u8>& needsMemory
	)
	{
		const size_t slotCount = pool.m_Slots.size();
		render::FrameGraphExecutorScratch& scratch = gpuPool.m_Scratch;
		std::vector<u64>& bytes = scratch.m_SlotBytes;
		std::vector<u64>& alignments = scratch.m_SlotAlignments;
		std::vector<render::TextureDesc>& descs = scratch.m_SlotDescs;
		bytes.assign(slotCount, 0);
		alignments.assign(slotCount, 1);
		descs.assign(slotCount, render::TextureDesc{});
		u32 memoryTypeBits = ~0u;

		for (size_t slotIndex = 0; slotIndex < slotCount; ++slotIndex)
		{
			const render::FrameGraphPoolSlot& slot = pool.m_Slots[slotIndex];
			const bool hasTransientTier = render::HasTier(device.m_Capabilities, render::DEVICE_TIER_TRANSIENT);
			const bool isLazy = needsMemory[slotIndex] == 0 && hasTransientTier;

			if (!slot.m_IsAlive || slot.m_UseCountThisFrame == 0 || isLazy)
			{
				continue; // unused, or lazily allocated (no real memory to share)
			}

			descs[slotIndex] = render::MakeSlotTextureDesc("FrameGraphAliased", slot.m_Desc, false);
			const render::TextureMemoryRequirements requirements =
				render::GetTextureMemoryRequirements(device, descs[slotIndex]);

			bytes[slotIndex] = requirements.m_Size;
			alignments[slotIndex] = requirements.m_Alignment;
			memoryTypeBits &= requirements.m_MemoryTypeBits;
		}

		render::PlanAliasing(graph, bytes, alignments, scratch.m_AliasingPlan, scratch.m_AliasingScratch);

		return memoryTypeBits;
	}

	// Whether the block and the textures placed in it already match the new plan, so nothing is rebuilt.
	bool IsPlacementUnchanged
	(
		const render::FrameGraphPool& pool,
		const render::FrameGraphGPUPool& gpuPool,
		const render::FrameGraphAliasingPlan& plan,
		const std::vector<u64>& offsets
	)
	{
		const bool hasEnoughOffsets = gpuPool.m_BlockOffsets.size() >= offsets.size();
		const bool isBlockBigEnough = gpuPool.m_Block.m_Size >= plan.m_TotalBytes;
		bool isSame = hasEnoughOffsets && isBlockBigEnough;

		for (size_t slotIndex = 0; slotIndex < offsets.size() && isSame; ++slotIndex)
		{
			const render::FrameGraphTextureDesc& have = gpuPool.m_Descs[slotIndex];
			const render::FrameGraphTextureDesc& want = pool.m_Slots[slotIndex].m_Desc;
			isSame = offsets[slotIndex] == NOT_IN_BLOCK ||
				(offsets[slotIndex] == gpuPool.m_BlockOffsets[slotIndex] &&
					IsSameSlotTexture(have, want) &&
					!core::IsNullHandle(gpuPool.m_Textures[slotIndex]));
		}

		return isSame;
	}

	// Replaces only textures whose placement or description changed; unused slots keep their textures for later frames.
	bool CreatePlacedTextures
	(
		const render::FrameGraphPool& pool,
		render::FrameGraphGPUPool& gpuPool,
		render::Device& device,
		const std::vector<u64>& offsets,
		std::vector<render::TextureDesc>& descs
	)
	{
		for (size_t slotIndex = 0; slotIndex < offsets.size(); ++slotIndex)
		{
			if (offsets[slotIndex] == NOT_IN_BLOCK)
			{
				continue;
			}

			const bool isSameTexture = IsSameSlotTexture(gpuPool.m_Descs[slotIndex], pool.m_Slots[slotIndex].m_Desc);
			const bool hasTexture = !core::IsNullHandle(gpuPool.m_Textures[slotIndex]);

			if (gpuPool.m_BlockOffsets[slotIndex] == offsets[slotIndex] && isSameTexture && hasTexture)
			{
				continue;
			}

			render::DestroyTexture(device, gpuPool.m_Textures[slotIndex]);
			gpuPool.m_Textures[slotIndex] = {};
			gpuPool.m_BlockOffsets[slotIndex] = NOT_IN_BLOCK;
			gpuPool.m_DebugNames[slotIndex] = std::string("FrameGraphAliased") + std::to_string(slotIndex);

			descs[slotIndex].m_DebugName = gpuPool.m_DebugNames[slotIndex].c_str();
			gpuPool.m_Textures[slotIndex] =
				render::CreateAliasedTexture(device, descs[slotIndex], gpuPool.m_Block, offsets[slotIndex]);

			if (core::IsNullHandle(gpuPool.m_Textures[slotIndex]))
			{
				return false;
			}

			gpuPool.m_Descs[slotIndex] = pool.m_Slots[slotIndex].m_Desc;
			gpuPool.m_IsTransient[slotIndex] = 0;
			gpuPool.m_BlockOffsets[slotIndex] = offsets[slotIndex];
		}

		return true;
	}

	// Whether the current aliasing block can hold the plan. A block far larger than the plan needs is rebuilt, so a window
	// made smaller gives its memory back.
	bool CanReusePlacedBlock
	(
		const render::Device& device,
		const render::FrameGraphGPUPool& gpuPool,
		const render::FrameGraphAliasingPlan& plan,
		u32 memoryTypeBits
	)
	{
		if (plan.m_TotalBytes == 0)
		{
			return true;
		}

		const bool isOversized = gpuPool.m_Block.m_Size / BLOCK_REUSE_MAXIMUM_RATIO > plan.m_TotalBytes;

		if (isOversized)
		{
			return false;
		}

		return render::CanReuseAliasingBlock(device, gpuPool.m_Block, plan.m_TotalBytes, memoryTypeBits);
	}

	// Places every pool slot that needs memory this frame in one aliasing block (PlanAliasing). The textures and the block are
	// rebuilt only when the block no longer fits; within a compatible block only changed slots are replaced.
	bool PlaceAliasedSlots
	(
		const render::FrameGraph& graph,
		render::FrameGraphPool& pool,
		render::FrameGraphGPUPool& gpuPool,
		render::Device& device,
		const std::vector<u8>& needsMemory
	)
	{
		const size_t slotCount = pool.m_Slots.size();
		render::FrameGraphExecutorScratch& scratch = gpuPool.m_Scratch;
		const u32 memoryTypeBits = MeasureSlots(graph, pool, gpuPool, device, needsMemory);

		const render::FrameGraphAliasingPlan& plan = scratch.m_AliasingPlan;
		std::vector<u64>& offsets = scratch.m_SlotOffsets;
		offsets.assign(slotCount, NOT_IN_BLOCK);

		for (size_t slotIndex = 0; slotIndex < slotCount; ++slotIndex)
		{
			offsets[slotIndex] = plan.m_IsPlaced[slotIndex] ? plan.m_Offsets[slotIndex] : NOT_IN_BLOCK;
		}

		if (IsPlacementUnchanged(pool, gpuPool, plan, offsets))
		{
			gpuPool.m_UnaliasedBytes = plan.m_UnaliasedBytes;

			return true;
		}

		if (CanReusePlacedBlock(device, gpuPool, plan, memoryTypeBits))
		{
			gpuPool.m_BlockOffsets.resize(slotCount, NOT_IN_BLOCK);
			gpuPool.m_AliasedBytes = plan.m_TotalBytes;
			gpuPool.m_UnaliasedBytes = plan.m_UnaliasedBytes;

			return CreatePlacedTextures(pool, gpuPool, device, offsets, scratch.m_SlotDescs);
		}

		// Rebuild: drop the textures placed in the old block and every texture of a slot that moves into the new one.
		for (size_t slotIndex = 0; slotIndex < slotCount; ++slotIndex)
		{
			const bool isInBlockRange = slotIndex < gpuPool.m_BlockOffsets.size();
			const bool wasPlaced = isInBlockRange && gpuPool.m_BlockOffsets[slotIndex] != NOT_IN_BLOCK;

			if (wasPlaced || offsets[slotIndex] != NOT_IN_BLOCK)
			{
				render::DestroyTexture(device, gpuPool.m_Textures[slotIndex]);
				gpuPool.m_Textures[slotIndex] = {};
				gpuPool.m_Descs[slotIndex] = {};
			}
		}

		render::DestroyAliasingBlock(device, gpuPool.m_Block);
		gpuPool.m_BlockOffsets.assign(slotCount, NOT_IN_BLOCK);
		gpuPool.m_AliasedBytes = 0;
		gpuPool.m_UnaliasedBytes = 0;

		u64 blockAlignment = 1;

		for (const u64 alignment : scratch.m_SlotAlignments)
		{
			blockAlignment = std::max(blockAlignment, alignment);
		}

		if (!render::CreateAliasingBlock(device, plan.m_TotalBytes, blockAlignment, memoryTypeBits, gpuPool.m_Block))
		{
			CORE_LOG_ERROR("render: aliasing block of %llu bytes failed", static_cast<unsigned long long>(plan.m_TotalBytes));

			return false;
		}

		if (!CreatePlacedTextures(pool, gpuPool, device, offsets, scratch.m_SlotDescs))
		{
			gpuPool.m_AliasedBytes = gpuPool.m_Block.m_Size;

			return false;
		}

		gpuPool.m_AliasedBytes = plan.m_TotalBytes;
		gpuPool.m_UnaliasedBytes = plan.m_UnaliasedBytes;

		return true;
	}

	// Calls the execute function of declared pass `passIndex` (a pass without one records nothing).
	void RunPassExecute(const render::FrameGraph& graph, const render::FrameGraphGPUPool& gpuPool, u32 passIndex)
	{
		const render::FrameGraphPassRecord& pass = graph.m_Passes[passIndex];

		if (pass.m_Execute == nullptr)
		{
			return;
		}

		const render::FrameGraphPassContext passContext =
		{
			.m_Graph = &graph,
			.m_PassIndex = passIndex,
			.m_GpuPool = &gpuPool,
		};

		pass.m_Execute(passContext, pass.m_ExecuteData);
	}

	// Resolves one FrameGraphTransition row into a device ResourceTransition.
	static render::ResourceTransition ResolveTransitionRow
	(
		const render::FrameGraph& graph,
		const render::FrameGraphGPUPool& gpuPool,
		const render::FrameGraphTransition& transition
	)
	{
		render::ResourceTransition resolved =
		{
			.m_Texture = {},
			.m_Buffer = {},
			.m_Before = transition.m_Before,
			.m_After = transition.m_After,
		};

		if (transition.m_IsBuffer)
		{
			resolved.m_Buffer = render::UnpackBufferHandle(graph.m_Buffers[transition.m_Resource].m_ExternalHandle);
		}
		else
		{
			resolved.m_Texture = FindGPUTexture(graph, gpuPool, { .m_Index = transition.m_Resource });
		}

		return resolved;
	}

	// Records the planned transitions in rows [first, first + count) (Device::RecordTransitions), with the graph's resource
	// indices resolved to this frame's device handles, plus an optional physical-aliasing memory barrier. It is called for
	// every compiled pass, also one with no rows: the call tells the device that the plan has no barrier for that pass.
	void RecordPlannedTransitions
	(
		const render::FrameGraph& graph,
		const render::FrameGraphGPUPool& gpuPool,
		render::Device& device,
		u32 first,
		u32 count,
		std::vector<render::ResourceTransition>& scratch,
		const render::FrameGraphAliasBarrier* aliasBarrier = nullptr
	)
	{
		scratch.clear();

		if (aliasBarrier != nullptr)
		{
			scratch.push_back
			(
				{
					.m_Texture = {},
					.m_Buffer = {},
					.m_Before = aliasBarrier->m_Before,
					.m_After = aliasBarrier->m_After,
				}
			);
		}

		for (u32 row = first; row < first + count && row < graph.m_Transitions.size(); ++row)
		{
			scratch.push_back(ResolveTransitionRow(graph, gpuPool, graph.m_Transitions[row]));
		}

		render::RecordTransitions(device, scratch.data(), static_cast<u32>(scratch.size()));
	}
} // namespace

namespace render
{
	// The device texture of a pool slot. Depth is sampled (the Hi-Z build reads it) and a texture the graph declared
	// compute-writable (FrameGraphTextureDesc::m_IsComputeWritable, the Hi-Z levels) is a compute storage texture, both unless
	// the slot is transient: lazily allocated memory allows attachment usage only. A multisampled slot is an attachment only on
	// every backend (compile refuses any other use of it).
	TextureDesc MakeSlotTextureDesc(const char* debugName, const FrameGraphTextureDesc& want, bool isTransient)
	{
		const bool isSingleSample = want.m_SampleCount == SINGLE_SAMPLE;

		const bool isSampledDepth = IsDepthFormat(want.m_Format) && !isTransient && isSingleSample;

		return
		{
			.m_DebugName = debugName,
			.m_Width = want.m_Width,
			.m_Height = want.m_Height,
			.m_Format = want.m_Format,
			.m_IsSampledDepth = isSampledDepth,
			.m_IsComputeWritable = want.m_IsComputeWritable && !isTransient && isSingleSample, // declared, not inferred
			.m_IsTransient = isTransient,
			.m_SampleCount = want.m_SampleCount,
		};
	}

	u64 PackTextureHandle(render::TextureHandle handle)
	{
		return (static_cast<u64>(handle.m_Generation) << 32) | handle.m_Index;
	}

	render::TextureHandle UnpackTextureHandle(u64 userData)
	{
		return
		{
			.m_Index = static_cast<u32>(userData & 0xffffffffu),
			.m_Generation = static_cast<u32>(userData >> 32),
		};
	}

	u64 PackBufferHandle(BufferHandle handle)
	{
		return (static_cast<u64>(handle.m_Generation) << 32) | handle.m_Index;
	}

	BufferHandle UnpackBufferHandle(u64 userData)
	{
		return
		{
			.m_Index = static_cast<u32>(userData & 0xffffffffu),
			.m_Generation = static_cast<u32>(userData >> 32),
		};
	}

	render::TextureHandle ResolveGraphTexture(const render::FrameGraphPassContext& context, render::FrameGraphTexture texture)
	{
		if (context.m_Graph == nullptr || context.m_GpuPool == nullptr)
		{
			return {};
		}

		const size_t textureCount = context.m_Graph->m_Textures.size();

		if (texture.m_Index >= textureCount)
		{
			return {};
		}

		return FindGPUTexture(*context.m_Graph, *context.m_GpuPool, texture);
	}

	BufferHandle ResolveGraphBuffer(const render::FrameGraphPassContext& context, FrameGraphBuffer buffer)
	{
		if (context.m_Graph == nullptr)
		{
			return {};
		}

		const size_t bufferCount = context.m_Graph->m_Buffers.size();

		if (buffer.m_Index >= bufferCount)
		{
			return {};
		}

		return render::UnpackBufferHandle(context.m_Graph->m_Buffers[buffer.m_Index].m_ExternalHandle);
	}

	// Creates the GPU texture of each live pool slot that has none, and recreates those whose description changed. False when
	// one cannot be made.
	static bool EnsurePoolTextures
	(
		render::FrameGraphPool& pool,
		render::FrameGraphGPUPool& gpuPool,
		render::Device& device,
		const std::vector<u8>& needsMemory
	)
	{
		const bool hasAliasing = render::HasTier(device.m_Capabilities, DEVICE_TIER_ALIASING);
		const bool isVulkan = device.m_Backend == DeviceBackend::VULKAN;
		const std::vector<u64>& slotOffsets = gpuPool.m_Scratch.m_SlotOffsets;

		for (size_t slotIndex = 0; slotIndex < pool.m_Slots.size(); ++slotIndex)
		{
			const render::FrameGraphPoolSlot& slot = pool.m_Slots[slotIndex];

			if (!slot.m_IsAlive || slot.m_UseCountThisFrame == 0)
			{
				continue;
			}

			const bool hasSlotOffset = slotIndex < slotOffsets.size();
			const bool isPlaced = hasAliasing && isVulkan && hasSlotOffset && slotOffsets[slotIndex] != NOT_IN_BLOCK;

			if (isPlaced)
			{
				continue; // placed in the aliasing block
			}

			const render::FrameGraphTextureDesc& want = slot.m_Desc;
			const render::FrameGraphTextureDesc& have = gpuPool.m_Descs[slotIndex];
			const u8 isTransient = needsMemory[slotIndex] == 0 ? 1 : 0;
			const bool isInBlockRange = slotIndex < gpuPool.m_BlockOffsets.size();
			const bool wasPlaced = isInBlockRange && gpuPool.m_BlockOffsets[slotIndex] != NOT_IN_BLOCK;
			const bool hasTexture = !core::IsNullHandle(gpuPool.m_Textures[slotIndex]);
			const bool isSameTexture = IsSameSlotTexture(have, want);
			const bool isSameTransience = gpuPool.m_IsTransient[slotIndex] == isTransient;
			const bool matches = !wasPlaced && hasTexture && isSameTexture && isSameTransience;

			if (matches)
			{
				continue;
			}

			if (isInBlockRange)
			{
				gpuPool.m_BlockOffsets[slotIndex] = NOT_IN_BLOCK;
			}

			render::DestroyTexture(device, gpuPool.m_Textures[slotIndex]);
			gpuPool.m_DebugNames[slotIndex] = std::string("FrameGraphPool") + std::to_string(slotIndex);

			gpuPool.m_Textures[slotIndex] =
				CreateTexture(device, MakeSlotTextureDesc(gpuPool.m_DebugNames[slotIndex].c_str(), want, isTransient != 0));

			gpuPool.m_Descs[slotIndex] = want;
			gpuPool.m_IsTransient[slotIndex] = isTransient;

			if (core::IsNullHandle(gpuPool.m_Textures[slotIndex]))
			{
				return false;
			}
		}

		return true;
	}

	// A compiled pass with no render pass (copy, compute, transfer): runs the callbacks, which record their own work.
	static bool RecordNonRenderGroup
	(
		const render::FrameGraph& graph,
		const render::FrameGraphGPUPool& gpuPool,
		const render::FrameGraphCompiledPass& group,
		Device& device,
		FrameGraphExecuteResult& result
	)
	{
		bool isRecorded = true;

		if (group.m_Type == FrameGraphPassType::COPY)
		{
			result.m_ReadbackTexture = FindGPUTexture(graph, gpuPool, group.m_ReadbackSource);
			const u32 request = RecordTextureReadback(device, result.m_ReadbackTexture);
			isRecorded = request != INVALID_TEXTURE_READBACK;

			if (isRecorded)
			{
				result.m_ReadbackRequests.push_back(request);
			}
		}

		// No render pass: the callback records its own compute passes (BeginComputePass) or copies, in declaration order.
		for (const u32 passIndex : render::GetRows(graph.m_CompiledDeclaredPasses, group.m_DeclaredPasses))
		{
			RunPassExecute(graph, gpuPool, passIndex);
		}

		return isRecorded;
	}

	// The render pass description of a compiled pass: its attachments resolved to this frame's textures.
	static RenderPassDesc MakeGroupPassDesc
	(
		const render::FrameGraph& graph,
		const render::FrameGraphGPUPool& gpuPool,
		const render::FrameGraphCompiledPass& group
	)
	{
		RenderPassDesc passDesc;
		const std::span<const u32> declaredPasses = render::GetRows(graph.m_CompiledDeclaredPasses, group.m_DeclaredPasses);

		const std::span<const render::FrameGraphAttachmentPlan> colors =
			render::GetRows(graph.m_CompiledColorAttachments, group.m_ColorAttachments);

		passDesc.m_DebugName = declaredPasses.empty() ? "" : graph.m_Passes[declaredPasses.front()].m_Name;
		passDesc.m_ColorCount = std::min(static_cast<u32>(colors.size()), MAX_COLOR_ATTACHMENTS);

		for (u32 c = 0; c < passDesc.m_ColorCount; ++c)
		{
			const render::FrameGraphAttachmentPlan& a = colors[c];
			ColorAttachment& color = passDesc.m_Colors[c];
			color.m_Texture = FindGPUTexture(graph, gpuPool, a.m_Texture);

			for (u32 channel = 0; channel < 4; ++channel)
			{
				color.m_ClearColor[channel] = a.m_ClearValue.m_Value[channel];
			}

			color.m_LoadOp = a.m_LoadOp;
			color.m_StoreOp = a.m_StoreOp;
			color.m_ResolveTexture = render::IsValid(a.m_ResolveTarget)
				? FindGPUTexture(graph, gpuPool, a.m_ResolveTarget)
				: render::TextureHandle{};
		}

		passDesc.m_HasDepth = group.m_HasDepth;

		if (group.m_HasDepth)
		{
			passDesc.m_Depth.m_Texture = FindGPUTexture(graph, gpuPool, group.m_DepthAttachment.m_Texture);

			passDesc.m_Depth.m_ClearDepth = group.m_DepthAttachment.m_ClearValue.m_Value[0];
			passDesc.m_Depth.m_LoadOp = group.m_DepthAttachment.m_LoadOp;
			passDesc.m_Depth.m_StoreOp = group.m_DepthAttachment.m_StoreOp;
			const render::FrameGraphTexture depthResolve = group.m_DepthAttachment.m_ResolveTarget;
			passDesc.m_Depth.m_ResolveTexture =
				render::IsValid(depthResolve) ? FindGPUTexture(graph, gpuPool, depthResolve) : render::TextureHandle{};

			passDesc.m_Depth.m_ResolveMode = group.m_DepthAttachment.m_ResolveMode;
		}

		return passDesc;
	}

	// The exit transitions that return the imported resources to their outside state, then the end of the planned barriers.
	// When `isEveryPassRecorded` is false, computes exit transitions from the recorded prefix rather than the full plan.
	static void RecordExitTransitions
	(
		const render::FrameGraph& graph,
		render::FrameGraphGPUPool& gpuPool,
		render::Device& device,
		bool isEveryPassRecorded,
		u32 recordedTransitionGroupCount
	)
	{
		std::vector<render::ResourceTransition>& transitionScratch = gpuPool.m_Scratch.m_Transitions;

		if (isEveryPassRecorded)
		{
			const u32 exitCount = static_cast<u32>(graph.m_Transitions.size()) - graph.m_FirstExitTransition;
			RecordPlannedTransitions(graph, gpuPool, device, graph.m_FirstExitTransition, exitCount, transitionScratch);
		}
		else
		{
			std::vector<render::FrameGraphTransition>& prefixExits = gpuPool.m_Scratch.m_PrefixExitTransitions;
			PlanPrefixExitTransitions(graph, recordedTransitionGroupCount, gpuPool.m_Scratch.m_AliasingScratch, prefixExits);
			transitionScratch.clear();

			for (const render::FrameGraphTransition& transition : prefixExits)
			{
				transitionScratch.push_back(ResolveTransitionRow(graph, gpuPool, transition));
			}

			render::RecordTransitions(device, transitionScratch.data(), static_cast<u32>(transitionScratch.size()));
		}

		EndPlannedBarriers(device);
	}

	// One entry per pool slot in each per-slot array of the GPU pool.
	static void ResizeGPUPool(const render::FrameGraphPool& pool, render::FrameGraphGPUPool& gpuPool)
	{
		gpuPool.m_Textures.resize(pool.m_Slots.size());
		gpuPool.m_Descs.resize(pool.m_Slots.size());
		gpuPool.m_DebugNames.resize(pool.m_Slots.size());
		gpuPool.m_IsTransient.resize(pool.m_Slots.size(), 0);
	}

	// Records the planned entry transitions of compiled pass `groupIndex`, with the aliasing barrier due before it (the cursor
	// moves past it).
	static void RecordGroupEntryTransitions
	(
		const render::FrameGraph& graph,
		render::FrameGraphGPUPool& gpuPool,
		render::Device& device,
		u32 groupIndex,
		size_t& aliasBarrierCursor
	)
	{
		const render::FrameGraphCompiledPass& group = graph.m_CompiledPasses[groupIndex];
		std::vector<render::ResourceTransition>& transitionScratch = gpuPool.m_Scratch.m_Transitions;
		const std::vector<render::FrameGraphAliasBarrier>& aliasBarriers = gpuPool.m_Scratch.m_AliasBarriers;
		const render::FrameGraphAliasBarrier* aliasBarrier = nullptr;
		const bool hasPendingAliasBarrier = aliasBarrierCursor < aliasBarriers.size();

		if (hasPendingAliasBarrier && aliasBarriers[aliasBarrierCursor].m_CompiledPass == groupIndex)
		{
			aliasBarrier = &aliasBarriers[aliasBarrierCursor++];
		}

		RecordPlannedTransitions
		(
			graph,
			gpuPool,
			device,
			group.m_FirstTransition,
			group.m_TransitionCount,
			transitionScratch,
			aliasBarrier
		);
	}

	// Records one compiled pass: the callbacks of a pass with no render pass, or its render pass with the callbacks inside it.
	static bool RecordCompiledGroup
	(
		const render::FrameGraph& graph,
		const render::FrameGraphGPUPool& gpuPool,
		const render::FrameGraphCompiledPass& group,
		Device& device,
		FrameGraphExecuteResult& result
	)
	{
		const bool isNonRenderGroup = group.m_Type == FrameGraphPassType::COPY ||
			group.m_Type == FrameGraphPassType::COMPUTE ||
			group.m_Type == FrameGraphPassType::TRANSFER;

		if (isNonRenderGroup)
		{
			return RecordNonRenderGroup(graph, gpuPool, group, device, result);
		}

		const std::span<const u32> declaredPasses = render::GetRows(graph.m_CompiledDeclaredPasses, group.m_DeclaredPasses);

		const RenderPassDesc passDesc = MakeGroupPassDesc(graph, gpuPool, group);

		if (!BeginRenderPass(device, passDesc))
		{
			CORE_LOG_ERROR("render: frame graph render pass failed");

			return false;
		}

		for (const u32 passIndex : declaredPasses)
		{
			RunPassExecute(graph, gpuPool, passIndex);
		}

		EndRenderPass(device);

		return true;
	}

	// Records all compiled passes in plan order; returns true if every pass succeeded, and writes how many
	// groups had their planned entry transitions recorded into `recordedTransitionGroupCount`.
	static bool RecordCompiledPasses
	(
		const render::FrameGraph& graph,
		render::FrameGraphGPUPool& gpuPool,
		render::Device& device,
		bool isPlanned,
		FrameGraphExecuteResult& result,
		u32& recordedTransitionGroupCount
	)
	{
		size_t aliasBarrierCursor = 0;

		for (u32 groupIndex = 0; groupIndex < graph.m_CompiledPasses.size(); ++groupIndex)
		{
			const render::FrameGraphCompiledPass& group = graph.m_CompiledPasses[groupIndex];

			if (isPlanned)
			{
				RecordGroupEntryTransitions(graph, gpuPool, device, groupIndex, aliasBarrierCursor);

				recordedTransitionGroupCount = groupIndex + 1;
			}

			if (!RecordCompiledGroup(graph, gpuPool, group, device, result))
			{
				return false;
			}
		}

		return true;
	}

	FrameGraphExecuteResult ExecuteFrameGraph
	(
		const render::FrameGraph& graph,
		render::FrameGraphPool& pool,
		render::FrameGraphGPUPool& gpuPool,
		render::Device& device,
		const RenderContext& context
	)
	{
		PROFILE_ZONE("render::ExecuteFrameGraph");
		FrameGraphExecuteResult result;

		if (!graph.m_IsCompiled || graph.m_Stats.m_ErrorCount != 0)
		{
			CORE_LOG_ERROR("render: frame graph not executed (not compiled, or it has errors)");

			return result;
		}

		// Pool slots to GPU textures: create what is missing, recreate what changed description.
		ResizeGPUPool(pool, gpuPool);
		std::vector<u8>& needsMemory = gpuPool.m_Scratch.m_NeedsMemory;
		FindSlotsNeedingMemory(graph, pool.m_Slots.size(), needsMemory);

		const bool hasAliasing = render::HasTier(device.m_Capabilities, DEVICE_TIER_ALIASING);
		const bool isVulkan = device.m_Backend == DeviceBackend::VULKAN;

		if (hasAliasing && isVulkan)
		{
			if (!PlaceAliasedSlots(graph, pool, gpuPool, device, needsMemory))
			{
				return result;
			}
		}

		if (!EnsurePoolTextures(pool, gpuPool, device, needsMemory))
		{
			return result;
		}

		// After the pool, so a frame that cannot get its textures does no CPU work; before the first command, so recording reads
		// finished data.
		result.m_PreparedPassCount = RunFrameGraphPrepares(graph, context);
		const bool isPlanned = IsUsingPlannedBarriers(device);
		gpuPool.m_Scratch.m_AliasBarriers.clear();

		if (isPlanned)
		{
			if (gpuPool.m_AliasedBytes > 0)
			{
				PlanAliasingBarriers
				(
					graph,
					gpuPool.m_Scratch.m_AliasingPlan,
					gpuPool.m_Scratch.m_SlotBytes,
					gpuPool.m_Scratch.m_AliasingScratch,
					gpuPool.m_Scratch.m_AliasBarriers
				);
			}

			BeginPlannedBarriers(device);
		}

		u32 recordedTransitionGroupCount = 0;
		const bool isEveryPassRecorded =
			RecordCompiledPasses(graph, gpuPool, device, isPlanned, result, recordedTransitionGroupCount);

		if (isPlanned)
		{
			RecordExitTransitions(graph, gpuPool, device, isEveryPassRecorded, recordedTransitionGroupCount);
		}

		result.m_Ok = isEveryPassRecorded;

		return result;
	}

	void QueueFrameGraphReadbacks
	(
		render::Device& device,
		const FrameGraphExecuteResult& result,
		std::vector<std::vector<u8>>& pixels
	)
	{
		// Resized before any pointer is handed out: a later resize would move the rows the device writes into.
		pixels.resize(result.m_ReadbackRequests.size());

		for (size_t i = 0; i < result.m_ReadbackRequests.size(); ++i)
		{
			pixels[i].clear();

			if (!SetTextureReadbackDestination(device, result.m_ReadbackRequests[i], pixels[i]))
			{
				CORE_LOG_ERROR("render: frame graph readback destination could not be attached");
			}
		}
	}

	bool FinishFrameGraph(Device& device, const FrameGraphExecuteResult& result, std::vector<u8>* pixels)
	{
		bool isDestinationAttached = true;

		if (pixels != nullptr)
		{
			pixels->clear();

			if (!result.m_ReadbackRequests.empty())
			{
				isDestinationAttached = SetTextureReadbackDestination(device, result.m_ReadbackRequests.back(), *pixels);
			}
		}

		const bool isSubmitted = EndFrame(device, {}, nullptr);

		return isSubmitted && isDestinationAttached;
	}

	void TrimGPUPool(render::FrameGraphPool& pool, render::FrameGraphGPUPool& gpuPool, render::Device& device)
	{
		std::vector<u32>& released = gpuPool.m_Scratch.m_ReleasedSlots;
		TrimPool(pool, released);

		for (const u32 slot : released)
		{
			if (slot < gpuPool.m_Textures.size())
			{
				render::DestroyTexture(device, gpuPool.m_Textures[slot]);
				gpuPool.m_Textures[slot] = {};
				gpuPool.m_Descs[slot] = {};
			}
		}
	}

	void DestroyGPUPool(render::FrameGraphGPUPool& gpuPool, render::Device& device)
	{
		for (render::TextureHandle& texture : gpuPool.m_Textures)
		{
			render::DestroyTexture(device, texture);
		}

		render::DestroyAliasingBlock(device, gpuPool.m_Block);
		gpuPool = render::FrameGraphGPUPool{};
	}
} // namespace render
