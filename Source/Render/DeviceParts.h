// Source/Render/DeviceParts.h
// What the .cpp files of the device layer share and nothing outside them needs: the backend test and handle lookups, the
// SDL GPU enum conversions, the upload ring mapping and the frame's read-backs. The public interface is Device.h.

#pragma once

#include <vector>

#include "SDL3/SDL_gpu.h"

#include "Device.h"

#include "Core/BasicTypes.h"

namespace render
{
	// Per call: the backend test and the SDL GPU object behind a handle (nullptr for a dead handle).
	inline bool IsVulkan(const render::Device& device)
	{
		return device.m_Backend == render::DeviceBackend::VULKAN;
	}

	inline SDL_GPUComputePipeline* GetNative(const render::Device& device, render::ComputePipelineHandle handle)
	{
		const render::ComputePipelineResource* resource = core::FindHandlePoolItem(device.m_ComputePipelines, handle);

		return resource ? resource->m_Native : nullptr;
	}

	inline SDL_GPUBuffer* GetNative(const render::Device& device, render::BufferHandle handle)
	{
		const render::BufferResource* resource = core::FindHandlePoolItem(device.m_Buffers, handle);

		return resource ? resource->m_Native : nullptr;
	}

	inline SDL_GPUTexture* GetNative(const render::Device& device, render::TextureHandle handle)
	{
		const render::TextureResource* resource = core::FindHandlePoolItem(device.m_Textures, handle);

		return resource ? resource->m_Native : nullptr;
	}

	inline SDL_GPUGraphicsPipeline* GetNative(const render::Device& device, render::GraphicsPipelineHandle handle)
	{
		const render::GraphicsPipelineResource* resource = core::FindHandlePoolItem(device.m_GraphicsPipelines, handle);

		return resource ? resource->m_Native : nullptr;
	}

	// SDL GPU forms of the renderer's enums.
	SDL_GPUTextureFormat ToSDL(TextureFormat format);

	SDL_GPUVertexElementFormat ToSDL(VertexFormat format);

	SDL_GPUSampleCount ToSDLSampleCount(u32 count);

	SDL_GPULoadOp ToSDL(LoadOp op);

	SDL_GPUStoreOp ToSDL(StoreOp op);

	// The SDL GPU upload ring, mapped while the CPU writes into it.
	void MapRing(Device& device);

	void UnmapRing(Device& device);

	// The SDL GPU read-backs of a frame, recorded and delivered by EndFrame.
	void RecordTextureDownloads
	(
		Device& device,
		std::vector<SDL_GPUTransferBuffer*>& textureDownloads,
		std::vector<u32>& textureDownloadBytes,
		bool& areReadbacksComplete
	);

	void RecordBufferDownloads
	(
		Device& device,
		std::vector<SDL_GPUTransferBuffer*>& bufferDownloads,
		bool& areReadbacksComplete
	);

	void DeliverBufferDownloads
	(
		Device& device,
		const std::vector<SDL_GPUTransferBuffer*>& bufferDownloads,
		bool isSubmitted,
		bool& areReadbacksComplete
	);

	void DeliverTextureDownloads
	(
		Device& device,
		const std::vector<SDL_GPUTransferBuffer*>& textureDownloads,
		const std::vector<u32>& textureDownloadBytes,
		bool isSubmitted,
		bool& areReadbacksComplete
	);
} // namespace render
