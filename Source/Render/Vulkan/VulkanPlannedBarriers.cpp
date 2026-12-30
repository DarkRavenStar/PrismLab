// Source/Render/Vulkan/VulkanPlannedBarriers.cpp
// Native Vulkan backend, planned barriers: the frame graph's transitions recorded as vkCmdPipelineBarrier2 calls.

#include "VulkanCommandsParts.h"

#include "Core/Log.h"

// ------------------------------------------------------------------------------------------------ planned barriers
// The frame graph's planned transitions (ResourceState.h) in Vulkan's synchronization2 terms: one vkCmdPipelineBarrier2 per
// graph pass with an image barrier per texture row and a buffer barrier per buffer row, instead of a full barrier at every
// pass boundary. The values map one to one; ALL_COMMANDS and MEMORY_* are the conservative entry and exit states.
namespace
{

	struct StageBit
	{
		render::PipelineStageFlags m_Stage;
		VkPipelineStageFlags2 m_Vulkan;
	};

	VkPipelineStageFlags2 ToVulkanStages(render::PipelineStageFlags stages)
	{
		constexpr StageBit STAGE_BITS[] =
		{
			{
				.m_Stage = render::PipelineStageFlags::DRAW_INDIRECT,
				.m_Vulkan = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
			},
			{
				.m_Stage = render::PipelineStageFlags::VERTEX_INPUT,
				.m_Vulkan = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
			},
			{
				.m_Stage = render::PipelineStageFlags::VERTEX_SHADER,
				.m_Vulkan = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
			},
			{
				.m_Stage = render::PipelineStageFlags::FRAGMENT_SHADER,
				.m_Vulkan = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
			},
			{
				.m_Stage = render::PipelineStageFlags::EARLY_FRAGMENT_TESTS,
				.m_Vulkan = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT,
			},
			{
				.m_Stage = render::PipelineStageFlags::LATE_FRAGMENT_TESTS,
				.m_Vulkan = VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
			},
			{
				.m_Stage = render::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
				.m_Vulkan = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
			},
			{
				.m_Stage = render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Vulkan = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
			},
			{
				.m_Stage = render::PipelineStageFlags::COPY,
				.m_Vulkan = VK_PIPELINE_STAGE_2_COPY_BIT,
			},
			{
				.m_Stage = render::PipelineStageFlags::ALL_COMMANDS,
				.m_Vulkan = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
			},
		};

		VkPipelineStageFlags2 result = VK_PIPELINE_STAGE_2_NONE;

		for (const StageBit& bit : STAGE_BITS)
		{
			result |= HasFlag(stages, bit.m_Stage) ? bit.m_Vulkan : VK_PIPELINE_STAGE_2_NONE;
		}

		return result;
	}

	struct AccessBit
	{
		render::AccessFlags m_Access;
		VkAccessFlags2 m_Vulkan;
	};

	VkAccessFlags2 ToVulkanAccess(render::AccessFlags access)
	{
		constexpr AccessBit ACCESS_BITS[] =
		{
			{
				.m_Access = render::AccessFlags::INDIRECT_COMMAND_READ,
				.m_Vulkan = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
			},
			{ .m_Access = render::AccessFlags::INDEX_READ, .m_Vulkan = VK_ACCESS_2_INDEX_READ_BIT },
			{
				.m_Access = render::AccessFlags::VERTEX_ATTRIBUTE_READ,
				.m_Vulkan = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT,
			},
			{
				.m_Access = render::AccessFlags::UNIFORM_READ,
				.m_Vulkan = VK_ACCESS_2_UNIFORM_READ_BIT,
			},
			{
				.m_Access = render::AccessFlags::SHADER_SAMPLED_READ,
				.m_Vulkan = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
			},
			{
				.m_Access = render::AccessFlags::SHADER_STORAGE_READ,
				.m_Vulkan = VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
			},
			{
				.m_Access = render::AccessFlags::SHADER_STORAGE_WRITE,
				.m_Vulkan = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
			},
			{
				.m_Access = render::AccessFlags::COLOR_ATTACHMENT_READ,
				.m_Vulkan = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT,
			},
			{
				.m_Access = render::AccessFlags::COLOR_ATTACHMENT_WRITE,
				.m_Vulkan = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
			},
			{
				.m_Access = render::AccessFlags::DEPTH_ATTACHMENT_READ,
				.m_Vulkan = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
			},
			{
				.m_Access = render::AccessFlags::DEPTH_ATTACHMENT_WRITE,
				.m_Vulkan = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
			},
			{
				.m_Access = render::AccessFlags::TRANSFER_READ,
				.m_Vulkan = VK_ACCESS_2_TRANSFER_READ_BIT,
			},
			{
				.m_Access = render::AccessFlags::TRANSFER_WRITE,
				.m_Vulkan = VK_ACCESS_2_TRANSFER_WRITE_BIT,
			},
			{
				.m_Access = render::AccessFlags::MEMORY_READ,
				.m_Vulkan = VK_ACCESS_2_MEMORY_READ_BIT,
			},
			{
				.m_Access = render::AccessFlags::MEMORY_WRITE,
				.m_Vulkan = VK_ACCESS_2_MEMORY_WRITE_BIT,
			},
		};

		VkAccessFlags2 result = VK_ACCESS_2_NONE;

		for (const AccessBit& bit : ACCESS_BITS)
		{
			result |= HasFlag(access, bit.m_Access) ? bit.m_Vulkan : VK_ACCESS_2_NONE;
		}

		return result;
	}

	// The Vulkan layout of a planned layout for this texture. A compute-writable texture rests in GENERAL and its descriptors are
	// written with GENERAL, so it is sampled in GENERAL too.
	VkImageLayout ToVulkanLayout(render::TextureLayout layout, const render::vulkan::VulkanTexture& texture)
	{
		switch (layout)
		{
			case render::TextureLayout::UNDEFINED: return VK_IMAGE_LAYOUT_UNDEFINED;
			case render::TextureLayout::EXTERNAL: return texture.m_RestingLayout;
			case render::TextureLayout::COLOR_ATTACHMENT: return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			case render::TextureLayout::DEPTH_ATTACHMENT: return VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
			case render::TextureLayout::SHADER_READ:
				return texture.m_RestingLayout == VK_IMAGE_LAYOUT_GENERAL
					? VK_IMAGE_LAYOUT_GENERAL
					: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			case render::TextureLayout::STORAGE: return VK_IMAGE_LAYOUT_GENERAL;
			case render::TextureLayout::TRANSFER_SOURCE: return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			case render::TextureLayout::TRANSFER_DESTINATION: return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		}

		return VK_IMAGE_LAYOUT_UNDEFINED;
	}
} // namespace

namespace render
{
	namespace vulkan
	{
		void BeginVulkanPlannedBarriers(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			vk.m_IsInPlannedBarriers = true;
			vk.m_IsPassEntryPlanned = false;
		}

		void EndVulkanPlannedBarriers(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			vk.m_IsInPlannedBarriers = false;
			vk.m_IsPassEntryPlanned = false;
		}

		// The stages and accesses one planned transition waits for and then blocks.
		struct TransitionScope
		{
			VkPipelineStageFlags2 m_SrcStages;
			VkAccessFlags2 m_SrcAccess;
			VkPipelineStageFlags2 m_DstStages;
			VkAccessFlags2 m_DstAccess;
		};

		// Plans the image barrier of a texture row; false when the row names no live texture.
		static bool PlanTextureBarrier
		(
			render::Device& device,
			const ResourceTransition& transition,
			const TransitionScope& scope
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::VulkanTexture* texture =
				core::IsNullHandle(transition.m_Texture)
					? nullptr
					: FindTexture(device, transition.m_Texture);

			if (texture == nullptr)
			{
				return false;
			}

			// The plan's before layout should be the layout this backend tracked; if not, the tracked one is the truth (the
			// barrier stays valid) and the disagreement is counted. UNDEFINED discards and needs no agreement.
			VkImageLayout oldLayout = ToVulkanLayout(transition.m_Before.m_Layout, *texture);

			if (oldLayout != VK_IMAGE_LAYOUT_UNDEFINED && oldLayout != texture->m_Layout)
			{
				++device.m_PlannedLayoutMismatchCount;
				oldLayout = texture->m_Layout;
			}

			const VkImageLayout newLayout = ToVulkanLayout(transition.m_After.m_Layout, *texture);

			vk.m_PlannedImageBarriers.push_back
			(
				{
					.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
					.srcStageMask = scope.m_SrcStages,
					.srcAccessMask = scope.m_SrcAccess,
					.dstStageMask = scope.m_DstStages,
					.dstAccessMask = scope.m_DstAccess,
					.oldLayout = oldLayout,
					.newLayout = newLayout,
					.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
					.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
					.image = texture->m_Image,
					.subresourceRange =
					{
						.aspectMask = texture->m_Aspect,
						.baseMipLevel = 0,
						.levelCount = VK_REMAINING_MIP_LEVELS,
						.baseArrayLayer = 0,
						.layerCount = VK_REMAINING_ARRAY_LAYERS,
					},
				}
			);

			SetTrackedLayout(vk, *texture, newLayout);

			// The frame graph's texture rows never end in UNDEFINED; a caller's own row could.
			if (newLayout == VK_IMAGE_LAYOUT_UNDEFINED)
			{
				render::vulkan::AddPendingLayoutTexture(vk, transition.m_Texture.m_Index);
			}

			return true;
		}

		// Plans the buffer barrier of a buffer row; returns true if the row named a buffer handle.
		static bool PlanBufferBarrier
		(
			render::Device& device,
			const ResourceTransition& transition,
			const TransitionScope& scope
		)
		{
			if (core::IsNullHandle(transition.m_Buffer))
			{
				return false;
			}

			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::VulkanBuffer* buffer = FindBuffer(device, transition.m_Buffer);

			if (buffer != nullptr)
			{
				vk.m_PlannedBufferBarriers.push_back
				(
					{
						.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
						.srcStageMask = scope.m_SrcStages,
						.srcAccessMask = scope.m_SrcAccess,
						.dstStageMask = scope.m_DstStages,
						.dstAccessMask = scope.m_DstAccess,
						.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
						.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
						.buffer = buffer->m_Buffer,
						.offset = 0,
						.size = VK_WHOLE_SIZE,
					}
				);
			}

			return true;
		}

		// Plans a global memory barrier when a transition names neither texture nor buffer (e.g. physical memory aliasing).
		static void PlanMemoryBarrier(render::vulkan::VulkanDevice& vk, const TransitionScope& scope)
		{
			if (scope.m_SrcStages == VK_PIPELINE_STAGE_2_NONE &&
				scope.m_DstStages == VK_PIPELINE_STAGE_2_NONE)
			{
				return;
			}

			vk.m_PlannedMemoryBarriers.push_back
			(
				{
					.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
					.srcStageMask = scope.m_SrcStages,
					.srcAccessMask = scope.m_SrcAccess,
					.dstStageMask = scope.m_DstStages,
					.dstAccessMask = scope.m_DstAccess,
				}
			);
		}

		// An image barrier with no source stage waits for the planned memory barriers' destination stages (or everything).
		static void OrderImageBarriersAfterAliasing(render::vulkan::VulkanDevice& vk)
		{
			VkPipelineStageFlags2 aliasDstStages = VK_PIPELINE_STAGE_2_NONE;

			for (const VkMemoryBarrier2& barrier : vk.m_PlannedMemoryBarriers)
			{
				aliasDstStages |= barrier.dstStageMask;
			}

			for (VkImageMemoryBarrier2& imageBarrier : vk.m_PlannedImageBarriers)
			{
				if (imageBarrier.srcStageMask == VK_PIPELINE_STAGE_2_NONE)
				{
					imageBarrier.srcStageMask =
						aliasDstStages != VK_PIPELINE_STAGE_2_NONE
							? aliasDstStages
							: VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
				}
			}
		}

		void RecordVulkanTransitions(render::Device& device, const ResourceTransition* transitions, u32 count)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_IsRenderPassOpen || vk.m_IsComputePassOpen)
			{
				CORE_LOG_ERROR("render: planned transitions recorded inside a pass");

				return;
			}

			if (vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return;
			}

			// even with no rows: the plan says the next pass needs no barrier
			vk.m_IsPassEntryPlanned = true;
			vk.m_PlannedMemoryBarriers.clear();
			vk.m_PlannedImageBarriers.clear();
			vk.m_PlannedBufferBarriers.clear();

			for (u32 i = 0; i < count; ++i)
			{
				const ResourceTransition& transition = transitions[i];
				const TransitionScope scope =
				{
					.m_SrcStages = ToVulkanStages(transition.m_Before.m_Stages),
					.m_SrcAccess = ToVulkanAccess(transition.m_Before.m_Access),
					.m_DstStages = ToVulkanStages(transition.m_After.m_Stages),
					.m_DstAccess = ToVulkanAccess(transition.m_After.m_Access),
				};

				const bool wasTexturePlanned = PlanTextureBarrier(device, transition, scope);

				if (wasTexturePlanned)
				{
					continue;
				}

				const bool wasBufferPlanned = PlanBufferBarrier(device, transition, scope);

				if (wasBufferPlanned)
				{
					continue;
				}

				const bool isTextureNull = core::IsNullHandle(transition.m_Texture);
				const bool isBufferNull = core::IsNullHandle(transition.m_Buffer);

				if (isTextureNull && isBufferNull)
				{
					PlanMemoryBarrier(vk, scope);
				}
			}

			const bool isMemoryPlanEmpty = vk.m_PlannedMemoryBarriers.empty();
			const bool isImagePlanEmpty = vk.m_PlannedImageBarriers.empty();
			const bool isBufferPlanEmpty = vk.m_PlannedBufferBarriers.empty();

			if (isMemoryPlanEmpty && isImagePlanEmpty && isBufferPlanEmpty)
			{
				return;
			}

			// Emit physical-memory aliasing barriers BEFORE image/buffer barriers so a new aliased image's
			// UNDEFINED layout transition is strictly ordered after the prior occupant's accesses.
			if (!isMemoryPlanEmpty)
			{
				const VkDependencyInfo memoryDependency =
				{
					.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
					.memoryBarrierCount = static_cast<u32>(vk.m_PlannedMemoryBarriers.size()),
					.pMemoryBarriers = vk.m_PlannedMemoryBarriers.data(),
				};

				++device.m_BarriersThisFrame;
				vkCmdPipelineBarrier2(vk.m_CommandBuffer, &memoryDependency);

				OrderImageBarriersAfterAliasing(vk);
			}

			if (isImagePlanEmpty && isBufferPlanEmpty)
			{
				return;
			}

			const VkDependencyInfo dependency =
			{
				.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
				.bufferMemoryBarrierCount = static_cast<u32>(vk.m_PlannedBufferBarriers.size()),
				.pBufferMemoryBarriers = vk.m_PlannedBufferBarriers.data(),
				.imageMemoryBarrierCount = static_cast<u32>(vk.m_PlannedImageBarriers.size()),
				.pImageMemoryBarriers = vk.m_PlannedImageBarriers.data(),
			};

			++device.m_BarriersThisFrame;
			vkCmdPipelineBarrier2(vk.m_CommandBuffer, &dependency);
		}
	} // namespace vulkan
} // namespace render
