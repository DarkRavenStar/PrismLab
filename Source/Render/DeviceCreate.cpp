// Source/Render/DeviceCreate.cpp
// Creation and destruction of render::Device: the choice between native Vulkan and SDL GPU, the capabilities and tiers
// of the chosen device, and the handle pools.

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "SDL3/SDL.h"
#include "SDL3/SDL_gpu.h"

#include "Device.h"
#include "DeviceParts.h"
#include "Vulkan/VulkanDevice.h"

#include "Core/Log.h"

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

	bool IsDriver(const render::Device& device, const char* name)
	{
		return std::strcmp(device.m_Capabilities.m_Driver, name) == 0;
	}

	// Capabilities::m_AttachmentSampleCounts of an SDL GPU device: every count both the RGBA8 colour target and the scene depth
	// target take (the forward renderer's attachments).
	u32 ProbeSDLSampleCounts(SDL_GPUDevice* device, render::TextureFormat depthFormat)
	{
		u32 counts = render::SINGLE_SAMPLE;
		const SDL_GPUTextureFormat nativeDepth = ToSDL(depthFormat);

		for (u32 count = render::SINGLE_SAMPLE * 2; count <= render::MAX_SAMPLE_COUNT; count *= 2)
		{
			const SDL_GPUSampleCount native = render::ToSDLSampleCount(count);
			const bool hasColor = SDL_GPUTextureSupportsSampleCount(device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, native);
			const bool hasDepth = SDL_GPUTextureSupportsSampleCount(device, nativeDepth, native);
			counts |= (hasColor && hasDepth) ? count : 0u;
		}

		return counts;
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
			const u32 bit = std::strcmp(name, "all") == 0
				? ((1u << render::DEVICE_TIER_COUNT) - 1u)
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
		return device.m_Backend == render::DeviceBackend::VULKAN &&
			device.m_Vulkan != nullptr &&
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
	static bool CreateNativeVulkanDevice
	(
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
} // namespace render
