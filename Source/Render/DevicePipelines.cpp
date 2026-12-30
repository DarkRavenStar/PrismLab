// Source/Render/DevicePipelines.cpp
// Shaders, graphics pipelines and compute pipelines of render::Device on both backends.

#include "SDL3/SDL.h"
#include "SDL3/SDL_gpu.h"

#include "Device.h"
#include "DeviceParts.h"
#include "ShaderBlobs.h"
#include "Vulkan/VulkanDevice.h"

#include "Core/Log.h"

namespace
{
	// A graphics pipeline's sample count, checked like a texture's (IsSampleCountAllowed): 1, 2, 4 or 8 and one of the
	// device's attachment counts. Otherwise SDL GPU would draw with one sample (ToSDLSampleCount) and Vulkan would get an
	// invalid VkSampleCountFlagBits. Logs and returns false for a refused count.
	bool IsPipelineSampleCountAllowed(const render::Device& device, const render::GraphicsPipelineDesc& desc)
	{
		const u32 supportedCounts = device.m_Capabilities.m_AttachmentSampleCounts;
		const bool isValid = render::IsValidSampleCount(desc.m_SampleCount);
		const bool isSupported = isValid && (supportedCounts & desc.m_SampleCount) != 0;

		if (isSupported)
		{
			return true;
		}

		constexpr const char* MESSAGE = "render: pipeline '%s': %u samples refused (supported 0x%x)";
		CORE_LOG_ERROR(MESSAGE, desc.m_DebugName, desc.m_SampleCount, supportedCounts);

		return false;
	}
} // namespace

namespace render
{
	SDL_GPUVertexElementFormat ToSDL(render::VertexFormat format)
	{
		switch (format)
		{
			case render::VertexFormat::FLOAT2: return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
			case render::VertexFormat::FLOAT3: return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
			case render::VertexFormat::FLOAT4: return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
			case render::VertexFormat::UINT1: return SDL_GPU_VERTEXELEMENTFORMAT_UINT;
			case render::VertexFormat::BYTE4_NORM: return SDL_GPU_VERTEXELEMENTFORMAT_BYTE4_NORM;
			case render::VertexFormat::SHORT2_NORM: return SDL_GPU_VERTEXELEMENTFORMAT_SHORT2_NORM;
			case render::VertexFormat::HALF2: return SDL_GPU_VERTEXELEMENTFORMAT_HALF2;
			case render::VertexFormat::UBYTE4_NORM: return SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
		}

		return SDL_GPU_VERTEXELEMENTFORMAT_INVALID;
	}

	ShaderHandle CreateShaderFromBlobs
	(
		Device& device,
		core::Allocator allocator,
		const char* directory,
		const char* shader,
		const char* entry,
		ShaderDesc desc
	)
	{
		ShaderBlobBuffers blobs;

		if (!ReadShaderBlobForBackend(directory, shader, entry, UsesSPIRVShaders(device), allocator, blobs))
		{
			return {};
		}

		desc.m_DebugName = entry;
		desc.m_EntryPoint = entry;
		desc.m_Spirv = blobs.m_Spirv.data();
		desc.m_SpirvSize = static_cast<u32>(blobs.m_Spirv.size());
		desc.m_Dxil = blobs.m_Dxil.data();
		desc.m_DxilSize = static_cast<u32>(blobs.m_Dxil.size());
		const ShaderHandle handle = CreateShader(device, desc);
		DestroyShaderBlobBuffers(allocator, blobs);

		return handle;
	}

	ShaderHandle CreateShader(render::Device& device, const ShaderDesc& desc)
	{
		if (!AreResourceCountsValid(desc))
		{
			CORE_LOG_ERROR
			(
				"render: shader '%s' declares %u samplers, %u storage buffers, %u uniform buffers: more than the %u, %u, %u it can bind",
				desc.m_DebugName,
				desc.m_SamplerCount,
				desc.m_StorageBufferCount,
				desc.m_UniformBufferCount,
				MAX_BOUND_TEXTURES,
				MAX_BOUND_STORAGE_BUFFERS,
				MAX_UNIFORM_SLOTS
			);

			return {};
		}

		if (IsVulkan(device))
		{
			const ShaderHandle handle =
				core::AllocateHandle(device.m_Shaders, render::ShaderResource{ .m_Stage = desc.m_Stage });

			if (core::IsNullHandle(handle))
			{
				return {};
			}

			const bool isCreated = vulkan::CreateVulkanShader(device, handle, desc);

			if (!isCreated)
			{
				core::FreeHandle(device.m_Shaders, handle);

				return {};
			}

			return handle;
		}

		const bool useSpirv = UsesSPIRVShaders(device);
		const u8* code = useSpirv ? desc.m_Spirv : desc.m_Dxil;
		const u32 size = useSpirv ? desc.m_SpirvSize : desc.m_DxilSize;

		if (code == nullptr || size == 0)
		{
			CORE_LOG_ERROR
			(
				"render: shader '%s' has no %s blob for the %s backend",
				desc.m_DebugName,
				useSpirv ? "SPIR-V" : "DXIL",
				device.m_Capabilities.m_Driver
			);

			return {};
		}

		const SDL_GPUShaderCreateInfo info =
		{
			.code_size = size,
			.code = code,
			.entrypoint = desc.m_EntryPoint,
			.format = useSpirv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL,
			.stage = desc.m_Stage == ShaderStage::VERTEX
				? SDL_GPU_SHADERSTAGE_VERTEX
				: SDL_GPU_SHADERSTAGE_FRAGMENT,
			.num_samplers = desc.m_SamplerCount,
			.num_storage_textures = 0,
			.num_storage_buffers = desc.m_StorageBufferCount,
			.num_uniform_buffers = desc.m_UniformBufferCount,
			.props = 0,
		};

		SDL_GPUShader* native = SDL_CreateGPUShader(device.m_Native, &info);

		if (native == nullptr)
		{
			CORE_LOG_ERROR("render: shader '%s' failed: %s", desc.m_DebugName, SDL_GetError());

			return {};
		}

		const ShaderHandle handle =
			core::AllocateHandle(device.m_Shaders, render::ShaderResource{ .m_Native = native, .m_Stage = desc.m_Stage });

		if (core::IsNullHandle(handle))
		{
			SDL_ReleaseGPUShader(device.m_Native, native);
		}

		return handle;
	}

	void DestroyShader(render::Device& device, ShaderHandle handle)
	{
		if (IsVulkan(device))
		{
			if (core::FindHandlePoolItem(device.m_Shaders, handle) != nullptr)
			{
				vulkan::DestroyVulkanShader(device, handle);
				core::FreeHandle(device.m_Shaders, handle);
			}

			return;
		}

		if (const render::ShaderResource* resource = core::FindHandlePoolItem(device.m_Shaders, handle))
		{
			SDL_ReleaseGPUShader(device.m_Native, resource->m_Native);
			core::FreeHandle(device.m_Shaders, handle);
		}
	}

	static render::GraphicsPipelineHandle CreateVulkanPipelineHandle(render::Device& device, const GraphicsPipelineDesc& desc)
	{
		// A destroyed handle's slot may hold another shader by now, so both handles are checked against their pool; only a
		// depth-only pipeline may leave the fragment shader out.
		const bool hasFragmentShader = !core::IsNullHandle(desc.m_FragmentShader);
		const bool isFragmentLeftOut = !hasFragmentShader && desc.m_ColorFormat == render::TextureFormat::NONE;

		const bool hasVertexShader = core::FindHandlePoolItem(device.m_Shaders, desc.m_VertexShader) != nullptr;
		bool hasValidShaders = hasVertexShader;

		if (hasValidShaders && !isFragmentLeftOut)
		{
			hasValidShaders = core::FindHandlePoolItem(device.m_Shaders, desc.m_FragmentShader) != nullptr;
		}

		if (!hasValidShaders)
		{
			CORE_LOG_ERROR("render: pipeline '%s' needs valid shaders", desc.m_DebugName);

			return {};
		}

		const render::GraphicsPipelineHandle handle =
			core::AllocateHandle(device.m_GraphicsPipelines, render::GraphicsPipelineResource{});

		if (core::IsNullHandle(handle))
		{
			return {};
		}

		const bool isCreated = vulkan::CreateVulkanGraphicsPipeline(device, handle, desc);

		if (!isCreated)
		{
			core::FreeHandle(device.m_GraphicsPipelines, handle);

			return {};
		}

		return handle;
	}

	static void FillSDLVertexInput
	(
		SDL_GPUVertexBufferDescription (&slots)[MAX_VERTEX_SLOTS],
		SDL_GPUVertexAttribute (&attributes)[MAX_VERTEX_ATTRIBUTES],
		const GraphicsPipelineDesc& desc
	)
	{
		for (u32 i = 0; i < desc.m_SlotCount; ++i)
		{
			slots[i] =
			{
				.slot = i,
				.pitch = desc.m_Slots[i].m_Stride,
				.input_rate = desc.m_Slots[i].m_IsPerInstance
					? SDL_GPU_VERTEXINPUTRATE_INSTANCE
					: SDL_GPU_VERTEXINPUTRATE_VERTEX,
				.instance_step_rate = 0,
			};
		}

		for (u32 i = 0; i < desc.m_AttributeCount; ++i)
		{
			attributes[i] =
			{
				.location = desc.m_Attributes[i].m_Location,
				.buffer_slot = desc.m_Attributes[i].m_Slot,
				.format = ToSDL(desc.m_Attributes[i].m_Format),
				.offset = desc.m_Attributes[i].m_Offset,
			};
		}
	}

	static SDL_GPUColorTargetDescription MakeSDLColorTarget(const GraphicsPipelineDesc& desc)
	{
		SDL_GPUColorTargetDescription color = {};
		color.format = ToSDL(desc.m_ColorFormat);
		color.blend_state.color_write_mask =
			SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B | SDL_GPU_COLORCOMPONENT_A;

		if (desc.m_IsBlendEnabled)
		{
			color.blend_state.enable_blend = true;
			color.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
			color.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
			color.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
			color.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
			color.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
			color.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
		}

		return color;
	}

	static render::GraphicsPipelineHandle CreateSDLGraphicsPipeline(render::Device& device, const GraphicsPipelineDesc& desc)
	{
		if (desc.m_IsBindless)
		{
			CORE_LOG_ERROR("render: pipeline '%s' is bindless; SDL GPU has no bindless model", desc.m_DebugName);

			return {};
		}

		const render::ShaderResource* vertex = core::FindHandlePoolItem(device.m_Shaders, desc.m_VertexShader);

		const render::ShaderResource* fragment = core::FindHandlePoolItem(device.m_Shaders, desc.m_FragmentShader);

		// shadow maps: no colour target, fragment shader optional
		const bool isDepthOnly = desc.m_ColorFormat == render::TextureFormat::NONE;

		if (vertex == nullptr || (fragment == nullptr && !isDepthOnly))
		{
			CORE_LOG_ERROR("render: pipeline '%s' needs valid shaders", desc.m_DebugName);

			return {};
		}

		SDL_GPUVertexBufferDescription slots[MAX_VERTEX_SLOTS] = {};
		SDL_GPUVertexAttribute attributes[MAX_VERTEX_ATTRIBUTES] = {};
		FillSDLVertexInput(slots, attributes, desc);
		SDL_GPUColorTargetDescription color = MakeSDLColorTarget(desc);

		SDL_GPUGraphicsPipelineCreateInfo info = {};
		info.vertex_shader = vertex->m_Native;
		info.fragment_shader = fragment != nullptr ? fragment->m_Native : nullptr;
		info.vertex_input_state =
		{
			.vertex_buffer_descriptions = slots,
			.num_vertex_buffers = desc.m_SlotCount,
			.vertex_attributes = attributes,
			.num_vertex_attributes = desc.m_AttributeCount,
		};

		info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
		info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
		info.rasterizer_state.cull_mode = desc.m_IsBackFaceCullingEnabled ? SDL_GPU_CULLMODE_BACK : SDL_GPU_CULLMODE_NONE;
		info.rasterizer_state.front_face =
			desc.m_IsFrontFaceClockwise
				? SDL_GPU_FRONTFACE_CLOCKWISE
				: SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
		info.rasterizer_state.enable_depth_clip = true;
		info.multisample_state.sample_count = ToSDLSampleCount(desc.m_SampleCount);
		info.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS;
		info.depth_stencil_state.enable_depth_test = desc.m_IsDepthTestEnabled;
		info.depth_stencil_state.enable_depth_write = desc.m_IsDepthWriteEnabled;
		info.target_info.color_target_descriptions = &color;
		info.target_info.num_color_targets = isDepthOnly ? 0 : 1;
		info.target_info.depth_stencil_format = ToSDL(desc.m_DepthFormat);
		info.target_info.has_depth_stencil_target = desc.m_DepthFormat != render::TextureFormat::NONE;
		SDL_GPUGraphicsPipeline* native = SDL_CreateGPUGraphicsPipeline(device.m_Native, &info);

		if (native == nullptr)
		{
			CORE_LOG_ERROR("render: pipeline '%s' failed: %s", desc.m_DebugName, SDL_GetError());

			return {};
		}

		const render::GraphicsPipelineHandle handle =
			core::AllocateHandle(device.m_GraphicsPipelines, render::GraphicsPipelineResource{ .m_Native = native });

		if (core::IsNullHandle(handle))
		{
			SDL_ReleaseGPUGraphicsPipeline(device.m_Native, native);
		}

		return handle;
	}

	render::GraphicsPipelineHandle CreateGraphicsPipeline(render::Device& device, const GraphicsPipelineDesc& desc)
	{
		if (!IsPipelineSampleCountAllowed(device, desc))
		{
			return {};
		}

		if (IsVulkan(device))
		{
			const render::GraphicsPipelineHandle handle = CreateVulkanPipelineHandle(device, desc);

			return handle;
		}

		const render::GraphicsPipelineHandle handle = CreateSDLGraphicsPipeline(device, desc);

		return handle;
	}

	void DestroyGraphicsPipeline(render::Device& device, render::GraphicsPipelineHandle handle)
	{
		if (IsVulkan(device))
		{
			if (core::FindHandlePoolItem(device.m_GraphicsPipelines, handle) != nullptr)
			{
				vulkan::DestroyVulkanGraphicsPipeline(device, handle);
				core::FreeHandle(device.m_GraphicsPipelines, handle);
			}

			return;
		}

		if (const render::GraphicsPipelineResource* resource = core::FindHandlePoolItem(device.m_GraphicsPipelines, handle))
		{
			SDL_ReleaseGPUGraphicsPipeline(device.m_Native, resource->m_Native);
			core::FreeHandle(device.m_GraphicsPipelines, handle);
		}
	}

	render::ComputePipelineHandle CreateComputePipeline(render::Device& device, const ComputePipelineDesc& desc)
	{
		if (!AreResourceCountsValid(desc))
		{
			CORE_LOG_ERROR
			(
				"render: compute pipeline '%s' declares more resources than it can bind (samplers %u of %u, "
				"read-only storage buffers %u and read-write %u of %u, storage textures %u of %u, uniform buffers %u of %u)",
				desc.m_DebugName,
				desc.m_SamplerCount,
				MAX_BOUND_TEXTURES,
				desc.m_ReadOnlyStorageBufferCount,
				desc.m_ReadWriteStorageBufferCount,
				MAX_BOUND_STORAGE_BUFFERS,
				desc.m_ReadWriteStorageTextureCount,
				MAX_BOUND_STORAGE_TEXTURES,
				desc.m_UniformBufferCount,
				MAX_UNIFORM_SLOTS
			);

			return {};
		}

		if (IsVulkan(device))
		{
			const render::ComputePipelineHandle handle =
				core::AllocateHandle(device.m_ComputePipelines, render::ComputePipelineResource{});

			if (core::IsNullHandle(handle))
			{
				return {};
			}

			const bool isCreated = vulkan::CreateVulkanComputePipeline(device, handle, desc);

			if (!isCreated)
			{
				core::FreeHandle(device.m_ComputePipelines, handle);

				return {};
			}

			return handle;
		}

		const bool useSpirv = UsesSPIRVShaders(device);
		const u8* code = useSpirv ? desc.m_Spirv : desc.m_Dxil;
		const u32 size = useSpirv ? desc.m_SpirvSize : desc.m_DxilSize;

		if (code == nullptr || size == 0)
		{
			CORE_LOG_ERROR
			(
				"render: compute pipeline '%s' has no blob for the %s backend",
				desc.m_DebugName,
				device.m_Capabilities.m_Driver
			);

			return {};
		}

		SDL_GPUComputePipelineCreateInfo info = {};
		info.code_size = size;
		info.code = code;
		info.entrypoint = desc.m_EntryPoint;
		info.format = useSpirv ? SDL_GPU_SHADERFORMAT_SPIRV : SDL_GPU_SHADERFORMAT_DXIL;
		info.num_readonly_storage_buffers = desc.m_ReadOnlyStorageBufferCount;
		info.num_readwrite_storage_buffers = desc.m_ReadWriteStorageBufferCount;
		info.num_samplers = desc.m_SamplerCount;
		info.num_readwrite_storage_textures = desc.m_ReadWriteStorageTextureCount;
		info.num_uniform_buffers = desc.m_UniformBufferCount;
		info.threadcount_x = desc.m_ThreadCountX;
		info.threadcount_y = desc.m_ThreadCountY;
		info.threadcount_z = desc.m_ThreadCountZ;
		SDL_GPUComputePipeline* native = SDL_CreateGPUComputePipeline(device.m_Native, &info);

		if (native == nullptr)
		{
			CORE_LOG_ERROR("render: compute pipeline '%s' failed: %s", desc.m_DebugName, SDL_GetError());

			return {};
		}

		const render::ComputePipelineHandle handle =
			core::AllocateHandle(device.m_ComputePipelines, render::ComputePipelineResource{ .m_Native = native });

		if (core::IsNullHandle(handle))
		{
			SDL_ReleaseGPUComputePipeline(device.m_Native, native);
		}

		return handle;
	}

	void DestroyComputePipeline(render::Device& device, render::ComputePipelineHandle handle)
	{
		if (IsVulkan(device))
		{
			if (core::FindHandlePoolItem(device.m_ComputePipelines, handle) != nullptr)
			{
				vulkan::DestroyVulkanComputePipeline(device, handle);
				core::FreeHandle(device.m_ComputePipelines, handle);
			}

			return;
		}

		if (const render::ComputePipelineResource* resource = core::FindHandlePoolItem(device.m_ComputePipelines, handle))
		{
			SDL_ReleaseGPUComputePipeline(device.m_Native, resource->m_Native);
			core::FreeHandle(device.m_ComputePipelines, handle);
		}
	}
} // namespace render
