// Source/Render/Vulkan/VulkanPipelines.cpp
// Native Vulkan backend, pipelines: compat set layouts (SDL GPU's convention), shader modules and the graphics and compute
// pipelines.

#include <cstdio>
#include <utility>

#include "VulkanDeviceParts.h"
#include "VulkanSPIRV.h"

#include "Core/Log.h"

namespace
{

	// Returns the uniform sets of the frame slots [0, slotCount) of `entry` to their pools.
	void FreeUniformSets(render::vulkan::VulkanDevice& vk, render::vulkan::SetLayoutEntry& entry, u32 slotCount)
	{
		for (u32 earlier = 0; earlier < slotCount; ++earlier)
		{
			if (entry.m_UniformSet[earlier] == VK_NULL_HANDLE)
			{
				continue;
			}

			vkFreeDescriptorSets(vk.m_Device, vk.m_FrameSlots[earlier].m_FrameData.m_SetPool, 1, &entry.m_UniformSet[earlier]);
		}
	}

	// Gives the uniform-only layout `entry` one uniform set per frame slot that has a ring; false (nothing kept allocated) when
	// a set cannot be allocated. The layout itself is left to the caller.
	bool AllocateLayoutUniformSets
	(
		render::vulkan::VulkanDevice& vk,
		const render::vulkan::SetLayoutKey& key,
		render::vulkan::SetLayoutEntry& entry
	)
	{
		for (u32 slotIndex = 0; slotIndex < render::FRAME_SLOT_COUNT; ++slotIndex)
		{
			const render::vulkan::FrameDataRing& ring = vk.m_FrameSlots[slotIndex].m_FrameData;

			if (ring.m_Buffer == VK_NULL_HANDLE)
			{
				continue;
			}

			entry.m_UniformSet[slotIndex] = AllocateUniformSet(vk, ring, entry.m_Layout, key.m_UniformCount);

			if (entry.m_UniformSet[slotIndex] != VK_NULL_HANDLE)
			{
				continue;
			}

			CORE_LOG_ERROR("render: no Vulkan descriptor set for %u uniform slots", key.m_UniformCount);

			// The sets of the earlier slots go back to their pools: a later try finds the same room.
			FreeUniformSets(vk, entry, slotIndex);

			return false;
		}

		return true;
	}

	VkFormat ToVulkanVertexFormat(render::VertexFormat format)
	{
		switch (format)
		{
			case render::VertexFormat::FLOAT2: return VK_FORMAT_R32G32_SFLOAT;
			case render::VertexFormat::FLOAT3: return VK_FORMAT_R32G32B32_SFLOAT;
			case render::VertexFormat::FLOAT4: return VK_FORMAT_R32G32B32A32_SFLOAT;
			case render::VertexFormat::UINT1: return VK_FORMAT_R32_UINT;
			case render::VertexFormat::BYTE4_NORM: return VK_FORMAT_R8G8B8A8_SNORM;
			case render::VertexFormat::SHORT2_NORM: return VK_FORMAT_R16G16_SNORM;
			case render::VertexFormat::HALF2: return VK_FORMAT_R16G16_SFLOAT;
			case render::VertexFormat::UBYTE4_NORM: return VK_FORMAT_R8G8B8A8_UNORM;
		}

		return VK_FORMAT_UNDEFINED;
	}

	VkPipelineLayout CreateCompatLayout(render::vulkan::VulkanDevice& vk, const u32* setLayouts, u32 setCount)
	{
		VkDescriptorSetLayout layouts[render::vulkan::COMPAT_SET_COUNT] = {};

		for (u32 i = 0; i < setCount; ++i)
		{
			layouts[i] = vk.m_SetLayouts[setLayouts[i]].m_Layout;
		}

		const VkPipelineLayoutCreateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
			.setLayoutCount = setCount,
			.pSetLayouts = layouts,
		};

		VkPipelineLayout layout = VK_NULL_HANDLE;

		if (vkCreatePipelineLayout(vk.m_Device, &info, vk.m_AllocationCallbacks, &layout) != VK_SUCCESS)
		{
			return VK_NULL_HANDLE;
		}

		return layout;
	}

	// The set layouts of a pipeline's keys and the pipeline layout over them; VK_NULL_HANDLE when one cannot be made.
	VkPipelineLayout CreatePipelineSetLayouts
	(
		render::vulkan::VulkanDevice& vk,
		const render::vulkan::SetLayoutKey* keys,
		u32* setLayouts,
		u32 setCount
	)
	{
		for (u32 set = 0; set < setCount; ++set)
		{
			setLayouts[set] = FindOrCreateSetLayout(vk, keys[set]);

			if (setLayouts[set] == render::vulkan::NO_SET_LAYOUT)
			{
				return VK_NULL_HANDLE;
			}
		}

		return CreateCompatLayout(vk, setLayouts, setCount);
	}
} // namespace

namespace render
{
	namespace vulkan
	{
		u32 FindOrCreateSetLayout(render::vulkan::VulkanDevice& vk, const render::vulkan::SetLayoutKey& key)
		{
			for (u32 i = 0; i < vk.m_SetLayouts.size(); ++i)
			{
				const render::vulkan::SetLayoutKey& have = vk.m_SetLayouts[i].m_Key;

				if (have.m_SamplerCount == key.m_SamplerCount &&
					have.m_StorageImageCount == key.m_StorageImageCount &&
					have.m_StorageBufferCount == key.m_StorageBufferCount &&
					have.m_UniformCount == key.m_UniformCount &&
					have.m_Stages == key.m_Stages)
				{
					return i;
				}
			}

			VkDescriptorSetLayoutBinding bindings
				[render::MAX_BOUND_TEXTURES + render::MAX_BOUND_STORAGE_TEXTURES + render::MAX_BOUND_STORAGE_BUFFERS +
				 render::MAX_UNIFORM_SLOTS] = {};

			u32 bindingCount = 0;
			const auto add = [&](VkDescriptorType type, u32 count)
			{
				for (u32 i = 0; i < count; ++i)
				{
					bindings[bindingCount] =
					{
						.binding = bindingCount,
						.descriptorType = type,
						.descriptorCount = 1,
						.stageFlags = key.m_Stages,
						.pImmutableSamplers = nullptr,
					};

					++bindingCount;
				}
			};

			add(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, key.m_SamplerCount);
			add(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, key.m_StorageImageCount);
			add(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, key.m_StorageBufferCount);
			add(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, key.m_UniformCount);
			const VkDescriptorSetLayoutCreateInfo info =
			{
				.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
				.bindingCount = bindingCount,
				.pBindings = bindings,
			};

			render::vulkan::SetLayoutEntry entry;
			entry.m_Key = key;

			// Only a complete entry is kept: a later request for the same key tries again.
			const bool shouldInjectFault = std::exchange(vk.m_Faults.m_ShouldFailSetLayout, false);
			bool isLayoutCreated = false;

			if (!shouldInjectFault)
			{
				const VkResult createResult =
					vkCreateDescriptorSetLayout(vk.m_Device, &info, vk.m_AllocationCallbacks, &entry.m_Layout);

				isLayoutCreated = createResult == VK_SUCCESS;
			}

			if (!isLayoutCreated)
			{
				CORE_LOG_ERROR("render: a Vulkan descriptor set layout of %u bindings failed", bindingCount);

				return NO_SET_LAYOUT;
			}

			// A uniform-only layout gets its sets now, one over the ring of each frame slot that has one.
			const bool isUniformOnly = IsUniformOnly(key);

			if (isUniformOnly)
			{
				const bool areSetsAllocated = AllocateLayoutUniformSets(vk, key, entry);

				if (!areSetsAllocated)
				{
					vkDestroyDescriptorSetLayout(vk.m_Device, entry.m_Layout, vk.m_AllocationCallbacks);

					return NO_SET_LAYOUT;
				}
			}

			vk.m_SetLayouts.push_back(entry);

			return static_cast<u32>(vk.m_SetLayouts.size() - 1);
		}

		// False (with a log line) for a blob or entry point name the driver must not see: see VulkanSPIRV.h.
		bool IsShaderBlobAcceptable
		(
			const char* what,
			const char* debugName,
			const u8* spirv,
			u32 spirvSize,
			const char* entryPoint
		)
		{
			if (!render::vulkan::IsPlausibleSPIRVModule(spirv, spirvSize))
			{
				CORE_LOG_ERROR("render: %s '%s' is not a SPIR-V module (%u bytes)", what, debugName, spirvSize);

				return false;
			}

			if (!render::vulkan::IsValidEntryPointName(entryPoint))
			{
				constexpr const char* MESSAGE = "render: %s '%s' has no entry point name or one over %u characters";
				CORE_LOG_ERROR(MESSAGE, what, debugName, static_cast<u32>(render::vulkan::MAX_ENTRY_POINT_LENGTH));

				return false;
			}

			return true;
		}

		bool CreateVulkanShader(render::Device& device, ShaderHandle handle, const ShaderDesc& desc)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (desc.m_Spirv == nullptr || desc.m_SpirvSize == 0)
			{
				CORE_LOG_ERROR("render: shader '%s' has no SPIR-V blob for the Vulkan backend", desc.m_DebugName);

				return false;
			}

			if (!IsShaderBlobAcceptable("shader", desc.m_DebugName, desc.m_Spirv, desc.m_SpirvSize, desc.m_EntryPoint))
			{
				return false;
			}

			VulkanShader& shader = vk.m_Shaders[handle.m_Index];
			shader = VulkanShader{};
			const VkShaderModuleCreateInfo info =
			{
				.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
				.codeSize = desc.m_SpirvSize,
				.pCode = reinterpret_cast<const u32*>(desc.m_Spirv),
			};

			if (vkCreateShaderModule(vk.m_Device, &info, vk.m_AllocationCallbacks, &shader.m_Module) != VK_SUCCESS)
			{
				CORE_LOG_ERROR("render: shader module '%s' failed", desc.m_DebugName);

				return false;
			}

			render::vulkan::SetObjectName
			(
				vk,
				VK_OBJECT_TYPE_SHADER_MODULE,
				reinterpret_cast<u64>(shader.m_Module),
				desc.m_DebugName
			);

			std::snprintf(shader.m_EntryPoint, sizeof shader.m_EntryPoint, "%s", desc.m_EntryPoint);
			shader.m_SamplerCount = desc.m_SamplerCount;
			shader.m_StorageBufferCount = desc.m_StorageBufferCount;
			shader.m_UniformBufferCount = desc.m_UniformBufferCount;

			return true;
		}

		void DestroyVulkanShader(render::Device& device, ShaderHandle handle)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			VulkanShader& shader = vk.m_Shaders[handle.m_Index];

			if (shader.m_Module != VK_NULL_HANDLE)
			{
				render::vulkan::DeferredDestroy item;
				item.m_Module = shader.m_Module;
				DestroyOrDefer(vk, item);
			}

			shader = VulkanShader{};
		}

		// Owns every create-info the graphics pipeline chains by pointer, so they outlive the create call.
		struct GraphicsPipelineStates
		{
			VkPipelineShaderStageCreateInfo m_Stages[2] = {};
			VkVertexInputBindingDescription m_Bindings[MAX_VERTEX_SLOTS] = {};
			VkVertexInputAttributeDescription m_Attributes[MAX_VERTEX_ATTRIBUTES] = {};
			VkPipelineVertexInputStateCreateInfo m_VertexInput = {};
			VkPipelineInputAssemblyStateCreateInfo m_InputAssembly = {};
			VkPipelineViewportStateCreateInfo m_Viewport = {};
			VkPipelineRasterizationStateCreateInfo m_Rasterization = {};
			VkPipelineMultisampleStateCreateInfo m_Multisample = {};
			VkPipelineDepthStencilStateCreateInfo m_DepthStencil = {};
			VkPipelineColorBlendAttachmentState m_BlendAttachment = {};
			VkPipelineColorBlendStateCreateInfo m_Blend = {};
			VkDynamicState m_DynamicStates[2] = {};
			VkPipelineDynamicStateCreateInfo m_Dynamic = {};
			VkFormat m_ColorFormat = VK_FORMAT_UNDEFINED;
			VkPipelineRenderingCreateInfo m_Rendering = {};
			VkGraphicsPipelineCreateInfo m_Info = {};
		};

		// Validates the bindless tier and shader modules; logs and returns false when the pipeline cannot be made.
		static bool ValidateGraphicsPipelineDesc(render::Device& device, const GraphicsPipelineDesc& desc)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			const bool hasBindlessTier = HasTier(device.m_Capabilities, render::DEVICE_TIER_BINDLESS);

			if (desc.m_IsBindless && !hasBindlessTier)
			{
				CORE_LOG_ERROR("render: pipeline '%s' is bindless but the bindless tier is off", desc.m_DebugName);

				return false;
			}

			const VulkanShader& vertex = vk.m_Shaders[desc.m_VertexShader.m_Index];
			const bool isDepthOnly = desc.m_ColorFormat == render::TextureFormat::NONE;
			const bool hasFragment = !core::IsNullHandle(desc.m_FragmentShader);
			const VulkanShader& fragment = vk.m_Shaders[hasFragment ? desc.m_FragmentShader.m_Index : 0];

			if (vertex.m_Module == VK_NULL_HANDLE ||
				(hasFragment && fragment.m_Module == VK_NULL_HANDLE) ||
				(!hasFragment && !isDepthOnly))
			{
				CORE_LOG_ERROR("render: pipeline '%s' needs valid shaders", desc.m_DebugName);

				return false;
			}

			return true;
		}

		// Fills the compat set keys and builds the layout; false (row cleared) when the layouts fail.
		static bool CreateGraphicsPipelineLayout
		(
			render::vulkan::VulkanDevice& vk,
			VulkanGraphicsPipeline& pipeline,
			const GraphicsPipelineDesc& desc
		)
		{
			const VulkanShader& vertex = vk.m_Shaders[desc.m_VertexShader.m_Index];
			const bool hasFragment = !core::IsNullHandle(desc.m_FragmentShader);
			const VulkanShader& fragment = vk.m_Shaders[hasFragment ? desc.m_FragmentShader.m_Index : 0];

			if (desc.m_IsBindless)
			{
				pipeline.m_Layout = vk.m_BindlessPipelineLayout;

				return true;
			}

			pipeline.m_SetKeys[COMPAT_SET_VERTEX_RESOURCES] =
			{
				.m_SamplerCount = vertex.m_SamplerCount,
				.m_StorageBufferCount = vertex.m_StorageBufferCount,
				.m_Stages = VK_SHADER_STAGE_VERTEX_BIT,
			};

			pipeline.m_SetKeys[COMPAT_SET_VERTEX_UNIFORMS] =
			{
				.m_UniformCount = vertex.m_UniformBufferCount,
				.m_Stages = VK_SHADER_STAGE_VERTEX_BIT,
			};

			if (hasFragment)
			{
				pipeline.m_SetKeys[COMPAT_SET_FRAGMENT_RESOURCES] =
				{
					.m_SamplerCount = fragment.m_SamplerCount,
					.m_StorageBufferCount = fragment.m_StorageBufferCount,
					.m_Stages = VK_SHADER_STAGE_FRAGMENT_BIT,
				};

				pipeline.m_SetKeys[COMPAT_SET_FRAGMENT_UNIFORMS] =
				{
					.m_UniformCount = fragment.m_UniformBufferCount,
					.m_Stages = VK_SHADER_STAGE_FRAGMENT_BIT,
				};
			}

			pipeline.m_Layout =
				CreatePipelineSetLayouts(vk, pipeline.m_SetKeys, pipeline.m_SetLayouts, render::vulkan::COMPAT_SET_COUNT);

			if (pipeline.m_Layout == VK_NULL_HANDLE)
			{
				CORE_LOG_ERROR("render: pipeline '%s' failed to make its layouts", desc.m_DebugName);

				pipeline = VulkanGraphicsPipeline{};

				return false;
			}

			return true;
		}

		// Fills the vertex slot and attribute arrays and the vertex-input state that points at them.
		static void FillGraphicsVertexInput
		(
			GraphicsPipelineStates& states,
			VulkanGraphicsPipeline& pipeline,
			const GraphicsPipelineDesc& desc
		)
		{
			for (u32 i = 0; i < desc.m_SlotCount; ++i)
			{
				pipeline.m_VertexSlotMask |= 1u << i;
				states.m_Bindings[i] =
				{
					.binding = i,
					.stride = desc.m_Slots[i].m_Stride,
					.inputRate = desc.m_Slots[i].m_IsPerInstance
						? VK_VERTEX_INPUT_RATE_INSTANCE
						: VK_VERTEX_INPUT_RATE_VERTEX,
				};
			}

			for (u32 i = 0; i < desc.m_AttributeCount; ++i)
			{
				states.m_Attributes[i] =
				{
					.location = desc.m_Attributes[i].m_Location,
					.binding = desc.m_Attributes[i].m_Slot,
					.format = ToVulkanVertexFormat(desc.m_Attributes[i].m_Format),
					.offset = desc.m_Attributes[i].m_Offset,
				};
			}

			states.m_VertexInput =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
				.vertexBindingDescriptionCount = desc.m_SlotCount,
				.pVertexBindingDescriptions = states.m_Bindings,
				.vertexAttributeDescriptionCount = desc.m_AttributeCount,
				.pVertexAttributeDescriptions = states.m_Attributes,
			};
		}

		// Fills the fixed-function states: input assembly, viewport, raster, multisample, depth, blend, dynamic.
		static void FillGraphicsFixedFunction
		(
			GraphicsPipelineStates& states,
			const GraphicsPipelineDesc& desc,
			bool isDepthOnly
		)
		{
			states.m_InputAssembly =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
				.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
			};

			states.m_Viewport =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
				.viewportCount = 1,
				.scissorCount = 1,
			};

			// SDL GPU's Vulkan driver: depth clip on (no clamp), the front face as given; the viewport is flipped at bind time.
			states.m_Rasterization =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
				.polygonMode = VK_POLYGON_MODE_FILL,
				.cullMode = desc.m_IsBackFaceCullingEnabled
					? static_cast<VkCullModeFlags>(VK_CULL_MODE_BACK_BIT)
					: static_cast<VkCullModeFlags>(VK_CULL_MODE_NONE),
				.frontFace = desc.m_IsFrontFaceClockwise
					? VK_FRONT_FACE_CLOCKWISE
					: VK_FRONT_FACE_COUNTER_CLOCKWISE,
				.lineWidth = 1.0f,
			};

			states.m_Multisample =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
				.rasterizationSamples = ToVulkanSampleCount(desc.m_SampleCount),
			};

			states.m_DepthStencil =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
				.depthTestEnable = desc.m_IsDepthTestEnabled ? VK_TRUE : VK_FALSE,
				.depthWriteEnable = desc.m_IsDepthWriteEnabled ? VK_TRUE : VK_FALSE,
				.depthCompareOp = VK_COMPARE_OP_LESS,
			};

			// Straight alpha blending, the same factors as the SDL GPU backend (DevicePipelines.cpp).
			states.m_BlendAttachment =
			{
				.blendEnable = desc.m_IsBlendEnabled ? VK_TRUE : VK_FALSE,
				.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
				.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
				.colorBlendOp = VK_BLEND_OP_ADD,
				.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
				.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
				.alphaBlendOp = VK_BLEND_OP_ADD,
				.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
					VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
			};

			states.m_Blend =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
				.attachmentCount = isDepthOnly ? 0u : 1u,
				.pAttachments = &states.m_BlendAttachment,
			};

			states.m_DynamicStates[0] = VK_DYNAMIC_STATE_VIEWPORT;
			states.m_DynamicStates[1] = VK_DYNAMIC_STATE_SCISSOR;
			states.m_Dynamic =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
				.dynamicStateCount = 2,
				.pDynamicStates = states.m_DynamicStates,
			};
		}

		// Builds every create-info into states; states must stay alive until vkCreateGraphicsPipelines returns.
		static void FillGraphicsPipelineStates
		(
			GraphicsPipelineStates& states,
			render::vulkan::VulkanDevice& vk,
			VulkanGraphicsPipeline& pipeline,
			const GraphicsPipelineDesc& desc
		)
		{
			const VulkanShader& vertex = vk.m_Shaders[desc.m_VertexShader.m_Index];
			const bool isDepthOnly = desc.m_ColorFormat == render::TextureFormat::NONE;
			const bool hasFragment = !core::IsNullHandle(desc.m_FragmentShader);
			const VulkanShader& fragment = vk.m_Shaders[hasFragment ? desc.m_FragmentShader.m_Index : 0];

			states.m_Stages[0] =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
				.stage = VK_SHADER_STAGE_VERTEX_BIT,
				.module = vertex.m_Module,
				.pName = vertex.m_EntryPoint,
			};

			states.m_Stages[1] =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
				.stage = VK_SHADER_STAGE_FRAGMENT_BIT,
				.module = fragment.m_Module,
				.pName = fragment.m_EntryPoint,
			};

			FillGraphicsVertexInput(states, pipeline, desc);
			FillGraphicsFixedFunction(states, desc, isDepthOnly);

			states.m_ColorFormat = render::vulkan::ToVulkanFormat(desc.m_ColorFormat);
			states.m_Rendering =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
				.colorAttachmentCount = isDepthOnly ? 0u : 1u,
				.pColorAttachmentFormats = &states.m_ColorFormat,
				.depthAttachmentFormat = render::vulkan::ToVulkanFormat(desc.m_DepthFormat),
			};

			states.m_Info =
			{
				.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
				.pNext = &states.m_Rendering,
				.stageCount = hasFragment ? 2u : 1u,
				.pStages = states.m_Stages,
				.pVertexInputState = &states.m_VertexInput,
				.pInputAssemblyState = &states.m_InputAssembly,
				.pViewportState = &states.m_Viewport,
				.pRasterizationState = &states.m_Rasterization,
				.pMultisampleState = &states.m_Multisample,
				.pDepthStencilState = &states.m_DepthStencil,
				.pColorBlendState = &states.m_Blend,
				.pDynamicState = &states.m_Dynamic,
				.layout = pipeline.m_Layout,
			};
		}

		bool CreateVulkanGraphicsPipeline
		(
			render::Device& device,
			GraphicsPipelineHandle handle,
			const GraphicsPipelineDesc& desc
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (!ValidateGraphicsPipelineDesc(device, desc))
			{
				return false;
			}

			VulkanGraphicsPipeline& pipeline = vk.m_GraphicsPipelines[handle.m_Index];
			pipeline = VulkanGraphicsPipeline{};
			pipeline.m_IsBindless = desc.m_IsBindless;

			if (!CreateGraphicsPipelineLayout(vk, pipeline, desc))
			{
				return false;
			}

			GraphicsPipelineStates states;
			FillGraphicsPipelineStates(states, vk, pipeline, desc);

			const VkResult result = vkCreateGraphicsPipelines
			(
				vk.m_Device,
				vk.m_PipelineCache,
				1,
				&states.m_Info,
				vk.m_AllocationCallbacks,
				&pipeline.m_Pipeline
			);

			if (result != VK_SUCCESS)
			{
				CORE_LOG_ERROR("render: Vulkan pipeline '%s' failed (VkResult %d)", desc.m_DebugName, static_cast<int>(result));

				DestroyVulkanGraphicsPipeline(device, handle);

				return false;
			}

			render::vulkan::SetObjectName
			(
				vk,
				VK_OBJECT_TYPE_PIPELINE,
				reinterpret_cast<u64>(pipeline.m_Pipeline),
				desc.m_DebugName
			);

			return true;
		}

		void DestroyVulkanGraphicsPipeline(render::Device& device, GraphicsPipelineHandle handle)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			VulkanGraphicsPipeline& pipeline = vk.m_GraphicsPipelines[handle.m_Index];
			render::vulkan::DeferredDestroy item;
			item.m_Pipeline = pipeline.m_Pipeline;
			// the bindless layout is shared
			item.m_PipelineLayout = pipeline.m_IsBindless ? VK_NULL_HANDLE : pipeline.m_Layout;
			DestroyOrDefer(vk, item);
			pipeline = VulkanGraphicsPipeline{};

			if (vk.m_GraphicsPipeline == handle.m_Index)
			{
				// a draw without a new bind then logs an error instead of using the cleared row
				vk.m_GraphicsPipeline = INVALID_BINDLESS_INDEX;
			}
		}

		// Resets the row and builds the compute set layouts and pipeline layout; false (row cleared) on failure.
		static bool CreateComputePipelineLayout
		(
			render::vulkan::VulkanDevice& vk,
			VulkanComputePipeline& pipeline,
			const ComputePipelineDesc& desc
		)
		{
			pipeline = VulkanComputePipeline{};
			pipeline.m_SetKeys[COMPUTE_SET_READ_ONLY] =
			{
				.m_SamplerCount = desc.m_SamplerCount,
				.m_StorageBufferCount = desc.m_ReadOnlyStorageBufferCount,
				.m_Stages = VK_SHADER_STAGE_COMPUTE_BIT,
			};

			pipeline.m_SetKeys[COMPUTE_SET_READ_WRITE] =
			{
				.m_StorageImageCount = desc.m_ReadWriteStorageTextureCount,
				.m_StorageBufferCount = desc.m_ReadWriteStorageBufferCount,
				.m_Stages = VK_SHADER_STAGE_COMPUTE_BIT,
			};

			pipeline.m_SetKeys[COMPUTE_SET_UNIFORMS] =
			{
				.m_UniformCount = desc.m_UniformBufferCount,
				.m_Stages = VK_SHADER_STAGE_COMPUTE_BIT,
			};

			pipeline.m_Layout = CreatePipelineSetLayouts(vk, pipeline.m_SetKeys, pipeline.m_SetLayouts, COMPUTE_SET_COUNT);

			if (pipeline.m_Layout == VK_NULL_HANDLE)
			{
				CORE_LOG_ERROR("render: compute pipeline '%s' failed to make its layouts", desc.m_DebugName);

				pipeline = VulkanComputePipeline{};

				return false;
			}

			return true;
		}

		bool CreateVulkanComputePipeline(render::Device& device, ComputePipelineHandle handle, const ComputePipelineDesc& desc)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (desc.m_Spirv == nullptr || desc.m_SpirvSize == 0)
			{
				CORE_LOG_ERROR("render: compute pipeline '%s' has no SPIR-V blob", desc.m_DebugName);

				return false;
			}

			const char* const subject = "compute pipeline";

			if (!IsShaderBlobAcceptable(subject, desc.m_DebugName, desc.m_Spirv, desc.m_SpirvSize, desc.m_EntryPoint))
			{
				return false;
			}

			VulkanComputePipeline& pipeline = vk.m_ComputePipelines[handle.m_Index];

			if (!CreateComputePipelineLayout(vk, pipeline, desc))
			{
				return false;
			}

			VkShaderModule module = VK_NULL_HANDLE;
			const VkShaderModuleCreateInfo moduleInfo =
			{
				.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
				.codeSize = desc.m_SpirvSize,
				.pCode = reinterpret_cast<const u32*>(desc.m_Spirv),
			};

			if (vkCreateShaderModule(vk.m_Device, &moduleInfo, vk.m_AllocationCallbacks, &module) != VK_SUCCESS)
			{
				DestroyVulkanComputePipeline(device, handle);

				return false;
			}

			const VkComputePipelineCreateInfo info =
			{
				.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
				.stage =
				{
					.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
					.stage = VK_SHADER_STAGE_COMPUTE_BIT,
					.module = module,
					.pName = desc.m_EntryPoint,
				},
				.layout = pipeline.m_Layout,
			};

			const VkResult result = vkCreateComputePipelines
			(
				vk.m_Device,
				vk.m_PipelineCache,
				1,
				&info,
				vk.m_AllocationCallbacks,
				&pipeline.m_Pipeline
			);

			vkDestroyShaderModule(vk.m_Device, module, vk.m_AllocationCallbacks);

			if (result != VK_SUCCESS)
			{
				CORE_LOG_ERROR
				(
					"render: Vulkan compute pipeline '%s' failed (VkResult %d)",
					desc.m_DebugName,
					static_cast<int>(result)
				);

				DestroyVulkanComputePipeline(device, handle);

				return false;
			}

			render::vulkan::SetObjectName
			(
				vk,
				VK_OBJECT_TYPE_PIPELINE,
				reinterpret_cast<u64>(pipeline.m_Pipeline),
				desc.m_DebugName
			);

			return true;
		}

		void DestroyVulkanComputePipeline(render::Device& device, ComputePipelineHandle handle)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			VulkanComputePipeline& pipeline = vk.m_ComputePipelines[handle.m_Index];
			render::vulkan::DeferredDestroy item;
			item.m_Pipeline = pipeline.m_Pipeline;
			item.m_PipelineLayout = pipeline.m_Layout;
			DestroyOrDefer(vk, item);
			pipeline = VulkanComputePipeline{};

			if (vk.m_ComputePipeline == handle.m_Index)
			{
				// a dispatch without a new bind then logs an error instead of using the cleared row
				vk.m_ComputePipeline = INVALID_BINDLESS_INDEX;
			}
		}
	} // namespace vulkan
} // namespace render
