// Source/Render/DeviceTransfers.cpp
// Data to and from the GPU: the upload ring, the queued copies into buffers and textures, and the read-backs of
// buffers and textures.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "SDL3/SDL.h"
#include "SDL3/SDL_gpu.h"

#include "Device.h"
#include "DeviceParts.h"
#include "IBL.h" // CUBE_FACE_COUNT
#include "TextureUploadRegions.h"
#include "Vulkan/VulkanDevice.h"

#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{
	// The ring is full. SDL GPU: run the pending copies; MapRing cycles to fresh memory. Vulkan: the recorded copies still read
	// the ring, so the frame so far is submitted and waited for before the ring starts over. Never inside a render or compute
	// pass: the copies would land inside it (SDL cannot open a copy pass there; Vulkan cannot copy inside dynamic rendering).
	bool RecycleUploadRing(render::Device& device)
	{
		if (IsVulkan(device))
		{
			return render::vulkan::RecycleVulkanUploadRing(device);
		}

		if (render::HasOpenSDLPass(device))
		{
			CORE_LOG_ERROR("render: upload ring cannot be recycled inside a render or compute pass");

			return false;
		}

		FlushUploads(device);

		return device.m_UploadRingMemory != nullptr;
	}

	// `size` bytes of the ring, aligned, recycling it when they do not fit after what is already there. nullptr when `size` is
	// larger than the whole ring or the recycle failed.
	u8* ReserveRing(render::Device& device, u32 size, u32& start)
	{
		if (size > render::UPLOAD_RING_BYTES || device.m_UploadRingMemory == nullptr)
		{
			return nullptr;
		}

		start = (device.m_UploadRingOffset + render::UPLOAD_ALIGNMENT - 1) & ~(render::UPLOAD_ALIGNMENT - 1);

		if (static_cast<u64>(start) + size > render::UPLOAD_RING_BYTES)
		{
			if (!RecycleUploadRing(device)) // the ring starts over
			{
				return nullptr;
			}
			start = 0;
		}

		device.m_UploadRingOffset = start + size;
		device.m_BytesUploadedThisFrame += size;

		return device.m_UploadRingMemory + start;
	}

	// Where the bands of one texture level go.
	struct TextureUploadTarget
	{
		render::TextureHandle m_Destination;
		u32 m_Width = 0;
		u32 m_Mip = 0;
		u32 m_Layer = 0;
	};

	// Copies each band of `pixels` into the upload ring and queues its copy; false when the ring has no room for a band.
	bool QueueTextureUploadRegions
	(
		render::Device& device,
		const TextureUploadTarget& target,
		const void* pixels,
		const std::vector<render::TextureUploadRegion>& regions
	)
	{
		for (const render::TextureUploadRegion& region : regions)
		{
			u32 start = 0;
			u8* ringBytes = ReserveRing(device, region.m_Bytes, start);

			if (ringBytes == nullptr)
			{
				return false;
			}

			std::memcpy(ringBytes, static_cast<const u8*>(pixels) + region.m_SourceOffset, region.m_Bytes);

			render::UploadCopy copy;
			copy.m_SourceOffset = start;
			copy.m_Size = region.m_Bytes;
			copy.m_DestinationTexture = target.m_Destination;
			copy.m_TextureWidth = target.m_Width;
			copy.m_TextureHeight = region.m_RowCount;
			copy.m_TextureFirstRow = region.m_FirstRow;
			copy.m_TextureMip = target.m_Mip;
			copy.m_TextureLayer = target.m_Layer;
			device.m_PendingCopies.push_back(copy);
		}

		return true;
	}
} // namespace

namespace
{
	// Creates the download transfer buffer of a texture readback; nullptr for zero bytes (no buffer asked for) or a failure.
	SDL_GPUTransferBuffer* CreateReadbackTransferBuffer(const render::Device& device, u32 bytes)
	{
		if (bytes == 0)
		{
			return nullptr;
		}

		const SDL_GPUTransferBufferCreateInfo info =
		{
			.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
			.size = bytes,
			.props = 0,
		};

		SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(device.m_Native, &info);

		if (transfer == nullptr)
		{
			// SDL checks its arguments for NULL only in debug builds: the copy is skipped, not recorded with a null object.
			CORE_LOG_ERROR("render: the readback transfer buffer of %u bytes failed: %s", bytes, SDL_GetError());
		}

		return transfer;
	}
} // namespace

namespace render
{
	void MapRing(render::Device& device)
	{
		device.m_UploadRingMemory = static_cast<u8*>(SDL_MapGPUTransferBuffer(device.m_Native, device.m_UploadRing, true));

		device.m_UploadRingOffset = 0;
	}

	void UnmapRing(render::Device& device)
	{
		if (device.m_UploadRingMemory != nullptr)
		{
			SDL_UnmapGPUTransferBuffer(device.m_Native, device.m_UploadRing);
			device.m_UploadRingMemory = nullptr;
		}
	}

	void QueueBufferReadback(render::Device& device, render::BufferHandle source, u32 size, std::vector<u8>* destination)
	{
		// The copy is recorded at EndFrame with this size: one past the buffer's end is an out-of-range copy command (undefined
		// on the GPU), so it is refused here, where the caller still gets a log line with the numbers.
		const render::BufferResource* resource = core::FindHandlePoolItem(device.m_Buffers, source);

		if (destination == nullptr || resource == nullptr || size == 0 || size > resource->m_Size)
		{
			CORE_LOG_ERROR
			(
				"render: readback of %u bytes refused: %s",
				size,
				resource == nullptr
					? "the buffer does not exist"
					: "zero size, no destination, or the buffer is smaller"
			);

			return;
		}

		device.m_BufferReadbacks.push_back
		(
			{
				.m_Source = source,
				.m_Size = size,
				.m_Destination = destination,
			}
		);
	}

	void QueueTextureReadback(render::Device& device, render::TextureHandle source, std::vector<u8>* destination)
	{
		// The level size is checked here, where the caller still gets a log line; EndFrame records one download per request.
		const render::TextureResource* resource = core::FindHandlePoolItem(device.m_Textures, source);
		const u64 levelBytes =
			resource != nullptr
				? TextureLevelBytes(resource->m_Format, resource->m_Width, resource->m_Height)
				: 0;

		// neither API copies the samples of a multisampled image to a buffer: its resolve target is read back instead
		const bool isMultisampled = resource != nullptr && resource->m_SampleCount > render::SINGLE_SAMPLE;

		if (destination == nullptr || levelBytes == 0 || levelBytes > UINT32_MAX || isMultisampled)
		{
			const char* reason = "no destination, or the level does not fit a transfer buffer";
			reason = isMultisampled ? "the texture is multisampled (read back its resolve target)" : reason;
			reason = resource == nullptr ? "the texture does not exist" : reason;
			constexpr const char* MESSAGE = "render: texture readback of %llu bytes refused: %s";
			CORE_LOG_ERROR(MESSAGE, static_cast<unsigned long long>(levelBytes), reason);

			return;
		}

		device.m_TextureReadbacks.push_back({ .m_Source = source, .m_Destination = destination });
	}

	// Records one queued copy into the open SDL copy pass; a destination with no native object is skipped.
	void RecordSDLUploadCopy(const render::Device& device, SDL_GPUCopyPass* pass, const UploadCopy& copy)
	{
		// A destination destroyed (or never created) after its copy was queued has no native object: skip the copy, as the
		// native Vulkan backend does. SDL checks for NULL only in its debug mode, and the driver dereferences it.
		if (!core::IsNullHandle(copy.m_DestinationTexture))
		{
			SDL_GPUTexture* texture = GetNative(device, copy.m_DestinationTexture);

			if (texture == nullptr)
			{
				return;
			}

			const SDL_GPUTextureTransferInfo textureSource =
			{
				.transfer_buffer = device.m_UploadRing,
				.offset = copy.m_SourceOffset,
				// 0: the rows follow each other. A length in pixels must be a multiple of the block of a compressed format, which
				// the width of a small mip level is not.
				.pixels_per_row = 0,
				.rows_per_layer = 0,
			};

			SDL_GPUTextureRegion textureDestination = {};
			textureDestination.texture = texture;
			textureDestination.mip_level = copy.m_TextureMip;
			textureDestination.layer = copy.m_TextureLayer;
			textureDestination.y = copy.m_TextureFirstRow;
			textureDestination.w = copy.m_TextureWidth;
			textureDestination.h = copy.m_TextureHeight;
			textureDestination.d = 1;
			SDL_UploadToGPUTexture(pass, &textureSource, &textureDestination, false);

			return;
		}

		SDL_GPUBuffer* buffer = GetNative(device, copy.m_DestinationBuffer);

		if (buffer == nullptr)
		{
			return;
		}

		const SDL_GPUTransferBufferLocation source =
		{
			.transfer_buffer = device.m_UploadRing,
			.offset = copy.m_SourceOffset,
		};

		const SDL_GPUBufferRegion destination =
		{
			.buffer = buffer,
			.offset = copy.m_DestinationOffset,
			.size = copy.m_Size,
		};

		SDL_UploadToGPUBuffer(pass, &source, &destination, false);
	}

	void FlushUploads(render::Device& device)
	{
		PROFILE_ZONE("render::FlushUploads");

		if (IsVulkan(device))
		{
			vulkan::FlushVulkanUploads(device);

			return;
		}

		if (device.m_PendingCopies.empty())
		{
			return;
		}

		// A copy pass cannot start inside a render or compute pass: uploads are flushed between passes.
		if (HasOpenSDLPass(device))
		{
			CORE_LOG_ERROR("render: uploads cannot be flushed while a render or compute pass is open");

			return;
		}

		UnmapRing(device);
		SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_CommandBuffer);

		for (const UploadCopy& copy : device.m_PendingCopies)
		{
			RecordSDLUploadCopy(device, pass, copy);
		}

		SDL_EndGPUCopyPass(pass);
		device.m_PendingCopies.clear();
		++device.m_RingFlushesThisFrame;
		MapRing(device);
	}

	void* BeginUploadToBuffer(render::Device& device, render::BufferHandle destination, u32 offset, u32 size)
	{
		// offset + size in u64 (two u32 values can wrap) against the buffer's own size: the copy is recorded later, so a bad range
		// would otherwise only show up as a GPU fault or a write into a neighbouring allocation.
		const render::BufferResource* resource = core::FindHandlePoolItem(device.m_Buffers, destination);

		if (resource == nullptr || static_cast<u64>(offset) + size > resource->m_Size)
		{
			CORE_LOG_ERROR
			(
				"render: upload of %u bytes at offset %u refused: %s",
				size,
				offset,
				resource == nullptr
					? "the buffer does not exist"
					: "it is past the end of the buffer"
			);

			return nullptr;
		}

		u32 start = 0;
		u8* target = ReserveRing(device, size, start);

		if (target == nullptr)
		{
			return nullptr;
		}

		UploadCopy copy;
		copy.m_SourceOffset = start;
		copy.m_DestinationBuffer = destination;
		copy.m_DestinationOffset = offset;
		copy.m_Size = size;
		device.m_PendingCopies.push_back(copy);

		return target;
	}

	bool UploadToTexture(render::Device& device, render::TextureHandle destination, const u8* rgba, u32 width, u32 height)
	{
		const u64 bytes = TextureLevelBytes(render::TextureFormat::RGBA8, width, height);

		if (bytes > UINT32_MAX)
		{
			return false;
		}

		return UploadToTextureLevel(device, destination, rgba, static_cast<u32>(bytes), width, height, 0, 0);
	}

	bool UploadToTextureLevel
	(
		render::Device& device,
		render::TextureHandle destination,
		const void* pixels,
		u32 bytes,
		u32 width,
		u32 height,
		u32 mip,
		u32 layer
	)
	{
		const render::TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, destination);

		const bool isVulkan = IsVulkan(device);
		const bool hasOpenPass = HasOpenSDLPass(device);
		const bool isPassOpenOnSDL = !isVulkan && hasOpenPass; // an SDL copy pass cannot nest

		if (texture == nullptr || pixels == nullptr || isPassOpenOnSDL)
		{
			return false;
		}

		// A buffer-to-image copy needs a single-sample destination, and a multisampled texture has no transfer usage either:
		// refused before any upload memory is reserved.
		if (texture->m_SampleCount > render::SINGLE_SAMPLE)
		{
			constexpr const char* MESSAGE = "render: upload refused: the texture has %u samples (uploads need one)";
			CORE_LOG_ERROR(MESSAGE, texture->m_SampleCount);

			return false;
		}

		// The copy is recorded later: a level the texture does not have would only show up as a GPU fault.
		const u32 layerCount = texture->m_Type == TextureType::TEXTURE_CUBE ? CUBE_FACE_COUNT : 1u;

		const bool hasLevelAndLayer = mip < texture->m_MipLevels && layer < layerCount;

		// The level size is read only for a level the texture has: a shift by mip is undefined beyond the width of the type.
		const u32 levelWidth = hasLevelAndLayer ? std::max(1u, texture->m_Width >> mip) : 0u;
		const u32 levelHeight = hasLevelAndLayer ? std::max(1u, texture->m_Height >> mip) : 0u;

		if (!hasLevelAndLayer || width != levelWidth || height != levelHeight)
		{
			CORE_LOG_ERROR
			(
				"render: upload of %ux%u to mip %u, layer %u refused: the texture is %ux%u, mips %u, layers %u",
				width,
				height,
				mip,
				layer,
				texture->m_Width,
				texture->m_Height,
				texture->m_MipLevels,
				layerCount
			);

			return false;
		}

		const u64 levelBytes = TextureLevelBytes(texture->m_Format, width, height);

		if (levelBytes == 0 || bytes < levelBytes)
		{
			CORE_LOG_ERROR
			(
				"render: upload of %ux%u mip %u: %u bytes given, the level needs %llu",
				width,
				height,
				mip,
				bytes,
				static_cast<unsigned long long>(levelBytes)
			);

			return false;
		}

		// One band when the level fits the ring; a 4096x4096 RGBA8 level (64 MiB) goes in two through the 32 MiB ring.
		std::vector<TextureUploadRegion> regions;
		PlanTextureUploadRegions(width, height, texture->m_Format, render::UPLOAD_RING_BYTES, regions);

		if (regions.empty())
		{
			CORE_LOG_ERROR("render: one block row of a %ux%u level does not fit the upload ring", width, height);

			return false;
		}

		const TextureUploadTarget target =
		{
			.m_Destination = destination,
			.m_Width = width,
			.m_Mip = mip,
			.m_Layer = layer,
		};

		return QueueTextureUploadRegions(device, target, pixels, regions);
	}

	bool UploadToBuffer(render::Device& device, render::BufferHandle destination, u32 offset, const void* data, u32 size)
	{
		if (size > 0 && data == nullptr)
		{
			return false;
		}

		u32 done = 0;

		while (done < size)
		{
			const u32 chunk = std::min(size - done, render::UPLOAD_RING_BYTES);
			void* target = BeginUploadToBuffer(device, destination, offset + done, chunk);

			if (target == nullptr)
			{
				return false;
			}

			std::memcpy(target, static_cast<const u8*>(data) + done, chunk);
			done += chunk;
		}

		return true;
	}

	u32 RecordTextureReadback(Device& device, TextureHandle source)
	{
		const TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, source);
		const u64 bytes = texture != nullptr ? TextureLevelBytes(texture->m_Format, texture->m_Width, texture->m_Height) : 0;
		const size_t requestCount = device.m_TextureReadbacks.size();

		if (texture == nullptr ||
			texture->m_SampleCount != SINGLE_SAMPLE ||
			bytes == 0 ||
			bytes > UINT32_MAX ||
			requestCount >= INVALID_TEXTURE_READBACK)
		{
			return INVALID_TEXTURE_READBACK;
		}

		TextureReadback request = { .m_Source = source, .m_Size = static_cast<u32>(bytes) };

		if (IsVulkan(device))
		{
			if (device.m_Vulkan == nullptr)
			{
				return INVALID_TEXTURE_READBACK;
			}

			const bool isRecorded = vulkan::RecordVulkanTextureReadback(device, request);

			if (!isRecorded)
			{
				return INVALID_TEXTURE_READBACK;
			}
		}
		else
		{
			const bool hasOpenPass = HasOpenSDLPass(device);

			if (device.m_CommandBuffer == nullptr || hasOpenPass)
			{
				return INVALID_TEXTURE_READBACK;
			}

			FlushUploads(device);
			SDL_GPUTransferBuffer* transfer = CreateReadbackTransferBuffer(device, request.m_Size);

			if (transfer == nullptr)
			{
				return INVALID_TEXTURE_READBACK;
			}

			SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_CommandBuffer);
			SDL_GPUTextureRegion region = {};
			region.texture = texture->m_Native;
			region.w = texture->m_Width;
			region.h = texture->m_Height;
			region.d = 1;
			const SDL_GPUTextureTransferInfo target =
			{
				.transfer_buffer = transfer,
				.pixels_per_row = texture->m_Width,
				.rows_per_layer = texture->m_Height,
			};

			SDL_DownloadFromGPUTexture(pass, &region, &target);
			SDL_EndGPUCopyPass(pass);
			request.m_StagingBuffer = reinterpret_cast<u64>(transfer);
		}

		const u32 requestIndex = static_cast<u32>(device.m_TextureReadbacks.size());
		device.m_TextureReadbacks.push_back(request);

		return requestIndex;
	}

	bool SetTextureReadbackDestination(Device& device, u32 requestIndex, std::vector<u8>& destination)
	{
		const size_t requestCount = device.m_TextureReadbacks.size();

		if (requestIndex >= requestCount || device.m_TextureReadbacks[requestIndex].m_StagingBuffer == 0)
		{
			return false;
		}

		destination.clear();
		device.m_TextureReadbacks[requestIndex].m_Destination = &destination;

		return true;
	}

	// Records one download per queued texture readback in one copy pass. A slot stays (nullptr) for a skipped request so
	// index i still matches m_TextureReadbacks[i].
	void RecordTextureDownloads
	(
		render::Device& device,
		std::vector<SDL_GPUTransferBuffer*>& textureDownloads,
		std::vector<u32>& textureDownloadBytes,
		bool& areReadbacksComplete
	)
	{
		const bool hasOpenPass = HasOpenSDLPass(device);

		if (hasOpenPass)
		{
			CORE_LOG_ERROR("render: texture readback refused while a render or compute pass is open");
			areReadbacksComplete = false;
		}

		SDL_GPUCopyPass* pass = hasOpenPass ? nullptr : SDL_BeginGPUCopyPass(device.m_CommandBuffer);

		for (const TextureReadback& readback : device.m_TextureReadbacks)
		{
			if (readback.m_StagingBuffer != 0)
			{
				textureDownloads.push_back(reinterpret_cast<SDL_GPUTransferBuffer*>(readback.m_StagingBuffer));
				textureDownloadBytes.push_back(readback.m_Size);
				continue;
			}

			if (pass == nullptr)
			{
				textureDownloads.push_back(nullptr);
				textureDownloadBytes.push_back(0);
				continue;
			}

			// A texture destroyed since the request is skipped; the size fit in u32 when it was queued (QueueTextureReadback).
			const render::TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, readback.m_Source);

			const u32 bytes = texture != nullptr
				? static_cast<u32>(TextureLevelBytes(texture->m_Format, texture->m_Width, texture->m_Height))
				: 0;
			SDL_GPUTransferBuffer* transfer = CreateReadbackTransferBuffer(device, bytes);

			textureDownloads.push_back(transfer);
			textureDownloadBytes.push_back(bytes);

			if (transfer == nullptr)
			{
				areReadbacksComplete = false; // the source is gone, or no transfer buffer
				continue;
			}

			SDL_GPUTextureRegion region = {};
			region.texture = texture->m_Native;
			region.w = texture->m_Width;
			region.h = texture->m_Height;
			region.d = 1;
			const SDL_GPUTextureTransferInfo destination =
			{
				.transfer_buffer = transfer,
				.offset = 0,
				.pixels_per_row = texture->m_Width,
				.rows_per_layer = texture->m_Height,
			};

			SDL_DownloadFromGPUTexture(pass, &region, &destination);
		}

		if (pass != nullptr)
		{
			SDL_EndGPUCopyPass(pass);
		}
	}

	// Records one download per queued buffer readback in one copy pass.
	void RecordBufferDownloads
	(
		render::Device& device,
		std::vector<SDL_GPUTransferBuffer*>& bufferDownloads,
		bool& areReadbacksComplete
	)
	{
		if (HasOpenSDLPass(device))
		{
			CORE_LOG_ERROR("render: buffer readback refused while a render or compute pass is open");
			areReadbacksComplete = false;

			return;
		}

		SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_CommandBuffer);

		for (const BufferReadback& readback : device.m_BufferReadbacks)
		{
			const SDL_GPUTransferBufferCreateInfo info =
			{
				.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
				.size = readback.m_Size,
				.props = 0,
			};

			// Same skip rules as native Vulkan (VulkanTransfers.cpp): a source destroyed since the request, an empty size or a
			// transfer buffer that failed record nothing. The slot stays (nullptr) so index i still matches the request.
			SDL_GPUBuffer* sourceNative = GetNative(device, readback.m_Source);
			SDL_GPUTransferBuffer* transfer =
				sourceNative != nullptr && readback.m_Size != 0
					? SDL_CreateGPUTransferBuffer(device.m_Native, &info)
					: nullptr;
			bufferDownloads.push_back(transfer);

			if (transfer == nullptr)
			{
				CORE_LOG_ERROR("render: a buffer readback of %u bytes was skipped", readback.m_Size);

				// nothing was asked for
				areReadbacksComplete = areReadbacksComplete && readback.m_Size == 0;
				continue;
			}

			const SDL_GPUBufferRegion source =
			{
				.buffer = sourceNative,
				.offset = 0,
				.size = readback.m_Size,
			};

			const SDL_GPUTransferBufferLocation destination =
			{
				.transfer_buffer = transfer,
				.offset = 0,
			};

			SDL_DownloadFromGPUBuffer(pass, &source, &destination);
		}

		SDL_EndGPUCopyPass(pass);
	}

	// Maps a finished download transfer buffer and copies byteCount bytes into the caller's vector; logs and clears the
	// completeness flag when the mapping fails. what names the readback type in the log line.
	void CopyOutDownload
	(
		render::Device& device,
		SDL_GPUTransferBuffer* transfer,
		std::vector<u8>& destination,
		u32 byteCount,
		const char* what,
		bool& areReadbacksComplete
	)
	{
		const void* mapped = SDL_MapGPUTransferBuffer(device.m_Native, transfer, false);

		if (mapped == nullptr)
		{
			CORE_LOG_ERROR("render: a %s readback could not be mapped: %s", what, SDL_GetError());

			areReadbacksComplete = false;

			return;
		}

		destination.assign(static_cast<const u8*>(mapped), static_cast<const u8*>(mapped) + byteCount);
		SDL_UnmapGPUTransferBuffer(device.m_Native, transfer);
	}

	void DeliverBufferDownloads
	(
		render::Device& device,
		const std::vector<SDL_GPUTransferBuffer*>& bufferDownloads,
		bool isSubmitted,
		bool& areReadbacksComplete
	)
	{
		for (size_t i = 0; i < bufferDownloads.size(); ++i)
		{
			const BufferReadback& readback = device.m_BufferReadbacks[i];

			if (bufferDownloads[i] == nullptr)
			{
				continue; // skipped above
			}

			if (isSubmitted && readback.m_Destination != nullptr)
			{
				CopyOutDownload
				(
					device,
					bufferDownloads[i],
					*readback.m_Destination,
					readback.m_Size,
					"buffer",
					areReadbacksComplete
				);
			}

			SDL_ReleaseGPUTransferBuffer(device.m_Native, bufferDownloads[i]);
		}
	}

	void DeliverTextureDownloads
	(
		render::Device& device,
		const std::vector<SDL_GPUTransferBuffer*>& textureDownloads,
		const std::vector<u32>& textureDownloadBytes,
		bool isSubmitted,
		bool& areReadbacksComplete
	)
	{
		for (size_t i = 0; i < textureDownloads.size(); ++i)
		{
			if (textureDownloads[i] == nullptr)
			{
				continue; // skipped above
			}

			if (isSubmitted && device.m_TextureReadbacks[i].m_Destination != nullptr)
			{
				CopyOutDownload
				(
					device,
					textureDownloads[i],
					*device.m_TextureReadbacks[i].m_Destination,
					textureDownloadBytes[i],
					"texture",
					areReadbacksComplete
				);
			}

			SDL_ReleaseGPUTransferBuffer(device.m_Native, textureDownloads[i]);
		}
	}
} // namespace render
