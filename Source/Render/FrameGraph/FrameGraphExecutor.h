// Source/Render/FrameGraph/FrameGraphExecutor.h
// Executes a compiled FrameGraph on a Device (either backend): pool slots become GPU textures (created and recreated as the
// pool asks), every compiled render pass becomes one render pass with the planned load / store ops, and the declared passes
// merged into it record their draws in order.
//
// Transient slots:
//   - This is a pool slot that is never loaded, stored, sampled or read back this frame.
//   - It is created transient: lazily allocated memory on native Vulkan with the transient tier.
//   - On a tile GPU it stays on chip.
//
// Other passes:
//   - Compute and transfer passes get no render pass.
//   - Their callbacks record compute passes (or run the uploads) themselves, in declaration order, between the render passes.
//   - Readback passes record staging copies in plan order.
//   - The caller attaches destinations with QueueFrameGraphReadbacks before EndFrame.
//   - Their callbacks run outside any render pass.
//
// Before the call:
//   - The frame's command buffer must already exist (BeginFrame) and uploads must be flushed.
//
// Threads:
//   - CPU work comes first: the prepare callback of every surviving pass runs as one job on context.m_Jobs.
//   - RunFrameGraphPrepares runs them and the executor waits for all of them.
//   - Only then does it record, in plan order, on the calling thread (the one that owns the device).
//   - Recording stays there because Device keeps one command buffer and one set of binding state per frame.

#pragma once

#include <vector>

#include "../Device.h"
#include "../RenderSystems.h"
#include "FrameGraph.h"

#include "Core/BasicTypes.h"

namespace render
{
	// Working arrays of ExecuteFrameGraph, kept across frames so a steady frame allocates nothing (cleared, never freed).
	struct FrameGraphExecutorScratch
	{
		// per pool slot: loaded, stored, sampled or read back this frame
		std::vector<u8> m_NeedsMemory;
		std::vector<u64> m_SlotBytes; // aliasing tier: per pool slot, the memory requirements
		std::vector<u64> m_SlotAlignments;
		std::vector<TextureDesc> m_SlotDescs;
		std::vector<u64> m_SlotOffsets; // aliasing tier: per pool slot, its offset in the block
		// planned barriers: one compiled pass's rows, resolved to device handles
		std::vector<ResourceTransition> m_Transitions;
		// aliasing tier: physical-memory handoff barriers per compiled pass
		std::vector<FrameGraphAliasBarrier> m_AliasBarriers;
		// early BeginRenderPass failure: prefix exit transitions
		std::vector<FrameGraphTransition> m_PrefixExitTransitions;
		// aliasing tier: PlanAliasing's output, reused each frame
		FrameGraphAliasingPlan m_AliasingPlan;
		FrameGraphAliasingScratch m_AliasingScratch; // and its working arrays
		std::vector<u32> m_ReleasedSlots; // TrimGPUPool: the pool slots TrimPool released
	};

	// The GPU textures of the pool slots, parallel to FrameGraphPool::m_Slots.
	struct FrameGraphGPUPool
	{
		std::vector<TextureHandle> m_Textures;
		std::vector<FrameGraphTextureDesc> m_Descs; // what each texture was created for
		// created as a transient attachment (never leaves the render pass)
		std::vector<u8> m_IsTransient;
		// Aliasing tier: slots share a block retained while its capacity and memory type serve the current plan.
		AliasingBlock m_Block;
		std::vector<u64> m_BlockOffsets; // per slot, the placement the textures were created at
		u64 m_UnaliasedBytes = 0; // what the aliased slots would take as separate allocations
		u64 m_AliasedBytes = 0; // the block
		std::vector<std::string> m_DebugNames; // keeps the names alive
		FrameGraphExecutorScratch m_Scratch;
	};

	struct FrameGraphExecuteResult
	{
		bool m_Ok = false;
		// Immediate staging copies in plan order; QueueFrameGraphReadbacks attaches their CPU destinations.
		std::vector<u32> m_ReadbackRequests;
		TextureHandle m_ReadbackTexture; // the last source, null when there was none
		// prepare callbacks that ran this frame (one job each when there is a job system)
		u32 m_PreparedPassCount = 0;
	};

	// The device texture a pool slot is created as. Depth is sampled (the Hi-Z build reads it) and a texture the graph declared
	// compute-writable (FrameGraphTextureDesc::m_IsComputeWritable, the Hi-Z levels) is a compute storage texture, both unless
	// the slot is transient: lazily allocated memory allows attachment usage only. A multisampled slot is an attachment only on
	// every backend (compile refuses any other use of it). Needs no device (exposed for the executor tests).
	TextureDesc MakeSlotTextureDesc(const char* debugName, const FrameGraphTextureDesc& want, bool isTransient);

	// Imported textures carry their handle in FrameGraphTextureRecord::m_ExternalHandle.
	u64 PackTextureHandle(TextureHandle handle);

	[[nodiscard]] TextureHandle UnpackTextureHandle(u64 userData);

	// The same for imported buffers (ImportBuffer's `externalHandle`).
	u64 PackBufferHandle(BufferHandle handle);

	[[nodiscard]] BufferHandle UnpackBufferHandle(u64 userData);

	// Inside a pass callback: the GPU object behind a graph handle (a pool slot's texture, an imported texture or buffer).
	[[nodiscard]] TextureHandle ResolveGraphTexture(const FrameGraphPassContext& context, FrameGraphTexture texture);

	[[nodiscard]] BufferHandle ResolveGraphBuffer(const FrameGraphPassContext& context, FrameGraphBuffer buffer);

	// Requires a compiled, error-free graph and an active frame. A failed result may follow partial recording.
	FrameGraphExecuteResult ExecuteFrameGraph
	(
		const FrameGraph& graph,
		FrameGraphPool& pool,
		FrameGraphGPUPool& gpuPool,
		Device& device,
		const RenderContext& context
	);

	// Attaches destinations to the recorded copies in plan order: after EndFrame, `pixels[i]` holds the tightly
	// packed mip 0 captured by result.m_ReadbackRequests[i]. `pixels` is resized first and must not change size until EndFrame
	// (the device keeps pointers to its rows). Call between ExecuteFrameGraph and EndFrame.
	void QueueFrameGraphReadbacks(Device& device, const FrameGraphExecuteResult& result, std::vector<std::vector<u8>>& pixels);

	// Finishes the device frame, optionally delivering the last recorded copy to `pixels`.
	// False on destination or submit failure.
	// Use QueueFrameGraphReadbacks and EndFrame instead when every copy's pixels are needed.
	[[nodiscard]] bool FinishFrameGraph(Device& device, const FrameGraphExecuteResult& result, std::vector<u8>* pixels);

	// TrimPool, then destroys the GPU textures of the released slots.
	void TrimGPUPool(FrameGraphPool& pool, FrameGraphGPUPool& gpuPool, Device& device);

	void DestroyGPUPool(FrameGraphGPUPool& gpuPool, Device& device);
} // namespace render
