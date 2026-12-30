// Source/Render/Device.cpp
// render::Device in use: frame begin and end, render and compute passes, binds, pushes, draws, dispatches and barriers.
// Every function switches on device.m_Backend; the native Vulkan backend lives in Vulkan/.

#include "Device.h"

#include <algorithm>
#include <vector>

#include "SDL3/SDL.h"
#include "SDL3/SDL_gpu.h"

#include "DeviceParts.h"
#include "Vulkan/VulkanDevice.h"

#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{
	// The depth resolve of a render pass, if it has one: from a multisampled depth into a single-sample texture of the same
	// format and size, with MAX, on a device that has it (Capabilities::m_SupportsDepthResolveMax: never on SDL GPU, which
	// refuses depth resolves). Logs and returns false otherwise.
	bool IsDepthResolveValid(const render::Device& device, const render::RenderPassDesc& desc)
	{
		const bool hasResolveTexture = !core::IsNullHandle(desc.m_Depth.m_ResolveTexture);
		const bool hasResolve = desc.m_HasDepth && hasResolveTexture;

		if (!hasResolve)
		{
			return true;
		}

		const render::TextureResource* source = core::FindHandlePoolItem(device.m_Textures, desc.m_Depth.m_Texture);
		const render::TextureResource* target = core::FindHandlePoolItem(device.m_Textures, desc.m_Depth.m_ResolveTexture);
		const bool areBothAlive = source != nullptr && target != nullptr;
		const bool isShapeValid = areBothAlive &&
			source->m_SampleCount > render::SINGLE_SAMPLE &&
			target->m_SampleCount == render::SINGLE_SAMPLE &&
			source->m_Format == target->m_Format &&
			source->m_Width == target->m_Width &&
			source->m_Height == target->m_Height;

		const bool isModeSupported =
			desc.m_Depth.m_ResolveMode == render::ResolveMode::MAX && device.m_Capabilities.m_SupportsDepthResolveMax;

		if (isShapeValid && isModeSupported)
		{
			return true;
		}

		constexpr const char* MESSAGE = "render: pass '%s' depth: invalid resolve (sample counts, format, size or mode %s)";
		CORE_LOG_ERROR(MESSAGE, desc.m_DebugName, isModeSupported ? "ok" : "not supported here");

		return false;
	}

	// The resolves of a render pass: each from a multisampled colour attachment into a single-sample texture of the same format
	// and size, and the depth resolve (IsDepthResolveValid). Checked on both backends before anything is recorded; logs and
	// returns false for the first that is not.
	bool AreResolvesValid(const render::Device& device, const render::RenderPassDesc& desc)
	{
		for (u32 c = 0; c < desc.m_ColorCount && c < render::MAX_COLOR_ATTACHMENTS; ++c)
		{
			const render::ColorAttachment& attachment = desc.m_Colors[c];

			if (core::IsNullHandle(attachment.m_ResolveTexture))
			{
				continue;
			}

			const render::TextureResource* source = core::FindHandlePoolItem(device.m_Textures, attachment.m_Texture);
			const render::TextureResource* target = core::FindHandlePoolItem(device.m_Textures, attachment.m_ResolveTexture);
			const bool areBothAlive = source != nullptr && target != nullptr;
			const bool isValid = areBothAlive &&
				source->m_SampleCount > render::SINGLE_SAMPLE &&
				target->m_SampleCount == render::SINGLE_SAMPLE &&
				source->m_Format == target->m_Format &&
				source->m_Width == target->m_Width &&
				source->m_Height == target->m_Height;

			if (!isValid)
			{
				constexpr const char* MESSAGE = "render: pass '%s' colour %u: invalid resolve (sample counts, format or size)";
				CORE_LOG_ERROR(MESSAGE, desc.m_DebugName, c);

				return false;
			}
		}

		return IsDepthResolveValid(device, desc);
	}

	// Sampled bindings: a multisampled texture is an attachment only (no sampler on SDL GPU, no sampled usage or bindless slot
	// on Vulkan); its resolve target is bound instead. Logs and returns false at the first multisampled one.
	bool AreTexturesSampleable(const render::Device& device, const render::TextureHandle* textures, u32 count)
	{
		for (u32 i = 0; i < count; ++i)
		{
			const render::TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, textures[i]);
			const bool isMultisampled = texture != nullptr && texture->m_SampleCount > render::SINGLE_SAMPLE;

			if (isMultisampled)
			{
				constexpr const char* MESSAGE = "render: texture binding %u refused: %u samples (bind its resolve target)";
				CORE_LOG_ERROR(MESSAGE, i, texture->m_SampleCount);

				return false;
			}
		}

		return true;
	}

	// A colour attachment with a resolve texture resolves at the end of the pass, and keeps its samples only when it stores.
	SDL_GPUStoreOp ToSDLStoreOp(const render::ColorAttachment& attachment)
	{
		if (core::IsNullHandle(attachment.m_ResolveTexture))
		{
			return ToSDL(attachment.m_StoreOp);
		}

		return attachment.m_StoreOp == render::StoreOp::STORE ? SDL_GPU_STOREOP_RESOLVE_AND_STORE : SDL_GPU_STOREOP_RESOLVE;
	}

	void GatherNativeBuffers
	(
		const render::Device& device,
		const render::BufferHandle* buffers,
		u32 count,
		SDL_GPUBuffer** natives
	)
	{
		for (u32 i = 0; i < count; ++i)
		{
			natives[i] = GetNative(device, buffers[i]);
		}
	}

	// Each texture with its own sampler (TextureResource::m_Sampler).
	void GatherNativeTextures
	(
		const render::Device& device,
		const render::TextureHandle* textures,
		u32 count,
		SDL_GPUTextureSamplerBinding* bindings
	)
	{
		for (u32 i = 0; i < count; ++i)
		{
			const render::TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, textures[i]);

			bindings[i].texture = texture != nullptr ? texture->m_Native : nullptr;
			bindings[i].sampler = texture != nullptr ? texture->m_Sampler : nullptr;
		}
	}
} // namespace

namespace render
{
	u32 GetFrameSlotCount(const render::Device& device)
	{
		return device.m_FrameSlotCount;
	}

	u32 GetCurrentFrameSlot(const render::Device& device)
	{
		return device.m_CurrentFrameSlot;
	}

	u64 GetCompletedFrameNumber(const render::Device& device)
	{
		return device.m_CompletedFrameNumber;
	}

	SDL_GPULoadOp ToSDL(render::LoadOp op)
	{
		switch (op)
		{
			case render::LoadOp::LOAD: return SDL_GPU_LOADOP_LOAD;
			case render::LoadOp::CLEAR: return SDL_GPU_LOADOP_CLEAR;
			case render::LoadOp::DONT_CARE: return SDL_GPU_LOADOP_DONT_CARE;
		}

		return SDL_GPU_LOADOP_DONT_CARE;
	}

	SDL_GPUStoreOp ToSDL(render::StoreOp op)
	{
		return op == render::StoreOp::STORE ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE;
	}

	// ------------------------------------------------------------------------------------------------ frame
	bool BeginFrame(render::Device& device)
	{
		PROFILE_ZONE("render::BeginFrame");
		device.m_DrawCallsThisFrame = 0;
		device.m_IndirectDrawCallsThisFrame = 0;
		device.m_DispatchesThisFrame = 0;
		device.m_DescriptorSetCacheHitsThisFrame = 0;
		device.m_DescriptorSetCacheMissesThisFrame = 0;
		++device.m_FrameNumber;
		device.m_CurrentFrameSlot = GetFrameSlotIndex(device.m_FrameNumber, device.m_FrameSlotCount);

		device.m_FrameSlots[device.m_CurrentFrameSlot].m_FrameNumber = device.m_FrameNumber;

		if (IsVulkan(device))
		{
			device.m_PendingCopies.clear();
			device.m_BytesUploadedThisFrame = 0;
			device.m_RingFlushesThisFrame = 0;
			device.m_UploadRingOffset = 0;

			return vulkan::BeginVulkanFrame(device);
		}

		device.m_CommandBuffer = SDL_AcquireGPUCommandBuffer(device.m_Native);

		if (device.m_CommandBuffer == nullptr)
		{
			CORE_LOG_ERROR("render: no command buffer: %s", SDL_GetError());

			return false;
		}

		device.m_PendingCopies.clear();
		device.m_BytesUploadedThisFrame = 0;
		device.m_RingFlushesThisFrame = 0;
		MapRing(device);

		if (device.m_UploadRingMemory == nullptr)
		{
			// No frame without the ring: give the acquired command buffer back, or it leaks (SDL keeps it as in flight).
			CORE_LOG_ERROR("render: the upload ring could not be mapped: %s", SDL_GetError());
			SDL_CancelGPUCommandBuffer(device.m_CommandBuffer);
			device.m_CommandBuffer = nullptr;

			return false;
		}

		return true;
	}

	// Submits the command buffer and waits for its fence; true when the frame ran.
	static bool SubmitAndWaitForFrame(render::Device& device)
	{
		SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(device.m_CommandBuffer);
		device.m_CommandBuffer = nullptr;
		bool isSubmitted = fence != nullptr;

		if (isSubmitted)
		{
			const u64 waitStart = profile::CurrentTimeMicroseconds();
			isSubmitted = SDL_WaitForGPUFences(device.m_Native, true, &fence, 1);
			device.m_GpuWaitMilliseconds += static_cast<double>(profile::CurrentTimeMicroseconds() - waitStart) * 0.001;
			SDL_ReleaseGPUFence(device.m_Native, fence);
		}

		if (isSubmitted)
		{
			device.m_CompletedFrameNumber = device.m_FrameNumber;
		}

		return isSubmitted;
	}

	bool EndFrame(render::Device& device, render::TextureHandle readTexture, std::vector<u8>* colorReadback)
	{
		PROFILE_ZONE("render::EndFrame");
		FlushUploads(device);
		// The caller's own readback joins the queue; an absent texture is no request (callers pass a null handle for "none").
		bool isOwnReadbackRefused = false;

		const bool hasReadTexture = !core::IsNullHandle(readTexture);

		if (colorReadback != nullptr && hasReadTexture)
		{
			const size_t queuedCount = device.m_TextureReadbacks.size();
			QueueTextureReadback(device, readTexture, colorReadback);
			isOwnReadbackRefused = device.m_TextureReadbacks.size() == queuedCount;

			if (isOwnReadbackRefused)
			{
				colorReadback->clear();
			}
		}

		// A request that cannot be delivered leaves its destination empty, not holding the bytes of an earlier frame.
		for (const BufferReadback& readback : device.m_BufferReadbacks)
		{
			if (readback.m_Destination != nullptr)
			{
				readback.m_Destination->clear();
			}
		}

		for (const TextureReadback& readback : device.m_TextureReadbacks)
		{
			if (readback.m_Destination != nullptr)
			{
				readback.m_Destination->clear();
			}
		}

		if (IsVulkan(device))
		{
			const bool isFrameComplete = vulkan::EndVulkanFrame(device);

			return isFrameComplete && !isOwnReadbackRefused;
		}

		UnmapRing(device);
		// every queued readback was recorded, mapped and copied out
		bool areReadbacksComplete = true;
		// Queued texture readbacks: one download transfer buffer each, copied in one copy pass after every pass of the frame.
		std::vector<SDL_GPUTransferBuffer*>& textureDownloads = device.m_TextureDownloads;
		std::vector<u32>& textureDownloadBytes = device.m_TextureDownloadBytes;
		textureDownloads.clear();
		textureDownloadBytes.clear();

		if (!device.m_TextureReadbacks.empty())
		{
			RecordTextureDownloads(device, textureDownloads, textureDownloadBytes, areReadbacksComplete);
		}

		// Queued buffer readbacks: one download transfer buffer each, copied in one copy pass.
		std::vector<SDL_GPUTransferBuffer*>& bufferDownloads = device.m_BufferDownloads;
		bufferDownloads.clear();

		if (!device.m_BufferReadbacks.empty())
		{
			RecordBufferDownloads(device, bufferDownloads, areReadbacksComplete);
		}

		const bool isSubmitted = SubmitAndWaitForFrame(device);
		DeliverBufferDownloads(device, bufferDownloads, isSubmitted, areReadbacksComplete);
		device.m_BufferReadbacks.clear();
		DeliverTextureDownloads(device, textureDownloads, textureDownloadBytes, isSubmitted, areReadbacksComplete);

		device.m_TextureReadbacks.clear();

		if (!isSubmitted)
		{
			CORE_LOG_ERROR("render: frame submit failed: %s", SDL_GetError());
		}

		return isSubmitted && areReadbacksComplete && !isOwnReadbackRefused;
	}

	// ------------------------------------------------------------------------------------------------ commands

	bool BeginRenderPass(render::Device& device, const RenderPassDesc& desc)
	{
		if (desc.m_ColorCount > MAX_COLOR_ATTACHMENTS)
		{
			CORE_LOG_ERROR
			(
				"render: a render pass with %u colour attachments is refused; the limit is %u",
				desc.m_ColorCount,
				MAX_COLOR_ATTACHMENTS
			);

			return false;
		}

		if (!AreResolvesValid(device, desc))
		{
			return false;
		}

		device.m_IsRenderPassLabelled = desc.m_DebugName != nullptr && desc.m_DebugName[0] != 0;

		if (IsVulkan(device))
		{
			return vulkan::BeginVulkanRenderPass(device, desc);
		}

		SDL_GPUColorTargetInfo colors[MAX_COLOR_ATTACHMENTS] = {};

		for (u32 c = 0; c < desc.m_ColorCount && c < MAX_COLOR_ATTACHMENTS; ++c)
		{
			const ColorAttachment& attachment = desc.m_Colors[c];
			colors[c].texture = GetNative(device, attachment.m_Texture);
			colors[c].clear_color =
			{
				.r = attachment.m_ClearColor[0],
				.g = attachment.m_ClearColor[1],
				.b = attachment.m_ClearColor[2],
				.a = attachment.m_ClearColor[3],
			};

			colors[c].load_op = ToSDL(attachment.m_LoadOp);
			colors[c].store_op = ToSDLStoreOp(attachment);
			colors[c].resolve_texture = GetNative(device, attachment.m_ResolveTexture);
		}

		SDL_GPUDepthStencilTargetInfo depth = {};

		if (desc.m_HasDepth)
		{
			depth.texture = GetNative(device, desc.m_Depth.m_Texture);
			depth.clear_depth = desc.m_Depth.m_ClearDepth;
			depth.load_op = ToSDL(desc.m_Depth.m_LoadOp);
			depth.store_op = ToSDL(desc.m_Depth.m_StoreOp);
		}

		PushDebugGroup(device, desc.m_DebugName);
		device.m_RenderPass =
			SDL_BeginGPURenderPass(device.m_CommandBuffer, colors, desc.m_ColorCount, desc.m_HasDepth ? &depth : nullptr);

		if (device.m_RenderPass == nullptr)
		{
			CORE_LOG_ERROR("render: render pass '%s' failed: %s", desc.m_DebugName, SDL_GetError());

			if (device.m_IsRenderPassLabelled)
			{
				PopDebugGroup(device);
			}

			return false;
		}

		return true;
	}

	void EndRenderPass(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::EndVulkanRenderPass(device);

			return;
		}

		if (device.m_RenderPass != nullptr)
		{
			SDL_EndGPURenderPass(device.m_RenderPass);
			device.m_RenderPass = nullptr;

			if (device.m_IsRenderPassLabelled)
			{
				PopDebugGroup(device);
			}
		}
	}

	void BindGraphicsPipeline(render::Device& device, render::GraphicsPipelineHandle pipeline)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanGraphicsPipeline(device, pipeline);

			return;
		}

		SDL_BindGPUGraphicsPipeline(device.m_RenderPass, GetNative(device, pipeline));
	}

	void BindVertexBuffers
	(
		render::Device& device,
		u32 firstSlot,
		const render::BufferHandle* buffers,
		u32 count,
		const u32* byteOffsets
	)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanVertexBuffers(device, firstSlot, buffers, count, byteOffsets);

			return;
		}

		// At most MAX_VERTEX_SLOTS bindings: the array has that many, and SDL reads `boundCount` entries of it.
		const u32 boundCount = std::min(count, MAX_VERTEX_SLOTS);
		SDL_GPUBufferBinding bindings[MAX_VERTEX_SLOTS] = {};

		for (u32 i = 0; i < boundCount; ++i)
		{
			const u32 offset = byteOffsets != nullptr ? byteOffsets[i] : 0u;
			bindings[i] = { .buffer = GetNative(device, buffers[i]), .offset = offset };
		}

		SDL_BindGPUVertexBuffers(device.m_RenderPass, firstSlot, bindings, boundCount);
	}

	void BindIndexBuffer(render::Device& device, render::BufferHandle buffer, IndexType indexType)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanIndexBuffer(device, buffer, indexType);

			return;
		}

		const SDL_GPUBufferBinding binding = { .buffer = GetNative(device, buffer), .offset = 0 };
		const SDL_GPUIndexElementSize elementSize =
			indexType == IndexType::UINT16
				? SDL_GPU_INDEXELEMENTSIZE_16BIT
				: SDL_GPU_INDEXELEMENTSIZE_32BIT;
		SDL_BindGPUIndexBuffer(device.m_RenderPass, &binding, elementSize);
	}

	void BindVertexStorageBuffers(render::Device& device, u32 firstSlot, const render::BufferHandle* buffers, u32 count)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanStorageBuffers(device, vulkan::STAGE_VERTEX, firstSlot, buffers, count);

			return;
		}

		SDL_GPUBuffer* natives[MAX_BOUND_STORAGE_BUFFERS] = {};
		const u32 bound = std::min(count, MAX_BOUND_STORAGE_BUFFERS);
		GatherNativeBuffers(device, buffers, bound, natives);
		SDL_BindGPUVertexStorageBuffers(device.m_RenderPass, firstSlot, natives, bound);
	}

	void BindFragmentStorageBuffers(render::Device& device, u32 firstSlot, const render::BufferHandle* buffers, u32 count)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanStorageBuffers(device, vulkan::STAGE_FRAGMENT, firstSlot, buffers, count);

			return;
		}

		SDL_GPUBuffer* natives[MAX_BOUND_STORAGE_BUFFERS] = {};
		const u32 bound = std::min(count, MAX_BOUND_STORAGE_BUFFERS);
		GatherNativeBuffers(device, buffers, bound, natives);
		SDL_BindGPUFragmentStorageBuffers(device.m_RenderPass, firstSlot, natives, bound);
	}

	void BindFragmentTextures(render::Device& device, u32 firstSlot, const render::TextureHandle* textures, u32 count)
	{
		BindFragmentTextures(device, firstSlot, textures, nullptr, count);
	}

	void BindFragmentTextures
	(
		render::Device& device,
		u32 firstSlot,
		const render::TextureHandle* textures,
		const SamplerHandle* samplers,
		u32 count
	)
	{
		if (!AreTexturesSampleable(device, textures, count))
		{
			return;
		}

		if (IsVulkan(device))
		{
			vulkan::BindVulkanTextures(device, vulkan::STAGE_FRAGMENT, firstSlot, textures, samplers, count);

			return;
		}

		SDL_GPUTextureSamplerBinding bindings[MAX_BOUND_TEXTURES] = {};
		const u32 bound = std::min(count, MAX_BOUND_TEXTURES);
		GatherNativeTextures(device, textures, bound, bindings);

		for (u32 i = 0; i < bound && samplers != nullptr; ++i)
		{
			if (const render::SamplerResource* sampler = core::FindHandlePoolItem(device.m_Samplers, samplers[i]))
			{
				bindings[i].sampler = sampler->m_Native;
			}
		}

		SDL_BindGPUFragmentSamplers(device.m_RenderPass, firstSlot, bindings, bound);
	}

	void PushVertexUniforms(render::Device& device, u32 slot, const void* data, u32 size)
	{
		if (IsVulkan(device))
		{
			vulkan::PushVulkanUniforms(device, vulkan::STAGE_VERTEX, slot, data, size);

			return;
		}

		SDL_PushGPUVertexUniformData(device.m_CommandBuffer, slot, data, size);
	}

	void PushFragmentUniforms(render::Device& device, u32 slot, const void* data, u32 size)
	{
		if (IsVulkan(device))
		{
			vulkan::PushVulkanUniforms(device, vulkan::STAGE_FRAGMENT, slot, data, size);

			return;
		}

		SDL_PushGPUFragmentUniformData(device.m_CommandBuffer, slot, data, size);
	}

	void PushComputeUniforms(render::Device& device, u32 slot, const void* data, u32 size)
	{
		if (IsVulkan(device))
		{
			vulkan::PushVulkanUniforms(device, vulkan::STAGE_COMPUTE, slot, data, size);

			return;
		}

		SDL_PushGPUComputeUniformData(device.m_CommandBuffer, slot, data, size);
	}

	void PushConstants(render::Device& device, const void* data, u32 size)
	{
		if (IsVulkan(device))
		{
			vulkan::PushVulkanConstants(device, data, size);

			return;
		}

		CORE_LOG_ERROR("render: push constants need native Vulkan with the bindless tier");
	}

	void Draw(render::Device& device, u32 vertexCount, u32 instanceCount, u32 firstVertex, u32 firstInstance)
	{
		if (IsVulkan(device))
		{
			const bool isRecorded = vulkan::VulkanDraw(device, vertexCount, instanceCount, firstVertex, firstInstance);

			device.m_DrawCallsThisFrame += isRecorded ? 1u : 0u;

			return;
		}

		++device.m_DrawCallsThisFrame;
		SDL_DrawGPUPrimitives(device.m_RenderPass, vertexCount, instanceCount, firstVertex, firstInstance);
	}

	void DrawIndexed
	(
		render::Device& device,
		u32 indexCount,
		u32 instanceCount,
		u32 firstIndex,
		i32 vertexOffset,
		u32 firstInstance
	)
	{
		if (IsVulkan(device))
		{
			const bool isRecorded =
				vulkan::VulkanDrawIndexed(device, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);

			device.m_DrawCallsThisFrame += isRecorded ? 1u : 0u;

			return;
		}

		++device.m_DrawCallsThisFrame;
		SDL_DrawGPUIndexedPrimitives(device.m_RenderPass, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
	}

	// SDL GPU: `drawCount` consecutive commands in calls of at most Capabilities::m_MaxDrawIndirectCount draws. SDL reports no
	// limit, so only DeviceDesc::m_MaxDrawIndirectCount splits them here (the Mali-G78 path tested on any GPU); on a Vulkan
	// device without multiDrawIndirect SDL's own backend issues one draw per call (SDL_gpu_vulkan.c,
	// supportsMultiDrawIndirect).
	static void DrawSDLIndirectInCalls(render::Device& device, render::BufferHandle arguments, u32 offset, u32 drawCount)
	{
		const u64 drawsPerCall = std::max(device.m_Capabilities.m_MaxDrawIndirectCount, 1u);
		SDL_GPUBuffer* buffer = GetNative(device, arguments);

		for (u64 first = 0; first < drawCount; first += drawsPerCall)
		{
			SDL_DrawGPUIndexedPrimitivesIndirect
			(
				device.m_RenderPass,
				buffer,
				static_cast<u32>(offset + first * sizeof(SDL_GPUIndexedIndirectDrawCommand)),
				static_cast<u32>(std::min<u64>(drawsPerCall, drawCount - first))
			);

			++device.m_IndirectDrawCallsThisFrame;
		}
	}

	void DrawIndexedIndirect(render::Device& device, render::BufferHandle arguments, u32 offset, u32 drawCount)
	{
		if (IsVulkan(device))
		{
			const bool isRecorded = vulkan::VulkanDrawIndexedIndirect(device, arguments, offset, drawCount);

			device.m_DrawCallsThisFrame += isRecorded ? 1u : 0u;

			return;
		}

		++device.m_DrawCallsThisFrame;
		DrawSDLIndirectInCalls(device, arguments, offset, drawCount);
	}

	void DrawIndexedIndirectCount
	(
		render::Device& device,
		render::BufferHandle arguments,
		u32 offset,
		render::BufferHandle countBuffer,
		u32 countOffset,
		u32 maxDrawCount
	)
	{
		if (IsVulkan(device))
		{
			const bool isRecorded =
				vulkan::VulkanDrawIndexedIndirectCount(device, arguments, offset, countBuffer, countOffset, maxDrawCount);

			device.m_DrawCallsThisFrame += isRecorded ? 1u : 0u;

			return;
		}

		++device.m_DrawCallsThisFrame;
		// SDL GPU has no count buffer: the worst case is drawn, unused commands carry zero instances.
		DrawSDLIndirectInCalls(device, arguments, offset, maxDrawCount);
	}

	bool BeginComputePass
	(
		render::Device& device,
		const render::TextureHandle* readWriteTextures,
		u32 readWriteTextureCount,
		const render::BufferHandle* readWriteBuffers,
		u32 readWriteBufferCount
	)
	{
		if (IsVulkan(device))
		{
			return vulkan::BeginVulkanComputePass
			(
				device,
				readWriteTextures,
				readWriteTextureCount,
				readWriteBuffers,
				readWriteBufferCount
			);
		}

		SDL_GPUStorageTextureReadWriteBinding textureBindings[MAX_BOUND_STORAGE_TEXTURES] = {};
		const u32 boundTextures = std::min(readWriteTextureCount, MAX_BOUND_STORAGE_TEXTURES);

		for (u32 i = 0; i < boundTextures; ++i)
		{
			const render::TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, readWriteTextures[i]);

			textureBindings[i].texture = texture != nullptr ? texture->m_Native : nullptr;
		}

		SDL_GPUStorageBufferReadWriteBinding bufferBindings[MAX_BOUND_STORAGE_BUFFERS] = {};
		const u32 boundBuffers = std::min(readWriteBufferCount, MAX_BOUND_STORAGE_BUFFERS);

		for (u32 i = 0; i < boundBuffers; ++i)
		{
			bufferBindings[i].buffer = GetNative(device, readWriteBuffers[i]);
		}

		device.m_ComputePass = SDL_BeginGPUComputePass
		(
			device.m_CommandBuffer,
			boundTextures > 0 ? textureBindings : nullptr,
			boundTextures,
			boundBuffers > 0 ? bufferBindings : nullptr,
			boundBuffers
		);

		if (device.m_ComputePass == nullptr)
		{
			CORE_LOG_ERROR("render: compute pass failed: %s", SDL_GetError());

			return false;
		}

		return true;
	}

	void BindComputePipeline(render::Device& device, render::ComputePipelineHandle pipeline)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanComputePipeline(device, pipeline);

			return;
		}

		SDL_BindGPUComputePipeline(device.m_ComputePass, GetNative(device, pipeline));
	}

	void BindComputeTextures(render::Device& device, u32 firstSlot, const render::TextureHandle* textures, u32 count)
	{
		if (!AreTexturesSampleable(device, textures, count))
		{
			return;
		}

		if (IsVulkan(device))
		{
			vulkan::BindVulkanTextures(device, vulkan::STAGE_COMPUTE, firstSlot, textures, nullptr, count);

			return;
		}

		SDL_GPUTextureSamplerBinding bindings[MAX_BOUND_TEXTURES] = {};
		const u32 bound = std::min(count, MAX_BOUND_TEXTURES);
		GatherNativeTextures(device, textures, bound, bindings);
		SDL_BindGPUComputeSamplers(device.m_ComputePass, firstSlot, bindings, bound);
	}

	void BindComputeStorageBuffers(render::Device& device, u32 firstSlot, const render::BufferHandle* readOnly, u32 count)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanStorageBuffers(device, vulkan::STAGE_COMPUTE, firstSlot, readOnly, count);

			return;
		}

		SDL_GPUBuffer* natives[MAX_BOUND_STORAGE_BUFFERS] = {};
		const u32 bound = std::min(count, MAX_BOUND_STORAGE_BUFFERS);
		GatherNativeBuffers(device, readOnly, bound, natives);
		SDL_BindGPUComputeStorageBuffers(device.m_ComputePass, firstSlot, natives, bound);
	}

	void Dispatch(render::Device& device, u32 groupCountX, u32 groupCountY, u32 groupCountZ)
	{
		++device.m_DispatchesThisFrame;

		if (IsVulkan(device))
		{
			vulkan::VulkanDispatch(device, groupCountX, groupCountY, groupCountZ);

			return;
		}

		SDL_DispatchGPUCompute(device.m_ComputePass, groupCountX, groupCountY, groupCountZ);
	}

	void EndComputePass(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::EndVulkanComputePass(device);

			return;
		}

		if (device.m_ComputePass != nullptr)
		{
			SDL_EndGPUComputePass(device.m_ComputePass);
			device.m_ComputePass = nullptr;
		}
	}

	void BeginAsyncCompute(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::BeginVulkanAsyncCompute(device);
		}
	}

	void EndAsyncCompute(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::EndVulkanAsyncCompute(device);
		}
	}

	void PushDebugGroup(render::Device& device, const char* name)
	{
		if (name == nullptr || name[0] == 0)
		{
			return;
		}

		if (IsVulkan(device))
		{
			vulkan::PushVulkanDebugGroup(device, name);

			return;
		}

		SDL_PushGPUDebugGroup(device.m_CommandBuffer, name);
	}

	void PopDebugGroup(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::PopVulkanDebugGroup(device);

			return;
		}

		SDL_PopGPUDebugGroup(device.m_CommandBuffer);
	}

	void BeginGPUTimer(render::Device& device, const char* name)
	{
		if (IsVulkan(device))
		{
			vulkan::BeginVulkanGPUTimer(device, name);
		}
	}

	void EndGPUTimer(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::EndVulkanGPUTimer(device);
		}
	}

	bool IsUsingPlannedBarriers(const render::Device& device)
	{
		const bool isVulkan = IsVulkan(device);

		return isVulkan && device.m_ShouldUsePlannedBarriers;
	}

	void BeginPlannedBarriers(render::Device& device)
	{
		if (IsUsingPlannedBarriers(device))
		{
			vulkan::BeginVulkanPlannedBarriers(device);
		}
	}

	void EndPlannedBarriers(render::Device& device)
	{
		if (IsUsingPlannedBarriers(device))
		{
			vulkan::EndVulkanPlannedBarriers(device);
		}
	}

	void RecordTransitions(render::Device& device, const ResourceTransition* transitions, u32 count)
	{
		const bool isUsingPlannedBarriers = IsUsingPlannedBarriers(device);

		if (isUsingPlannedBarriers && count > 0)
		{
			vulkan::RecordVulkanTransitions(device, transitions, count);
		}
	}
} // namespace render
