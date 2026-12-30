// Source/Render/DeviceResources.cpp
// Buffers, textures, samplers and aliased memory of render::Device on both backends, their bindless indices and
// addresses, and the SDL GPU formats and sample counts.

#include <algorithm>

#include "SDL3/SDL.h"
#include "SDL3/SDL_gpu.h"

#include "Device.h"
#include "DeviceParts.h"
#include "Vulkan/VulkanDevice.h"
#include "Vulkan/VulkanMemory.h"

#include "Core/Log.h"

namespace
{
	// every mip level (SDL GPU clamps to the texture's own count)
	constexpr f32 SAMPLER_MAX_LOD = 1000.0f;

	// A texture's sample count: one the device supports and, above one sample, only for what a multisampled attachment can be
	// (2D, one mip, not uploaded to, compute-written or sampled). Logs and returns false for anything else.
	bool IsSampleCountAllowed(const render::Device& device, const render::TextureDesc& desc)
	{
		if (desc.m_SampleCount == render::SINGLE_SAMPLE)
		{
			return true;
		}

		const bool isValidCount = render::IsValidSampleCount(desc.m_SampleCount);
		const bool isCountAttachable = (device.m_Capabilities.m_AttachmentSampleCounts & desc.m_SampleCount) != 0;
		const bool isSupported = isValidCount && isCountAttachable;

		const bool isAttachmentOnly = desc.m_Type == render::TextureType::TEXTURE_2D &&
			desc.m_MipLevels <= 1 &&
			!desc.m_IsSampledOnly &&
			!desc.m_IsComputeWritable &&
			!desc.m_IsSampledDepth;

		if (isSupported && isAttachmentOnly)
		{
			return true;
		}

		constexpr const char* MESSAGE = "render: texture '%s': %u samples refused (supported 0x%x; 2D one-mip only)";
		CORE_LOG_ERROR(MESSAGE, desc.m_DebugName, desc.m_SampleCount, device.m_Capabilities.m_AttachmentSampleCounts);

		return false;
	}

	// m_AttachmentSampleCounts holds the counts of RGBA8 and the scene depth format (ProbeSDLSampleCounts):
	// a multisampled SDL GPU texture of another format is checked for its own format. Logs and returns false when SDL does not
	// support that count for it.
	bool IsSDLFormatSampleCountSupported(const render::Device& device, const render::TextureDesc& desc)
	{
		if (desc.m_SampleCount == render::SINGLE_SAMPLE)
		{
			return true;
		}

		const SDL_GPUSampleCount native = render::ToSDLSampleCount(desc.m_SampleCount);
		const bool isSupported = SDL_GPUTextureSupportsSampleCount(device.m_Native, ToSDL(desc.m_Format), native);

		if (isSupported)
		{
			return true;
		}

		constexpr const char* MESSAGE = "render: texture '%s': %u samples refused (not supported for its format)";
		CORE_LOG_ERROR(MESSAGE, desc.m_DebugName, desc.m_SampleCount);

		return false;
	}
} // namespace

namespace render
{
	SDL_GPUTextureFormat ToSDL(render::TextureFormat format)
	{
		switch (format)
		{
			case render::TextureFormat::RGBA8: return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
			case render::TextureFormat::RGBA8_SRGB: return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
			case render::TextureFormat::RGBA16F: return SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
			case render::TextureFormat::RGBA32F: return SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
			case render::TextureFormat::D32F: return SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
			case render::TextureFormat::D16: return SDL_GPU_TEXTUREFORMAT_D16_UNORM;
			case render::TextureFormat::R32F: return SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
			case render::TextureFormat::BC7: return SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM;
			case render::TextureFormat::BC7_SRGB: return SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM_SRGB;
			case render::TextureFormat::BC5: return SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM;
			case render::TextureFormat::BC4: return SDL_GPU_TEXTUREFORMAT_BC4_R_UNORM;
			case render::TextureFormat::ASTC_4X4: return SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM;
			case render::TextureFormat::ASTC_4X4_SRGB: return SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM_SRGB;
			case render::TextureFormat::RG16F: return SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
			case render::TextureFormat::RG11B10F: return SDL_GPU_TEXTUREFORMAT_R11G11B10_UFLOAT;
			case render::TextureFormat::NONE: break;
		}

		return SDL_GPU_TEXTUREFORMAT_INVALID;
	}

	// SampleCount.h counts as SDL's enum; IsSampleCountAllowed has refused every other count before a texture gets here.
	SDL_GPUSampleCount ToSDLSampleCount(u32 count)
	{
		switch (count)
		{
			case 2: return SDL_GPU_SAMPLECOUNT_2;
			case 4: return SDL_GPU_SAMPLECOUNT_4;
			case 8: return SDL_GPU_SAMPLECOUNT_8;
			default: return SDL_GPU_SAMPLECOUNT_1;
		}
	}

	// ------------------------------------------------------------------------------------------------ resources
	render::BufferHandle CreateBuffer(render::Device& device, const BufferDesc& desc)
	{
		if (IsVulkan(device))
		{
			const render::BufferHandle handle = core::AllocateHandle
			(
				device.m_Buffers,
				render::BufferResource{ .m_Size = desc.m_Size, .m_Usage = desc.m_Usage }
			);

			if (core::IsNullHandle(handle))
			{
				return {};
			}

			const bool isCreated = vulkan::CreateVulkanBuffer(device, handle, desc);

			if (!isCreated)
			{
				core::FreeHandle(device.m_Buffers, handle);

				return {};
			}

			return handle;
		}

		SDL_GPUBufferUsageFlags usage = 0;
		usage |= (desc.m_Usage & BUFFER_USAGE_VERTEX) ? SDL_GPU_BUFFERUSAGE_VERTEX : 0;
		usage |= (desc.m_Usage & BUFFER_USAGE_INDEX) ? SDL_GPU_BUFFERUSAGE_INDEX : 0;
		usage |= (desc.m_Usage & BUFFER_USAGE_STORAGE_READ)
			? SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ
			: 0;
		usage |= (desc.m_Usage & BUFFER_USAGE_COMPUTE_READ)
			? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ
			: 0;
		usage |= (desc.m_Usage & BUFFER_USAGE_COMPUTE_WRITE)
			? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE
			: 0;
		usage |= (desc.m_Usage & BUFFER_USAGE_INDIRECT) ? SDL_GPU_BUFFERUSAGE_INDIRECT : 0;
		const SDL_PropertiesID properties = SDL_CreateProperties();
		SDL_SetStringProperty(properties, SDL_PROP_GPU_BUFFER_CREATE_NAME_STRING, desc.m_DebugName);
		const SDL_GPUBufferCreateInfo info =
		{
			.usage = usage,
			.size = desc.m_Size,
			.props = properties,
		};

		SDL_GPUBuffer* native = SDL_CreateGPUBuffer(device.m_Native, &info);
		SDL_DestroyProperties(properties);

		if (native == nullptr)
		{
			CORE_LOG_ERROR("render: buffer '%s' (%u bytes) failed: %s", desc.m_DebugName, desc.m_Size, SDL_GetError());

			return {};
		}

		const render::BufferHandle handle = core::AllocateHandle
		(
			device.m_Buffers,
			render::BufferResource
			{
				.m_Native = native,
				.m_Size = desc.m_Size,
				.m_Usage = desc.m_Usage,
			}
		);

		if (core::IsNullHandle(handle))
		{
			SDL_ReleaseGPUBuffer(device.m_Native, native);
		}

		return handle;
	}

	void DestroyBuffer(render::Device& device, render::BufferHandle handle)
	{
		if (IsVulkan(device))
		{
			if (core::FindHandlePoolItem(device.m_Buffers, handle) != nullptr)
			{
				vulkan::DestroyVulkanBuffer(device, handle);
				core::FreeHandle(device.m_Buffers, handle);
			}

			return;
		}

		if (const render::BufferResource* resource = core::FindHandlePoolItem(device.m_Buffers, handle))
		{
			SDL_ReleaseGPUBuffer(device.m_Native, resource->m_Native);
			core::FreeHandle(device.m_Buffers, handle);
		}
	}

	static render::TextureHandle CreateVulkanTextureHandle(render::Device& device, const TextureDesc& desc)
	{
		const render::TextureHandle handle = core::AllocateHandle
		(
			device.m_Textures,
			render::TextureResource
			{
				.m_Width = desc.m_Width,
				.m_Height = desc.m_Height,
				.m_MipLevels = std::max(1u, desc.m_MipLevels),
				.m_Format = desc.m_Format,
				.m_Type = desc.m_Type,
				.m_SampleCount = desc.m_SampleCount,
			}
		);

		if (core::IsNullHandle(handle))
		{
			return {};
		}

		const bool isCreated = vulkan::CreateVulkanTexture(device, handle, desc);

		if (!isCreated)
		{
			core::FreeHandle(device.m_Textures, handle);

			return {};
		}

		return handle;
	}

	static SDL_GPUTextureUsageFlags ChooseSDLTextureUsage(const TextureDesc& desc, bool isDepth)
	{
		// 32-bit float targets are not filterable everywhere: colour target only.
		const SDL_GPUTextureUsageFlags colorUsage = desc.m_Format == render::TextureFormat::RGBA32F
			? SDL_GPU_TEXTUREUSAGE_COLOR_TARGET
			: (SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);

		// Depth targets are sampled only when asked (shadow maps, Hi-Z build); the Hi-Z pyramid levels are compute storage textures.
		const SDL_GPUTextureUsageFlags depthUsage =
			SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | (desc.m_IsSampledDepth ? SDL_GPU_TEXTUREUSAGE_SAMPLER : 0);

		const SDL_GPUTextureUsageFlags computeWritableUsage =
			SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
		SDL_GPUTextureUsageFlags usage = isDepth ? depthUsage : colorUsage;

		if (desc.m_IsSampledOnly)
		{
			usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
		}

		if (desc.m_IsComputeWritable)
		{
			usage = computeWritableUsage;
		}

		// SDL GPU binds no multisampled texture to a sampler: a multisampled one is an attachment only, resolved at the end of
		// its pass (SDL_gpu.c refuses SAMPLER bindings of such textures).
		if (desc.m_SampleCount > render::SINGLE_SAMPLE)
		{
			usage = isDepth ? SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET : SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
		}

		return usage;
	}

	// The sampler every sampled SDL GPU texture gets (nullptr for a plain depth target).
	static SDL_GPUSampler* CreateSDLTextureSampler(render::Device& device, const TextureDesc& desc, bool isDepth)
	{
		const bool isCube = desc.m_Type == TextureType::TEXTURE_CUBE;
		SDL_GPUSampler* sampler = nullptr;

		if ((isDepth && desc.m_IsSampledDepth) || desc.m_IsComputeWritable)
		{
			// Depth (Hi-Z build) and compute-written float data (Hi-Z levels) are read with exact texel values: nearest,
			// clamped; not every GPU filters 32-bit float. A shadow map is bound with a comparison sampler of its user.
			SDL_GPUSamplerCreateInfo samplerInfo = {};
			samplerInfo.min_filter = SDL_GPU_FILTER_NEAREST;
			samplerInfo.mag_filter = SDL_GPU_FILTER_NEAREST;
			samplerInfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
			samplerInfo.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
			samplerInfo.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
			samplerInfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
			sampler = SDL_CreateGPUSampler(device.m_Native, &samplerInfo);
		}
		else if (!isDepth)
		{
			// Every colour texture can be sampled by a later pass (an RGBA16F frame-graph target read by tone mapping), so each gets
			// a sampler, as on native Vulkan. Model images wrap (glTF default); environment, lookup tables and colour targets of
			// other formats clamp; all filter linearly, including between mips.
			const bool repeat = render::IsMaterialImageFormat(desc.m_Format) && !isCube;
			const SDL_GPUSamplerAddressMode address =
				repeat
					? SDL_GPU_SAMPLERADDRESSMODE_REPEAT
					: SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
			SDL_GPUSamplerCreateInfo samplerInfo = {};
			samplerInfo.min_filter = SDL_GPU_FILTER_LINEAR;
			samplerInfo.mag_filter = SDL_GPU_FILTER_LINEAR;
			samplerInfo.mipmap_mode =
				desc.m_MipLevels > 1
					? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR
					: SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
			samplerInfo.address_mode_u = address;
			samplerInfo.address_mode_v = address;
			samplerInfo.address_mode_w = address;
			samplerInfo.max_lod = SAMPLER_MAX_LOD;
			sampler = SDL_CreateGPUSampler(device.m_Native, &samplerInfo);
		}

		return sampler;
	}

	static render::TextureHandle CreateSDLTexture(render::Device& device, const TextureDesc& desc)
	{
		if (!IsSDLFormatSampleCountSupported(device, desc))
		{
			return {};
		}

		const bool isDepth = IsDepthFormat(desc.m_Format);
		const SDL_PropertiesID properties = SDL_CreateProperties();
		SDL_SetStringProperty(properties, SDL_PROP_GPU_TEXTURE_CREATE_NAME_STRING, desc.m_DebugName);

		const bool isCube = desc.m_Type == TextureType::TEXTURE_CUBE;
		const SDL_GPUTextureCreateInfo info =
		{
			.type = isCube
				? SDL_GPU_TEXTURETYPE_CUBE
				: SDL_GPU_TEXTURETYPE_2D,
			.format = ToSDL(desc.m_Format),
			.usage = ChooseSDLTextureUsage(desc, isDepth),
			.width = desc.m_Width,
			.height = desc.m_Height,
			.layer_count_or_depth = isCube ? 6u : 1u,
			.num_levels = std::max(1u, desc.m_MipLevels),
			.sample_count = ToSDLSampleCount(desc.m_SampleCount),
			.props = properties,
		};

		SDL_GPUTexture* native = SDL_CreateGPUTexture(device.m_Native, &info);
		SDL_DestroyProperties(properties);

		if (native == nullptr)
		{
			CORE_LOG_ERROR
			(
				"render: texture '%s' (%ux%u) failed: %s",
				desc.m_DebugName,
				desc.m_Width,
				desc.m_Height,
				SDL_GetError()
			);

			return {};
		}

		// a multisampled texture is never sampled: no sampler
		const bool isMultisampled = desc.m_SampleCount > render::SINGLE_SAMPLE;
		SDL_GPUSampler* sampler = isMultisampled ? nullptr : CreateSDLTextureSampler(device, desc, isDepth);

		// A texture CreateSDLTextureSampler gives a sampler (every colour texture, sampled depth, compute-written data) is
		// not created without one: a null sampler would be bound to its draws.
		const bool isSamplerExpected = !isMultisampled && (!isDepth || desc.m_IsSampledDepth || desc.m_IsComputeWritable);

		if (isSamplerExpected && sampler == nullptr)
		{
			CORE_LOG_ERROR("render: texture '%s' has no sampler: %s", desc.m_DebugName, SDL_GetError());
			SDL_ReleaseGPUTexture(device.m_Native, native);

			return {};
		}

		const render::TextureHandle handle = core::AllocateHandle
		(
			device.m_Textures,
			render::TextureResource
			{
				.m_Native = native,
				.m_Sampler = sampler,
				.m_Width = desc.m_Width,
				.m_Height = desc.m_Height,
				.m_MipLevels = std::max(1u, desc.m_MipLevels),
				.m_Format = desc.m_Format,
				.m_Type = desc.m_Type,
				.m_SampleCount = desc.m_SampleCount,
			}
		);

		if (core::IsNullHandle(handle))
		{
			SDL_ReleaseGPUSampler(device.m_Native, sampler);
			SDL_ReleaseGPUTexture(device.m_Native, native);
		}

		return handle;
	}

	render::TextureHandle CreateTexture(render::Device& device, const TextureDesc& desc)
	{
		if (!IsSampleCountAllowed(device, desc))
		{
			return {};
		}

		// The device's own limit, read at creation: a larger image is an error value here, not a driver failure later.
		if (desc.m_Width > device.m_Capabilities.m_MaxTextureSide || desc.m_Height > device.m_Capabilities.m_MaxTextureSide)
		{
			CORE_LOG_ERROR
			(
				"render: texture '%s' (%ux%u) is larger than the device's %u pixels per side",
				desc.m_DebugName,
				desc.m_Width,
				desc.m_Height,
				device.m_Capabilities.m_MaxTextureSide
			);

			return {};
		}

		if (IsVulkan(device))
		{
			const render::TextureHandle handle = CreateVulkanTextureHandle(device, desc);

			return handle;
		}

		const render::TextureHandle handle = CreateSDLTexture(device, desc);

		return handle;
	}

	void DestroyTexture(render::Device& device, render::TextureHandle handle)
	{
		if (IsVulkan(device))
		{
			if (core::FindHandlePoolItem(device.m_Textures, handle) != nullptr)
			{
				vulkan::DestroyVulkanTexture(device, handle);
				core::FreeHandle(device.m_Textures, handle);
			}

			return;
		}

		if (const render::TextureResource* resource = core::FindHandlePoolItem(device.m_Textures, handle))
		{
			SDL_ReleaseGPUSampler(device.m_Native, resource->m_Sampler);
			SDL_ReleaseGPUTexture(device.m_Native, resource->m_Native);
			core::FreeHandle(device.m_Textures, handle);
		}
	}

	SDL_GPUTexture* GetNativeSDLGPUTexture(const render::Device& device, render::TextureHandle handle)
	{
		return device.m_Backend == render::DeviceBackend::SDL_GPU ? GetNative(device, handle) : nullptr;
	}

	SamplerHandle CreateSampler(render::Device& device, const SamplerDesc& desc)
	{
		if (IsVulkan(device))
		{
			const SamplerHandle handle = core::AllocateHandle(device.m_Samplers, render::SamplerResource{});

			if (core::IsNullHandle(handle))
			{
				return {};
			}

			const bool isCreated = vulkan::CreateVulkanSampler(device, handle, desc);

			if (!isCreated)
			{
				core::FreeHandle(device.m_Samplers, handle);

				return {};
			}

			return handle;
		}

		const auto toFilter = [](SamplerFilterMode filter)
		{
			return filter == SamplerFilterMode::NEAREST
				? SDL_GPU_FILTER_NEAREST
				: SDL_GPU_FILTER_LINEAR;
		};

		const auto toAddress = [](SamplerAddressMode address)
		{
			switch (address)
			{
				case SamplerAddressMode::MIRRORED_REPEAT: return SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT;
				case SamplerAddressMode::CLAMP_TO_EDGE: return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
				case SamplerAddressMode::REPEAT: break;
			}

			return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
		};

		SDL_GPUSamplerCreateInfo info = {};
		info.min_filter = toFilter(desc.m_MinFilter);
		info.mag_filter = toFilter(desc.m_MagFilter);
		info.mipmap_mode = desc.m_MipFilter == SamplerFilterMode::NEAREST
			? SDL_GPU_SAMPLERMIPMAPMODE_NEAREST
			: SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
		info.address_mode_u = toAddress(desc.m_AddressU);
		info.address_mode_v = toAddress(desc.m_AddressV);
		info.address_mode_w = toAddress(desc.m_AddressW);
		info.max_lod = desc.m_UsesMips ? SAMPLER_MAX_LOD : 0.0f;
		info.enable_compare = desc.m_IsComparison;
		info.compare_op = desc.m_IsComparison ? SDL_GPU_COMPAREOP_LESS_OR_EQUAL : SDL_GPU_COMPAREOP_INVALID;
		SDL_GPUSampler* native = SDL_CreateGPUSampler(device.m_Native, &info);

		if (native == nullptr)
		{
			CORE_LOG_ERROR("render: sampler '%s' failed: %s", desc.m_DebugName, SDL_GetError());

			return {};
		}

		const SamplerHandle handle = core::AllocateHandle(device.m_Samplers, render::SamplerResource{ .m_Native = native });

		if (core::IsNullHandle(handle))
		{
			SDL_ReleaseGPUSampler(device.m_Native, native);
		}

		return handle;
	}

	void DestroySampler(render::Device& device, SamplerHandle handle)
	{
		if (IsVulkan(device))
		{
			if (core::FindHandlePoolItem(device.m_Samplers, handle) != nullptr)
			{
				vulkan::DestroyVulkanSampler(device, handle);
				core::FreeHandle(device.m_Samplers, handle);
			}

			return;
		}

		if (const render::SamplerResource* resource = core::FindHandlePoolItem(device.m_Samplers, handle))
		{
			SDL_ReleaseGPUSampler(device.m_Native, resource->m_Native);
			core::FreeHandle(device.m_Samplers, handle);
		}
	}

	u32 GetBindlessIndex(const render::Device& device, render::TextureHandle handle)
	{
		const bool isVulkan = IsVulkan(device);

		if (!isVulkan)
		{
			return INVALID_BINDLESS_INDEX;
		}

		const bool hasTexture = core::FindHandlePoolItem(device.m_Textures, handle) != nullptr;

		if (!hasTexture)
		{
			return INVALID_BINDLESS_INDEX;
		}

		return device.m_Vulkan->m_Textures[handle.m_Index].m_BindlessIndex;
	}

	u32 GetBindlessIndex(const render::Device& device, render::BufferHandle handle)
	{
		const bool isVulkan = IsVulkan(device);

		if (!isVulkan)
		{
			return INVALID_BINDLESS_INDEX;
		}

		const bool hasBuffer = core::FindHandlePoolItem(device.m_Buffers, handle) != nullptr;

		if (!hasBuffer)
		{
			return INVALID_BINDLESS_INDEX;
		}

		return device.m_Vulkan->m_Buffers[handle.m_Index].m_BindlessIndex;
	}

	u64 GetBufferAddress(const render::Device& device, render::BufferHandle handle)
	{
		const bool isVulkan = IsVulkan(device);

		if (!isVulkan)
		{
			return 0;
		}

		const bool hasBuffer = core::FindHandlePoolItem(device.m_Buffers, handle) != nullptr;

		if (!hasBuffer)
		{
			return 0;
		}

		return device.m_Vulkan->m_Buffers[handle.m_Index].m_Address;
	}

	TextureMemoryRequirements GetTextureMemoryRequirements(render::Device& device, const TextureDesc& desc)
	{
		const bool isVulkan = IsVulkan(device);
		const bool hasAliasingTier = HasTier(device.m_Capabilities, render::DEVICE_TIER_ALIASING);

		if (!isVulkan || !hasAliasingTier)
		{
			return {};
		}

		// The image info goes to Vulkan as it is: a count the device lacks, or a multisampled texture that is more than an
		// attachment, is refused (with a log line) before Vulkan sees it. A multisampled attachment is measured: the frame
		// graph places its multisampled targets in the aliasing block too.
		if (!IsSampleCountAllowed(device, desc))
		{
			return {};
		}

		const VkMemoryRequirements requirements =
			vulkan::GetImageMemoryRequirements(*device.m_Vulkan, vulkan::MakeImageInfo(*device.m_Vulkan, desc));

		return
		{
			.m_Size = requirements.size,
			.m_Alignment = requirements.alignment,
			.m_MemoryTypeBits = requirements.memoryTypeBits,
		};
	}

	bool CreateAliasingBlock(render::Device& device, u64 size, u64 alignment, u32 memoryTypeBits, AliasingBlock& block)
	{
		block = AliasingBlock{};

		const bool isVulkan = IsVulkan(device);
		const bool hasAliasingTier = HasTier(device.m_Capabilities, render::DEVICE_TIER_ALIASING);

		if (!isVulkan || !hasAliasingTier || size == 0)
		{
			return false;
		}

		const VkMemoryRequirements requirements =
		{
			.size = size,
			.alignment = alignment,
			.memoryTypeBits = memoryTypeBits,
		};

		block.m_Allocation = vulkan::AllocateAliasingBlock(*device.m_Vulkan, requirements);
		block.m_Size = block.m_Allocation != nullptr ? size : 0;

		return block.m_Allocation != nullptr;
	}

	bool CanReuseAliasingBlock(const Device& device, const AliasingBlock& block, u64 size, u32 memoryTypeBits)
	{
		const bool isVulkan = IsVulkan(device);

		if (!isVulkan || device.m_Vulkan == nullptr || block.m_Allocation == nullptr || block.m_Size < size)
		{
			return false;
		}

		return vulkan::IsAliasingMemoryCompatible
		(
			*device.m_Vulkan,
			static_cast<VmaAllocation>(block.m_Allocation),
			memoryTypeBits
		);
	}

	void DestroyAliasingBlock(render::Device& device, AliasingBlock& block)
	{
		const bool isVulkan = IsVulkan(device);

		if (isVulkan && block.m_Allocation != nullptr)
		{
			vulkan::DeferredDestroy item;
			item.m_AliasingBlock = static_cast<VmaAllocation>(block.m_Allocation);
			vulkan::QueueDeferredDestroy(*device.m_Vulkan, item);
			vulkan::RunDeferredDestroys(*device.m_Vulkan, device.m_Vulkan->m_CompletedFrameIndex);
		}

		block = AliasingBlock{};
	}

	render::TextureHandle CreateAliasedTexture
	(
		render::Device& device,
		const TextureDesc& desc,
		const AliasingBlock& block,
		u64 offset
	)
	{
		const bool isAllowed = IsSampleCountAllowed(device, desc);
		const bool isVulkan = IsVulkan(device);

		if (!isVulkan || block.m_Allocation == nullptr || !isAllowed)
		{
			return {};
		}

		const render::TextureHandle handle = core::AllocateHandle
		(
			device.m_Textures,
			render::TextureResource
			{
				.m_Width = desc.m_Width,
				.m_Height = desc.m_Height,
				.m_MipLevels = std::max(1u, desc.m_MipLevels),
				.m_Format = desc.m_Format,
				.m_Type = desc.m_Type,
				.m_SampleCount = desc.m_SampleCount,
			}
		);

		if (core::IsNullHandle(handle))
		{
			return {};
		}

		const bool isCreated =
			vulkan::CreateVulkanAliasedTexture(device, handle, desc, static_cast<VmaAllocation>(block.m_Allocation), offset);

		if (!isCreated)
		{
			core::FreeHandle(device.m_Textures, handle);

			return {};
		}

		return handle;
	}
} // namespace render
