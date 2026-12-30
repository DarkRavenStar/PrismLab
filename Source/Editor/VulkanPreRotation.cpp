// Source/Editor/VulkanPreRotation.cpp
// See VulkanPreRotation.h.

#include "Editor/VulkanPreRotation.h"

#include "imgui.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Editor/VulkanImGuiPipeline.h"

namespace
{
	constexpr const char* SHADER_NAME = "PreRotation";
	constexpr const char* VERTEX_ENTRY = "VSImGuiTurned";
	constexpr const char* FRAGMENT_ENTRY = "PSImGuiTurned";

	static_assert(editor::SURFACE_TRANSFORM_IDENTITY == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
	static_assert(editor::SURFACE_TRANSFORM_ROTATE_90 == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR);
	static_assert(editor::SURFACE_TRANSFORM_ROTATE_180 == VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR);
	static_assert(editor::SURFACE_TRANSFORM_ROTATE_270 == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);

	bool CreateLayouts(editor::VulkanPreRotation& preRotation, const render::VulkanPresentationHandles& handles)
	{
		preRotation.m_SetLayouts[editor::IMGUI_VULKAN_SET_IMAGE] =
			editor::CreateImGuiSetLayout(handles, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);

		preRotation.m_SetLayouts[editor::IMGUI_VULKAN_SET_SAMPLER] =
			editor::CreateImGuiSetLayout(handles, VK_DESCRIPTOR_TYPE_SAMPLER);

		const bool hasImageLayout = preRotation.m_SetLayouts[editor::IMGUI_VULKAN_SET_IMAGE] != VK_NULL_HANDLE;
		const bool hasSamplerLayout = preRotation.m_SetLayouts[editor::IMGUI_VULKAN_SET_SAMPLER] != VK_NULL_HANDLE;

		if (!hasImageLayout || !hasSamplerLayout)
		{
			return false;
		}

		const VkPushConstantRange pushRange =
		{
			.stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
			.offset = 0,
			.size = editor::IMGUI_VULKAN_PUSH_CONSTANT_BYTES,
		};

		const VkPipelineLayoutCreateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
			.setLayoutCount = editor::IMGUI_VULKAN_BACKEND_SET_COUNT,
			.pSetLayouts = preRotation.m_SetLayouts,
			.pushConstantRangeCount = 1,
			.pPushConstantRanges = &pushRange,
		};

		const VkResult created =
			vkCreatePipelineLayout(handles.m_Device, &info, handles.m_AllocationCallbacks, &preRotation.m_PipelineLayout);

		return created == VK_SUCCESS;
	}

	bool CreateImGuiPipeline(editor::VulkanPreRotation& preRotation, const render::VulkanPresentationHandles& handles)
	{
		const VkShaderModule vertex = editor::LoadEditorShaderModule(handles, SHADER_NAME, VERTEX_ENTRY);
		const VkShaderModule fragment = editor::LoadEditorShaderModule(handles, SHADER_NAME, FRAGMENT_ENTRY);

		if (vertex != VK_NULL_HANDLE && fragment != VK_NULL_HANDLE)
		{
			preRotation.m_ImGuiPipeline = editor::CreateImGuiStylePipeline
			(
				handles,
				preRotation.m_PipelineLayout,
				preRotation.m_Format,
				vertex,
				VERTEX_ENTRY,
				fragment,
				FRAGMENT_ENTRY,
				preRotation.m_Rotation
			);
		}

		vkDestroyShaderModule(handles.m_Device, vertex, handles.m_AllocationCallbacks);
		vkDestroyShaderModule(handles.m_Device, fragment, handles.m_AllocationCallbacks);

		return preRotation.m_ImGuiPipeline != VK_NULL_HANDLE;
	}

	editor::PlaneRect PlaneRectOf(const ImVec4& clipRect)
	{
		return
		{
			.m_Min = { clipRect.x, clipRect.y },
			.m_Max = { clipRect.z, clipRect.w },
		};
	}

	ImVec4 ClipRectOf(const editor::PlaneRect& rect)
	{
		return { rect.m_Min.x, rect.m_Min.y, rect.m_Max.x, rect.m_Max.y };
	}
} // namespace

namespace editor
{
	PreTransformChoice ChooseVulkanPreTransform(const VkSurfaceCapabilitiesKHR& capabilities)
	{
		const u32 current = static_cast<u32>(capabilities.currentTransform);
		const PreTransformChoice choice = ChoosePreTransform(current, capabilities.supportedTransforms);

		if (!choice.m_IsMatched)
		{
			CORE_LOG_WARNING("vulkan pre-rotation: surface transform 0x%x cannot be drawn; the picture may be turned", current);
		}

		return choice;
	}

	u32 FindVulkanMemoryType(VkPhysicalDevice physicalDevice, u32 typeBits, VkMemoryPropertyFlags properties)
	{
		VkPhysicalDeviceMemoryProperties memoryProperties = {};
		vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memoryProperties);

		for (u32 i = 0; i < memoryProperties.memoryTypeCount; ++i)
		{
			if ((typeBits & (1u << i)) != 0 && (memoryProperties.memoryTypes[i].propertyFlags & properties) == properties)
			{
				return i;
			}
		}

		return ~0u;
	}

	void TransitionVulkanColorImage
	(
		VkCommandBuffer commandBuffer,
		VkImage image,
		VkImageLayout oldLayout,
		VkImageLayout newLayout,
		VkPipelineStageFlags2 srcStage,
		VkAccessFlags2 srcAccess,
		VkPipelineStageFlags2 dstStage,
		VkAccessFlags2 dstAccess
	)
	{
		const VkImageMemoryBarrier2 barrier =
		{
			.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
			.srcStageMask = srcStage,
			.srcAccessMask = srcAccess,
			.dstStageMask = dstStage,
			.dstAccessMask = dstAccess,
			.oldLayout = oldLayout,
			.newLayout = newLayout,
			.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.image = image,
			.subresourceRange =
			{
				.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				.baseMipLevel = 0,
				.levelCount = 1,
				.baseArrayLayer = 0,
				.layerCount = 1,
			},
		};

		const VkDependencyInfo dependency =
		{
			.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.imageMemoryBarrierCount = 1,
			.pImageMemoryBarriers = &barrier,
		};

		vkCmdPipelineBarrier2(commandBuffer, &dependency);
	}

	bool CreateVulkanPreRotation
	(
		VulkanPreRotation& preRotation,
		const render::VulkanPresentationHandles& handles,
		SurfaceRotation rotation,
		VkFormat format
	)
	{
		preRotation = VulkanPreRotation{};
		preRotation.m_Rotation = rotation;
		preRotation.m_Format = format;

		// the pipeline needs the layout
		bool isCreated = CreateLayouts(preRotation, handles);

		if (isCreated)
		{
			isCreated = CreateImGuiPipeline(preRotation, handles);
		}

		if (!isCreated)
		{
			const u32 degrees = static_cast<u32>(rotation) * DEGREES_PER_QUARTER_TURN;
			CORE_LOG_ERROR("vulkan pre-rotation: no turned UI pipeline for %u degrees", degrees);
			DestroyVulkanPreRotation(preRotation, handles);

			return false;
		}

		return true;
	}

	void DestroyVulkanPreRotation(VulkanPreRotation& preRotation, const render::VulkanPresentationHandles& handles)
	{
		const VkDevice device = handles.m_Device;
		const VkAllocationCallbacks* allocator = handles.m_AllocationCallbacks;

		// a null handle is a no-op in every vkDestroy* below
		if (device != VK_NULL_HANDLE)
		{
			vkDestroyPipeline(device, preRotation.m_ImGuiPipeline, allocator);
			vkDestroyPipelineLayout(device, preRotation.m_PipelineLayout, allocator);

			for (VkDescriptorSetLayout layout : preRotation.m_SetLayouts)
			{
				vkDestroyDescriptorSetLayout(device, layout, allocator);
			}
		}

		preRotation = VulkanPreRotation{};
	}

	void TurnImGuiDrawDataForSwapchain(ImDrawData& drawData, VulkanPreRotation& preRotation)
	{
		CORE_ASSERT(drawData.DisplayPos.x == 0.0f && drawData.DisplayPos.y == 0.0f);

		const core::Vec2 display = { drawData.DisplaySize.x, drawData.DisplaySize.y };
		preRotation.m_UprightDisplaySize = display;
		preRotation.m_UprightClipRects.clear();

		for (ImDrawList* drawList : drawData.CmdLists)
		{
			for (ImDrawCmd& command : drawList->CmdBuffer)
			{
				const PlaneRect upright = PlaneRectOf(command.ClipRect);
				preRotation.m_UprightClipRects.push_back(upright);
				command.ClipRect = ClipRectOf(SwapchainRectOfDisplayRect(upright, display, preRotation.m_Rotation));
			}
		}

		if (SwapsAxes(preRotation.m_Rotation))
		{
			drawData.DisplaySize = { display.y, display.x };
		}
	}

	void RestoreImGuiDrawData(ImDrawData& drawData, const VulkanPreRotation& preRotation)
	{
		u32 index = 0;

		for (ImDrawList* drawList : drawData.CmdLists)
		{
			for (ImDrawCmd& command : drawList->CmdBuffer)
			{
				CORE_ASSERT(index < preRotation.m_UprightClipRects.size());
				command.ClipRect = ClipRectOf(preRotation.m_UprightClipRects[index]);
				++index;
			}
		}

		drawData.DisplaySize = { preRotation.m_UprightDisplaySize.x, preRotation.m_UprightDisplaySize.y };
	}
} // namespace editor
