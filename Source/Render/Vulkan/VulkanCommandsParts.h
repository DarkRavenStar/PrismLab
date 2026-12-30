// Source/Render/Vulkan/VulkanCommandsParts.h
// What the .cpp files of the native Vulkan recording share and nothing outside them needs: the small helpers that run per
// barrier or per bind (inline here, so every file can inline them) and the functions one of these files calls in another.

#pragma once

#include <vector>

#include "VulkanDevice.h"
#include "VulkanRangeChecks.h"

namespace render
{
	namespace vulkan
	{
		struct PendingReadback
		{
			VkBuffer m_Buffer = VK_NULL_HANDLE;
			VmaAllocation m_Allocation = nullptr;
			void* m_Mapped = nullptr;
			u32 m_Size = 0;
			std::vector<u8>* m_Destination = nullptr;
		};

		inline void FullBarrier(VkCommandBuffer commandBuffer)
		{
			const VkMemoryBarrier2 barrier =
			{
				.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
				.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
				.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
				.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
				.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
			};

			const VkDependencyInfo dependency =
			{
				.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
				.memoryBarrierCount = 1,
				.pMemoryBarriers = &barrier,
			};

			vkCmdPipelineBarrier2(commandBuffer, &dependency);
		}

		// A full barrier into the open command buffer, counted in Device::m_BarriersThisFrame.
		inline void RecordFullBarrier(render::Device& device)
		{
			++device.m_BarriersThisFrame;
			FullBarrier(device.m_Vulkan->m_CommandBuffer);
		}

		// The tracked layout of `texture` (a row of vk.m_Textures) after a barrier recorded into the open command buffer.
		inline void SetTrackedLayout
		(
			render::vulkan::VulkanDevice& vk,
			render::vulkan::VulkanTexture& texture,
			VkImageLayout layout
		)
		{
			const u32 textureSlot = static_cast<u32>(&texture - vk.m_Textures.data());

			// Only the first change of a texture is kept (it holds the layout to restore). The texture names that entry, so
			// the lookup is O(1); a stale index (the list was cleared since) does not name an entry of this texture (its slot, image
			// and generation).
			if (texture.m_FirstLayoutChange < vk.m_RecordedLayoutChanges.size())
			{
				const render::vulkan::RecordedLayoutChange& first = vk.m_RecordedLayoutChanges[texture.m_FirstLayoutChange];

				const bool isOfThisTexture = render::vulkan::IsRecordedLayoutOfTexture
				(
					first.m_Image,
					first.m_TextureGeneration,
					texture.m_Image,
					texture.m_Generation
				);

				if (first.m_TextureSlot == textureSlot && isOfThisTexture)
				{
					texture.m_Layout = layout;

					return;
				}
			}

			texture.m_FirstLayoutChange = static_cast<u32>(vk.m_RecordedLayoutChanges.size());
			vk.m_RecordedLayoutChanges.push_back
			(
				{
					.m_TextureSlot = textureSlot,
					.m_Image = texture.m_Image,
					.m_TextureGeneration = texture.m_Generation,
					.m_PreviousLayout = texture.m_Layout,
				}
			);

			texture.m_Layout = layout;
		}

		// Moves every subresource of the image to `layout`. `isDiscard`: the old contents are not needed (layout
		// UNDEFINED as source).
		inline void Transition
		(
			render::vulkan::VulkanDevice& vk,
			render::vulkan::VulkanTexture& texture,
			VkImageLayout layout,
			bool isDiscard = false
		)
		{
			if (texture.m_Layout == layout && !isDiscard)
			{
				return;
			}

			const VkImageMemoryBarrier2 barrier =
			{
				.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
				.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
				.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
				.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
				.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
				.oldLayout = isDiscard ? VK_IMAGE_LAYOUT_UNDEFINED : texture.m_Layout,
				.newLayout = layout,
				.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
				.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
				.image = texture.m_Image,
				.subresourceRange =
				{
					.aspectMask = texture.m_Aspect,
					.baseMipLevel = 0,
					.levelCount = VK_REMAINING_MIP_LEVELS,
					.baseArrayLayer = 0,
					.layerCount = VK_REMAINING_ARRAY_LAYERS,
				},
			};

			const VkDependencyInfo dependency =
			{
				.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
				.imageMemoryBarrierCount = 1,
				.pImageMemoryBarriers = &barrier,
			};

			vkCmdPipelineBarrier2(vk.m_CommandBuffer, &dependency);
			SetTrackedLayout(vk, texture, layout);
		}

		inline render::vulkan::VulkanTexture* FindTexture(render::Device& device, render::TextureHandle handle)
		{
			if (core::FindHandlePoolItem(device.m_Textures, handle) == nullptr)
			{
				return nullptr;
			}

			render::vulkan::VulkanTexture& texture = device.m_Vulkan->m_Textures[handle.m_Index];

			return texture.m_Image != VK_NULL_HANDLE ? &texture : nullptr;
		}

		inline render::vulkan::VulkanBuffer* FindBuffer(render::Device& device, render::BufferHandle handle)
		{
			if (core::FindHandlePoolItem(device.m_Buffers, handle) == nullptr)
			{
				return nullptr;
			}

			render::vulkan::VulkanBuffer& buffer = device.m_Vulkan->m_Buffers[handle.m_Index];

			return buffer.m_Buffer != VK_NULL_HANDLE ? &buffer : nullptr;
		}

		// Query `query` of the current slot's range of the timestamp pool.
		inline u32 GetSlotQuery(const render::vulkan::VulkanDevice& vk, u32 query)
		{
			return vk.m_FrameSlots[vk.m_CurrentFrameSlot].m_TimestampFirstQuery + query;
		}

		// VulkanCommands.cpp
		void ResetBindings(VulkanDevice& vk);

		void SweepCachedSets(VulkanDevice& vk);

		// VulkanFrames.cpp: command buffers, submissions, completed frames.
		FrameCommands& GetFrameCommands(VulkanDevice& vk, const CommandQueue& queue);

		void ResetFrameCommands(VulkanDevice& vk, FrameCommands& commands);

		bool BeginCommandBuffer(VulkanDevice& vk, CommandQueue& queue);

		bool SubmitRecording(VulkanDevice& vk);

		bool WaitForQueue(VulkanDevice& vk, const CommandQueue& queue);

		void AdvanceCompletedFrames(VulkanDevice& vk);

		// VulkanTransfers.cpp: the readbacks the end of a frame records and hands out.
		void HostReadBarrier(VkCommandBuffer commandBuffer);

		void CollectRecordedReadbacks(Device& device, std::vector<PendingReadback>& readbacks);

		bool RecordTextureReadbacks(Device& device, std::vector<PendingReadback>& readbacks);

		bool RecordBufferReadbacks(Device& device, VulkanDevice& vk, std::vector<PendingReadback>& readbacks);

		void FinishReadbacks(VulkanDevice& vk, std::vector<PendingReadback>& readbacks, bool isSubmitted, bool isDone);
	} // namespace vulkan
} // namespace render
