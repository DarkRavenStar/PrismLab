// Source/Render/Device.cpp
// Device: backend selection, the handle pools, upload ring allocation, and the SDL GPU backend. Every function switches
// on device.m_Backend; the native Vulkan backend lives in Vulkan/ (VulkanDevice.cpp, VulkanCommands.cpp).

#include "Device.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "SDL3/SDL.h"
#include "SDL3/SDL_gpu.h"

#include "IBL.h" // CUBE_FACE_COUNT
#include "ShaderBlobs.h"
#include "TextureUploadRegions.h"
#include "Vulkan/VulkanDevice.h"
#include "Vulkan/VulkanMemory.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{

	// Device::Capabilities::m_Driver of the Vulkan paths.
	constexpr const char* VULKAN_DRIVER_NAME = "vulkan";

	// "0": every native Vulkan device takes the full barrier at each pass boundary instead of the frame graph's planned
	// transitions (DeviceDesc::m_ShouldUsePlannedBarriers is on by default).
	constexpr const char* PLANNED_BARRIERS_ENVIRONMENT = "PRISMLAB_PLANNED_BARRIERS";
	// A number: DeviceDesc::m_MaxDrawIndirectCount for every device (1 = the Mali-G78 draw path on any GPU).
	constexpr const char* MAX_DRAW_INDIRECT_ENVIRONMENT = "PRISMLAB_MAX_DRAW_INDIRECT";

	// Parts of the adapter names of software rasterisers, matched with case ignored (IsSoftwareRasterizerName). Only used
	// where the device type is not reported (SDL GPU) or not CPU: "SwiftShader Device (Subzero)" (Android emulator,
	// Chromium), "llvmpipe (LLVM ...)" (Mesa's lavapipe Vulkan driver reports this name), "lavapipe", and "Software"
	// for other drivers that say so in their name.
	constexpr const char* SOFTWARE_RASTERIZER_NAMES[] =
	{
		"SwiftShader",
		"llvmpipe",
		"lavapipe",
		"Software",
	};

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

	bool IsDriver(const render::Device& device, const char* name)
	{
		return std::strcmp(device.m_Capabilities.m_Driver, name) == 0;
	}

	void MapRing(render::Device& device)
	{
		device.m_UploadRingMemory = static_cast<u8*>(SDL_MapGPUTransferBuffer(device.m_Native, device.m_UploadRing, true));

		device.m_UploadRingOffset = 0;
	}

	SDL_GPUBuffer* GetNative(const render::Device& device, render::BufferHandle handle);
	SDL_GPUTexture* GetNative(const render::Device& device, render::TextureHandle handle);
	SDL_GPUGraphicsPipeline* GetNative(const render::Device& device, render::GraphicsPipelineHandle handle);
	SDL_GPUComputePipeline* GetNative(const render::Device& device, render::ComputePipelineHandle handle);

	bool IsVulkan(const render::Device& device)
	{
		return device.m_Backend == render::DeviceBackend::VULKAN;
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

	// Capabilities::m_AttachmentSampleCounts of an SDL GPU device: every count both the RGBA8 colour target and the scene depth
	// target take (the forward renderer's attachments).
	u32 ProbeSDLSampleCounts(SDL_GPUDevice* device, render::TextureFormat depthFormat)
	{
		u32 counts = render::SINGLE_SAMPLE;
		const SDL_GPUTextureFormat nativeDepth = ToSDL(depthFormat);

		for (u32 count = render::SINGLE_SAMPLE * 2; count <= render::MAX_SAMPLE_COUNT; count *= 2)
		{
			const SDL_GPUSampleCount native = ToSDLSampleCount(count);
			const bool hasColor = SDL_GPUTextureSupportsSampleCount(device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, native);
			const bool hasDepth = SDL_GPUTextureSupportsSampleCount(device, nativeDepth, native);
			counts |= (hasColor && hasDepth) ? count : 0u;
		}

		return counts;
	}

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

		const bool isAttachmentOnly = desc.m_Type == render::TextureType::TEXTURE_2D && desc.m_MipLevels <= 1 &&
			!desc.m_IsSampledOnly && !desc.m_IsComputeWritable && !desc.m_IsSampledDepth;

		if (isSupported && isAttachmentOnly)
		{
			return true;
		}

		constexpr const char* MESSAGE = "render: texture '%s': %u samples refused (supported 0x%x; 2D one-mip only)";
		CORE_LOG_ERROR(MESSAGE, desc.m_DebugName, desc.m_SampleCount, device.m_Capabilities.m_AttachmentSampleCounts);

		return false;
	}

	// The depth resolve of a render pass, if it has one: from a multisampled depth into a single-sample texture of the same
	// format and size, with MAX, on a device that has it (Capabilities::m_SupportsDepthResolveMax: never on SDL GPU, which
	// refuses depth resolves). Logs and returns false otherwise.
	bool IsDepthResolveValid(const render::Device& device, const render::RenderPassDesc& desc)
	{
		const bool hasResolveTexture = !core::IsNullHandle(desc.m_Depth.m_ResolveTexture);
		const bool hasResolve = desc.m_HasDepth && hasResolveTexture;

		if (!hasResolve)
		{
			return true;
		}

		const render::TextureResource* source = core::FindHandlePoolItem(device.m_Textures, desc.m_Depth.m_Texture);
		const render::TextureResource* target = core::FindHandlePoolItem(device.m_Textures, desc.m_Depth.m_ResolveTexture);
		const bool areBothAlive = source != nullptr && target != nullptr;
		const bool isShapeValid = areBothAlive && source->m_SampleCount > render::SINGLE_SAMPLE &&
			target->m_SampleCount == render::SINGLE_SAMPLE && source->m_Format == target->m_Format &&
			source->m_Width == target->m_Width && source->m_Height == target->m_Height;

		const bool isModeSupported =
			desc.m_Depth.m_ResolveMode == render::ResolveMode::MAX && device.m_Capabilities.m_SupportsDepthResolveMax;

		if (isShapeValid && isModeSupported)
		{
			return true;
		}

		constexpr const char* MESSAGE = "render: pass '%s' depth: invalid resolve (sample counts, format, size or mode %s)";
		CORE_LOG_ERROR(MESSAGE, desc.m_DebugName, isModeSupported ? "ok" : "not supported here");

		return false;
	}

	// The resolves of a render pass: each from a multisampled colour attachment into a single-sample texture of the same format
	// and size, and the depth resolve (IsDepthResolveValid). Checked on both backends before anything is recorded; logs and
	// returns false for the first that is not.
	bool AreResolvesValid(const render::Device& device, const render::RenderPassDesc& desc)
	{
		for (u32 c = 0; c < desc.m_ColorCount && c < render::MAX_COLOR_ATTACHMENTS; ++c)
		{
			const render::ColorAttachment& attachment = desc.m_Colors[c];

			if (core::IsNullHandle(attachment.m_ResolveTexture))
			{
				continue;
			}

			const render::TextureResource* source = core::FindHandlePoolItem(device.m_Textures, attachment.m_Texture);
			const render::TextureResource* target = core::FindHandlePoolItem(device.m_Textures, attachment.m_ResolveTexture);
			const bool areBothAlive = source != nullptr && target != nullptr;
			const bool isValid = areBothAlive && source->m_SampleCount > render::SINGLE_SAMPLE &&
				target->m_SampleCount == render::SINGLE_SAMPLE && source->m_Format == target->m_Format &&
				source->m_Width == target->m_Width && source->m_Height == target->m_Height;

			if (!isValid)
			{
				constexpr const char* MESSAGE = "render: pass '%s' colour %u: invalid resolve (sample counts, format or size)";
				CORE_LOG_ERROR(MESSAGE, desc.m_DebugName, c);

				return false;
			}
		}

		return IsDepthResolveValid(device, desc);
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

		const SDL_GPUSampleCount native = ToSDLSampleCount(desc.m_SampleCount);
		const bool isSupported = SDL_GPUTextureSupportsSampleCount(device.m_Native, ToSDL(desc.m_Format), native);

		if (isSupported)
		{
			return true;
		}

		constexpr const char* MESSAGE = "render: texture '%s': %u samples refused (not supported for its format)";
		CORE_LOG_ERROR(MESSAGE, desc.m_DebugName, desc.m_SampleCount);

		return false;
	}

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

	// Sampled bindings: a multisampled texture is an attachment only (no sampler on SDL GPU, no sampled usage or bindless slot
	// on Vulkan); its resolve target is bound instead. Logs and returns false at the first multisampled one.
	bool AreTexturesSampleable(const render::Device& device, const render::TextureHandle* textures, u32 count)
	{
		for (u32 i = 0; i < count; ++i)
		{
			const render::TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, textures[i]);
			const bool isMultisampled = texture != nullptr && texture->m_SampleCount > render::SINGLE_SAMPLE;

			if (isMultisampled)
			{
				constexpr const char* MESSAGE = "render: texture binding %u refused: %u samples (bind its resolve target)";
				CORE_LOG_ERROR(MESSAGE, i, texture->m_SampleCount);

				return false;
			}
		}

		return true;
	}

	void CreatePools(render::Device& device, core::Allocator allocator)
	{
		device.m_Buffers = core::CreateHandlePool<render::BufferResource>(render::MAX_BUFFERS, allocator);
		device.m_Textures = core::CreateHandlePool<render::TextureResource>(render::MAX_TEXTURES, allocator);
		device.m_Shaders = core::CreateHandlePool<render::ShaderResource>(render::MAX_SHADERS, allocator);
		device.m_GraphicsPipelines =
			core::CreateHandlePool<render::GraphicsPipelineResource>(render::MAX_GRAPHICS_PIPELINES, allocator);

		device.m_ComputePipelines =
			core::CreateHandlePool<render::ComputePipelineResource>(render::MAX_COMPUTE_PIPELINES, allocator);

		device.m_Samplers = core::CreateHandlePool<render::SamplerResource>(render::MAX_SAMPLERS, allocator);
	}

	void DestroyPools(render::Device& device)
	{
		core::DestroyHandlePool(device.m_Buffers);
		core::DestroyHandlePool(device.m_Textures);
		core::DestroyHandlePool(device.m_Shaders);
		core::DestroyHandlePool(device.m_GraphicsPipelines);
		core::DestroyHandlePool(device.m_ComputePipelines);
		core::DestroyHandlePool(device.m_Samplers);
	}

	struct TierName
	{
		u32 m_Bit = 0;
		const char* m_Name = "";
	};

	// every mip level (SDL GPU clamps to the texture's own count)
	constexpr f32 SAMPLER_MAX_LOD = 1000.0f;

	constexpr TierName TIER_NAMES[render::DEVICE_TIER_COUNT] =
	{
		{ .m_Bit = render::DEVICE_TIER_BINDLESS, .m_Name = "bindless" },
		{ .m_Bit = render::DEVICE_TIER_BUFFER_ADDRESS, .m_Name = "buffer-address" },
		{ .m_Bit = render::DEVICE_TIER_INDIRECT_COUNT, .m_Name = "indirect-count" },
		{ .m_Bit = render::DEVICE_TIER_LOCAL_READ, .m_Name = "local-read" },
		{ .m_Bit = render::DEVICE_TIER_TRANSIENT, .m_Name = "transient" },
		{ .m_Bit = render::DEVICE_TIER_ALIASING, .m_Name = "aliasing" },
		{ .m_Bit = render::DEVICE_TIER_ASYNC_COMPUTE, .m_Name = "async-compute" },
		{ .m_Bit = render::DEVICE_TIER_TIMESTAMPS, .m_Name = "timestamps" },
		{ .m_Bit = render::DEVICE_TIER_PIPELINE_CACHE, .m_Name = "pipeline-cache" },
		{ .m_Bit = render::DEVICE_TIER_DEBUG_LABELS, .m_Name = "debug-labels" },
		{ .m_Bit = render::DEVICE_TIER_WAVE_OPS, .m_Name = "wave-ops" },
	};

	// SDL GPU: releases every live graphics pipeline, compute pipeline and shader (DestroyDevice, before the device goes).
	void ReleaseSDLPipelinesAndShaders(render::Device& device)
	{
		for (u32 i = 0; i < device.m_GraphicsPipelines.m_Slots.m_Capacity; ++i)
		{
			if (core::IsSlotInUse(device.m_GraphicsPipelines.m_Slots, i))
			{
				SDL_ReleaseGPUGraphicsPipeline(device.m_Native, device.m_GraphicsPipelines.m_Items[i].m_Native);
			}
		}

		for (u32 i = 0; i < device.m_ComputePipelines.m_Slots.m_Capacity; ++i)
		{
			if (core::IsSlotInUse(device.m_ComputePipelines.m_Slots, i))
			{
				SDL_ReleaseGPUComputePipeline(device.m_Native, device.m_ComputePipelines.m_Items[i].m_Native);
			}
		}

		for (u32 i = 0; i < device.m_Shaders.m_Slots.m_Capacity; ++i)
		{
			if (core::IsSlotInUse(device.m_Shaders.m_Slots, i))
			{
				SDL_ReleaseGPUShader(device.m_Native, device.m_Shaders.m_Items[i].m_Native);
			}
		}
	}

	void UnmapRing(render::Device& device)
	{
		if (device.m_UploadRingMemory != nullptr)
		{
			SDL_UnmapGPUTransferBuffer(device.m_Native, device.m_UploadRing);
			device.m_UploadRingMemory = nullptr;
		}
	}
} // namespace

namespace
{
	SDL_GPUComputePipeline* GetNative(const render::Device& device, render::ComputePipelineHandle handle)
	{
		const render::ComputePipelineResource* resource = core::FindHandlePoolItem(device.m_ComputePipelines, handle);

		return resource ? resource->m_Native : nullptr;
	}

	SDL_GPUBuffer* GetNative(const render::Device& device, render::BufferHandle handle)
	{
		const render::BufferResource* resource = core::FindHandlePoolItem(device.m_Buffers, handle);

		return resource ? resource->m_Native : nullptr;
	}

	SDL_GPUTexture* GetNative(const render::Device& device, render::TextureHandle handle)
	{
		const render::TextureResource* resource = core::FindHandlePoolItem(device.m_Textures, handle);

		return resource ? resource->m_Native : nullptr;
	}

	SDL_GPUGraphicsPipeline* GetNative(const render::Device& device, render::GraphicsPipelineHandle handle)
	{
		const render::GraphicsPipelineResource* resource = core::FindHandlePoolItem(device.m_GraphicsPipelines, handle);

		return resource ? resource->m_Native : nullptr;
	}
} // namespace

namespace render
{
	const char* GetTierName(u32 tierBit)
	{
		for (const TierName& tier : TIER_NAMES)
		{
			if (tier.m_Bit == tierBit)
			{
				return tier.m_Name;
			}
		}

		return nullptr;
	}

	u32 ParseTierName(const char* name)
	{
		for (const TierName& tier : TIER_NAMES)
		{
			if (std::strcmp(tier.m_Name, name) == 0)
			{
				return tier.m_Bit;
			}
		}

		return 0;
	}

	u32 ParseTierList(const char* list)
	{
		u32 tiers = 0;
		const char* cursor = list;

		while (cursor != nullptr && *cursor != 0)
		{
			const char* comma = std::strchr(cursor, ',');
			const size_t length = comma != nullptr ? static_cast<size_t>(comma - cursor) : std::strlen(cursor);

			char name[32] = {};
			std::memcpy(name, cursor, std::min(length, sizeof name - 1));
			const u32 bit = std::strcmp(name, "all") == 0 ? ((1u << render::DEVICE_TIER_COUNT) - 1u)
				: ParseTierName(name);

			if (bit == 0)
			{
				CORE_LOG_WARNING("render: unknown tier '%s'", name);
			}

			tiers |= bit;
			cursor = comma != nullptr ? comma + 1 : nullptr;
		}

		return tiers;
	}

	const char* GetBackendName(render::DeviceBackend backend, const char* driver)
	{
		if (backend == render::DeviceBackend::VULKAN)
		{
			return "vulkan";
		}

		if (backend != render::DeviceBackend::SDL_GPU)
		{
			return "none";
		}

		if (std::strcmp(driver, VULKAN_DRIVER_NAME) == 0)
		{
			return "sdlgpu-vulkan";
		}

		return std::strcmp(driver, "direct3d12") == 0 ? "sdlgpu-direct3d12" : "sdlgpu";
	}

	const char* GetBackendName(const render::Device& device)
	{
		return GetBackendName(device.m_Backend, device.m_Capabilities.m_Driver);
	}

	const char* GetDeviceTypeName(render::DeviceType type)
	{
		switch (type)
		{
			case render::DeviceType::OTHER: return "other";
			case render::DeviceType::INTEGRATED_GPU: return "integrated";
			case render::DeviceType::DISCRETE_GPU: return "discrete";
			case render::DeviceType::VIRTUAL_GPU: return "virtual";
			case render::DeviceType::CPU: return "cpu";
			default: return "unknown";
		}
	}

	bool IsSoftwareRasterizerName(const char* deviceName)
	{
		if (deviceName == nullptr)
		{
			return false;
		}

		for (const char* softwareName : SOFTWARE_RASTERIZER_NAMES)
		{
			if (SDL_strcasestr(deviceName, softwareName) != nullptr)
			{
				return true;
			}
		}

		return false;
	}

	render::DeviceType ClassifyDeviceType(render::DeviceType reportedType, const char* deviceName)
	{
		const bool isSoftwareName = IsSoftwareRasterizerName(deviceName);

		if (reportedType == render::DeviceType::CPU || isSoftwareName)
		{
			return render::DeviceType::CPU;
		}

		return reportedType;
	}

	u32 GetFrameSlotCount(const render::Device& device)
	{
		return device.m_FrameSlotCount;
	}

	u32 GetCurrentFrameSlot(const render::Device& device)
	{
		return device.m_CurrentFrameSlot;
	}

	u64 GetCompletedFrameNumber(const render::Device& device)
	{
		return device.m_CompletedFrameNumber;
	}

	bool UsesSPIRVShaders(const render::Device& device)
	{
		const bool isVulkan = IsVulkan(device);

		if (isVulkan)
		{
			return true;
		}

		const bool isVulkanDriver = IsDriver(device, VULKAN_DRIVER_NAME);

		return isVulkanDriver;
	}

	bool TakesGeneratedShaders(const render::Device& device)
	{
		const bool usesSPIRV = UsesSPIRVShaders(device);

		return usesSPIRV || device.m_Capabilities.m_SupportsDxil;
	}

	SDL_GPUDevice* GetNativeSDLGPUDevice(const render::Device& device)
	{
		return device.m_Backend == render::DeviceBackend::SDL_GPU ? device.m_Native : nullptr;
	}

	bool IsValidationActive(const render::Device& device)
	{
		return device.m_Backend == render::DeviceBackend::VULKAN && device.m_Vulkan != nullptr &&
			device.m_Vulkan->m_IsValidationActive;
	}

	u32 GetValidationMessageCount(const render::Device& device)
	{
		const bool isNativeVulkan = device.m_Backend == render::DeviceBackend::VULKAN;
		const bool hasVulkanState = device.m_Vulkan != nullptr;

		if (!isNativeVulkan || !hasVulkanState)
		{
			return 0;
		}

		return device.m_Vulkan->m_ValidationMessages.load(std::memory_order_relaxed);
	}

	static void ResetDeviceKeepingVideo(render::Device& device, u32 requestedSlots)
	{
		const bool ownsVideo = device.m_OwnsVideoSubsystem;
		device = render::Device{};
		device.m_OwnsVideoSubsystem = ownsVideo;
		device.m_FrameSlotCount = ClampFrameSlotCount(requestedSlots);
	}

	// Tries the native Vulkan backend; on success the device is fully set up (pools, barrier mode), on failure the caller
	// resets it. fallbackReason says why it failed.
	static bool CreateNativeVulkanDevice(
		render::Device& device,
		const DeviceDesc& desc,
		[[maybe_unused]] u32 requestedSlots,
		char* fallbackReason,
		u32 reasonSize
	)
	{
		bool created = vulkan::CreateVulkanDevice(device, desc, fallbackReason, reasonSize);
#ifdef __OHOS__
		if (!created)
		{
			ResetDeviceKeepingVideo(device, requestedSlots);
			char systemReason[sizeof device.m_Capabilities.m_FallbackReason];
			SDL_strlcpy(systemReason, fallbackReason, sizeof systemReason);
			vulkan::SetDirectDriver("libvk_swiftshader.so");
			created = vulkan::CreateVulkanDevice(device, desc, fallbackReason, reasonSize);

			if (created)
			{
				CORE_LOG_INFO("render: using packaged SwiftShader Vulkan driver");
			}
			else
			{
				CORE_LOG_INFO
				(
					"render: packaged SwiftShader driver unavailable (%s); system Vulkan failed (%s)",
					fallbackReason,
					systemReason
				);

				vulkan::SetDirectDriver(nullptr);
			}
		}
#endif
		if (!created)
		{
			return false;
		}

		device.m_Backend = render::DeviceBackend::VULKAN;
		CreatePools(device, desc.m_Allocator);
		const char* plannedBarriers = SDL_getenv(PLANNED_BARRIERS_ENVIRONMENT);
		device.m_ShouldUsePlannedBarriers =
			desc.m_ShouldUsePlannedBarriers &&
			!(plannedBarriers != nullptr && std::strcmp(plannedBarriers, "0") == 0);

		CORE_LOG_INFO
		(
			"render: native Vulkan on %s (device type %s, api %u.%u, tiers 0x%x of 0x%x)",
			device.m_Capabilities.m_DeviceName,
			render::GetDeviceTypeName(device.m_Capabilities.m_DeviceType),
			VK_API_VERSION_MAJOR(device.m_Capabilities.m_ApiVersion),
			VK_API_VERSION_MINOR(device.m_Capabilities.m_ApiVersion),
			device.m_Capabilities.m_Tiers,
			device.m_Capabilities.m_ProbedTiers
		);

		CORE_LOG_INFO("render: %u frame slot(s)", device.m_FrameSlotCount);

		return true;
	}

	// Maps a backend name to the SDL GPU driver name (nullptr = SDL's choice); false for an unknown name.
	static bool ResolveSDLDriver(const char* backend, bool isNamed, const char*& sdlDriver)
	{
		sdlDriver = nullptr; // "sdlgpu" (or the fallback): SDL's choice

		if (!isNamed)
		{
			return true;
		}

		if (std::strcmp(backend, "direct3d12") == 0)
		{
			sdlDriver = "direct3d12";
		}
		else if (std::strcmp(backend, "sdlgpu-vulkan") == 0)
		{
			sdlDriver = "vulkan";
		}
		else if (std::strcmp(backend, "sdlgpu") != 0)
		{
			CORE_LOG_ERROR("render: unknown backend '%s' (vulkan, sdlgpu, direct3d12, sdlgpu-vulkan)", backend);

			return false;
		}

		return true;
	}

	// Creates (or adopts) the SDL GPU device and reads its driver and shader formats; false when there is none.
	static bool OpenSDLNativeDevice(render::Device& device, const DeviceDesc& desc, const char* sdlDriver)
	{
		if (desc.m_ExternalSDLGPUDevice != nullptr)
		{
			device.m_Native = desc.m_ExternalSDLGPUDevice;
			device.m_OwnsNativeDevice = false;
		}
		else
		{
			device.m_Native =
				SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL, desc.m_IsDebugMode, sdlDriver);
		}

		if (device.m_Native == nullptr)
		{
			CORE_LOG_ERROR("render: no GPU device (%s): %s", sdlDriver ? sdlDriver : "any", SDL_GetError());

			if (device.m_OwnsVideoSubsystem)
			{
				SDL_QuitSubSystem(SDL_INIT_VIDEO);
				device.m_OwnsVideoSubsystem = false;
			}

			return false;
		}

		const char* driver = SDL_GetGPUDeviceDriver(device.m_Native);
		SDL_strlcpy(device.m_Capabilities.m_Driver, driver ? driver : "?", sizeof device.m_Capabilities.m_Driver);
		// SDL GPU names the adapter but reports no device type (its Vulkan driver reads deviceType only to rank adapters),
		// so a software rasteriser is known by its name alone.
		const SDL_PropertiesID properties = SDL_GetGPUDeviceProperties(device.m_Native);
		const char* deviceName = SDL_GetStringProperty(properties, SDL_PROP_GPU_DEVICE_NAME_STRING, "");
		SDL_strlcpy(device.m_Capabilities.m_DeviceName, deviceName, sizeof device.m_Capabilities.m_DeviceName);
		device.m_Capabilities.m_DeviceType = render::ClassifyDeviceType(render::DeviceType::UNKNOWN, deviceName);

		const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device.m_Native);
		device.m_Capabilities.m_SupportsSpirv = (formats & SDL_GPU_SHADERFORMAT_SPIRV) != 0;
		device.m_Capabilities.m_SupportsDxil = (formats & SDL_GPU_SHADERFORMAT_DXIL) != 0;

		return true;
	}

	// Probes the texture formats the SDL GPU device can use (ChooseTextureFormat reads only these flags).
	static void ProbeSDLTextureFormats(render::Device& device)
	{
		constexpr SDL_GPUTextureUsageFlags COLOR_USAGE = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
		device.m_Capabilities.m_SupportsRgba8Color = SDL_GPUTextureSupportsFormat
		(
			device.m_Native,
			SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
			SDL_GPU_TEXTURETYPE_2D,
			COLOR_USAGE
		);

		device.m_Capabilities.m_SupportsD32FDepth = SDL_GPUTextureSupportsFormat
		(
			device.m_Native,
			SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
			SDL_GPU_TEXTURETYPE_2D,
			SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER
		);

		device.m_Capabilities.m_SupportsRgba32FColor = SDL_GPUTextureSupportsFormat
		(
			device.m_Native,
			SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT,
			SDL_GPU_TEXTURETYPE_2D,
			SDL_GPU_TEXTUREUSAGE_COLOR_TARGET
		);

		device.m_Capabilities.m_SupportsRgba16FColor = SDL_GPUTextureSupportsFormat
		(
			device.m_Native,
			SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
			SDL_GPU_TEXTURETYPE_2D,
			COLOR_USAGE
		);

		// SDL GPU cannot ask for blending support per format; a colour target that can be sampled is what it can check.
		device.m_Capabilities.m_SupportsRg11b10fColor = SDL_GPUTextureSupportsFormat
		(
			device.m_Native,
			SDL_GPU_TEXTUREFORMAT_R11G11B10_UFLOAT,
			SDL_GPU_TEXTURETYPE_2D,
			COLOR_USAGE
		);

		// Compressed texture formats (sampled 2D).
		const auto supportsSampled = [&](SDL_GPUTextureFormat format)
		{
			return SDL_GPUTextureSupportsFormat(device.m_Native, format, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER);
		};

		device.m_Capabilities.m_SupportsBC7 =
			supportsSampled(SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM) &&
			supportsSampled(SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM_SRGB);

		device.m_Capabilities.m_SupportsBC5 = supportsSampled(SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM);
		device.m_Capabilities.m_SupportsBC4 = supportsSampled(SDL_GPU_TEXTUREFORMAT_BC4_R_UNORM);
		device.m_Capabilities.m_SupportsAstc4x4 =
			supportsSampled(SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM) &&
			supportsSampled(SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM_SRGB);
	}

	// Probes the formats, makes the pools and the upload ring, and logs the result; false when the ring fails.
	static bool FinishSDLDeviceCreation(render::Device& device, const DeviceDesc& desc)
	{
		ProbeSDLTextureFormats(device);
		device.m_Capabilities.m_AttachmentSampleCounts =
			ProbeSDLSampleCounts(device.m_Native, ChooseSceneDepthFormat(device.m_Capabilities));

		CreatePools(device, desc.m_Allocator);
		const SDL_GPUTransferBufferCreateInfo ringInfo =
		{
			.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
			.size = render::UPLOAD_RING_BYTES,
			.props = 0,
		};

		device.m_UploadRing = SDL_CreateGPUTransferBuffer(device.m_Native, &ringInfo);

		if (device.m_UploadRing == nullptr)
		{
			CORE_LOG_ERROR("render: upload ring creation failed: %s", SDL_GetError());
			DestroyDevice(device);

			return false;
		}

		CORE_LOG_INFO
		(
			"render: GPU device on %s ('%s', device type %s, rgba8 %d, d32f %d, rgba16f %d)",
			device.m_Capabilities.m_Driver,
			device.m_Capabilities.m_DeviceName,
			render::GetDeviceTypeName(device.m_Capabilities.m_DeviceType),
			device.m_Capabilities.m_SupportsRgba8Color,
			device.m_Capabilities.m_SupportsD32FDepth,
			device.m_Capabilities.m_SupportsRgba16FColor
		);

		if (!device.m_OwnsNativeDevice)
		{
			CORE_LOG_INFO("render: the GPU device is the SDL renderer's (adopted, not owned)");
		}

		CORE_LOG_INFO("render: %u frame slot(s)", device.m_FrameSlotCount);

		return true;
	}

	// An adopted device may take neither shader format: the shader blobs need one. Tears the device down and returns true then.
	static bool RejectUnusableAdoptedDevice(render::Device& device)
	{
		if (device.m_Capabilities.m_SupportsSpirv || device.m_Capabilities.m_SupportsDxil)
		{
			return false;
		}

		// Only an adopted device can get here (a created one was asked for these formats): the shader blobs need one.
		CORE_LOG_ERROR("render: the adopted GPU device on %s takes neither SPIR-V nor DXIL", device.m_Capabilities.m_Driver);

		if (device.m_OwnsNativeDevice)
		{
			SDL_DestroyGPUDevice(device.m_Native);
		}

		const bool ownsVideo = device.m_OwnsVideoSubsystem;
		device = render::Device{}; // nothing was made on it yet (no pools, no ring)

		if (ownsVideo)
		{
			SDL_QuitSubSystem(SDL_INIT_VIDEO);
		}

		return true;
	}

	// SDL GPU has one frame slot: a larger request is logged and cut.
	static void LimitToOneFrameSlot(render::Device& device)
	{
		if (device.m_FrameSlotCount > DEFAULT_FRAME_SLOT_COUNT)
		{
			CORE_LOG_INFO("render: SDL GPU keeps one frame slot (requested %u)", device.m_FrameSlotCount);
		}

		device.m_FrameSlotCount = DEFAULT_FRAME_SLOT_COUNT;
	}

	void LimitDrawIndirectCount(render::Capabilities& capabilities, u32 maxDrawCount)
	{
		if (maxDrawCount != 0 && maxDrawCount < capabilities.m_MaxDrawIndirectCount)
		{
			capabilities.m_MaxDrawIndirectCount = maxDrawCount;
			CORE_LOG_INFO("render: at most %u draw(s) per indirect call (limit lowered)", maxDrawCount);
		}

		// The device's own limit of 1 and a lowered one take the same path.
		if (capabilities.m_MaxDrawIndirectCount <= 1)
		{
			capabilities.m_Tiers &= ~static_cast<u32>(render::DEVICE_TIER_INDIRECT_COUNT);
		}
	}

	// DeviceDesc::m_MaxDrawIndirectCount and the environment's value on a created device. Like PRISMLAB_PLANNED_BARRIERS
	// the environment only takes away: the lower limit wins, so it never raises or cancels the limit a caller asked for, and a
	// value that is not a positive number is ignored with a warning.
	static bool ApplyDrawIndirectLimit(render::Device& device, const DeviceDesc& desc)
	{
		LimitDrawIndirectCount(device.m_Capabilities, desc.m_MaxDrawIndirectCount);
		const char* environment = SDL_getenv(MAX_DRAW_INDIRECT_ENVIRONMENT);

		if (environment == nullptr)
		{
			return true;
		}

		char* end = nullptr;
		const Uint64 parsed = SDL_strtoull(environment, &end, 10);
		const bool isPositiveNumber = end != environment && *end == '\0' && parsed != 0 && parsed <= 0xffffffffu;

		if (!isPositiveNumber)
		{
			CORE_LOG_WARNING("render: %s=\"%s\" ignored: not a positive number", MAX_DRAW_INDIRECT_ENVIRONMENT, environment);

			return true;
		}

		const u32 maxDrawCount = static_cast<u32>(parsed);
		CORE_LOG_WARNING("render: %s=%u lowers the draws per indirect call", MAX_DRAW_INDIRECT_ENVIRONMENT, maxDrawCount);
		LimitDrawIndirectCount(device.m_Capabilities, maxDrawCount);

		return true;
	}

	// True when CreateDevice tries native Vulkan first: not for an adopted SDL GPU device, yes for no name or "vulkan".
	static bool ShouldTryNativeVulkan(bool adoptsExternal, const char* backend, bool isNamed)
	{
		if (adoptsExternal)
		{
			return false;
		}

		if (!isNamed)
		{
			return true;
		}

		return std::strcmp(backend, "vulkan") == 0;
	}

	// A backend named "vulkan" has no fallback: logs why, gives the video subsystem back and leaves an empty device.
	static bool FailNamedNativeVulkan(render::Device& device, bool ownsVideo, const char* fallbackReason)
	{
		CORE_LOG_ERROR("render: native Vulkan unavailable: %s", fallbackReason);

		if (ownsVideo)
		{
			SDL_QuitSubSystem(SDL_INIT_VIDEO);
		}

		device = render::Device{};

		return false;
	}

	bool CreateDevice(render::Device& device, const DeviceDesc& desc)
	{
		device = render::Device{};
		// The environment wins over the description, so a whole test run can be switched (as PRISMLAB_PLANNED_BARRIERS).
		const char* frameSlots = SDL_getenv(FRAME_SLOTS_ENVIRONMENT);
		const u32 requestedSlots =
			frameSlots != nullptr
			? static_cast<u32>(SDL_strtoul(frameSlots, nullptr, 10))
			: desc.m_FrameSlotCount;
		device.m_FrameSlotCount = ClampFrameSlotCount(requestedSlots);

		// A program that has not started SDL itself has no event loop. SDL's signal handlers only queue a quit event, so
		// there Ctrl+C and a request to end would do nothing: the program keeps its own.
		if (SDL_WasInit(SDL_INIT_EVENTS) == 0)
		{
			SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
		}

		// Vulkan needs the video subsystem for its loader even when no window is ever created.
		if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
		{
			CORE_LOG_ERROR("render: SDL video init failed: %s", SDL_GetError());

			return false;
		}

		device.m_OwnsVideoSubsystem = true;
		// Backend: "vulkan" = native Vulkan only; no name = native Vulkan when the probe passes, else SDL GPU. An adopted SDL GPU
		// device decides alone: the name is not read.
		const bool adoptsExternal = desc.m_ExternalSDLGPUDevice != nullptr;
		const char* backend = adoptsExternal ? nullptr : desc.m_Backend;
		const bool isNamed = backend != nullptr && backend[0] != 0;
		char fallbackReason[sizeof device.m_Capabilities.m_FallbackReason] = {};

		const bool shouldTryVulkan = ShouldTryNativeVulkan(adoptsExternal, backend, isNamed);

		if (shouldTryVulkan)
		{
			if (CreateNativeVulkanDevice(device, desc, requestedSlots, fallbackReason, sizeof fallbackReason))
			{
				return ApplyDrawIndirectLimit(device, desc);
			}

			const bool ownsVideo = device.m_OwnsVideoSubsystem;
			ResetDeviceKeepingVideo(device, requestedSlots);

			if (isNamed)
			{
				return FailNamedNativeVulkan(device, ownsVideo, fallbackReason);
			}

			CORE_LOG_INFO("render: native Vulkan not used (%s); SDL GPU instead", fallbackReason);
		}

		const char* sdlDriver = nullptr;

		if (!ResolveSDLDriver(backend, isNamed, sdlDriver))
		{
			if (device.m_OwnsVideoSubsystem)
			{
				SDL_QuitSubSystem(SDL_INIT_VIDEO);
			}

			device = render::Device{};

			return false;
		}

		std::memcpy(device.m_Capabilities.m_FallbackReason, fallbackReason, sizeof fallbackReason);
		device.m_Backend = render::DeviceBackend::SDL_GPU;

		LimitToOneFrameSlot(device);

		if (!OpenSDLNativeDevice(device, desc, sdlDriver))
		{
			return false;
		}

		if (RejectUnusableAdoptedDevice(device))
		{
			return false;
		}

		const bool isFinished = FinishSDLDeviceCreation(device, desc);

		if (!isFinished)
		{
			return false;
		}

		return ApplyDrawIndirectLimit(device, desc);
	}

	// Waits for the GPU, then releases every SDL object of the device: ring, readbacks, pipelines, samplers, textures, buffers.
	static void ReleaseSDLDeviceObjects(render::Device& device)
	{
		SDL_WaitForGPUIdle(device.m_Native);
		UnmapRing(device);

		if (device.m_CommandBuffer != nullptr)
		{
			SDL_CancelGPUCommandBuffer(device.m_CommandBuffer);
		}

		for (const TextureReadback& request : device.m_TextureReadbacks)
		{
			if (request.m_StagingBuffer != 0)
			{
				SDL_ReleaseGPUTransferBuffer
				(
					device.m_Native,
					reinterpret_cast<SDL_GPUTransferBuffer*>(request.m_StagingBuffer)
				);
			}
		}

		if (device.m_UploadRing != nullptr)
		{
			SDL_ReleaseGPUTransferBuffer(device.m_Native, device.m_UploadRing);
		}

		ReleaseSDLPipelinesAndShaders(device);

		for (u32 i = 0; i < device.m_Samplers.m_Slots.m_Capacity; ++i)
		{
			if (core::IsSlotInUse(device.m_Samplers.m_Slots, i))
			{
				SDL_ReleaseGPUSampler(device.m_Native, device.m_Samplers.m_Items[i].m_Native);
			}
		}

		for (u32 i = 0; i < device.m_Textures.m_Slots.m_Capacity; ++i)
		{
			if (core::IsSlotInUse(device.m_Textures.m_Slots, i))
			{
				SDL_ReleaseGPUSampler(device.m_Native, device.m_Textures.m_Items[i].m_Sampler);
				SDL_ReleaseGPUTexture(device.m_Native, device.m_Textures.m_Items[i].m_Native);
			}
		}

		for (u32 i = 0; i < device.m_Buffers.m_Slots.m_Capacity; ++i)
		{
			if (core::IsSlotInUse(device.m_Buffers.m_Slots, i))
			{
				SDL_ReleaseGPUBuffer(device.m_Native, device.m_Buffers.m_Items[i].m_Native);
			}
		}

		if (device.m_OwnsNativeDevice)
		{
			SDL_DestroyGPUDevice(device.m_Native); // an adopted device stays with its owner
		}
	}

	void DestroyDevice(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::DestroyVulkanDevice(device);
			DestroyPools(device);
			const bool ownsVideo = device.m_OwnsVideoSubsystem;
			device = render::Device{};

			if (ownsVideo)
			{
				SDL_QuitSubSystem(SDL_INIT_VIDEO);
			}

			return;
		}

		if (device.m_Native != nullptr)
		{
			ReleaseSDLDeviceObjects(device);
		}

		DestroyPools(device);
		const bool ownsVideo = device.m_OwnsVideoSubsystem;
		device = render::Device{};

		if (ownsVideo)
		{
			SDL_QuitSubSystem(SDL_INIT_VIDEO);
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
				desc.m_MipLevels > 1 ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR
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
			.type = isCube ? SDL_GPU_TEXTURETYPE_CUBE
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

	ShaderHandle CreateShaderFromBlobs(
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
			.stage = desc.m_Stage == ShaderStage::VERTEX ? SDL_GPU_SHADERSTAGE_VERTEX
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

	static void FillSDLVertexInput(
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
				.input_rate =
					desc.m_Slots[i].m_IsPerInstance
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
			return filter == SamplerFilterMode::NEAREST ? SDL_GPU_FILTER_NEAREST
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

	void QueueBufferReadback(render::Device& device, render::BufferHandle source, u32 size, std::vector<u8>* destination)
	{
		// The copy is recorded at EndFrame with this size: one past the buffer's end is an out-of-range copy command (undefined
		// on the GPU), so it is refused here, where the caller still gets a log line with the numbers.
		const render::BufferResource* resource = core::FindHandlePoolItem(device.m_Buffers, source);

		if (destination == nullptr || resource == nullptr || size == 0 || size > resource->m_Size)
		{
			CORE_LOG_ERROR
			(
				"render: readback of %u bytes refused: %s",
				size,
				resource == nullptr ? "the buffer does not exist"
					: "zero size, no destination, or the buffer is smaller"
			);

			return;
		}

		device.m_BufferReadbacks.push_back(
		{
			.m_Source = source,
			.m_Size = size,
			.m_Destination = destination,
		});
	}

	void QueueTextureReadback(render::Device& device, render::TextureHandle source, std::vector<u8>* destination)
	{
		// The level size is checked here, where the caller still gets a log line; EndFrame records one download per request.
		const render::TextureResource* resource = core::FindHandlePoolItem(device.m_Textures, source);
		const u64 levelBytes =
			resource != nullptr
			? TextureLevelBytes(resource->m_Format, resource->m_Width, resource->m_Height)
			: 0;

		// neither API copies the samples of a multisampled image to a buffer: its resolve target is read back instead
		const bool isMultisampled = resource != nullptr && resource->m_SampleCount > render::SINGLE_SAMPLE;

		if (destination == nullptr || levelBytes == 0 || levelBytes > UINT32_MAX || isMultisampled)
		{
			const char* reason = "no destination, or the level does not fit a transfer buffer";
			reason = isMultisampled ? "the texture is multisampled (read back its resolve target)" : reason;
			reason = resource == nullptr ? "the texture does not exist" : reason;
			constexpr const char* MESSAGE = "render: texture readback of %llu bytes refused: %s";
			CORE_LOG_ERROR(MESSAGE, static_cast<unsigned long long>(levelBytes), reason);

			return;
		}

		device.m_TextureReadbacks.push_back({ .m_Source = source, .m_Destination = destination });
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

	render::TextureHandle CreateAliasedTexture(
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

	// ------------------------------------------------------------------------------------------------ frame
	bool BeginFrame(render::Device& device)
	{
		PROFILE_ZONE("render::BeginFrame");
		device.m_DrawCallsThisFrame = 0;
		device.m_IndirectDrawCallsThisFrame = 0;
		device.m_DispatchesThisFrame = 0;
		device.m_DescriptorSetCacheHitsThisFrame = 0;
		device.m_DescriptorSetCacheMissesThisFrame = 0;
		++device.m_FrameNumber;
		device.m_CurrentFrameSlot = GetFrameSlotIndex(device.m_FrameNumber, device.m_FrameSlotCount);

		device.m_FrameSlots[device.m_CurrentFrameSlot].m_FrameNumber = device.m_FrameNumber;

		if (IsVulkan(device))
		{
			device.m_PendingCopies.clear();
			device.m_BytesUploadedThisFrame = 0;
			device.m_RingFlushesThisFrame = 0;
			device.m_UploadRingOffset = 0;

			return vulkan::BeginVulkanFrame(device);
		}

		device.m_CommandBuffer = SDL_AcquireGPUCommandBuffer(device.m_Native);

		if (device.m_CommandBuffer == nullptr)
		{
			CORE_LOG_ERROR("render: no command buffer: %s", SDL_GetError());

			return false;
		}

		device.m_PendingCopies.clear();
		device.m_BytesUploadedThisFrame = 0;
		device.m_RingFlushesThisFrame = 0;
		MapRing(device);

		if (device.m_UploadRingMemory == nullptr)
		{
			// No frame without the ring: give the acquired command buffer back, or it leaks (SDL keeps it as in flight).
			CORE_LOG_ERROR("render: the upload ring could not be mapped: %s", SDL_GetError());
			SDL_CancelGPUCommandBuffer(device.m_CommandBuffer);
			device.m_CommandBuffer = nullptr;

			return false;
		}

		return true;
	}

	// Records one queued copy into the open SDL copy pass; a destination with no native object is skipped.
	static void RecordSDLUploadCopy(const render::Device& device, SDL_GPUCopyPass* pass, const UploadCopy& copy)
	{
		// A destination destroyed (or never created) after its copy was queued has no native object: skip the copy, as the
		// native Vulkan backend does. SDL checks for NULL only in its debug mode, and the driver dereferences it.
		if (!core::IsNullHandle(copy.m_DestinationTexture))
		{
			SDL_GPUTexture* texture = GetNative(device, copy.m_DestinationTexture);

			if (texture == nullptr)
			{
				return;
			}

			const SDL_GPUTextureTransferInfo textureSource =
			{
				.transfer_buffer = device.m_UploadRing,
				.offset = copy.m_SourceOffset,
				// 0: the rows follow each other. A length in pixels must be a multiple of the block of a compressed format, which
				// the width of a small mip level is not.
				.pixels_per_row = 0,
				.rows_per_layer = 0,
			};

			SDL_GPUTextureRegion textureDestination = {};
			textureDestination.texture = texture;
			textureDestination.mip_level = copy.m_TextureMip;
			textureDestination.layer = copy.m_TextureLayer;
			textureDestination.y = copy.m_TextureFirstRow;
			textureDestination.w = copy.m_TextureWidth;
			textureDestination.h = copy.m_TextureHeight;
			textureDestination.d = 1;
			SDL_UploadToGPUTexture(pass, &textureSource, &textureDestination, false);

			return;
		}

		SDL_GPUBuffer* buffer = GetNative(device, copy.m_DestinationBuffer);

		if (buffer == nullptr)
		{
			return;
		}

		const SDL_GPUTransferBufferLocation source =
		{
			.transfer_buffer = device.m_UploadRing,
			.offset = copy.m_SourceOffset,
		};

		const SDL_GPUBufferRegion destination =
		{
			.buffer = buffer,
			.offset = copy.m_DestinationOffset,
			.size = copy.m_Size,
		};

		SDL_UploadToGPUBuffer(pass, &source, &destination, false);
	}

	void FlushUploads(render::Device& device)
	{
		PROFILE_ZONE("render::FlushUploads");

		if (IsVulkan(device))
		{
			vulkan::FlushVulkanUploads(device);

			return;
		}

		if (device.m_PendingCopies.empty())
		{
			return;
		}

		// A copy pass cannot start inside a render or compute pass: uploads are flushed between passes.
		if (HasOpenSDLPass(device))
		{
			CORE_LOG_ERROR("render: uploads cannot be flushed while a render or compute pass is open");

			return;
		}

		UnmapRing(device);
		SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_CommandBuffer);

		for (const UploadCopy& copy : device.m_PendingCopies)
		{
			RecordSDLUploadCopy(device, pass, copy);
		}

		SDL_EndGPUCopyPass(pass);
		device.m_PendingCopies.clear();
		++device.m_RingFlushesThisFrame;
		MapRing(device);
	}

} // namespace render

namespace
{
	// The ring is full. SDL GPU: run the pending copies; MapRing cycles to fresh memory. Vulkan: the recorded copies still read
	// the ring, so the frame so far is submitted and waited for before the ring starts over. Never inside a render or compute
	// pass: the copies would land inside it (SDL cannot open a copy pass there; Vulkan cannot copy inside dynamic rendering).
	bool RecycleUploadRing(render::Device& device)
	{
		if (IsVulkan(device))
		{
			return render::vulkan::RecycleVulkanUploadRing(device);
		}

		if (render::HasOpenSDLPass(device))
		{
			CORE_LOG_ERROR("render: upload ring cannot be recycled inside a render or compute pass");

			return false;
		}

		FlushUploads(device);

		return device.m_UploadRingMemory != nullptr;
	}

	// `size` bytes of the ring, aligned, recycling it when they do not fit after what is already there. nullptr when `size` is
	// larger than the whole ring or the recycle failed.
	u8* ReserveRing(render::Device& device, u32 size, u32& start)
	{
		if (size > render::UPLOAD_RING_BYTES || device.m_UploadRingMemory == nullptr)
		{
			return nullptr;
		}

		start = (device.m_UploadRingOffset + render::UPLOAD_ALIGNMENT - 1) & ~(render::UPLOAD_ALIGNMENT - 1);

		if (static_cast<u64>(start) + size > render::UPLOAD_RING_BYTES)
		{
			if (!RecycleUploadRing(device)) // the ring starts over
			{
				return nullptr;
			}
			start = 0;
		}

		device.m_UploadRingOffset = start + size;
		device.m_BytesUploadedThisFrame += size;

		return device.m_UploadRingMemory + start;
	}

	// Where the bands of one texture level go.
	struct TextureUploadTarget
	{
		render::TextureHandle m_Destination;
		u32 m_Width = 0;
		u32 m_Mip = 0;
		u32 m_Layer = 0;
	};

	// Copies each band of `pixels` into the upload ring and queues its copy; false when the ring has no room for a band.
	bool QueueTextureUploadRegions(
		render::Device& device,
		const TextureUploadTarget& target,
		const void* pixels,
		const std::vector<render::TextureUploadRegion>& regions
	)
	{
		for (const render::TextureUploadRegion& region : regions)
		{
			u32 start = 0;
			u8* ringBytes = ReserveRing(device, region.m_Bytes, start);

			if (ringBytes == nullptr)
			{
				return false;
			}

			std::memcpy(ringBytes, static_cast<const u8*>(pixels) + region.m_SourceOffset, region.m_Bytes);

			render::UploadCopy copy;
			copy.m_SourceOffset = start;
			copy.m_Size = region.m_Bytes;
			copy.m_DestinationTexture = target.m_Destination;
			copy.m_TextureWidth = target.m_Width;
			copy.m_TextureHeight = region.m_RowCount;
			copy.m_TextureFirstRow = region.m_FirstRow;
			copy.m_TextureMip = target.m_Mip;
			copy.m_TextureLayer = target.m_Layer;
			device.m_PendingCopies.push_back(copy);
		}

		return true;
	}
} // namespace

namespace render
{

	void* BeginUploadToBuffer(render::Device& device, render::BufferHandle destination, u32 offset, u32 size)
	{
		// offset + size in u64 (two u32 values can wrap) against the buffer's own size: the copy is recorded later, so a bad range
		// would otherwise only show up as a GPU fault or a write into a neighbouring allocation.
		const render::BufferResource* resource = core::FindHandlePoolItem(device.m_Buffers, destination);

		if (resource == nullptr || static_cast<u64>(offset) + size > resource->m_Size)
		{
			CORE_LOG_ERROR
			(
				"render: upload of %u bytes at offset %u refused: %s",
				size,
				offset,
				resource == nullptr ? "the buffer does not exist"
					: "it is past the end of the buffer"
			);

			return nullptr;
		}

		u32 start = 0;
		u8* target = ReserveRing(device, size, start);

		if (target == nullptr)
		{
			return nullptr;
		}

		UploadCopy copy;
		copy.m_SourceOffset = start;
		copy.m_DestinationBuffer = destination;
		copy.m_DestinationOffset = offset;
		copy.m_Size = size;
		device.m_PendingCopies.push_back(copy);

		return target;
	}

	bool UploadToTexture(render::Device& device, render::TextureHandle destination, const u8* rgba, u32 width, u32 height)
	{
		const u64 bytes = TextureLevelBytes(render::TextureFormat::RGBA8, width, height);

		if (bytes > UINT32_MAX)
		{
			return false;
		}

		return UploadToTextureLevel(device, destination, rgba, static_cast<u32>(bytes), width, height, 0, 0);
	}

	bool UploadToTextureLevel(
		render::Device& device,
		render::TextureHandle destination,
		const void* pixels,
		u32 bytes,
		u32 width,
		u32 height,
		u32 mip,
		u32 layer
	)
	{
		const render::TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, destination);

		const bool isVulkan = IsVulkan(device);
		const bool hasOpenPass = HasOpenSDLPass(device);
		const bool isPassOpenOnSDL = !isVulkan && hasOpenPass; // an SDL copy pass cannot nest

		if (texture == nullptr || pixels == nullptr || isPassOpenOnSDL)
		{
			return false;
		}

		// A buffer-to-image copy needs a single-sample destination, and a multisampled texture has no transfer usage either:
		// refused before any upload memory is reserved.
		if (texture->m_SampleCount > render::SINGLE_SAMPLE)
		{
			constexpr const char* MESSAGE = "render: upload refused: the texture has %u samples (uploads need one)";
			CORE_LOG_ERROR(MESSAGE, texture->m_SampleCount);

			return false;
		}

		// The copy is recorded later: a level the texture does not have would only show up as a GPU fault.
		const u32 layerCount = texture->m_Type == TextureType::TEXTURE_CUBE ? CUBE_FACE_COUNT : 1u;

		const bool hasLevelAndLayer = mip < texture->m_MipLevels && layer < layerCount;

		// The level size is read only for a level the texture has: a shift by mip is undefined beyond the width of the type.
		const u32 levelWidth = hasLevelAndLayer ? std::max(1u, texture->m_Width >> mip) : 0u;
		const u32 levelHeight = hasLevelAndLayer ? std::max(1u, texture->m_Height >> mip) : 0u;

		if (!hasLevelAndLayer || width != levelWidth || height != levelHeight)
		{
			CORE_LOG_ERROR
			(
				"render: upload of %ux%u to mip %u, layer %u refused: the texture is %ux%u, mips %u, layers %u",
				width,
				height,
				mip,
				layer,
				texture->m_Width,
				texture->m_Height,
				texture->m_MipLevels,
				layerCount
			);

			return false;
		}

		const u64 levelBytes = TextureLevelBytes(texture->m_Format, width, height);

		if (levelBytes == 0 || bytes < levelBytes)
		{
			CORE_LOG_ERROR
			(
				"render: upload of %ux%u mip %u: %u bytes given, the level needs %llu",
				width,
				height,
				mip,
				bytes,
				static_cast<unsigned long long>(levelBytes)
			);

			return false;
		}

		// One band when the level fits the ring; a 4096x4096 RGBA8 level (64 MiB) goes in two through the 32 MiB ring.
		std::vector<TextureUploadRegion> regions;
		PlanTextureUploadRegions(width, height, texture->m_Format, render::UPLOAD_RING_BYTES, regions);

		if (regions.empty())
		{
			CORE_LOG_ERROR("render: one block row of a %ux%u level does not fit the upload ring", width, height);

			return false;
		}

		const TextureUploadTarget target =
		{
			.m_Destination = destination,
			.m_Width = width,
			.m_Mip = mip,
			.m_Layer = layer,
		};

		return QueueTextureUploadRegions(device, target, pixels, regions);
	}

	bool UploadToBuffer(render::Device& device, render::BufferHandle destination, u32 offset, const void* data, u32 size)
	{
		if (size > 0 && data == nullptr)
		{
			return false;
		}

		u32 done = 0;

		while (done < size)
		{
			const u32 chunk = std::min(size - done, render::UPLOAD_RING_BYTES);
			void* target = BeginUploadToBuffer(device, destination, offset + done, chunk);

			if (target == nullptr)
			{
				return false;
			}

			std::memcpy(target, static_cast<const u8*>(data) + done, chunk);
			done += chunk;
		}

		return true;
	}

} // namespace render

namespace
{
	// Creates the download transfer buffer of a texture readback; nullptr for zero bytes (no buffer asked for) or a failure.
	SDL_GPUTransferBuffer* CreateReadbackTransferBuffer(const render::Device& device, u32 bytes)
	{
		if (bytes == 0)
		{
			return nullptr;
		}

		const SDL_GPUTransferBufferCreateInfo info =
		{
			.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
			.size = bytes,
			.props = 0,
		};

		SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(device.m_Native, &info);

		if (transfer == nullptr)
		{
			// SDL checks its arguments for NULL only in debug builds: the copy is skipped, not recorded with a null object.
			CORE_LOG_ERROR("render: the readback transfer buffer of %u bytes failed: %s", bytes, SDL_GetError());
		}

		return transfer;
	}
} // namespace

namespace render
{

	u32 RecordTextureReadback(Device& device, TextureHandle source)
	{
		const TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, source);
		const u64 bytes = texture != nullptr ? TextureLevelBytes(texture->m_Format, texture->m_Width, texture->m_Height) : 0;
		const size_t requestCount = device.m_TextureReadbacks.size();

		if (texture == nullptr || texture->m_SampleCount != SINGLE_SAMPLE || bytes == 0 || bytes > UINT32_MAX ||
			requestCount >= INVALID_TEXTURE_READBACK)
		{
			return INVALID_TEXTURE_READBACK;
		}

		TextureReadback request = { .m_Source = source, .m_Size = static_cast<u32>(bytes) };

		if (IsVulkan(device))
		{
			if (device.m_Vulkan == nullptr)
			{
				return INVALID_TEXTURE_READBACK;
			}

			const bool isRecorded = vulkan::RecordVulkanTextureReadback(device, request);

			if (!isRecorded)
			{
				return INVALID_TEXTURE_READBACK;
			}
		}
		else
		{
			const bool hasOpenPass = HasOpenSDLPass(device);

			if (device.m_CommandBuffer == nullptr || hasOpenPass)
			{
				return INVALID_TEXTURE_READBACK;
			}

			FlushUploads(device);
			SDL_GPUTransferBuffer* transfer = CreateReadbackTransferBuffer(device, request.m_Size);

			if (transfer == nullptr)
			{
				return INVALID_TEXTURE_READBACK;
			}

			SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_CommandBuffer);
			SDL_GPUTextureRegion region = {};
			region.texture = texture->m_Native;
			region.w = texture->m_Width;
			region.h = texture->m_Height;
			region.d = 1;
			const SDL_GPUTextureTransferInfo target =
			{
				.transfer_buffer = transfer,
				.pixels_per_row = texture->m_Width,
				.rows_per_layer = texture->m_Height,
			};

			SDL_DownloadFromGPUTexture(pass, &region, &target);
			SDL_EndGPUCopyPass(pass);
			request.m_StagingBuffer = reinterpret_cast<u64>(transfer);
		}

		const u32 requestIndex = static_cast<u32>(device.m_TextureReadbacks.size());
		device.m_TextureReadbacks.push_back(request);

		return requestIndex;
	}

	bool SetTextureReadbackDestination(Device& device, u32 requestIndex, std::vector<u8>& destination)
	{
		const size_t requestCount = device.m_TextureReadbacks.size();

		if (requestIndex >= requestCount || device.m_TextureReadbacks[requestIndex].m_StagingBuffer == 0)
		{
			return false;
		}

		destination.clear();
		device.m_TextureReadbacks[requestIndex].m_Destination = &destination;

		return true;
	}

	// Records one download per queued texture readback in one copy pass. A slot stays (nullptr) for a skipped request so
	// index i still matches m_TextureReadbacks[i].
	static void RecordTextureDownloads(
		render::Device& device,
		std::vector<SDL_GPUTransferBuffer*>& textureDownloads,
		std::vector<u32>& textureDownloadBytes,
		bool& areReadbacksComplete
	)
	{
		const bool hasOpenPass = HasOpenSDLPass(device);

		if (hasOpenPass)
		{
			CORE_LOG_ERROR("render: texture readback refused while a render or compute pass is open");
			areReadbacksComplete = false;
		}

		SDL_GPUCopyPass* pass = hasOpenPass ? nullptr : SDL_BeginGPUCopyPass(device.m_CommandBuffer);

		for (const TextureReadback& readback : device.m_TextureReadbacks)
		{
			if (readback.m_StagingBuffer != 0)
			{
				textureDownloads.push_back(reinterpret_cast<SDL_GPUTransferBuffer*>(readback.m_StagingBuffer));
				textureDownloadBytes.push_back(readback.m_Size);
				continue;
			}

			if (pass == nullptr)
			{
				textureDownloads.push_back(nullptr);
				textureDownloadBytes.push_back(0);
				continue;
			}

			// A texture destroyed since the request is skipped; the size fit in u32 when it was queued (QueueTextureReadback).
			const render::TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, readback.m_Source);

			const u32 bytes = texture != nullptr
				? static_cast<u32>(TextureLevelBytes(texture->m_Format, texture->m_Width, texture->m_Height))
				: 0;
			SDL_GPUTransferBuffer* transfer = CreateReadbackTransferBuffer(device, bytes);

			textureDownloads.push_back(transfer);
			textureDownloadBytes.push_back(bytes);

			if (transfer == nullptr)
			{
				areReadbacksComplete = false; // the source is gone, or no transfer buffer
				continue;
			}

			SDL_GPUTextureRegion region = {};
			region.texture = texture->m_Native;
			region.w = texture->m_Width;
			region.h = texture->m_Height;
			region.d = 1;
			const SDL_GPUTextureTransferInfo destination =
			{
				.transfer_buffer = transfer,
				.offset = 0,
				.pixels_per_row = texture->m_Width,
				.rows_per_layer = texture->m_Height,
			};

			SDL_DownloadFromGPUTexture(pass, &region, &destination);
		}

		if (pass != nullptr)
		{
			SDL_EndGPUCopyPass(pass);
		}
	}

	// Records one download per queued buffer readback in one copy pass.
	static void RecordBufferDownloads(
		render::Device& device,
		std::vector<SDL_GPUTransferBuffer*>& bufferDownloads,
		bool& areReadbacksComplete
	)
	{
		if (HasOpenSDLPass(device))
		{
			CORE_LOG_ERROR("render: buffer readback refused while a render or compute pass is open");
			areReadbacksComplete = false;

			return;
		}

		SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(device.m_CommandBuffer);

		for (const BufferReadback& readback : device.m_BufferReadbacks)
		{
			const SDL_GPUTransferBufferCreateInfo info =
			{
				.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
				.size = readback.m_Size,
				.props = 0,
			};

			// Same skip rules as native Vulkan (VulkanCommands.cpp): a source destroyed since the request, an empty size or a
			// transfer buffer that failed record nothing. The slot stays (nullptr) so index i still matches the request.
			SDL_GPUBuffer* sourceNative = GetNative(device, readback.m_Source);
			SDL_GPUTransferBuffer* transfer =
				sourceNative != nullptr && readback.m_Size != 0
				? SDL_CreateGPUTransferBuffer(device.m_Native, &info)
				: nullptr;
			bufferDownloads.push_back(transfer);

			if (transfer == nullptr)
			{
				CORE_LOG_ERROR("render: a buffer readback of %u bytes was skipped", readback.m_Size);

				// nothing was asked for
				areReadbacksComplete = areReadbacksComplete && readback.m_Size == 0;
				continue;
			}

			const SDL_GPUBufferRegion source =
			{
				.buffer = sourceNative,
				.offset = 0,
				.size = readback.m_Size,
			};

			const SDL_GPUTransferBufferLocation destination = { .transfer_buffer = transfer,
				.offset = 0 };

			SDL_DownloadFromGPUBuffer(pass, &source, &destination);
		}

		SDL_EndGPUCopyPass(pass);
	}

	// Submits the command buffer and waits for its fence; true when the frame ran.
	static bool SubmitAndWaitForFrame(render::Device& device)
	{
		SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(device.m_CommandBuffer);
		device.m_CommandBuffer = nullptr;
		bool isSubmitted = fence != nullptr;

		if (isSubmitted)
		{
			const u64 waitStart = profile::CurrentTimeMicroseconds();
			isSubmitted = SDL_WaitForGPUFences(device.m_Native, true, &fence, 1);
			device.m_GpuWaitMilliseconds += static_cast<double>(profile::CurrentTimeMicroseconds() - waitStart) * 0.001;
			SDL_ReleaseGPUFence(device.m_Native, fence);
		}

		if (isSubmitted)
		{
			device.m_CompletedFrameNumber = device.m_FrameNumber;
		}

		return isSubmitted;
	}

	// Maps a finished download transfer buffer and copies byteCount bytes into the caller's vector; logs and clears the
	// completeness flag when the mapping fails. what names the readback type in the log line.
	static void CopyOutDownload(
		render::Device& device,
		SDL_GPUTransferBuffer* transfer,
		std::vector<u8>& destination,
		u32 byteCount,
		const char* what,
		bool& areReadbacksComplete
	)
	{
		const void* mapped = SDL_MapGPUTransferBuffer(device.m_Native, transfer, false);

		if (mapped == nullptr)
		{
			CORE_LOG_ERROR("render: a %s readback could not be mapped: %s", what, SDL_GetError());

			areReadbacksComplete = false;

			return;
		}

		destination.assign(static_cast<const u8*>(mapped), static_cast<const u8*>(mapped) + byteCount);
		SDL_UnmapGPUTransferBuffer(device.m_Native, transfer);
	}

	static void DeliverBufferDownloads(
		render::Device& device,
		const std::vector<SDL_GPUTransferBuffer*>& bufferDownloads,
		bool isSubmitted,
		bool& areReadbacksComplete
	)
	{
		for (size_t i = 0; i < bufferDownloads.size(); ++i)
		{
			const BufferReadback& readback = device.m_BufferReadbacks[i];

			if (bufferDownloads[i] == nullptr)
			{
				continue; // skipped above
			}

			if (isSubmitted && readback.m_Destination != nullptr)
			{
				CopyOutDownload
				(
					device,
					bufferDownloads[i],
					*readback.m_Destination,
					readback.m_Size,
					"buffer",
					areReadbacksComplete
				);
			}

			SDL_ReleaseGPUTransferBuffer(device.m_Native, bufferDownloads[i]);
		}
	}

	static void DeliverTextureDownloads(
		render::Device& device,
		const std::vector<SDL_GPUTransferBuffer*>& textureDownloads,
		const std::vector<u32>& textureDownloadBytes,
		bool isSubmitted,
		bool& areReadbacksComplete
	)
	{
		for (size_t i = 0; i < textureDownloads.size(); ++i)
		{
			if (textureDownloads[i] == nullptr)
			{
				continue; // skipped above
			}

			if (isSubmitted && device.m_TextureReadbacks[i].m_Destination != nullptr)
			{
				CopyOutDownload
				(
					device,
					textureDownloads[i],
					*device.m_TextureReadbacks[i].m_Destination,
					textureDownloadBytes[i],
					"texture",
					areReadbacksComplete
				);
			}

			SDL_ReleaseGPUTransferBuffer(device.m_Native, textureDownloads[i]);
		}
	}

	bool EndFrame(render::Device& device, render::TextureHandle readTexture, std::vector<u8>* colorReadback)
	{
		PROFILE_ZONE("render::EndFrame");
		FlushUploads(device);
		// The caller's own readback joins the queue; an absent texture is no request (callers pass a null handle for "none").
		bool isOwnReadbackRefused = false;

		const bool hasReadTexture = !core::IsNullHandle(readTexture);

		if (colorReadback != nullptr && hasReadTexture)
		{
			const size_t queuedCount = device.m_TextureReadbacks.size();
			QueueTextureReadback(device, readTexture, colorReadback);
			isOwnReadbackRefused = device.m_TextureReadbacks.size() == queuedCount;

			if (isOwnReadbackRefused)
			{
				colorReadback->clear();
			}
		}

		// A request that cannot be delivered leaves its destination empty, not holding the bytes of an earlier frame.
		for (const BufferReadback& readback : device.m_BufferReadbacks)
		{
			if (readback.m_Destination != nullptr)
			{
				readback.m_Destination->clear();
			}
		}

		for (const TextureReadback& readback : device.m_TextureReadbacks)
		{
			if (readback.m_Destination != nullptr)
			{
				readback.m_Destination->clear();
			}
		}

		if (IsVulkan(device))
		{
			const bool isFrameComplete = vulkan::EndVulkanFrame(device);

			return isFrameComplete && !isOwnReadbackRefused;
		}

		UnmapRing(device);
		// every queued readback was recorded, mapped and copied out
		bool areReadbacksComplete = true;
		// Queued texture readbacks: one download transfer buffer each, copied in one copy pass after every pass of the frame.
		std::vector<SDL_GPUTransferBuffer*>& textureDownloads = device.m_TextureDownloads;
		std::vector<u32>& textureDownloadBytes = device.m_TextureDownloadBytes;
		textureDownloads.clear();
		textureDownloadBytes.clear();

		if (!device.m_TextureReadbacks.empty())
		{
			RecordTextureDownloads(device, textureDownloads, textureDownloadBytes, areReadbacksComplete);
		}

		// Queued buffer readbacks: one download transfer buffer each, copied in one copy pass.
		std::vector<SDL_GPUTransferBuffer*>& bufferDownloads = device.m_BufferDownloads;
		bufferDownloads.clear();

		if (!device.m_BufferReadbacks.empty())
		{
			RecordBufferDownloads(device, bufferDownloads, areReadbacksComplete);
		}

		const bool isSubmitted = SubmitAndWaitForFrame(device);
		DeliverBufferDownloads(device, bufferDownloads, isSubmitted, areReadbacksComplete);
		device.m_BufferReadbacks.clear();
		DeliverTextureDownloads(device, textureDownloads, textureDownloadBytes, isSubmitted, areReadbacksComplete);

		device.m_TextureReadbacks.clear();

		if (!isSubmitted)
		{
			CORE_LOG_ERROR("render: frame submit failed: %s", SDL_GetError());
		}

		return isSubmitted && areReadbacksComplete && !isOwnReadbackRefused;
	}

	// ------------------------------------------------------------------------------------------------ commands
} // namespace render

namespace
{
	SDL_GPULoadOp ToSDL(render::LoadOp op)
	{
		switch (op)
		{
			case render::LoadOp::LOAD: return SDL_GPU_LOADOP_LOAD;
			case render::LoadOp::CLEAR: return SDL_GPU_LOADOP_CLEAR;
			case render::LoadOp::DONT_CARE: return SDL_GPU_LOADOP_DONT_CARE;
		}

		return SDL_GPU_LOADOP_DONT_CARE;
	}

	SDL_GPUStoreOp ToSDL(render::StoreOp op)
	{
		return op == render::StoreOp::STORE ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE;
	}

	// A colour attachment with a resolve texture resolves at the end of the pass, and keeps its samples only when it stores.
	SDL_GPUStoreOp ToSDLStoreOp(const render::ColorAttachment& attachment)
	{
		if (core::IsNullHandle(attachment.m_ResolveTexture))
		{
			return ToSDL(attachment.m_StoreOp);
		}

		return attachment.m_StoreOp == render::StoreOp::STORE ? SDL_GPU_STOREOP_RESOLVE_AND_STORE : SDL_GPU_STOREOP_RESOLVE;
	}

	void GatherNativeBuffers(
		const render::Device& device,
		const render::BufferHandle* buffers,
		u32 count,
		SDL_GPUBuffer** natives
	)
	{
		for (u32 i = 0; i < count; ++i)
		{
			natives[i] = GetNative(device, buffers[i]);
		}
	}

	// Each texture with its own sampler (TextureResource::m_Sampler).
	void GatherNativeTextures(
		const render::Device& device,
		const render::TextureHandle* textures,
		u32 count,
		SDL_GPUTextureSamplerBinding* bindings
	)
	{
		for (u32 i = 0; i < count; ++i)
		{
			const render::TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, textures[i]);

			bindings[i].texture = texture != nullptr ? texture->m_Native : nullptr;
			bindings[i].sampler = texture != nullptr ? texture->m_Sampler : nullptr;
		}
	}
} // namespace

namespace render
{

	bool BeginRenderPass(render::Device& device, const RenderPassDesc& desc)
	{
		if (desc.m_ColorCount > MAX_COLOR_ATTACHMENTS)
		{
			CORE_LOG_ERROR
			(
				"render: a render pass with %u colour attachments is refused; the limit is %u",
				desc.m_ColorCount,
				MAX_COLOR_ATTACHMENTS
			);

			return false;
		}

		if (!AreResolvesValid(device, desc))
		{
			return false;
		}

		device.m_IsRenderPassLabelled = desc.m_DebugName != nullptr && desc.m_DebugName[0] != 0;

		if (IsVulkan(device))
		{
			return vulkan::BeginVulkanRenderPass(device, desc);
		}

		SDL_GPUColorTargetInfo colors[MAX_COLOR_ATTACHMENTS] = {};

		for (u32 c = 0; c < desc.m_ColorCount && c < MAX_COLOR_ATTACHMENTS; ++c)
		{
			const ColorAttachment& attachment = desc.m_Colors[c];
			colors[c].texture = GetNative(device, attachment.m_Texture);
			colors[c].clear_color =
			{
				.r = attachment.m_ClearColor[0],
				.g = attachment.m_ClearColor[1],
				.b = attachment.m_ClearColor[2],
				.a = attachment.m_ClearColor[3],
			};

			colors[c].load_op = ToSDL(attachment.m_LoadOp);
			colors[c].store_op = ToSDLStoreOp(attachment);
			colors[c].resolve_texture = GetNative(device, attachment.m_ResolveTexture);
		}

		SDL_GPUDepthStencilTargetInfo depth = {};

		if (desc.m_HasDepth)
		{
			depth.texture = GetNative(device, desc.m_Depth.m_Texture);
			depth.clear_depth = desc.m_Depth.m_ClearDepth;
			depth.load_op = ToSDL(desc.m_Depth.m_LoadOp);
			depth.store_op = ToSDL(desc.m_Depth.m_StoreOp);
		}

		PushDebugGroup(device, desc.m_DebugName);
		device.m_RenderPass =
			SDL_BeginGPURenderPass(device.m_CommandBuffer, colors, desc.m_ColorCount, desc.m_HasDepth ? &depth : nullptr);

		if (device.m_RenderPass == nullptr)
		{
			CORE_LOG_ERROR("render: render pass '%s' failed: %s", desc.m_DebugName, SDL_GetError());

			if (device.m_IsRenderPassLabelled)
			{
				PopDebugGroup(device);
			}

			return false;
		}

		return true;
	}

	void EndRenderPass(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::EndVulkanRenderPass(device);

			return;
		}

		if (device.m_RenderPass != nullptr)
		{
			SDL_EndGPURenderPass(device.m_RenderPass);
			device.m_RenderPass = nullptr;

			if (device.m_IsRenderPassLabelled)
			{
				PopDebugGroup(device);
			}
		}
	}

	void BindGraphicsPipeline(render::Device& device, render::GraphicsPipelineHandle pipeline)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanGraphicsPipeline(device, pipeline);

			return;
		}

		SDL_BindGPUGraphicsPipeline(device.m_RenderPass, GetNative(device, pipeline));
	}

	void BindVertexBuffers(
		render::Device& device,
		u32 firstSlot,
		const render::BufferHandle* buffers,
		u32 count,
		const u32* byteOffsets
	)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanVertexBuffers(device, firstSlot, buffers, count, byteOffsets);

			return;
		}

		// At most MAX_VERTEX_SLOTS bindings: the array has that many, and SDL reads `boundCount` entries of it.
		const u32 boundCount = std::min(count, MAX_VERTEX_SLOTS);
		SDL_GPUBufferBinding bindings[MAX_VERTEX_SLOTS] = {};

		for (u32 i = 0; i < boundCount; ++i)
		{
			const u32 offset = byteOffsets != nullptr ? byteOffsets[i] : 0u;
			bindings[i] = { .buffer = GetNative(device, buffers[i]), .offset = offset };
		}

		SDL_BindGPUVertexBuffers(device.m_RenderPass, firstSlot, bindings, boundCount);
	}

	void BindIndexBuffer(render::Device& device, render::BufferHandle buffer, IndexType indexType)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanIndexBuffer(device, buffer, indexType);

			return;
		}

		const SDL_GPUBufferBinding binding = { .buffer = GetNative(device, buffer), .offset = 0 };
		const SDL_GPUIndexElementSize elementSize =
			indexType == IndexType::UINT16
			? SDL_GPU_INDEXELEMENTSIZE_16BIT
			: SDL_GPU_INDEXELEMENTSIZE_32BIT;
		SDL_BindGPUIndexBuffer(device.m_RenderPass, &binding, elementSize);
	}

	void BindVertexStorageBuffers(render::Device& device, u32 firstSlot, const render::BufferHandle* buffers, u32 count)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanStorageBuffers(device, vulkan::STAGE_VERTEX, firstSlot, buffers, count);

			return;
		}

		SDL_GPUBuffer* natives[MAX_BOUND_STORAGE_BUFFERS] = {};
		const u32 bound = std::min(count, MAX_BOUND_STORAGE_BUFFERS);
		GatherNativeBuffers(device, buffers, bound, natives);
		SDL_BindGPUVertexStorageBuffers(device.m_RenderPass, firstSlot, natives, bound);
	}

	void BindFragmentStorageBuffers(render::Device& device, u32 firstSlot, const render::BufferHandle* buffers, u32 count)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanStorageBuffers(device, vulkan::STAGE_FRAGMENT, firstSlot, buffers, count);

			return;
		}

		SDL_GPUBuffer* natives[MAX_BOUND_STORAGE_BUFFERS] = {};
		const u32 bound = std::min(count, MAX_BOUND_STORAGE_BUFFERS);
		GatherNativeBuffers(device, buffers, bound, natives);
		SDL_BindGPUFragmentStorageBuffers(device.m_RenderPass, firstSlot, natives, bound);
	}

	void BindFragmentTextures(render::Device& device, u32 firstSlot, const render::TextureHandle* textures, u32 count)
	{
		BindFragmentTextures(device, firstSlot, textures, nullptr, count);
	}

	void BindFragmentTextures(
		render::Device& device,
		u32 firstSlot,
		const render::TextureHandle* textures,
		const SamplerHandle* samplers,
		u32 count
	)
	{
		if (!AreTexturesSampleable(device, textures, count))
		{
			return;
		}

		if (IsVulkan(device))
		{
			vulkan::BindVulkanTextures(device, vulkan::STAGE_FRAGMENT, firstSlot, textures, samplers, count);

			return;
		}

		SDL_GPUTextureSamplerBinding bindings[MAX_BOUND_TEXTURES] = {};
		const u32 bound = std::min(count, MAX_BOUND_TEXTURES);
		GatherNativeTextures(device, textures, bound, bindings);

		for (u32 i = 0; i < bound && samplers != nullptr; ++i)
		{
			if (const render::SamplerResource* sampler = core::FindHandlePoolItem(device.m_Samplers, samplers[i]))
			{
				bindings[i].sampler = sampler->m_Native;
			}
		}

		SDL_BindGPUFragmentSamplers(device.m_RenderPass, firstSlot, bindings, bound);
	}

	void PushVertexUniforms(render::Device& device, u32 slot, const void* data, u32 size)
	{
		if (IsVulkan(device))
		{
			vulkan::PushVulkanUniforms(device, vulkan::STAGE_VERTEX, slot, data, size);

			return;
		}

		SDL_PushGPUVertexUniformData(device.m_CommandBuffer, slot, data, size);
	}

	void PushFragmentUniforms(render::Device& device, u32 slot, const void* data, u32 size)
	{
		if (IsVulkan(device))
		{
			vulkan::PushVulkanUniforms(device, vulkan::STAGE_FRAGMENT, slot, data, size);

			return;
		}

		SDL_PushGPUFragmentUniformData(device.m_CommandBuffer, slot, data, size);
	}

	void PushComputeUniforms(render::Device& device, u32 slot, const void* data, u32 size)
	{
		if (IsVulkan(device))
		{
			vulkan::PushVulkanUniforms(device, vulkan::STAGE_COMPUTE, slot, data, size);

			return;
		}

		SDL_PushGPUComputeUniformData(device.m_CommandBuffer, slot, data, size);
	}

	void PushConstants(render::Device& device, const void* data, u32 size)
	{
		if (IsVulkan(device))
		{
			vulkan::PushVulkanConstants(device, data, size);

			return;
		}

		CORE_LOG_ERROR("render: push constants need native Vulkan with the bindless tier");
	}

	void Draw(render::Device& device, u32 vertexCount, u32 instanceCount, u32 firstVertex, u32 firstInstance)
	{
		if (IsVulkan(device))
		{
			const bool isRecorded = vulkan::VulkanDraw(device, vertexCount, instanceCount, firstVertex, firstInstance);

			device.m_DrawCallsThisFrame += isRecorded ? 1u : 0u;

			return;
		}

		++device.m_DrawCallsThisFrame;
		SDL_DrawGPUPrimitives(device.m_RenderPass, vertexCount, instanceCount, firstVertex, firstInstance);
	}

	void DrawIndexed(
		render::Device& device,
		u32 indexCount,
		u32 instanceCount,
		u32 firstIndex,
		i32 vertexOffset,
		u32 firstInstance
	)
	{
		if (IsVulkan(device))
		{
			const bool isRecorded =
				vulkan::VulkanDrawIndexed(device, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);

			device.m_DrawCallsThisFrame += isRecorded ? 1u : 0u;

			return;
		}

		++device.m_DrawCallsThisFrame;
		SDL_DrawGPUIndexedPrimitives(device.m_RenderPass, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
	}

	// SDL GPU: `drawCount` consecutive commands in calls of at most Capabilities::m_MaxDrawIndirectCount draws. SDL reports no
	// limit, so only DeviceDesc::m_MaxDrawIndirectCount splits them here (the Mali-G78 path tested on any GPU); on a Vulkan
	// device without multiDrawIndirect SDL's own backend issues one draw per call (SDL_gpu_vulkan.c,
	// supportsMultiDrawIndirect).
	static void DrawSDLIndirectInCalls(render::Device& device, render::BufferHandle arguments, u32 offset, u32 drawCount)
	{
		const u64 drawsPerCall = std::max(device.m_Capabilities.m_MaxDrawIndirectCount, 1u);
		SDL_GPUBuffer* buffer = GetNative(device, arguments);

		for (u64 first = 0; first < drawCount; first += drawsPerCall)
		{
			SDL_DrawGPUIndexedPrimitivesIndirect
			(
				device.m_RenderPass,
				buffer,
				static_cast<u32>(offset + first * sizeof(SDL_GPUIndexedIndirectDrawCommand)),
				static_cast<u32>(std::min<u64>(drawsPerCall, drawCount - first))
			);

			++device.m_IndirectDrawCallsThisFrame;
		}
	}

	void DrawIndexedIndirect(render::Device& device, render::BufferHandle arguments, u32 offset, u32 drawCount)
	{
		if (IsVulkan(device))
		{
			const bool isRecorded = vulkan::VulkanDrawIndexedIndirect(device, arguments, offset, drawCount);

			device.m_DrawCallsThisFrame += isRecorded ? 1u : 0u;

			return;
		}

		++device.m_DrawCallsThisFrame;
		DrawSDLIndirectInCalls(device, arguments, offset, drawCount);
	}

	void DrawIndexedIndirectCount(
		render::Device& device,
		render::BufferHandle arguments,
		u32 offset,
		render::BufferHandle countBuffer,
		u32 countOffset,
		u32 maxDrawCount
	)
	{
		if (IsVulkan(device))
		{
			const bool isRecorded =
				vulkan::VulkanDrawIndexedIndirectCount(device, arguments, offset, countBuffer, countOffset, maxDrawCount);

			device.m_DrawCallsThisFrame += isRecorded ? 1u : 0u;

			return;
		}

		++device.m_DrawCallsThisFrame;
		// SDL GPU has no count buffer: the worst case is drawn, unused commands carry zero instances.
		DrawSDLIndirectInCalls(device, arguments, offset, maxDrawCount);
	}

	bool BeginComputePass(
		render::Device& device,
		const render::TextureHandle* readWriteTextures,
		u32 readWriteTextureCount,
		const render::BufferHandle* readWriteBuffers,
		u32 readWriteBufferCount
	)
	{
		if (IsVulkan(device))
		{
			return vulkan::BeginVulkanComputePass
			(
				device,
				readWriteTextures,
				readWriteTextureCount,
				readWriteBuffers,
				readWriteBufferCount
			);
		}

		SDL_GPUStorageTextureReadWriteBinding textureBindings[MAX_BOUND_STORAGE_TEXTURES] = {};
		const u32 boundTextures = std::min(readWriteTextureCount, MAX_BOUND_STORAGE_TEXTURES);

		for (u32 i = 0; i < boundTextures; ++i)
		{
			const render::TextureResource* texture = core::FindHandlePoolItem(device.m_Textures, readWriteTextures[i]);

			textureBindings[i].texture = texture != nullptr ? texture->m_Native : nullptr;
		}

		SDL_GPUStorageBufferReadWriteBinding bufferBindings[MAX_BOUND_STORAGE_BUFFERS] = {};
		const u32 boundBuffers = std::min(readWriteBufferCount, MAX_BOUND_STORAGE_BUFFERS);

		for (u32 i = 0; i < boundBuffers; ++i)
		{
			bufferBindings[i].buffer = GetNative(device, readWriteBuffers[i]);
		}

		device.m_ComputePass = SDL_BeginGPUComputePass
		(
			device.m_CommandBuffer,
			boundTextures > 0 ? textureBindings : nullptr,
			boundTextures,
			boundBuffers > 0 ? bufferBindings : nullptr,
			boundBuffers
		);

		if (device.m_ComputePass == nullptr)
		{
			CORE_LOG_ERROR("render: compute pass failed: %s", SDL_GetError());

			return false;
		}

		return true;
	}

	void BindComputePipeline(render::Device& device, render::ComputePipelineHandle pipeline)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanComputePipeline(device, pipeline);

			return;
		}

		SDL_BindGPUComputePipeline(device.m_ComputePass, GetNative(device, pipeline));
	}

	void BindComputeTextures(render::Device& device, u32 firstSlot, const render::TextureHandle* textures, u32 count)
	{
		if (!AreTexturesSampleable(device, textures, count))
		{
			return;
		}

		if (IsVulkan(device))
		{
			vulkan::BindVulkanTextures(device, vulkan::STAGE_COMPUTE, firstSlot, textures, nullptr, count);

			return;
		}

		SDL_GPUTextureSamplerBinding bindings[MAX_BOUND_TEXTURES] = {};
		const u32 bound = std::min(count, MAX_BOUND_TEXTURES);
		GatherNativeTextures(device, textures, bound, bindings);
		SDL_BindGPUComputeSamplers(device.m_ComputePass, firstSlot, bindings, bound);
	}

	void BindComputeStorageBuffers(render::Device& device, u32 firstSlot, const render::BufferHandle* readOnly, u32 count)
	{
		if (IsVulkan(device))
		{
			vulkan::BindVulkanStorageBuffers(device, vulkan::STAGE_COMPUTE, firstSlot, readOnly, count);

			return;
		}

		SDL_GPUBuffer* natives[MAX_BOUND_STORAGE_BUFFERS] = {};
		const u32 bound = std::min(count, MAX_BOUND_STORAGE_BUFFERS);
		GatherNativeBuffers(device, readOnly, bound, natives);
		SDL_BindGPUComputeStorageBuffers(device.m_ComputePass, firstSlot, natives, bound);
	}

	void Dispatch(render::Device& device, u32 groupCountX, u32 groupCountY, u32 groupCountZ)
	{
		++device.m_DispatchesThisFrame;

		if (IsVulkan(device))
		{
			vulkan::VulkanDispatch(device, groupCountX, groupCountY, groupCountZ);

			return;
		}

		SDL_DispatchGPUCompute(device.m_ComputePass, groupCountX, groupCountY, groupCountZ);
	}

	void EndComputePass(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::EndVulkanComputePass(device);

			return;
		}

		if (device.m_ComputePass != nullptr)
		{
			SDL_EndGPUComputePass(device.m_ComputePass);
			device.m_ComputePass = nullptr;
		}
	}

	void BeginAsyncCompute(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::BeginVulkanAsyncCompute(device);
		}
	}

	void EndAsyncCompute(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::EndVulkanAsyncCompute(device);
		}
	}

	void PushDebugGroup(render::Device& device, const char* name)
	{
		if (name == nullptr || name[0] == 0)
		{
			return;
		}

		if (IsVulkan(device))
		{
			vulkan::PushVulkanDebugGroup(device, name);

			return;
		}

		SDL_PushGPUDebugGroup(device.m_CommandBuffer, name);
	}

	void PopDebugGroup(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::PopVulkanDebugGroup(device);

			return;
		}

		SDL_PopGPUDebugGroup(device.m_CommandBuffer);
	}

	void BeginGPUTimer(render::Device& device, const char* name)
	{
		if (IsVulkan(device))
		{
			vulkan::BeginVulkanGPUTimer(device, name);
		}
	}

	void EndGPUTimer(render::Device& device)
	{
		if (IsVulkan(device))
		{
			vulkan::EndVulkanGPUTimer(device);
		}
	}

	bool IsUsingPlannedBarriers(const render::Device& device)
	{
		const bool isVulkan = IsVulkan(device);

		return isVulkan && device.m_ShouldUsePlannedBarriers;
	}

	void BeginPlannedBarriers(render::Device& device)
	{
		if (IsUsingPlannedBarriers(device))
		{
			vulkan::BeginVulkanPlannedBarriers(device);
		}
	}

	void EndPlannedBarriers(render::Device& device)
	{
		if (IsUsingPlannedBarriers(device))
		{
			vulkan::EndVulkanPlannedBarriers(device);
		}
	}

	void RecordTransitions(render::Device& device, const ResourceTransition* transitions, u32 count)
	{
		const bool isUsingPlannedBarriers = IsUsingPlannedBarriers(device);

		if (isUsingPlannedBarriers && count > 0)
		{
			vulkan::RecordVulkanTransitions(device, transitions, count);
		}
	}
} // namespace render
