// Source/Render/FrameGraph/FrameGraphExecutor.cpp
// Frame graph execution on the Device command API (native Vulkan or SDL GPU).

#include "FrameGraphExecutor.h"

#include <algorithm>
#include <span>

#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{

	// Pool slots whose contents must exist in memory this frame: loaded, stored, sampled or read back. The others are transient.
	void FindSlotsNeedingMemory(const render::FrameGraph& graph, size_t slotCount, std::vector<u8>& needsMemory)
	{
		needsMemory.assign(slotCount, 0);
		const auto mark = [&](render::FrameGraphTexture texture)
		{
			if (!render::IsValid(texture) || texture.m_Index >= graph.m_Textures.size())
			{
				return;
			}

			const i32 slot = graph.m_Textures[texture.m_Index].m_PoolSlot;

			if (slot >= 0 && static_cast<size_t>(slot) < slotCount)
			{
				needsMemory[static_cast<size_t>(slot)] = 1;
			}
		};

		for (const render::FrameGraphCompiledPass& group : graph.m_CompiledPasses)
		{
			for (const u32 passIndex : render::GetRows(graph.m_CompiledDeclaredPasses, group.m_DeclaredPasses))
			{
				const render::FrameGraphPassRecord& pass = graph.m_Passes[passIndex];

				for (const render::FrameGraphTexture texture :
					 render::GetRows(graph.m_PassSampledTextures, pass.m_SampledTextures))
				{
					mark(texture);
				}

				for (const render::FrameGraphTexture texture :
					 render::GetRows(graph.m_PassStorageReadTextures, pass.m_StorageReadTextures))
				{
					mark(texture);
				}

				for (const render::FrameGraphTexture texture :
					 render::GetRows(graph.m_PassStorageWriteTextures, pass.m_StorageWriteTextures))
				{
					mark(texture);
				}
			}

			mark(group.m_ReadbackSource);

			for (const render::FrameGraphTexture texture :
				 render::GetRows(graph.m_CompiledSampledTextures, group.m_SampledTextures))
			{
				mark(texture);
			}

			for (const render::FrameGraphAttachmentPlan& attachment :
				 render::GetRows(graph.m_CompiledColorAttachments, group.m_ColorAttachments))
			{
				if (attachment.m_LoadOp == render::LoadOp::LOAD ||
					attachment.m_StoreOp == render::StoreOp::STORE)
				{
					mark(attachment.m_Texture);
				}

				mark(attachment.m_ResolveTarget); // the resolve writes it to memory (an invalid handle marks nothing)
			}

			if (group.m_HasDepth &&
				(group.m_DepthAttachment.m_LoadOp == render::LoadOp::LOAD ||
				 group.m_DepthAttachment.m_StoreOp == render::StoreOp::STORE))
			{
				mark(group.m_DepthAttachment.m_Texture);
			}

			if (group.m_HasDepth)
			{
				mark(group.m_DepthAttachment.m_ResolveTarget); // the depth resolve writes it to memory (invalid: nothing)
			}
		}
	}

	constexpr u64 NOT_IN_BLOCK = ~0ull;

	// The device texture of a pool slot. Depth is sampled (the Hi-Z build reads it) and a texture the graph declared
	// compute-writable (FrameGraphTextureDesc::m_IsComputeWritable, the Hi-Z levels) is a compute storage texture, both unless
	// the slot is transient: lazily allocated memory allows attachment usage only. A multisampled slot is an attachment only on
	// every backend (compile refuses any other use of it).
	render::TextureDesc MakeSlotTextureDesc(const char* debugName, const render::FrameGraphTextureDesc& want, bool isTransient)
	{
		const bool isSingleSample = want.m_SampleCount == render::SINGLE_SAMPLE;

		return
		{
			.m_DebugName = debugName,
			.m_Width = want.m_Width,
			.m_Height = want.m_Height,
			.m_Format = want.m_Format,
			.m_IsSampledDepth = IsDepthFormat(want.m_Format) && !isTransient && isSingleSample,
			.m_IsComputeWritable = want.m_IsComputeWritable && !isTransient && isSingleSample, // declared, not inferred
			.m_IsTransient = isTransient,
			.m_SampleCount = want.m_SampleCount,
		};
	}

	// Whether a pool texture made for `have` serves a slot that now wants `want` (names do not count).
	bool IsSameSlotTexture(const render::FrameGraphTextureDesc& have, const render::FrameGraphTextureDesc& want)
	{
		return have.m_Width == want.m_Width && have.m_Height == want.m_Height && have.m_Format == want.m_Format &&
			have.m_SampleCount == want.m_SampleCount && have.m_IsComputeWritable == want.m_IsComputeWritable;
	}

	render::TextureHandle FindGPUTexture(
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

	// Destroys the textures of the slots [0, slotCount) that were placed in the aliasing block (offset != NOT_IN_BLOCK).
	void DestroyPlacedTextures(
		render::Device& device,
		render::FrameGraphGPUPool& gpuPool,
		const std::vector<u64>& offsets,
		size_t slotCount
	)
	{
		for (size_t slotIndex = 0; slotIndex < slotCount; ++slotIndex)
		{
			if (offsets[slotIndex] == NOT_IN_BLOCK)
			{
				continue;
			}

			render::DestroyTexture(device, gpuPool.m_Textures[slotIndex]);
			gpuPool.m_Textures[slotIndex] = {};
			gpuPool.m_Descs[slotIndex] = {};
		}
	}

	// Sizes the texture of every pool slot that takes real memory this frame into the scratch (bytes, alignments, descs).
	// Returns the memory types all of them can live in.
	u32 MeasureSlots(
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
			const bool isLazy =
				needsMemory[slotIndex] == 0 &&
				render::HasTier(device.m_Capabilities, render::DEVICE_TIER_TRANSIENT);

			if (!slot.m_IsAlive || slot.m_UseCountThisFrame == 0 || isLazy)
			{
				continue; // unused, or lazily allocated (no real memory to share)
			}

			descs[slotIndex] = MakeSlotTextureDesc("FrameGraphAliased", slot.m_Desc, false);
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
	bool IsPlacementUnchanged(
		const render::FrameGraphPool& pool,
		const render::FrameGraphGPUPool& gpuPool,
		const render::FrameGraphAliasingPlan& plan,
		const std::vector<u64>& offsets
	)
	{
		bool isSame = offsets == gpuPool.m_BlockOffsets && gpuPool.m_Block.m_Size >= plan.m_TotalBytes;

		for (size_t slotIndex = 0; slotIndex < offsets.size() && isSame; ++slotIndex)
		{
			const render::FrameGraphTextureDesc& have = gpuPool.m_Descs[slotIndex];
			const render::FrameGraphTextureDesc& want = pool.m_Slots[slotIndex].m_Desc;
			isSame = offsets[slotIndex] == NOT_IN_BLOCK || IsSameSlotTexture(have, want);
		}

		return isSame;
	}

	// Creates the aliased texture of every slot placed in the new block. False when one fails, with the block and the
	// textures already made destroyed again.
	bool CreatePlacedTextures(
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

			gpuPool.m_DebugNames[slotIndex] = std::string("FrameGraphAliased") + std::to_string(slotIndex);

			descs[slotIndex].m_DebugName = gpuPool.m_DebugNames[slotIndex].c_str();
			gpuPool.m_Textures[slotIndex] =
				render::CreateAliasedTexture(device, descs[slotIndex], gpuPool.m_Block, offsets[slotIndex]);

			if (core::IsNullHandle(gpuPool.m_Textures[slotIndex]))
			{
				// Roll back textures already placed in this block so no slot keeps a handle into a destroyed block.
				DestroyPlacedTextures(device, gpuPool, offsets, slotIndex);

				render::DestroyAliasingBlock(device, gpuPool.m_Block);

				return false;
			}

			gpuPool.m_Descs[slotIndex] = pool.m_Slots[slotIndex].m_Desc;
			gpuPool.m_IsTransient[slotIndex] = 0;
		}

		return true;
	}

	// Places every pool slot that needs memory this frame in one aliasing block (PlanAliasing). The textures and the block are
	// rebuilt only when the placement changes (a new slot, another size); a steady frame reuses them.
	bool PlaceAliasedSlots(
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
			return true;
		}

		// Rebuild: drop the textures placed in the old block and every texture of a slot that moves into the new one.
		for (size_t slotIndex = 0; slotIndex < slotCount; ++slotIndex)
		{
			const bool wasPlaced =
				slotIndex < gpuPool.m_BlockOffsets.size() &&
				gpuPool.m_BlockOffsets[slotIndex] != NOT_IN_BLOCK;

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

		if (plan.m_TotalBytes == 0)
		{
			return true;
		}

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
			return false;
		}

		gpuPool.m_BlockOffsets = offsets;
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
	static render::ResourceTransition ResolveTransitionRow(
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

	// Records the planned transitions rows [first, first + count) (Device::RecordTransitions), the graph's resource indices
	// resolved to this frame's device handles, plus an optional physical-aliasing memory barrier. Called for every compiled
	// pass, also one with no rows: the device then knows the plan owes that pass no barrier.
	void RecordPlannedTransitions(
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
			scratch.push_back(
			{
				.m_Texture = {},
				.m_Buffer = {},
				.m_Before = aliasBarrier->m_Before,
				.m_After = aliasBarrier->m_After,
			});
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
	u64 PackTextureHandle(render::TextureHandle handle)
	{
		return (static_cast<u64>(handle.m_Generation) << 32) | handle.m_Index;
	}

	render::TextureHandle UnpackTextureHandle(u64 userData)
	{
		return { .m_Index = static_cast<u32>(userData & 0xffffffffu),
			.m_Generation = static_cast<u32>(userData >> 32) };
	}

	u64 PackBufferHandle(BufferHandle handle)
	{
		return (static_cast<u64>(handle.m_Generation) << 32) | handle.m_Index;
	}

	BufferHandle UnpackBufferHandle(u64 userData)
	{
		return { .m_Index = static_cast<u32>(userData & 0xffffffffu),
			.m_Generation = static_cast<u32>(userData >> 32) };
	}

	render::TextureHandle ResolveGraphTexture(const render::FrameGraphPassContext& context, render::FrameGraphTexture texture)
	{
		if (context.m_Graph == nullptr || context.m_GpuPool == nullptr || texture.m_Index >= context.m_Graph->m_Textures.size())
		{
			return {};
		}

		return FindGPUTexture(*context.m_Graph, *context.m_GpuPool, texture);
	}

	BufferHandle ResolveGraphBuffer(const render::FrameGraphPassContext& context, FrameGraphBuffer buffer)
	{
		if (context.m_Graph == nullptr || buffer.m_Index >= context.m_Graph->m_Buffers.size())
		{
			return {};
		}

		return render::UnpackBufferHandle(context.m_Graph->m_Buffers[buffer.m_Index].m_ExternalHandle);
	}

	// Creates the GPU texture of each live pool slot that has none, and recreates those whose description changed. False when
	// one cannot be made.
	static bool EnsurePoolTextures(
		render::FrameGraphPool& pool,
		render::FrameGraphGPUPool& gpuPool,
		render::Device& device,
		const std::vector<u8>& needsMemory
	)
	{
		for (size_t slotIndex = 0; slotIndex < pool.m_Slots.size(); ++slotIndex)
		{
			const render::FrameGraphPoolSlot& slot = pool.m_Slots[slotIndex];

			if (!slot.m_IsAlive || slot.m_UseCountThisFrame == 0)
			{
				continue;
			}

			if (slotIndex < gpuPool.m_BlockOffsets.size() &&
				gpuPool.m_BlockOffsets[slotIndex] != NOT_IN_BLOCK)
			{
				continue; // placed in the aliasing block
			}

			const render::FrameGraphTextureDesc& want = slot.m_Desc;
			const render::FrameGraphTextureDesc& have = gpuPool.m_Descs[slotIndex];
			const u8 isTransient = needsMemory[slotIndex] == 0 ? 1 : 0;
			const bool matches = !core::IsNullHandle(gpuPool.m_Textures[slotIndex]) && IsSameSlotTexture(have, want) &&
				gpuPool.m_IsTransient[slotIndex] == isTransient;

			if (!matches)
			{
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
		}

		return true;
	}

	// A compiled pass with no render pass (copy, compute, transfer): runs the callbacks, which record their own work.
	static void RecordNonRenderGroup(
		const render::FrameGraph& graph,
		const render::FrameGraphGPUPool& gpuPool,
		const render::FrameGraphCompiledPass& group,
		FrameGraphExecuteResult& result
	)
	{
		if (group.m_Type == FrameGraphPassType::COPY)
		{
			// The copies are recorded by EndFrame (QueueFrameGraphReadbacks queues them all); the callback runs here.
			// KNOWN LIMIT: a readback therefore captures the texture as it is at the END of the frame, not as it was
			// at this copy pass. Two readbacks of one texture that is rewritten between them (clear red, read back,
			// clear blue, read back) both see the final contents. A faithful readback needs a staging copy recorded
			// here, in pass order, and Device has no mid-frame copy-to-staging-buffer call: QueueTextureReadback only
			// queues work for EndFrame, on both backends. Adding one is a Device / backend API change (a recorded
			// texture-to-buffer copy with its own barriers and buffer lifetime), not done in this function.
			result.m_ReadbackTexture = FindGPUTexture(graph, gpuPool, group.m_ReadbackSource);
			result.m_ReadbackTextures.push_back(result.m_ReadbackTexture);
		}

		// No render pass: the callback records its own compute passes (BeginComputePass) or copies, in declaration order.
		for (const u32 passIndex : render::GetRows(graph.m_CompiledDeclaredPasses, group.m_DeclaredPasses))
		{
			RunPassExecute(graph, gpuPool, passIndex);
		}
	}

	// The render pass description of a compiled pass: its attachments resolved to this frame's textures.
	static RenderPassDesc MakeGroupPassDesc(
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
			color.m_ResolveTexture = render::IsValid(a.m_ResolveTarget) ? FindGPUTexture(graph, gpuPool, a.m_ResolveTarget)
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
	static void RecordExitTransitions(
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
			PlanPrefixExitTransitions(graph, recordedTransitionGroupCount, prefixExits);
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

	// Records all compiled passes in plan order; returns true if every pass succeeded, and writes how many
	// groups had their planned entry transitions recorded into `recordedTransitionGroupCount`.
	static bool RecordCompiledPasses(
		const render::FrameGraph& graph,
		render::FrameGraphGPUPool& gpuPool,
		render::Device& device,
		bool isPlanned,
		FrameGraphExecuteResult& result,
		u32& recordedTransitionGroupCount
	)
	{
		std::vector<render::ResourceTransition>& transitionScratch = gpuPool.m_Scratch.m_Transitions;
		const std::vector<render::FrameGraphAliasBarrier>& aliasBarriers = gpuPool.m_Scratch.m_AliasBarriers;
		size_t aliasBarrierCursor = 0;

		for (u32 groupIndex = 0; groupIndex < graph.m_CompiledPasses.size(); ++groupIndex)
		{
			const render::FrameGraphCompiledPass& group = graph.m_CompiledPasses[groupIndex];

			if (isPlanned)
			{
				const render::FrameGraphAliasBarrier* aliasBarrier = nullptr;

				if (aliasBarrierCursor < aliasBarriers.size() &&
					aliasBarriers[aliasBarrierCursor].m_CompiledPass == groupIndex)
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

				recordedTransitionGroupCount = groupIndex + 1;
			}

			if (group.m_Type == FrameGraphPassType::COPY ||
				group.m_Type == FrameGraphPassType::COMPUTE ||
				group.m_Type == FrameGraphPassType::TRANSFER)
			{
				RecordNonRenderGroup(graph, gpuPool, group, result);

				continue;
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
		}

		return true;
	}

	FrameGraphExecuteResult ExecuteFrameGraph(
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

		if (render::HasTier(device.m_Capabilities, DEVICE_TIER_ALIASING) &&
			device.m_Backend == DeviceBackend::VULKAN)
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

	void QueueFrameGraphReadbacks(
		render::Device& device,
		const FrameGraphExecuteResult& result,
		std::vector<std::vector<u8>>& pixels
	)
	{
		// Resized before any pointer is handed out: a later resize would move the rows the device writes into.
		pixels.resize(result.m_ReadbackTextures.size());

		for (size_t i = 0; i < result.m_ReadbackTextures.size(); ++i)
		{
			pixels[i].clear();
			QueueTextureReadback(device, result.m_ReadbackTextures[i], &pixels[i]);
		}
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
