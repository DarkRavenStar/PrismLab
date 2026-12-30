// Source/Editor/MSDFTextVulkan.cpp
// See MSDFTextVulkan.h.

#include "Editor/MSDFTextVulkan.h"

#include <cstring>

#include "imgui.h"

#include "imgui_impl_vulkan.h"

#include "Core/Log.h"
#include "Editor/VulkanImGuiPipeline.h"
#include "Editor/VulkanPreRotation.h"

namespace
{

	constexpr const char* SHADER_NAME = "MSDFTextImGui";
	constexpr const char* VERTEX_ENTRY = "VSMSDFTextImGui";
	constexpr const char* FRAGMENT_ENTRY = "PSMSDFTextImGui";
	constexpr u32 SET_IMAGE = editor::IMGUI_VULKAN_SET_IMAGE;
	constexpr u32 SET_SAMPLER = editor::IMGUI_VULKAN_SET_SAMPLER;
	constexpr u32 SET_TEXT = 2;
	constexpr u64 FENCE_TIMEOUT_NANOSECONDS = ~0ull;
	constexpr u32 BYTES_PER_PIXEL = 4;

	struct HostBuffer
	{
		VkBuffer m_Buffer = VK_NULL_HANDLE;
		VkDeviceMemory m_Memory = VK_NULL_HANDLE;
		void* m_Mapped = nullptr;
	};

	bool AllocateAndBind
	(
		const render::VulkanPresentationHandles& handles,
		const VkMemoryRequirements& requirements,
		VkMemoryPropertyFlags flags,
		VkDeviceMemory& memory
	)
	{
		const u32 type = editor::FindVulkanMemoryType(handles.m_PhysicalDevice, requirements.memoryTypeBits, flags);

		if (type == ~0u)
		{
			return false;
		}

		const VkMemoryAllocateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
			.allocationSize = requirements.size,
			.memoryTypeIndex = type,
		};

		return vkAllocateMemory(handles.m_Device, &info, handles.m_AllocationCallbacks, &memory) == VK_SUCCESS;
	}

	bool CreateHostBuffer
	(
		const render::VulkanPresentationHandles& handles,
		VkDeviceSize size,
		VkBufferUsageFlags usage,
		HostBuffer& out
	)
	{
		const VkBufferCreateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
			.size = size,
			.usage = usage,
			.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		};

		if (vkCreateBuffer(handles.m_Device, &info, handles.m_AllocationCallbacks, &out.m_Buffer) != VK_SUCCESS)
		{
			return false;
		}

		VkMemoryRequirements requirements = {};
		vkGetBufferMemoryRequirements(handles.m_Device, out.m_Buffer, &requirements);
		const VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

		const bool isAllocated = AllocateAndBind(handles, requirements, flags, out.m_Memory);

		if (!isAllocated)
		{
			return false;
		}

		const VkResult bindResult = vkBindBufferMemory(handles.m_Device, out.m_Buffer, out.m_Memory, 0);

		if (bindResult != VK_SUCCESS)
		{
			return false;
		}

		return vkMapMemory(handles.m_Device, out.m_Memory, 0, size, 0, &out.m_Mapped) == VK_SUCCESS;
	}

	void DestroyHostBuffer(const render::VulkanPresentationHandles& handles, HostBuffer& buffer)
	{
		if (buffer.m_Mapped != nullptr)
		{
			vkUnmapMemory(handles.m_Device, buffer.m_Memory);
		}

		vkDestroyBuffer(handles.m_Device, buffer.m_Buffer, handles.m_AllocationCallbacks);
		vkFreeMemory(handles.m_Device, buffer.m_Memory, handles.m_AllocationCallbacks);
		buffer = HostBuffer{};
	}

	bool CreateAtlasImage(editor::MSDFVulkanText& text, u32 width, u32 height)
	{
		const render::VulkanPresentationHandles& handles = text.m_Handles;
		const VkImageCreateInfo imageInfo =
		{
			.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
			.imageType = VK_IMAGE_TYPE_2D,
			// linear RGBA8, like the SDL texture: the field distances are data, not colours
			.format = VK_FORMAT_R8G8B8A8_UNORM,
			.extent =
			{
				.width = width,
				.height = height,
				.depth = 1,
			},
			.mipLevels = 1,
			.arrayLayers = 1,
			.samples = VK_SAMPLE_COUNT_1_BIT,
			.tiling = VK_IMAGE_TILING_OPTIMAL,
			.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
			.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
			.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		};

		if (vkCreateImage(handles.m_Device, &imageInfo, handles.m_AllocationCallbacks, &text.m_Image) != VK_SUCCESS)
		{
			return false;
		}

		VkMemoryRequirements requirements = {};
		vkGetImageMemoryRequirements(handles.m_Device, text.m_Image, &requirements);

		const VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
		const bool isAllocated = AllocateAndBind(handles, requirements, flags, text.m_ImageMemory);

		if (!isAllocated)
		{
			return false;
		}

		const VkResult bindResult = vkBindImageMemory(handles.m_Device, text.m_Image, text.m_ImageMemory, 0);

		if (bindResult != VK_SUCCESS)
		{
			return false;
		}

		const VkImageViewCreateInfo viewInfo =
		{
			.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
			.image = text.m_Image,
			.viewType = VK_IMAGE_VIEW_TYPE_2D,
			.format = imageInfo.format,
			.subresourceRange =
			{
				.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				.baseMipLevel = 0,
				.levelCount = 1,
				.baseArrayLayer = 0,
				.layerCount = 1,
			},
		};

		return vkCreateImageView(handles.m_Device, &viewInfo, handles.m_AllocationCallbacks, &text.m_ImageView) == VK_SUCCESS;
	}

	VkImageMemoryBarrier2 AtlasBarrier(VkImage image, VkImageLayout from, VkImageLayout to, bool isUpload)
	{
		return VkImageMemoryBarrier2
		{
			.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
			.srcStageMask = isUpload ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_COPY_BIT,
			.srcAccessMask = isUpload ? VK_ACCESS_2_NONE : VK_ACCESS_2_TRANSFER_WRITE_BIT,
			.dstStageMask = isUpload ? VK_PIPELINE_STAGE_2_COPY_BIT : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
			.dstAccessMask = isUpload ? VK_ACCESS_2_TRANSFER_WRITE_BIT : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
			.oldLayout = from,
			.newLayout = to,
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
	}

	void RecordAtlasCopy(VkCommandBuffer commands, VkImage image, VkBuffer staging, u32 width, u32 height)
	{
		VkImageMemoryBarrier2 barrier =
			AtlasBarrier(image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true);

		VkDependencyInfo dependency =
		{
			.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.imageMemoryBarrierCount = 1,
			.pImageMemoryBarriers = &barrier,
		};

		vkCmdPipelineBarrier2(commands, &dependency);

		const VkBufferImageCopy region =
		{
			.imageSubresource =
			{
				.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				.mipLevel = 0,
				.baseArrayLayer = 0,
				.layerCount = 1,
			},
			.imageExtent =
			{
				.width = width,
				.height = height,
				.depth = 1,
			},
		};

		vkCmdCopyBufferToImage(commands, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

		barrier = AtlasBarrier(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false);

		vkCmdPipelineBarrier2(commands, &dependency);
	}

	// Submits the recorded one-time command buffer and waits for its fence: the staging buffer may be freed afterwards.
	bool SubmitAndWait(const render::VulkanPresentationHandles& handles, VkCommandBuffer commands)
	{
		const VkFenceCreateInfo fenceInfo = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
		VkFence fence = VK_NULL_HANDLE;

		if (vkCreateFence(handles.m_Device, &fenceInfo, handles.m_AllocationCallbacks, &fence) != VK_SUCCESS)
		{
			return false;
		}

		const VkCommandBufferSubmitInfo commandSubmit =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
			.commandBuffer = commands,
		};

		const VkSubmitInfo2 submit =
		{
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
			.commandBufferInfoCount = 1,
			.pCommandBufferInfos = &commandSubmit,
		};

		const VkResult submitResult = vkQueueSubmit2(handles.m_GraphicsQueue, 1, &submit, fence);
		const bool isSubmitted = submitResult == VK_SUCCESS;
		const VkResult waitResult =
			isSubmitted
				? vkWaitForFences(handles.m_Device, 1, &fence, VK_TRUE, FENCE_TIMEOUT_NANOSECONDS)
				: submitResult;
		const bool isFinished = waitResult == VK_SUCCESS;

		if (waitResult == VK_ERROR_DEVICE_LOST)
		{
			// The caller only learns that the creation failed, so the reason is logged here. The device is marked lost for
			// the recovery check by the next fence wait of the UI host (or the render device's own wait).
			CORE_LOG_ERROR("msdf text: the device was lost while the atlas was uploaded (VK_ERROR_DEVICE_LOST)");
		}

		if (isSubmitted && !isFinished)
		{
			// completion is unknown: the command pool and the staging buffer may still be read, so let the device go idle first
			vkDeviceWaitIdle(handles.m_Device);
		}

		vkDestroyFence(handles.m_Device, fence, handles.m_AllocationCallbacks);

		return isFinished;
	}

	// Copies the staging buffer into the atlas image on a one-time command buffer and leaves the image shader readable.
	bool UploadAtlas(editor::MSDFVulkanText& text, VkBuffer staging, u32 width, u32 height)
	{
		const render::VulkanPresentationHandles& handles = text.m_Handles;
		const VkCommandPoolCreateInfo poolInfo =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
			.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
			.queueFamilyIndex = handles.m_GraphicsQueueFamily,
		};

		VkCommandPool pool = VK_NULL_HANDLE;

		if (vkCreateCommandPool(handles.m_Device, &poolInfo, handles.m_AllocationCallbacks, &pool) != VK_SUCCESS)
		{
			return false;
		}

		const VkCommandBufferAllocateInfo allocateInfo =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
			.commandPool = pool,
			.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
			.commandBufferCount = 1,
		};

		const VkCommandBufferBeginInfo beginInfo =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
			.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
		};

		VkCommandBuffer commands = VK_NULL_HANDLE;
		bool isDone = vkAllocateCommandBuffers(handles.m_Device, &allocateInfo, &commands) == VK_SUCCESS;

		if (isDone)
		{
			isDone = vkBeginCommandBuffer(commands, &beginInfo) == VK_SUCCESS;
		}

		if (isDone)
		{
			RecordAtlasCopy(commands, text.m_Image, staging, width, height);
			isDone = vkEndCommandBuffer(commands) == VK_SUCCESS && SubmitAndWait(handles, commands);
		}

		vkDestroyCommandPool(handles.m_Device, pool, handles.m_AllocationCallbacks);

		return isDone;
	}

	bool UploadSheet(editor::MSDFVulkanText& text, const ui::MSDFAtlas& sheet)
	{
		const VkDeviceSize byteCount = static_cast<VkDeviceSize>(sheet.m_Width) * sheet.m_Height * BYTES_PER_PIXEL;

		if (sheet.m_Pixels.size() < byteCount)
		{
			return false;
		}

		HostBuffer staging;
		bool isUploaded = CreateHostBuffer(text.m_Handles, byteCount, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, staging);

		if (isUploaded)
		{
			std::memcpy(staging.m_Mapped, sheet.m_Pixels.data(), static_cast<size_t>(byteCount));
			isUploaded = CreateAtlasImage(text, sheet.m_Width, sheet.m_Height) &&
				UploadAtlas(text, staging.m_Buffer, sheet.m_Width, sheet.m_Height);
		}

		DestroyHostBuffer(text.m_Handles, staging);

		return isUploaded;
	}

	bool CreateSampler(editor::MSDFVulkanText& text)
	{
		// the same as the backend's linear sampler: the atlas is read with bilinear filtering and clamped at its edges
		const VkSamplerCreateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
			.magFilter = VK_FILTER_LINEAR,
			.minFilter = VK_FILTER_LINEAR,
			.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
			.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
			.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
			.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
			.maxAnisotropy = 1.0f,
			.maxLod = 1.0f,
		};

		const render::VulkanPresentationHandles& handles = text.m_Handles;

		return vkCreateSampler(handles.m_Device, &info, handles.m_AllocationCallbacks, &text.m_Sampler) == VK_SUCCESS;
	}

	// Set layouts, the pool, the sampler and uniform sets (written once: the style never changes after start-up).
	bool CreateDescriptors(editor::MSDFVulkanText& text, const ui::TextUniforms& uniforms)
	{
		const render::VulkanPresentationHandles& handles = text.m_Handles;
		text.m_SetLayouts[SET_IMAGE] = editor::CreateImGuiSetLayout(handles, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
		text.m_SetLayouts[SET_SAMPLER] = editor::CreateImGuiSetLayout(handles, VK_DESCRIPTOR_TYPE_SAMPLER);
		text.m_SetLayouts[SET_TEXT] = editor::CreateImGuiSetLayout(handles, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);

		// a failed layout stays null: nothing below may use it
		const bool isEveryLayoutMade = text.m_SetLayouts[SET_IMAGE] != VK_NULL_HANDLE &&
			text.m_SetLayouts[SET_SAMPLER] != VK_NULL_HANDLE &&
			text.m_SetLayouts[SET_TEXT] != VK_NULL_HANDLE;

		HostBuffer uniformBuffer;

		bool areResourcesMade = isEveryLayoutMade;

		if (areResourcesMade)
		{
			areResourcesMade = CreateSampler(text);
		}

		if (areResourcesMade)
		{
			areResourcesMade = CreateHostBuffer(handles, sizeof uniforms, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, uniformBuffer);
		}

		if (!areResourcesMade)
		{
			DestroyHostBuffer(handles, uniformBuffer);

			return false;
		}

		// written once, so the buffer is unmapped at once; coherent memory needs no flush
		std::memcpy(uniformBuffer.m_Mapped, &uniforms, sizeof uniforms);
		vkUnmapMemory(handles.m_Device, uniformBuffer.m_Memory);
		text.m_UniformBuffer = uniformBuffer.m_Buffer;
		text.m_UniformMemory = uniformBuffer.m_Memory;

		const VkDescriptorPoolSize sizes[] =
		{
			{ .type = VK_DESCRIPTOR_TYPE_SAMPLER, .descriptorCount = 1 },
			{ .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1 },
		};

		const VkDescriptorPoolCreateInfo poolInfo =
		{
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
			.maxSets = 2,
			.poolSizeCount = 2,
			.pPoolSizes = sizes,
		};

		return vkCreateDescriptorPool(handles.m_Device, &poolInfo, handles.m_AllocationCallbacks, &text.m_DescriptorPool) ==
			VK_SUCCESS;
	}

	bool AllocateAndWriteSets(editor::MSDFVulkanText& text)
	{
		const render::VulkanPresentationHandles& handles = text.m_Handles;
		const VkDescriptorSetLayout layouts[2] = { text.m_SetLayouts[SET_SAMPLER], text.m_SetLayouts[SET_TEXT] };
		const VkDescriptorSetAllocateInfo allocateInfo =
		{
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
			.descriptorPool = text.m_DescriptorPool,
			.descriptorSetCount = 2,
			.pSetLayouts = layouts,
		};

		VkDescriptorSet sets[2] = {};

		if (vkAllocateDescriptorSets(handles.m_Device, &allocateInfo, sets) != VK_SUCCESS)
		{
			return false;
		}

		text.m_SamplerSet = sets[0];
		text.m_TextSet = sets[1];
		const VkDescriptorImageInfo samplerInfo = { .sampler = text.m_Sampler };
		const VkDescriptorBufferInfo bufferInfo =
		{
			.buffer = text.m_UniformBuffer,
			.offset = 0,
			.range = VK_WHOLE_SIZE,
		};

		const VkWriteDescriptorSet writes[2] =
		{
			{
				.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
				.dstSet = text.m_SamplerSet,
				.descriptorCount = 1,
				.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
				.pImageInfo = &samplerInfo,
			},
			{
				.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
				.dstSet = text.m_TextSet,
				.descriptorCount = 1,
				.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
				.pBufferInfo = &bufferInfo,
			},
		};

		vkUpdateDescriptorSets(handles.m_Device, 2, writes, 0, nullptr);

		return true;
	}

	bool CreatePipelineLayout(editor::MSDFVulkanText& text)
	{
		const VkPushConstantRange pushRange =
		{
			.stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
			.offset = 0,
			.size = editor::IMGUI_VULKAN_PUSH_CONSTANT_BYTES,
		};

		const VkPipelineLayoutCreateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
			.setLayoutCount = editor::MSDF_VULKAN_SET_COUNT,
			.pSetLayouts = text.m_SetLayouts,
			.pushConstantRangeCount = 1,
			.pPushConstantRanges = &pushRange,
		};

		const render::VulkanPresentationHandles& handles = text.m_Handles;

		return vkCreatePipelineLayout(handles.m_Device, &info, handles.m_AllocationCallbacks, &text.m_PipelineLayout) ==
			VK_SUCCESS;
	}

	// The pipeline for `colorFormat` and `rotation`; the shader modules live only as long as the build.
	bool CreatePipeline(editor::MSDFVulkanText& text, VkFormat colorFormat, editor::SurfaceRotation rotation)
	{
		const render::VulkanPresentationHandles& handles = text.m_Handles;
		const VkShaderModule vertex = editor::LoadEditorShaderModule(handles, SHADER_NAME, VERTEX_ENTRY);
		const VkShaderModule fragment = editor::LoadEditorShaderModule(handles, SHADER_NAME, FRAGMENT_ENTRY);
		VkPipeline pipeline = VK_NULL_HANDLE;

		if (vertex != VK_NULL_HANDLE && fragment != VK_NULL_HANDLE)
		{
			pipeline = editor::CreateImGuiStylePipeline
			(
				handles,
				text.m_PipelineLayout,
				colorFormat,
				vertex,
				VERTEX_ENTRY,
				fragment,
				FRAGMENT_ENTRY,
				rotation
			);
		}

		vkDestroyShaderModule(handles.m_Device, vertex, handles.m_AllocationCallbacks);
		vkDestroyShaderModule(handles.m_Device, fragment, handles.m_AllocationCallbacks);

		if (pipeline == VK_NULL_HANDLE)
		{
			return false;
		}

		vkDestroyPipeline(handles.m_Device, text.m_Pipeline, handles.m_AllocationCallbacks);
		text.m_Pipeline = pipeline;
		text.m_ColorFormat = colorFormat;
		text.m_Rotation = rotation;

		return true;
	}
} // namespace

namespace editor
{
	bool CreateMSDFVulkanText
	(
		MSDFVulkanText& text,
		const render::VulkanPresentationHandles& handles,
		VkFormat colorFormat,
		SurfaceRotation rotation,
		const ui::MSDFAtlas& sheet,
		const ui::TextStyle& style
	)
	{
		text = MSDFVulkanText{};
		text.m_Handles = handles;
		const ui::TextUniforms uniforms = ui::BuildTextUniforms(sheet, style);

		bool isBuilt = handles.m_Device != VK_NULL_HANDLE;

		if (isBuilt)
		{
			isBuilt = UploadSheet(text, sheet);
		}

		if (isBuilt)
		{
			isBuilt = CreateDescriptors(text, uniforms);
		}

		if (isBuilt)
		{
			isBuilt = AllocateAndWriteSets(text);
		}

		if (isBuilt)
		{
			isBuilt = CreatePipelineLayout(text);
		}

		if (isBuilt)
		{
			isBuilt = CreatePipeline(text, colorFormat, rotation);
		}

		if (!isBuilt)
		{
			CORE_LOG_WARNING("MSDF text (Vulkan): the pipeline or the atlas image could not be created; bitmap glyphs stay");
			DestroyMSDFVulkanText(text);

			return false;
		}

		text.m_AtlasDescriptor = ImGui_ImplVulkan_AddTexture(text.m_ImageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		text.m_IsReady = text.m_AtlasDescriptor != VK_NULL_HANDLE;

		if (!text.m_IsReady)
		{
			DestroyMSDFVulkanText(text);
		}

		return text.m_IsReady;
	}

	void DestroyMSDFVulkanText(MSDFVulkanText& text)
	{
		const render::VulkanPresentationHandles& handles = text.m_Handles;

		if (handles.m_Device == VK_NULL_HANDLE)
		{
			text = MSDFVulkanText{};

			return;
		}

		vkDeviceWaitIdle(handles.m_Device);

		if (text.m_AtlasDescriptor != VK_NULL_HANDLE)
		{
			ImGui_ImplVulkan_RemoveTexture(text.m_AtlasDescriptor);
		}

		const VkAllocationCallbacks* allocator = handles.m_AllocationCallbacks;
		vkDestroyPipeline(handles.m_Device, text.m_Pipeline, allocator);
		vkDestroyPipelineLayout(handles.m_Device, text.m_PipelineLayout, allocator);
		// the pool frees its sets
		vkDestroyDescriptorPool(handles.m_Device, text.m_DescriptorPool, allocator);

		for (VkDescriptorSetLayout layout : text.m_SetLayouts)
		{
			vkDestroyDescriptorSetLayout(handles.m_Device, layout, allocator);
		}

		vkDestroyBuffer(handles.m_Device, text.m_UniformBuffer, allocator);
		vkFreeMemory(handles.m_Device, text.m_UniformMemory, allocator);
		vkDestroySampler(handles.m_Device, text.m_Sampler, allocator);
		vkDestroyImageView(handles.m_Device, text.m_ImageView, allocator);
		vkDestroyImage(handles.m_Device, text.m_Image, allocator);
		vkFreeMemory(handles.m_Device, text.m_ImageMemory, allocator);
		text = MSDFVulkanText{};
	}

	bool RecreateMSDFVulkanPipeline(MSDFVulkanText& text, VkFormat colorFormat, SurfaceRotation rotation)
	{
		if (!text.m_IsReady || (text.m_ColorFormat == colorFormat && text.m_Rotation == rotation))
		{
			return text.m_IsReady;
		}

		// the old pipeline may still be bound in a submitted UI frame
		vkDeviceWaitIdle(text.m_Handles.m_Device);
		text.m_IsReady = CreatePipeline(text, colorFormat, rotation);

		return text.m_IsReady;
	}

	void RecordMSDFVulkanBegin
	(
		const MSDFVulkanText& text,
		const ImGui_ImplVulkan_RenderState& state,
		const ImDrawData& drawData
	)
	{
		const VkCommandBuffer commands = state.CommandBuffer;
		// the backend's own transform (ImGui_ImplVulkan_SetupRenderState): the pipeline switch keeps the viewport and scissor; on a
		// turned display DisplaySize is the swapchain's and the vertex shader turns (VulkanPreRotation.h)
		const float scaleX = 2.0f / drawData.DisplaySize.x;
		const float scaleY = 2.0f / drawData.DisplaySize.y;
		const float transform[4] =
		{
			scaleX,
			scaleY,
			-1.0f - drawData.DisplayPos.x * scaleX,
			-1.0f - drawData.DisplayPos.y * scaleY,
		};

		vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, text.m_Pipeline);
		vkCmdPushConstants(commands, text.m_PipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof transform, transform);
		vkCmdBindDescriptorSets
		(
			commands,
			VK_PIPELINE_BIND_POINT_GRAPHICS,
			text.m_PipelineLayout,
			SET_SAMPLER,
			1,
			&text.m_SamplerSet,
			0,
			nullptr
		);

		vkCmdBindDescriptorSets
		(
			commands,
			VK_PIPELINE_BIND_POINT_GRAPHICS,
			text.m_PipelineLayout,
			SET_TEXT,
			1,
			&text.m_TextSet,
			0,
			nullptr
		);
	}
} // namespace editor
