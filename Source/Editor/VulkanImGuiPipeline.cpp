// Source/Editor/VulkanImGuiPipeline.cpp
// See VulkanImGuiPipeline.h.

#include "Editor/VulkanImGuiPipeline.h"

#include <cstddef>
#include <cstdio>
#include <vector>

#include "imgui.h"

#include "Core/Log.h"
#include "Render/Renderer.h"
#include "Render/ShaderBlobs.h"

namespace
{
	constexpr u32 SHADER_DIRECTORY_CAPACITY = 512;
	constexpr u32 BLOB_NAME_CAPACITY = 128;
	// ImDrawVert: float2 position, float2 uv, RGBA8 colour
	constexpr u32 VERTEX_UV_OFFSET = 8;
	constexpr u32 VERTEX_COLOR_OFFSET = 16;
	constexpr u32 QUARTER_TURNS_CONSTANT_ID = 0; // [[vk::constant_id(0)]] SURFACE_QUARTER_TURNS

	static_assert(offsetof(ImDrawVert, uv) == VERTEX_UV_OFFSET && offsetof(ImDrawVert, col) == VERTEX_COLOR_OFFSET);

	const VkVertexInputBindingDescription VERTEX_BINDING =
	{
		.binding = 0,
		.stride = sizeof(ImDrawVert),
		.inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
	};

	const VkVertexInputAttributeDescription VERTEX_ATTRIBUTES[3] =
	{
		{
			.location = 0,
			.binding = 0,
			.format = VK_FORMAT_R32G32_SFLOAT,
			.offset = offsetof(ImDrawVert, pos),
		},
		{
			.location = 1,
			.binding = 0,
			.format = VK_FORMAT_R32G32_SFLOAT,
			.offset = VERTEX_UV_OFFSET,
		},
		{
			.location = 2,
			.binding = 0,
			.format = VK_FORMAT_R8G8B8A8_UNORM,
			.offset = VERTEX_COLOR_OFFSET,
		},
	};

	const VkPipelineVertexInputStateCreateInfo VERTEX_INPUT =
	{
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
		.vertexBindingDescriptionCount = 1,
		.pVertexBindingDescriptions = &VERTEX_BINDING,
		.vertexAttributeDescriptionCount = 3,
		.pVertexAttributeDescriptions = VERTEX_ATTRIBUTES,
	};

	const VkPipelineInputAssemblyStateCreateInfo INPUT_ASSEMBLY =
	{
		.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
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

	// straight alpha, as the backend blends: every ImGui draw composites the same way
	const VkPipelineColorBlendAttachmentState BLEND_ATTACHMENT =
	{
		.blendEnable = VK_TRUE,
		.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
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

	const VkPipelineDepthStencilStateCreateInfo DEPTH_STATE =
	{
		.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
	};

	const VkSpecializationMapEntry QUARTER_TURNS_ENTRY =
	{
		.constantID = QUARTER_TURNS_CONSTANT_ID,
		.offset = 0,
		.size = sizeof(u32),
	};
} // namespace

namespace editor
{
	VkDescriptorSetLayout CreateImGuiSetLayout(const render::VulkanPresentationHandles& handles, VkDescriptorType type)
	{
		const VkDescriptorSetLayoutBinding binding =
		{
			.binding = 0,
			.descriptorType = type,
			.descriptorCount = 1,
			.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
		};

		const VkDescriptorSetLayoutCreateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
			.bindingCount = 1,
			.pBindings = &binding,
		};

		VkDescriptorSetLayout layout = VK_NULL_HANDLE;

		if (vkCreateDescriptorSetLayout(handles.m_Device, &info, handles.m_AllocationCallbacks, &layout) != VK_SUCCESS)
		{
			return VK_NULL_HANDLE;
		}

		return layout;
	}

	VkShaderModule LoadEditorShaderModule
	(
		const render::VulkanPresentationHandles& handles,
		const char* shaderName,
		const char* entry
	)
	{
		char directory[SHADER_DIRECTORY_CAPACITY];
		render::DefaultShaderDirectory(directory, sizeof directory);
		char blobName[BLOB_NAME_CAPACITY];
		std::snprintf(blobName, sizeof blobName, "%s.%s.spv", shaderName, entry);
		std::vector<u8> code;

		const bool isRead = render::ReadShaderBlob(directory, blobName, code);
		const std::size_t codeSize = code.size();
		const bool isWholeWords = codeSize != 0 && codeSize % sizeof(u32) == 0;

		if (!isRead || !isWholeWords)
		{
			CORE_LOG_WARNING("vulkan ui: shader blob %s not found in %s (build prismlab_render_shaders)", blobName, directory);

			return VK_NULL_HANDLE;
		}

		const VkShaderModuleCreateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
			.codeSize = code.size(),
			.pCode = reinterpret_cast<const u32*>(code.data()),
		};

		VkShaderModule module = VK_NULL_HANDLE;

		if (vkCreateShaderModule(handles.m_Device, &info, handles.m_AllocationCallbacks, &module) != VK_SUCCESS)
		{
			return VK_NULL_HANDLE;
		}

		return module;
	}

	VkPipeline CreateImGuiStylePipeline
	(
		const render::VulkanPresentationHandles& handles,
		VkPipelineLayout layout,
		VkFormat colorFormat,
		VkShaderModule vertex,
		const char* vertexEntry,
		VkShaderModule fragment,
		const char* fragmentEntry,
		SurfaceRotation rotation
	)
	{
		const u32 quarterTurns = static_cast<u32>(rotation);
		const VkSpecializationInfo specialization =
		{
			.mapEntryCount = 1,
			.pMapEntries = &QUARTER_TURNS_ENTRY,
			.dataSize = sizeof quarterTurns,
			.pData = &quarterTurns,
		};

		const VkPipelineShaderStageCreateInfo stages[2] =
		{
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
				.stage = VK_SHADER_STAGE_VERTEX_BIT,
				.module = vertex,
				.pName = vertexEntry,
				.pSpecializationInfo = &specialization,
			},
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
				.stage = VK_SHADER_STAGE_FRAGMENT_BIT,
				.module = fragment,
				.pName = fragmentEntry,
				.pSpecializationInfo = &specialization,
			},
		};

		const VkPipelineRenderingCreateInfo rendering =
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
			.colorAttachmentCount = 1,
			.pColorAttachmentFormats = &colorFormat,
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
			.pDepthStencilState = &DEPTH_STATE,
			.pColorBlendState = &BLEND_STATE,
			.pDynamicState = &DYNAMIC_STATE,
			.layout = layout,
		};

		VkPipeline pipeline = VK_NULL_HANDLE;
		const VkResult created = vkCreateGraphicsPipelines
		(
			handles.m_Device,
			handles.m_PipelineCache,
			1,
			&info,
			handles.m_AllocationCallbacks,
			&pipeline
		);

		return created == VK_SUCCESS ? pipeline : VK_NULL_HANDLE;
	}
} // namespace editor
