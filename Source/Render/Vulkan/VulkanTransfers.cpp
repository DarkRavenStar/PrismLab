// Source/Render/Vulkan/VulkanTransfers.cpp
// Native Vulkan backend, transfers: the uploads of the upload ring and the texture and buffer readbacks.

#include <bit>
#include <vector>

#include "VulkanCommandsParts.h"
#include "VulkanMemory.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{

	render::vulkan::PendingReadback CreateReadback(render::vulkan::VulkanDevice& vk, u32 size, std::vector<u8>* destination)
	{
		render::vulkan::PendingReadback readback;
		readback.m_Size = size;
		readback.m_Destination = destination;

		readback.m_Buffer = CreateMappedBuffer
		(
			vk,
			size,
			VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			&readback.m_Allocation,
			&readback.m_Mapped,
			"Readback",
			true
		);

		return readback;
	}
} // namespace

namespace render
{
	namespace vulkan
	{
		// The CPU reads the readback buffers after the frame's wait: the copies' writes are made visible to those reads.
		void HostReadBarrier(VkCommandBuffer commandBuffer)
		{
			const VkMemoryBarrier2 barrier =
			{
				.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
				.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
				.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
				.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
				.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
			};

			const VkDependencyInfo dependency =
			{
				.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
				.memoryBarrierCount = 1,
				.pMemoryBarriers = &barrier,
			};

			vkCmdPipelineBarrier2(commandBuffer, &dependency);
		}

		// Records the copy of one upload into its destination buffer; a stale destination skips it.
		static void RecordBufferUpload
		(
			render::Device& device,
			const render::vulkan::VulkanFrameSlot& frameSlot,
			const UploadCopy& copy
		)
		{
			const render::vulkan::VulkanBuffer* destination = FindBuffer(device, copy.m_DestinationBuffer);

			if (destination == nullptr)
			{
				return;
			}

			const VkBufferCopy region =
			{
				.srcOffset = copy.m_SourceOffset,
				.dstOffset = copy.m_DestinationOffset,
				.size = copy.m_Size,
			};

			vkCmdCopyBuffer(device.m_Vulkan->m_CommandBuffer, frameSlot.m_UploadRing, destination->m_Buffer, 1, &region);
		}

		// Records the copy of one upload into its destination texture; a stale destination skips it.
		static void RecordTextureUpload
		(
			render::Device& device,
			const render::vulkan::VulkanFrameSlot& frameSlot,
			const UploadCopy& copy
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::VulkanTexture* texture = FindTexture(device, copy.m_DestinationTexture);

			if (texture == nullptr)
			{
				return;
			}

			Transition(vk, *texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			// Row length and image height 0: the band is tightly packed. Giving the pixel width instead breaks the VkBufferImageCopy
			// rule for block-compressed formats (a multiple of the block width) on mips such as 10x6 or 2x1. The band starts at
			// its first row and covers whole rows; the last band of a block-compressed level ends at the level's bottom edge.
			const VkBufferImageCopy region =
			{
				.bufferOffset = copy.m_SourceOffset,
				.bufferRowLength = 0,
				.bufferImageHeight = 0,
				.imageSubresource =
				{
					.aspectMask = texture->m_Aspect,
					.mipLevel = copy.m_TextureMip,
					.baseArrayLayer = copy.m_TextureLayer,
					.layerCount = 1,
				},
				.imageOffset = { .x = 0, .y = static_cast<i32>(copy.m_TextureFirstRow), .z = 0 },
				.imageExtent =
				{
					.width = copy.m_TextureWidth,
					.height = copy.m_TextureHeight,
					.depth = 1,
				},
			};

			vkCmdCopyBufferToImage
			(
				vk.m_CommandBuffer,
				frameSlot.m_UploadRing,
				texture->m_Image,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				1,
				&region
			);
		}

		void FlushVulkanUploads(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			const bool isCopyListEmpty = device.m_PendingCopies.empty();

			if (isCopyListEmpty || vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return;
			}

			// Copies are recorded on the graphics queue between passes: its family owns the images, and copies are not allowed inside
			// dynamic rendering. An async-compute section flushes the uploads before it starts (BeginVulkanAsyncCompute).
			CORE_ASSERT(vk.m_RecordingQueue == &vk.m_Graphics && !vk.m_IsRenderPassOpen && !vk.m_IsComputePassOpen);

			const render::vulkan::VulkanFrameSlot& frameSlot = vk.m_FrameSlots[vk.m_CurrentFrameSlot];
			FlushMapped(vk, frameSlot.m_UploadRingAllocation, 0, device.m_UploadRingOffset);
			// earlier reads of the destinations finish before the copies overwrite them
			RecordFullBarrier(device);

			for (const UploadCopy& copy : device.m_PendingCopies)
			{
				if (core::IsNullHandle(copy.m_DestinationTexture))
				{
					RecordBufferUpload(device, frameSlot, copy);

					continue;
				}

				RecordTextureUpload(device, frameSlot, copy);
			}

			for (const UploadCopy& copy : device.m_PendingCopies)
			{
				if (render::vulkan::VulkanTexture* texture = FindTexture(device, copy.m_DestinationTexture))
				{
					Transition(vk, *texture, texture->m_RestingLayout);
				}
			}

			RecordFullBarrier(device);
			device.m_PendingCopies.clear();
			++device.m_RingFlushesThisFrame;
		}

		bool RecycleVulkanUploadRing(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			// Only on the graphics queue, outside passes (see FlushVulkanUploads). Inside an async-compute section the submission
			// below would go to the compute queue while the wait is on the graphics timeline, and the ring would be reused too early.
			CORE_ASSERT(vk.m_RecordingQueue == &vk.m_Graphics && !vk.m_IsRenderPassOpen && !vk.m_IsComputePassOpen);

			if (vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return false;
			}

			render::vulkan::FlushVulkanUploads(device);
			render::vulkan::CommandQueue& queue = *vk.m_RecordingQueue;
			bool isDone = SubmitRecording(vk);

			if (isDone)
			{
				const u64 waitStart = profile::CurrentTimeMicroseconds();
				isDone = WaitForQueue(vk, queue);
				device.m_GpuWaitMilliseconds += static_cast<double>(profile::CurrentTimeMicroseconds() - waitStart) * 0.001;
			}

			if (!isDone)
			{
				CORE_LOG_ERROR("render: the upload ring could not be recycled (submit or wait failed)");

				return false;
			}

			AdvanceCompletedFrames(vk);
			// Everything this queue was given this frame is finished, so its command buffers can be reused: a frame may recycle the
			// ring any number of times. The timestamp reset and the frame-start timestamp were in the first buffer and have
			// executed; later timestamps go into the new buffers.
			ResetFrameCommands(vk, GetFrameCommands(vk, queue));

			if (!BeginCommandBuffer(vk, queue))
			{
				return false;
			}

			ResetBindings(vk);
			device.m_UploadRingOffset = 0;

			return true;
		}

		bool RecordVulkanTextureReadback(Device& device, TextureReadback& request)
		{
			VulkanDevice& vk = *device.m_Vulkan;
			VulkanTexture* texture = FindTexture(device, request.m_Source);
			const TextureResource* record = core::FindHandlePoolItem(device.m_Textures, request.m_Source);

			if (texture == nullptr ||
				record == nullptr ||
				!vk.m_IsFrameOpen ||
				vk.m_CommandBuffer == VK_NULL_HANDLE ||
				vk.m_RecordingQueue != &vk.m_Graphics ||
				vk.m_IsRenderPassOpen ||
				vk.m_IsComputePassOpen)
			{
				return false;
			}

			FlushVulkanUploads(device);
			const u32 size = static_cast<u32>(TextureLevelBytes(record->m_Format, record->m_Width, record->m_Height));
			const PendingReadback readback = CreateReadback(vk, size, request.m_Destination);

			if (readback.m_Buffer == VK_NULL_HANDLE)
			{
				return false;
			}

			const VkImageLayout previous = texture->m_Layout;
			Transition(vk, *texture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
			const VkBufferImageCopy region =
			{
				.imageSubresource =
				{
					.aspectMask = texture->m_Aspect,
					.mipLevel = 0,
					.baseArrayLayer = 0,
					.layerCount = 1,
				},
				.imageExtent =
				{
					.width = record->m_Width,
					.height = record->m_Height,
					.depth = 1,
				},
			};

			vkCmdCopyImageToBuffer
			(
				vk.m_CommandBuffer,
				texture->m_Image,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				readback.m_Buffer,
				1,
				&region
			);

			// This copy can be submitted before EndFrame by a ring recycle or a queue switch.
			HostReadBarrier(vk.m_CommandBuffer);

			// Planned copy passes stay in TRANSFER_SRC for the next planned transition; standalone copies restore rest.
			Transition(vk, *texture, previous == VK_IMAGE_LAYOUT_UNDEFINED ? texture->m_RestingLayout : previous);
			request.m_StagingBuffer = std::bit_cast<u64>(readback.m_Buffer);
			request.m_StagingAllocation = readback.m_Allocation;
			request.m_Mapped = readback.m_Mapped;
			request.m_Size = size;

			return true;
		}

		// Moves ownership of immediate copies to the finishing list, including when recording was dropped later.
		void CollectRecordedReadbacks(Device& device, std::vector<PendingReadback>& readbacks)
		{
			for (TextureReadback& request : device.m_TextureReadbacks)
			{
				if (request.m_StagingBuffer == 0)
				{
					continue;
				}

				readbacks.push_back
				(
					{
						.m_Buffer = std::bit_cast<VkBuffer>(request.m_StagingBuffer),
						.m_Allocation = static_cast<VmaAllocation>(request.m_StagingAllocation),
						.m_Mapped = request.m_Mapped,
						.m_Size = request.m_Size,
						.m_Destination = request.m_Destination,
					}
				);

				request.m_StagingBuffer = 0;
			}
		}

		// Deferred requests are recorded at frame end; immediate requests already own a staging copy.
		bool RecordTextureReadbacks(Device& device, std::vector<PendingReadback>& readbacks)
		{
			bool isEveryReadbackRecorded = true;

			for (TextureReadback& request : device.m_TextureReadbacks)
			{
				if (request.m_StagingBuffer != 0)
				{
					continue; // an immediate request already owns its staging copy
				}

				const bool isRecorded = RecordVulkanTextureReadback(device, request);

				if (!isRecorded)
				{
					CORE_LOG_ERROR("render: a texture readback could not be recorded");
					isEveryReadbackRecorded = false;
				}
			}

			CollectRecordedReadbacks(device, readbacks);
			device.m_TextureReadbacks.clear();

			return isEveryReadbackRecorded;
		}

		// Queued buffer readbacks, after a full barrier. False when a request got no bytes.
		bool RecordBufferReadbacks
		(
			render::Device& device,
			render::vulkan::VulkanDevice& vk,
			std::vector<PendingReadback>& readbacks
		)
		{
			bool isEveryReadbackRecorded = true;

			if (device.m_BufferReadbacks.empty())
			{
				return true;
			}

			RecordFullBarrier(device);

			for (const BufferReadback& request : device.m_BufferReadbacks)
			{
				if (request.m_Size == 0)
				{
					continue; // nothing was asked for
				}

				const render::vulkan::VulkanBuffer* source = FindBuffer(device, request.m_Source);

				if (source == nullptr)
				{
					CORE_LOG_ERROR("render: a buffer readback was skipped, its buffer no longer exists");

					isEveryReadbackRecorded = false;
					continue;
				}

				PendingReadback readback = CreateReadback(vk, request.m_Size, request.m_Destination);

				if (readback.m_Buffer == VK_NULL_HANDLE)
				{
					CORE_LOG_ERROR("render: a buffer readback of %u bytes could not be allocated, skipped", request.m_Size);

					isEveryReadbackRecorded = false;
					continue;
				}

				const VkBufferCopy region =
				{
					.srcOffset = 0,
					.dstOffset = 0,
					.size = request.m_Size,
				};

				vkCmdCopyBuffer(vk.m_CommandBuffer, source->m_Buffer, readback.m_Buffer, 1, &region);

				readbacks.push_back(readback);
			}

			device.m_BufferReadbacks.clear();

			return isEveryReadbackRecorded;
		}

		// Hands the readback bytes to their destinations once the frame is done, then frees (or defers) each staging buffer.
		void FinishReadbacks
		(
			render::vulkan::VulkanDevice& vk,
			std::vector<PendingReadback>& readbacks,
			bool isSubmitted,
			bool isDone
		)
		{
			for (PendingReadback& readback : readbacks)
			{
				// A frame that is missing work would copy out whatever the missing work should have overwritten.
				if (isDone && !vk.m_HasLostWork && readback.m_Destination != nullptr && readback.m_Mapped != nullptr)
				{
					InvalidateMapped(vk, readback.m_Allocation);
					const u8* bytes = static_cast<const u8*>(readback.m_Mapped);
					readback.m_Destination->assign(bytes, bytes + readback.m_Size);
				}

				if (vk.m_IsDeviceLost || (isSubmitted && !isDone))
				{
					// A failed wait can leave an earlier submission writing this buffer, so it waits with the rest.
					render::vulkan::DeferredDestroy item;
					item.m_Buffer = readback.m_Buffer;
					item.m_Allocation = readback.m_Allocation;
					render::vulkan::QueueDeferredDestroy(vk, item);
					continue;
				}

				DestroyMappedBuffer(vk, readback.m_Buffer, readback.m_Allocation);
			}
		}
	} // namespace vulkan
} // namespace render
