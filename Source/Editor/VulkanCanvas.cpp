// Source/Editor/VulkanCanvas.cpp

#include "Editor/VulkanCanvas.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "imgui.h"

#include "imgui_impl_vulkan.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Render/Renderer.h"
#include "Render/ShaderBlobs.h"

namespace
{
	constexpr const char* SHADER_NAME = "CanvasSSBO";
	constexpr VkDeviceSize MIN_TABLE_CAPACITY = 4096;
	constexpr u32 TRIANGLE_STRIP_QUAD_VERTICES = 4;
	constexpr u32 FLAG_LOW_ZOOM = 1u;
	constexpr u32 FLAG_SHOWS_GRID = 2u;

	// Mirrors CanvasParams of CanvasSSBO.hlsl (five rows of 16 bytes).
	struct CanvasPushConstants
	{
		f32 m_Scale = 1.0f;
		f32 m_TranslateX = 0.0f;
		f32 m_TranslateY = 0.0f;
		f32 m_PixelUnit = 1.0f;
		f32 m_Canvas[4] = {};
		f32 m_FramebufferWidth = 0.0f;
		f32 m_FramebufferHeight = 0.0f;
		f32 m_UIScale = 1.0f;
		u32 m_Flags = 0;
		f32 m_GridSpacing = 24.0f;
		u32 m_GridMajorEvery = 4;
		u32 m_MinorDotColor = 0;
		u32 m_MajorDotColor = 0;
		u32 m_SelectionColor = 0;
		u32 m_FirstInstance = 0;
		u32 m_SurfaceQuarterTurns = 0; // editor::SurfaceRotation of the swapchain (PreRotation.hlsli)
		u32 m_Reserved1 = 0;
	};

	static_assert(sizeof(CanvasPushConstants) == 80);

	struct TableView
	{
		const void* m_Data = nullptr;
		VkDeviceSize m_RecordBytes = 0;
		u32 m_Count = 0;
		std::vector<ui::CanvasGPURange>* m_Pending = nullptr;
	};

	const char* const ENTRY_NAMES[4][2] =
	{
		{ "VSCanvasGrid", "PSCanvasGrid" },
		{ "VSCanvasNode", "PSCanvasNode" },
		{ "VSCanvasPin", "PSCanvasPin" },
		{ "VSCanvasWire", "PSCanvasWire" },
	};

	VkShaderModule LoadModule(VkDevice device, const VkAllocationCallbacks* allocator, const char* entry)
	{
		char directory[512];
		render::DefaultShaderDirectory(directory, sizeof directory);
		std::vector<u8> spirv;
		std::vector<u8> dxil;

		const bool isRead = render::ReadShaderBlobForBackend(directory, SHADER_NAME, entry, true, spirv, dxil);
		const std::size_t spirvSize = spirv.size();
		const bool isWholeWords = spirvSize != 0 && spirvSize % 4 == 0;

		if (!isRead || !isWholeWords)
		{
			CORE_LOG_WARNING("vulkan canvas: shader blob %s.%s.spv not found in %s", SHADER_NAME, entry, directory);

			return VK_NULL_HANDLE;
		}

		const VkShaderModuleCreateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
			.codeSize = spirv.size(),
			.pCode = reinterpret_cast<const u32*>(spirv.data()),
		};

		VkShaderModule module = VK_NULL_HANDLE;
		const VkResult result = vkCreateShaderModule(device, &info, allocator, &module);

		return result == VK_SUCCESS ? module : VK_NULL_HANDLE;
	}

	// Fixed-function state shared by the four pipelines: a triangle strip quad per instance, premultiplied-alpha blending.
	const VkPipelineVertexInputStateCreateInfo VERTEX_INPUT =
	{
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
	};
	const VkPipelineInputAssemblyStateCreateInfo INPUT_ASSEMBLY =
	{
		.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
	};

	const VkPipelineViewportStateCreateInfo VIEWPORT_STATE =
	{
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
		.viewportCount = 1,
		.scissorCount = 1,
	};

	const VkPipelineRasterizationStateCreateInfo RASTER_STATE =
	{
		.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
		.polygonMode = VK_POLYGON_MODE_FILL,
		.cullMode = VK_CULL_MODE_NONE,
		.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
		.lineWidth = 1.0f,
	};

	const VkPipelineMultisampleStateCreateInfo MULTISAMPLE_STATE =
	{
		.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
		.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
	};

	const VkPipelineColorBlendAttachmentState BLEND_ATTACHMENT =
	{
		.blendEnable = VK_TRUE,
		.srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
		.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
		.colorBlendOp = VK_BLEND_OP_ADD,
		.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
		.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
		.alphaBlendOp = VK_BLEND_OP_ADD,
		.colorWriteMask =
			VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
	};

	const VkPipelineColorBlendStateCreateInfo BLEND_STATE =
	{
		.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
		.attachmentCount = 1,
		.pAttachments = &BLEND_ATTACHMENT,
	};

	const VkDynamicState DYNAMIC_STATES[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	const VkPipelineDynamicStateCreateInfo DYNAMIC_STATE =
	{
		.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
		.dynamicStateCount = 2,
		.pDynamicStates = DYNAMIC_STATES,
	};

	VkPipeline CreatePipeline(editor::VulkanCanvasRenderer& renderer, u32 variant)
	{
		const VkShaderModule vertex = LoadModule(renderer.m_Device, renderer.m_AllocationCallbacks, ENTRY_NAMES[variant][0]);
		const VkShaderModule fragment = LoadModule(renderer.m_Device, renderer.m_AllocationCallbacks, ENTRY_NAMES[variant][1]);
		VkPipeline pipeline = VK_NULL_HANDLE;

		if (vertex != VK_NULL_HANDLE && fragment != VK_NULL_HANDLE)
		{
			const VkPipelineShaderStageCreateInfo stages[2] =
			{
				{
					.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
					.stage = VK_SHADER_STAGE_VERTEX_BIT,
					.module = vertex,
					.pName = ENTRY_NAMES[variant][0],
				},
				{
					.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
					.stage = VK_SHADER_STAGE_FRAGMENT_BIT,
					.module = fragment,
					.pName = ENTRY_NAMES[variant][1],
				},
			};

			const VkPipelineRenderingCreateInfo rendering =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
				.colorAttachmentCount = 1,
				.pColorAttachmentFormats = &renderer.m_ColorFormat,
			};

			const VkGraphicsPipelineCreateInfo info =
			{
				.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
				.pNext = &rendering,
				.stageCount = 2,
				.pStages = stages,
				.pVertexInputState = &VERTEX_INPUT,
				.pInputAssemblyState = &INPUT_ASSEMBLY,
				.pViewportState = &VIEWPORT_STATE,
				.pRasterizationState = &RASTER_STATE,
				.pMultisampleState = &MULTISAMPLE_STATE,
				.pColorBlendState = &BLEND_STATE,
				.pDynamicState = &DYNAMIC_STATE,
				.layout = renderer.m_PipelineLayout,
			};

			const VkResult result = vkCreateGraphicsPipelines
			(
				renderer.m_Device,
				renderer.m_PipelineCache,
				1,
				&info,
				renderer.m_AllocationCallbacks,
				&pipeline
			);

			pipeline = result == VK_SUCCESS ? pipeline : VK_NULL_HANDLE;
		}

		vkDestroyShaderModule(renderer.m_Device, vertex, renderer.m_AllocationCallbacks);
		vkDestroyShaderModule(renderer.m_Device, fragment, renderer.m_AllocationCallbacks);

		return pipeline;
	}

	void DestroyPipelines(editor::VulkanCanvasRenderer& renderer)
	{
		VkPipeline* pipelines[4] =
		{
			&renderer.m_GridPipeline,
			&renderer.m_NodePipeline,
			&renderer.m_PinPipeline,
			&renderer.m_WirePipeline,
		};

		for (VkPipeline* pipeline : pipelines)
		{
			vkDestroyPipeline(renderer.m_Device, *pipeline, renderer.m_AllocationCallbacks);
			*pipeline = VK_NULL_HANDLE;
		}
	}

	bool CreatePipelines(editor::VulkanCanvasRenderer& renderer, VkFormat colorFormat)
	{
		renderer.m_ColorFormat = colorFormat;
		renderer.m_GridPipeline = CreatePipeline(renderer, 0);
		renderer.m_NodePipeline = CreatePipeline(renderer, 1);
		renderer.m_PinPipeline = CreatePipeline(renderer, 2);
		renderer.m_WirePipeline = CreatePipeline(renderer, 3);
		const bool isComplete = renderer.m_GridPipeline != VK_NULL_HANDLE &&
			renderer.m_NodePipeline != VK_NULL_HANDLE &&
			renderer.m_PinPipeline != VK_NULL_HANDLE &&
			renderer.m_WirePipeline != VK_NULL_HANDLE;

		if (!isComplete)
		{
			DestroyPipelines(renderer);
		}

		return isComplete;
	}

	bool CreateLayouts(editor::VulkanCanvasRenderer& renderer)
	{
		VkDescriptorSetLayoutBinding bindings[editor::VULKAN_CANVAS_TABLE_COUNT] = {};

		for (u32 binding = 0; binding < editor::VULKAN_CANVAS_TABLE_COUNT; ++binding)
		{
			bindings[binding].binding = binding;
			bindings[binding].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			bindings[binding].descriptorCount = 1;
			bindings[binding].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
		}

		const VkDescriptorSetLayoutCreateInfo setInfo =
		{
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
			.bindingCount = editor::VULKAN_CANVAS_TABLE_COUNT,
			.pBindings = bindings,
		};

		if (vkCreateDescriptorSetLayout(renderer.m_Device, &setInfo, renderer.m_AllocationCallbacks, &renderer.m_SetLayout) !=
			VK_SUCCESS)
		{
			return false;
		}

		const VkPushConstantRange range =
		{
			.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			.size = sizeof(CanvasPushConstants),
		};

		const VkPipelineLayoutCreateInfo layoutInfo =
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
			.setLayoutCount = 1,
			.pSetLayouts = &renderer.m_SetLayout,
			.pushConstantRangeCount = 1,
			.pPushConstantRanges = &range,
		};

		if (vkCreatePipelineLayout
		(
			renderer.m_Device,
			&layoutInfo,
			renderer.m_AllocationCallbacks,
			&renderer.m_PipelineLayout
		) != VK_SUCCESS)
		{
			return false;
		}

		const VkDescriptorPoolSize poolSize =
		{
			.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			.descriptorCount =
				editor::VULKAN_CANVAS_MAX_SCENES * ui::CANVAS_GPU_FRAME_SLOTS * editor::VULKAN_CANVAS_TABLE_COUNT,
		};

		const VkDescriptorPoolCreateInfo poolInfo =
		{
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
			.maxSets = editor::VULKAN_CANVAS_MAX_SCENES * ui::CANVAS_GPU_FRAME_SLOTS,
			.poolSizeCount = 1,
			.pPoolSizes = &poolSize,
		};

		return vkCreateDescriptorPool
		(
			renderer.m_Device,
			&poolInfo,
			renderer.m_AllocationCallbacks,
			&renderer.m_DescriptorPool
		) == VK_SUCCESS;
	}

	u32 FindHostVisibleMemoryType(const editor::VulkanCanvasRenderer& renderer, u32 typeBits)
	{
		const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

		for (u32 type = 0; type < renderer.m_MemoryProperties.memoryTypeCount; ++type)
		{
			const bool isAllowed = (typeBits & (1u << type)) != 0;

			if (isAllowed && (renderer.m_MemoryProperties.memoryTypes[type].propertyFlags & wanted) == wanted)
			{
				return type;
			}
		}

		return ~0u;
	}

	void DestroyBuffer(const editor::VulkanCanvasRenderer& renderer, editor::VulkanCanvasBuffer& buffer)
	{
		if (buffer.m_Mapped != nullptr)
		{
			vkUnmapMemory(renderer.m_Device, buffer.m_Memory);
		}

		vkDestroyBuffer(renderer.m_Device, buffer.m_Buffer, renderer.m_AllocationCallbacks);
		vkFreeMemory(renderer.m_Device, buffer.m_Memory, renderer.m_AllocationCallbacks);
		buffer = editor::VulkanCanvasBuffer{};
	}

	// Allocates the memory of `info`, binds it to `buffer` and maps it; false when a step fails (the caller frees the buffer).
	bool AllocateMappedMemory
	(
		const editor::VulkanCanvasRenderer& renderer,
		editor::VulkanCanvasBuffer& buffer,
		const VkMemoryAllocateInfo& info
	)
	{
		if (info.memoryTypeIndex == ~0u)
		{
			return false;
		}

		const VkResult allocated = vkAllocateMemory(renderer.m_Device, &info, renderer.m_AllocationCallbacks, &buffer.m_Memory);

		if (allocated != VK_SUCCESS)
		{
			return false;
		}

		const VkResult bound = vkBindBufferMemory(renderer.m_Device, buffer.m_Buffer, buffer.m_Memory, 0);

		if (bound != VK_SUCCESS)
		{
			return false;
		}

		const VkResult mapped = vkMapMemory(renderer.m_Device, buffer.m_Memory, 0, VK_WHOLE_SIZE, 0, &buffer.m_Mapped);

		return mapped == VK_SUCCESS;
	}

	// Frees the buffers of every table of one slot.
	void DestroySlotBuffers(const editor::VulkanCanvasRenderer& renderer, editor::VulkanCanvasSceneSlot& slot)
	{
		for (editor::VulkanCanvasBuffer& buffer : slot.m_Tables)
		{
			DestroyBuffer(renderer, buffer);
		}
	}

	// A mapped storage buffer of at least `bytes` (doubling from the old capacity). The slot's fence was waited, so the old one is idle.
	bool GrowBuffer(const editor::VulkanCanvasRenderer& renderer, editor::VulkanCanvasBuffer& buffer, VkDeviceSize bytes)
	{
		VkDeviceSize capacity = std::max(MIN_TABLE_CAPACITY, buffer.m_Capacity);

		while (capacity < bytes)
		{
			capacity *= 2;
		}

		editor::VulkanCanvasBuffer fresh;
		fresh.m_Capacity = capacity;
		const VkBufferCreateInfo bufferInfo =
		{
			.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
			.size = capacity,
			.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
			.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		};

		if (vkCreateBuffer(renderer.m_Device, &bufferInfo, renderer.m_AllocationCallbacks, &fresh.m_Buffer) != VK_SUCCESS)
		{
			return false;
		}

		VkMemoryRequirements requirements = {};
		vkGetBufferMemoryRequirements(renderer.m_Device, fresh.m_Buffer, &requirements);
		const u32 type = FindHostVisibleMemoryType(renderer, requirements.memoryTypeBits);
		const VkMemoryAllocateInfo allocateInfo =
		{
			.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
			.allocationSize = requirements.size,
			.memoryTypeIndex = type,
		};

		const bool isAllocated = AllocateMappedMemory(renderer, fresh, allocateInfo);

		if (!isAllocated)
		{
			DestroyBuffer(renderer, fresh);

			return false;
		}

		DestroyBuffer(renderer, buffer);
		buffer = fresh;

		return true;
	}

	void WriteDescriptors(const editor::VulkanCanvasRenderer& renderer, editor::VulkanCanvasSceneSlot& slot)
	{
		VkDescriptorBufferInfo infos[editor::VULKAN_CANVAS_TABLE_COUNT] = {};
		VkWriteDescriptorSet writes[editor::VULKAN_CANVAS_TABLE_COUNT] = {};

		for (u32 table = 0; table < editor::VULKAN_CANVAS_TABLE_COUNT; ++table)
		{
			infos[table] =
			{
				.buffer = slot.m_Tables[table].m_Buffer,
				.offset = 0,
				.range = VK_WHOLE_SIZE,
			};

			writes[table].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[table].dstSet = slot.m_DescriptorSet;
			writes[table].dstBinding = table;
			writes[table].descriptorCount = 1;
			writes[table].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			writes[table].pBufferInfo = &infos[table];
		}

		vkUpdateDescriptorSets(renderer.m_Device, editor::VULKAN_CANVAS_TABLE_COUNT, writes, 0, nullptr);
	}

	// Copies what `view` lacks for `slotIndex`: the whole table after the buffer grew, else its pending ranges. Returns the bytes written.
	VkDeviceSize UploadTable
	(
		const editor::VulkanCanvasRenderer& renderer,
		editor::VulkanCanvasBuffer& buffer,
		const TableView& view,
		bool& isGrown,
		bool& isFailed
	)
	{
		const VkDeviceSize bytes = static_cast<VkDeviceSize>(view.m_Count) * view.m_RecordBytes;
		const bool isFull = bytes > buffer.m_Capacity || buffer.m_Buffer == VK_NULL_HANDLE;

		if (isFull)
		{
			isFailed = !GrowBuffer(renderer, buffer, bytes);
			isGrown = isGrown || !isFailed; // one of an earlier table counts too
		}

		if (isFailed)
		{
			return 0;
		}

		VkDeviceSize written = 0;
		const u8* source = static_cast<const u8*>(view.m_Data);
		u8* target = static_cast<u8*>(buffer.m_Mapped);

		// an empty table has no data pointer (memcpy with a null source is undefined even for zero bytes)
		if (isFull && bytes > 0)
		{
			std::memcpy(target, source, static_cast<std::size_t>(bytes));
			written = bytes;
		}

		for (const ui::CanvasGPURange& range : *view.m_Pending)
		{
			const VkDeviceSize first = static_cast<VkDeviceSize>(range.m_First) * view.m_RecordBytes;
			const VkDeviceSize count = std::min<VkDeviceSize>
			(
				static_cast<VkDeviceSize>(range.m_Count) * view.m_RecordBytes,
				bytes > first ? bytes - first : 0
			);

			if (!isFull && count > 0)
			{
				std::memcpy(target + first, source + first, static_cast<std::size_t>(count));
				written += count;
			}
		}

		view.m_Pending->clear();

		return written;
	}

	// A scene whose canvas is gone (or hidden) for longer than the frames in flight gives its slot to a new canvas: its buffers are idle,
	// so they are freed, and the descriptor sets stay (they are rewritten when the new scene's buffers are made).
	editor::VulkanCanvasScene* RecycleIdleScene(editor::VulkanCanvasRenderer& renderer)
	{
		for (u32 index = 0; index < renderer.m_SceneCount; ++index)
		{
			editor::VulkanCanvasScene& candidate = renderer.m_Scenes[index];

			if (renderer.m_FrameSerial - candidate.m_LastUsedFrame <= editor::VULKAN_CANVAS_IDLE_FRAMES)
			{
				continue;
			}

			for (editor::VulkanCanvasSceneSlot& slot : candidate.m_Slots)
			{
				DestroySlotBuffers(renderer, slot);
				slot.m_UploadedFrame = ~0ull;
			}

			return &candidate;
		}

		return nullptr;
	}

	editor::VulkanCanvasScene* FindOrAddScene(editor::VulkanCanvasRenderer& renderer, const ui::CanvasGPUScene* scene)
	{
		for (u32 index = 0; index < renderer.m_SceneCount; ++index)
		{
			if (renderer.m_Scenes[index].m_Scene == scene)
			{
				renderer.m_Scenes[index].m_LastUsedFrame = renderer.m_FrameSerial;

				return &renderer.m_Scenes[index];
			}
		}

		editor::VulkanCanvasScene* free = renderer.m_SceneCount < editor::VULKAN_CANVAS_MAX_SCENES
			? &renderer.m_Scenes[renderer.m_SceneCount++]
			: RecycleIdleScene(renderer);

		if (free != nullptr)
		{
			free->m_Scene = scene;
			free->m_LastUsedFrame = renderer.m_FrameSerial;
		}

		return free;
	}

	bool EnsureDescriptorSet(editor::VulkanCanvasRenderer& renderer, editor::VulkanCanvasSceneSlot& slot)
	{
		if (slot.m_DescriptorSet != VK_NULL_HANDLE)
		{
			return true;
		}

		const VkDescriptorSetAllocateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
			.descriptorPool = renderer.m_DescriptorPool,
			.descriptorSetCount = 1,
			.pSetLayouts = &renderer.m_SetLayout,
		};

		return vkAllocateDescriptorSets(renderer.m_Device, &info, &slot.m_DescriptorSet) == VK_SUCCESS;
	}

	// Brings the buffers of the current frame slot up to date, once per scene and frame; false when it could not.
	bool UploadScene(editor::VulkanCanvasRenderer& renderer, editor::VulkanCanvasScene& entry, ui::CanvasGPUScene& scene)
	{
		editor::VulkanCanvasSceneSlot& slot = entry.m_Slots[renderer.m_FrameSlot];

		if (slot.m_UploadedFrame == renderer.m_FrameSerial)
		{
			return true;
		}

		const TableView views[editor::VULKAN_CANVAS_TABLE_COUNT] =
		{
			{
				.m_Data = scene.m_Nodes.m_Records.data(),
				.m_RecordBytes = ui::NODE_GPU_BYTES,
				.m_Count = static_cast<u32>(scene.m_Nodes.m_Records.size()),
				.m_Pending = &scene.m_Nodes.m_Pending[renderer.m_FrameSlot],
			},
			{
				.m_Data = scene.m_Wires.m_Records.data(),
				.m_RecordBytes = ui::WIRE_GPU_BYTES,
				.m_Count = static_cast<u32>(scene.m_Wires.m_Records.size()),
				.m_Pending = &scene.m_Wires.m_Pending[renderer.m_FrameSlot],
			},
			{
				.m_Data = scene.m_Pins.m_Records.data(),
				.m_RecordBytes = ui::PIN_GPU_BYTES,
				.m_Count = static_cast<u32>(scene.m_Pins.m_Records.size()),
				.m_Pending = &scene.m_Pins.m_Pending[renderer.m_FrameSlot],
			},
		};

		bool isGrown = false;
		bool isFailed = !EnsureDescriptorSet(renderer, slot);
		u64 written = 0;

		for (u32 table = 0; table < editor::VULKAN_CANVAS_TABLE_COUNT && !isFailed; ++table)
		{
			written += UploadTable(renderer, slot.m_Tables[table], views[table], isGrown, isFailed);
		}

		// Remembered in the slot: a table that grew has a new buffer and the descriptor set still names the old one, also when
		// a later table fails and this frame returns early. The next upload that succeeds writes the set.
		if (isGrown)
		{
			slot.m_AreDescriptorsStale = true;
		}

		if (isFailed)
		{
			return false;
		}

		if (slot.m_AreDescriptorsStale)
		{
			WriteDescriptors(renderer, slot);
			slot.m_AreDescriptorsStale = false;
		}

		slot.m_UploadedFrame = renderer.m_FrameSerial;
		renderer.m_UploadBytes += written;
		scene.m_LastUploadBytes = written;

		return true;
	}

	// In swapchain pixels: on a turned display the clip rectangle and DisplaySize are already the swapchain's
	// (TurnImGuiDrawDataForSwapchain).
	void SetScissor(VkCommandBuffer commandBuffer, const ImDrawCmd* command, const ImDrawData* drawData)
	{
		const ImVec2 offset = drawData->DisplayPos;
		const ImVec2 scale = drawData->FramebufferScale;
		const f32 framebufferWidth = drawData->DisplaySize.x * scale.x;
		const f32 framebufferHeight = drawData->DisplaySize.y * scale.y;
		const f32 minX = std::clamp((command->ClipRect.x - offset.x) * scale.x, 0.0f, framebufferWidth);
		const f32 minY = std::clamp((command->ClipRect.y - offset.y) * scale.y, 0.0f, framebufferHeight);
		const f32 maxX = std::clamp((command->ClipRect.z - offset.x) * scale.x, minX, framebufferWidth);
		const f32 maxY = std::clamp((command->ClipRect.w - offset.y) * scale.y, minY, framebufferHeight);
		const VkRect2D scissor =
		{
			.offset = { .x = static_cast<i32>(minX), .y = static_cast<i32>(minY) },
			.extent = { .width = static_cast<u32>(maxX - minX), .height = static_cast<u32>(maxY - minY) },
		};

		vkCmdSetScissor(commandBuffer, 0, 1, &scissor);
	}

	CanvasPushConstants MakePushConstants
	(
		const ui::CanvasGPUView& view,
		const ImDrawData* drawData,
		editor::SurfaceRotation rotation
	)
	{
		// SDL reports one framebuffer scale for both axes; the shader's circles and widths rely on it
		const f32 fb = drawData->FramebufferScale.x;
		const ImVec2 offset = drawData->DisplayPos;
		// on a turned display DisplaySize is the swapchain's (TurnImGuiDrawDataForSwapchain); the canvas works upright
		const bool swapsAxes = editor::SwapsAxes(rotation);
		const f32 uprightWidth = swapsAxes ? drawData->DisplaySize.y : drawData->DisplaySize.x;
		const f32 uprightHeight = swapsAxes ? drawData->DisplaySize.x : drawData->DisplaySize.y;
		CanvasPushConstants constants;
		constants.m_Scale = view.m_Scale * fb;
		constants.m_TranslateX = (view.m_TranslateX - offset.x) * fb;
		constants.m_TranslateY = (view.m_TranslateY - offset.y) * fb;
		constants.m_PixelUnit = fb;
		constants.m_Canvas[0] = (view.m_CanvasMinX - offset.x) * fb;
		constants.m_Canvas[1] = (view.m_CanvasMinY - offset.y) * fb;
		constants.m_Canvas[2] = (view.m_CanvasMaxX - offset.x) * fb;
		constants.m_Canvas[3] = (view.m_CanvasMaxY - offset.y) * fb;
		constants.m_FramebufferWidth = uprightWidth * fb;
		constants.m_FramebufferHeight = uprightHeight * fb;
		constants.m_SurfaceQuarterTurns = static_cast<u32>(rotation);
		constants.m_UIScale = view.m_PixelScale;
		constants.m_Flags = (view.m_IsLowZoom != 0 ? FLAG_LOW_ZOOM : 0u) | (view.m_ShowsGrid != 0 ? FLAG_SHOWS_GRID : 0u);
		constants.m_GridSpacing = view.m_GridSpacing;
		constants.m_GridMajorEvery = view.m_GridMajorEvery;
		constants.m_MinorDotColor = view.m_MinorDotColor;
		constants.m_MajorDotColor = view.m_MajorDotColor;
		constants.m_SelectionColor = view.m_SelectionColor;

		return constants;
	}

	void DrawRun
	(
		editor::VulkanCanvasRenderer& renderer,
		VkCommandBuffer commandBuffer,
		VkPipeline pipeline,
		CanvasPushConstants& constants,
		u32 first,
		u32 count
	)
	{
		if (count == 0)
		{
			return;
		}

		constants.m_FirstInstance = first;
		vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
		vkCmdPushConstants
		(
			commandBuffer,
			renderer.m_PipelineLayout,
			VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			0,
			sizeof constants,
			&constants
		);

		vkCmdDraw(commandBuffer, TRIANGLE_STRIP_QUAD_VERTICES, count, 0, 0);
		++renderer.m_DrawCalls;
	}

	void RecordCommand
	(
		editor::VulkanCanvasRenderer& renderer,
		VkCommandBuffer commandBuffer,
		const ui::CanvasGPUCommand& command,
		CanvasPushConstants& constants
	)
	{
		switch (command.m_Type)
		{
			case ui::CanvasGPUCommandType::GRID:
				DrawRun(renderer, commandBuffer, renderer.m_GridPipeline, constants, 0, 1);
				break;
			case ui::CanvasGPUCommandType::WIRES:
				DrawRun(renderer, commandBuffer, renderer.m_WirePipeline, constants, command.m_First, command.m_Count);
				break;
			case ui::CanvasGPUCommandType::NODES:
				DrawRun(renderer, commandBuffer, renderer.m_NodePipeline, constants, command.m_First, command.m_Count);
				DrawRun(renderer, commandBuffer, renderer.m_PinPipeline, constants, command.m_FirstPin, command.m_PinCount);
				break;
		}
	}
} // namespace

namespace editor
{
	bool InitializeVulkanCanvas
	(
		VulkanCanvasRenderer& renderer,
		VkInstance instance,
		VkPhysicalDevice physicalDevice,
		VkDevice device,
		VkPipelineCache pipelineCache,
		const VkAllocationCallbacks* allocationCallbacks,
		VkFormat colorFormat
	)
	{
		MARK_UNUSED(instance);
		renderer = VulkanCanvasRenderer{};
		renderer.m_Device = device;
		renderer.m_AllocationCallbacks = allocationCallbacks;
		renderer.m_PipelineCache = pipelineCache;
		vkGetPhysicalDeviceMemoryProperties(physicalDevice, &renderer.m_MemoryProperties);
		renderer.m_IsReady = CreateLayouts(renderer) && CreatePipelines(renderer, colorFormat);

		if (!renderer.m_IsReady)
		{
			ShutdownVulkanCanvas(renderer);
			CORE_LOG_WARNING("vulkan canvas: unavailable, the canvas is tessellated on the CPU");
		}

		return renderer.m_IsReady;
	}

	void ShutdownVulkanCanvas(VulkanCanvasRenderer& renderer)
	{
		if (renderer.m_Device == VK_NULL_HANDLE)
		{
			return;
		}

		for (u32 scene = 0; scene < renderer.m_SceneCount; ++scene)
		{
			for (VulkanCanvasSceneSlot& slot : renderer.m_Scenes[scene].m_Slots)
			{
				DestroySlotBuffers(renderer, slot);
			}
		}

		DestroyPipelines(renderer);
		vkDestroyDescriptorPool(renderer.m_Device, renderer.m_DescriptorPool, renderer.m_AllocationCallbacks);
		vkDestroyPipelineLayout(renderer.m_Device, renderer.m_PipelineLayout, renderer.m_AllocationCallbacks);
		vkDestroyDescriptorSetLayout(renderer.m_Device, renderer.m_SetLayout, renderer.m_AllocationCallbacks);
		renderer = VulkanCanvasRenderer{};
	}

	void BeginVulkanCanvasFrame(VulkanCanvasRenderer& renderer, u32 frameSlot, VkFormat colorFormat, SurfaceRotation rotation)
	{
		if (!renderer.m_IsReady)
		{
			return;
		}

		if (colorFormat != renderer.m_ColorFormat)
		{
			DestroyPipelines(renderer); // the host waited for idle before it recreated the swapchain
			renderer.m_IsReady = CreatePipelines(renderer, colorFormat);
		}

		CORE_ASSERT(frameSlot < ui::CANVAS_GPU_FRAME_SLOTS);
		renderer.m_FrameSlot = frameSlot;
		renderer.m_Rotation = rotation;
		++renderer.m_FrameSerial;
		renderer.m_UploadBytes = 0;
		renderer.m_DrawCalls = 0;
	}

	void EndVulkanCanvasFrame(VulkanCanvasRenderer& renderer)
	{
		renderer.m_LastUploadBytes = renderer.m_UploadBytes;
		renderer.m_LastDrawCalls = renderer.m_DrawCalls;
	}

	void VulkanCanvasDrawCallback(const ImDrawList* drawList, const ImDrawCmd* command)
	{
		MARK_UNUSED(drawList);
		const ui::CanvasGPUCallbackData data = *static_cast<const ui::CanvasGPUCallbackData*>(command->UserCallbackData);
		VulkanCanvasRenderer& renderer = *static_cast<VulkanCanvasRenderer*>(data.m_Context);
		const ImGui_ImplVulkan_RenderState* state =
			static_cast<const ImGui_ImplVulkan_RenderState*>(ImGui::GetPlatformIO().Renderer_RenderState);

		VulkanCanvasScene* entry = renderer.m_IsReady && state != nullptr ? FindOrAddScene(renderer, data.m_Scene) : nullptr;

		if (entry == nullptr)
		{
			return;
		}

		const bool isUploaded = UploadScene(renderer, *entry, *data.m_Scene);

		if (!isUploaded)
		{
			return;
		}

		const VkCommandBuffer commandBuffer = state->CommandBuffer;
		const ImDrawData* drawData = ImGui::GetDrawData();
		SetScissor(commandBuffer, command, drawData);
		const VkDescriptorSet descriptorSet = entry->m_Slots[renderer.m_FrameSlot].m_DescriptorSet;
		vkCmdBindDescriptorSets
		(
			commandBuffer,
			VK_PIPELINE_BIND_POINT_GRAPHICS,
			renderer.m_PipelineLayout,
			0,
			1,
			&descriptorSet,
			0,
			nullptr
		);

		CanvasPushConstants constants = MakePushConstants(data.m_Scene->m_View, drawData, renderer.m_Rotation);
		RecordCommand(renderer, commandBuffer, data.m_Scene->m_Commands[data.m_CommandIndex], constants);
	}
} // namespace editor
