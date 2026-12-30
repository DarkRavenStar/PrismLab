// Source/Render/Device.h
// Guide: Docs/Learn/04-FrameGraphAndBackends.md
// Device: one GPU API over two backends, chosen at creation.
//
// Backends:
//   - Native Vulkan 1.3 (Source/Render/Vulkan).
//   - SDL GPU: Direct3D 12 on Windows, Vulkan elsewhere, and the fallback.
//
// How it works:
//   - Resources are plain records in core::HandlePool pools named by generational handles.
//   - A stale handle is detected, never dereferenced.
//   - Each backend keeps its native objects in arrays indexed by the same pool slot.
//   - Commands are free functions on the Device (BeginRenderPass, BindGraphicsPipeline, DrawIndexed, ...).
//   - Each one switches on m_Backend.
//   - No SDL or Vulkan header is needed by callers.
//
// Binding model (both backends): SDL GPU's per-stage slots.
//   - A vertex shader reads its textures, then storage buffers from set 0 and its uniforms from set 1.
//   - A fragment shader uses sets 2 and 3.
//   - A compute shader reads its sampled textures and read-only storage from set 0.
//   - It uses read-write storage textures and buffers from set 1 and uniforms from set 2.
//
// Native Vulkan:
//   - It builds the same layouts, so one SPIR-V blob runs on both.
//   - It adds the bindless model behind capability tiers.
//   - That is GraphicsPipelineDesc::m_IsBindless, PushConstants, GetBindlessIndex and GetBufferAddress.
//
// Frame model:
//   - BeginFrame (selects a frame slot) -> Upload* -> record passes -> EndFrame (submit, wait).
//   - Upload* goes into a temporary upload ring, copied by one copy pass.
//   - EndFrame waits for the GPU with any slot count.

#pragma once

#include <vector>

#include "FrameSlots.h"
#include "IndexData.h"
#include "RenderFormat.h"
#include "ResourceState.h"
#include "SampleCount.h"

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "Core/HandlePool.h"

struct SDL_Window;
struct SDL_GPUDevice;
struct SDL_GPUBuffer;
struct SDL_GPUTexture;
struct SDL_GPUSampler;
struct SDL_GPUShader;
struct SDL_GPUGraphicsPipeline;
struct SDL_GPUComputePipeline;
struct SDL_GPUTransferBuffer;
struct SDL_GPUCommandBuffer;
struct SDL_GPURenderPass;
struct SDL_GPUComputePass;

namespace render
{
	namespace vulkan
	{
		struct VulkanDevice;
	} // namespace vulkan

	// ------------------------------------------------------------------------------------------------ named values
	// Resource caps.
	//
	// Textures and buffers:
	//   - They are capped by the native Vulkan bindless heap: one heap slot per sampled texture or storage buffer.
	//   - So a handle can never exist without a slot.
	//   - Frame-graph slots, Hi-Z levels (separate textures), IBL maps and default textures share the texture cap.
	//   - They share it with a model's images (Sponza alone has 69).
	//   - Every compiled material is a graphics pipeline with its own two shaders.
	//
	// Memory:
	//   - The caps size CPU arrays only, allocated once per device.
	//   - Per texture: a handle-pool row (about 48 bytes) plus VulkanTexture (88).
	//   - Per buffer: a row (about 24) plus VulkanBuffer (32).
	//   - Per pipeline: a few hundred bytes.
	//   - That is about 0.7 MiB in all for the values below.
	//   - GPU memory is used only by resources that exist.
	// descriptors in the native Vulkan heap's texture binding
	inline constexpr u32 BINDLESS_TEXTURE_CAPACITY = 4096;
	// descriptors in its storage-buffer binding
	inline constexpr u32 BINDLESS_BUFFER_CAPACITY = 4096;
	inline constexpr u32 MAX_BUFFERS = BINDLESS_BUFFER_CAPACITY;
	inline constexpr u32 MAX_TEXTURES = BINDLESS_TEXTURE_CAPACITY;
	// compiled materials, plus the renderer's own passes
	inline constexpr u32 MAX_GRAPHICS_PIPELINES = 256;
	inline constexpr u32 MAX_COMPUTE_PIPELINES = 64;
	// a vertex and a fragment shader per pipeline
	inline constexpr u32 MAX_SHADERS = 2 * MAX_GRAPHICS_PIPELINES + MAX_COMPUTE_PIPELINES;
	// explicit samplers (glTF wrap and filter modes); textures also carry their own
	inline constexpr u32 MAX_SAMPLERS = 64;
	inline constexpr u32 UPLOAD_RING_BYTES = 32u * 1024u * 1024u;
	inline constexpr u32 UPLOAD_ALIGNMENT = 16;
	inline constexpr u32 MAX_VERTEX_SLOTS = 4;
	inline constexpr u32 MAX_VERTEX_ATTRIBUTES = 8;
	inline constexpr u32 MAX_BOUND_STORAGE_BUFFERS = 8; // per stage (or per compute access kind)
	inline constexpr u32 MAX_BOUND_TEXTURES = 16; // texture + sampler pairs per stage
	// read-write storage textures of a compute pass
	inline constexpr u32 MAX_BOUND_STORAGE_TEXTURES = 4;
	inline constexpr u32 MAX_UNIFORM_SLOTS = 4; // per stage
	// bindless pipelines: the minimum maxPushConstantsSize Vulkan guarantees
	inline constexpr u32 PUSH_CONSTANT_BYTES = 128;
	inline constexpr u32 INVALID_BINDLESS_INDEX = 0xffffffffu;
	inline constexpr u32 MAX_GPU_TIMERS = 32; // named GPU time scopes per frame

	// ------------------------------------------------------------------------------------------------ resources
	enum BufferUsage : u32
	{
		BUFFER_USAGE_VERTEX = 1,
		BUFFER_USAGE_INDEX = 2,
		BUFFER_USAGE_STORAGE_READ = 4, // read in a vertex or fragment shader
		BUFFER_USAGE_COMPUTE_READ = 8, // read-only storage in a compute shader
		BUFFER_USAGE_COMPUTE_WRITE = 16, // read-write storage in a compute shader
		BUFFER_USAGE_INDIRECT = 32, // draw arguments and draw counts
	};

	struct BufferResource
	{
		// SDL GPU backend only; native Vulkan keeps its objects in VulkanDevice
		SDL_GPUBuffer* m_Native = nullptr;
		u32 m_Size = 0;
		u32 m_Usage = 0;
	};

	enum class TextureType : u8
	{
		TEXTURE_2D,
		TEXTURE_CUBE, // 6 layers, +X -X +Y -Y +Z -Z (see IBL.h)
	};

	struct TextureResource
	{
		SDL_GPUTexture* m_Native = nullptr; // SDL GPU backend only
		// linear; repeat for 2D RGBA8 (material textures), clamp for sampled-only textures
		SDL_GPUSampler* m_Sampler = nullptr;
		u32 m_Width = 0;
		u32 m_Height = 0;
		u32 m_MipLevels = 1;
		TextureFormat m_Format = TextureFormat::NONE;
		TextureType m_Type = TextureType::TEXTURE_2D;
		u32 m_SampleCount = SINGLE_SAMPLE; // TextureDesc::m_SampleCount
	};

	enum class ShaderStage : u8
	{
		VERTEX,
		FRAGMENT,
	};

	struct ShaderResource
	{
		SDL_GPUShader* m_Native = nullptr; // SDL GPU backend only
		ShaderStage m_Stage = ShaderStage::VERTEX;
	};

	struct GraphicsPipelineResource
	{
		SDL_GPUGraphicsPipeline* m_Native = nullptr; // SDL GPU backend only
	};

	struct ComputePipelineResource
	{
		SDL_GPUComputePipeline* m_Native = nullptr; // SDL GPU backend only
	};

	// An explicit sampler, for textures sampled with another filter or wrap than their own (glTF samplers).
	enum class SamplerFilterMode : u8
	{
		LINEAR,
		NEAREST,
	};

	enum class SamplerAddressMode : u8
	{
		REPEAT,
		MIRRORED_REPEAT,
		CLAMP_TO_EDGE,
	};

	struct SamplerDesc
	{
		const char* m_DebugName = "";
		SamplerFilterMode m_MinFilter = SamplerFilterMode::LINEAR;
		SamplerFilterMode m_MagFilter = SamplerFilterMode::LINEAR;
		SamplerFilterMode m_MipFilter = SamplerFilterMode::LINEAR;
		SamplerAddressMode m_AddressU = SamplerAddressMode::REPEAT;
		SamplerAddressMode m_AddressV = SamplerAddressMode::REPEAT;
		SamplerAddressMode m_AddressW = SamplerAddressMode::REPEAT;
		// false: only mip 0 is read (a glTF minification filter without a mipmap part)
		bool m_UsesMips = true;
		// A comparison sampler (HLSL SamplerComparisonState) for a sampled depth texture: SampleCmp and GatherCmp give 1 for
		// a texel when their reference value is less than or equal to it, else 0.
		bool m_IsComparison = false;
	};

	struct SamplerResource
	{
		SDL_GPUSampler* m_Native = nullptr; // SDL GPU backend only
	};

	using ComputePipelineHandle = core::Handle<ComputePipelineResource>;
	using SamplerHandle = core::Handle<SamplerResource>;
	using BufferHandle = core::Handle<BufferResource>;
	using TextureHandle = core::Handle<TextureResource>;
	using ShaderHandle = core::Handle<ShaderResource>;
	using GraphicsPipelineHandle = core::Handle<GraphicsPipelineResource>;

	struct BufferDesc
	{
		const char* m_DebugName = "";
		u32 m_Size = 0;
		u32 m_Usage = 0;
	};

	struct TextureDesc
	{
		const char* m_DebugName = "";
		u32 m_Width = 0;
		u32 m_Height = 0;
		TextureFormat m_Format = TextureFormat::RGBA8;
		TextureType m_Type = TextureType::TEXTURE_2D;
		u32 m_MipLevels = 1;
		// filled by uploads and only sampled (model images, environment cube, BRDF table)
		bool m_IsSampledOnly = false;
		// depth target that shaders also read, graphics or compute, with point taps (shadow maps, Hi-Z build); nearest filtering
		bool m_IsSampledDepth = false;
		// a storage texture written by compute and then sampled (the R32F Hi-Z levels); nearest filtering
		bool m_IsComputeWritable = false;
		// An attachment that is never stored, sampled or read back (it lives inside one render pass): on native Vulkan with the
		// `transient` tier it gets lazily allocated memory, so a tile GPU may keep it in tile memory only.
		bool m_IsTransient = false;
		// Samples per pixel (SampleCount.h; one of Capabilities::m_AttachmentSampleCounts).
		//
		// Above SINGLE_SAMPLE:
		//   - The texture is a multisampled colour or depth attachment: 2D, one mip, never sampled, read back or uploaded to.
		//   - Its pixels reach a single-sample texture through a resolve at the end of a render pass.
		//     See ColorAttachment::m_ResolveTexture and DepthAttachment::m_ResolveTexture.
		//   - If m_IsTransient is set as well (the samples never leave the pass), a tile GPU keeps them in tile memory only.
		u32 m_SampleCount = SINGLE_SAMPLE;
	};

	// Both blobs are given; the one matching the device's backend is used (SPIR-V for Vulkan, DXIL for Direct3D 12).
	struct ShaderDesc
	{
		const char* m_DebugName = "";
		ShaderStage m_Stage = ShaderStage::VERTEX;
		const char* m_EntryPoint = "main";
		const u8* m_Spirv = nullptr;
		u32 m_SpirvSize = 0;
		const u8* m_Dxil = nullptr;
		u32 m_DxilSize = 0;
		u32 m_StorageBufferCount = 0;
		u32 m_UniformBufferCount = 0;
		u32 m_SamplerCount = 0; // texture + sampler pairs
	};

	enum class VertexFormat : u8
	{
		FLOAT2,
		FLOAT3,
		FLOAT4,
		UINT1,
		BYTE4_NORM, // four signed 8-bit values, read as -1 to 1
		SHORT2_NORM, // two signed 16-bit values, read as -1 to 1
		HALF2, // two half floats
		UBYTE4_NORM, // four bytes, read as 0 to 1; the first byte is x
	};

	struct VertexSlot
	{
		u32 m_Stride = 0;
		bool m_IsPerInstance = false;
	};

	struct VertexAttribute
	{
		u32 m_Location = 0;
		u32 m_Slot = 0;
		VertexFormat m_Format = VertexFormat::FLOAT3;
		u32 m_Offset = 0;
	};

	// A compute pipeline: both blobs given (the one for the backend is used), resource counts as in the shader (SDL compute
	// convention: read-only storage t / space0, read-write storage u / space1, uniforms b / space2) and its thread group size.
	struct ComputePipelineDesc
	{
		const char* m_DebugName = "";
		const char* m_EntryPoint = "main";
		const u8* m_Spirv = nullptr;
		u32 m_SpirvSize = 0;
		const u8* m_Dxil = nullptr;
		u32 m_DxilSize = 0;
		u32 m_ReadOnlyStorageBufferCount = 0;
		u32 m_ReadWriteStorageBufferCount = 0;
		// texture + sampler pairs (t / s, space0; they come first in the SPIR-V set 0 numbering)
		u32 m_SamplerCount = 0;
		// u, space1 (they come before the read-write buffers in set 1)
		u32 m_ReadWriteStorageTextureCount = 0;
		u32 m_UniformBufferCount = 0;
		u32 m_ThreadCountX = 1;
		u32 m_ThreadCountY = 1;
		u32 m_ThreadCountZ = 1;
	};

	struct GraphicsPipelineDesc
	{
		const char* m_DebugName = "";
		ShaderHandle m_VertexShader;
		ShaderHandle m_FragmentShader;
		VertexSlot m_Slots[MAX_VERTEX_SLOTS];
		u32 m_SlotCount = 0;
		VertexAttribute m_Attributes[MAX_VERTEX_ATTRIBUTES];
		u32 m_AttributeCount = 0;
		// NONE = depth-only pipeline (shadow pass), the fragment shader may be empty
		TextureFormat m_ColorFormat = TextureFormat::RGBA8;
		TextureFormat m_DepthFormat = TextureFormat::D32F;
		bool m_IsDepthTestEnabled = true;
		bool m_IsDepthWriteEnabled = true;
		bool m_IsBackFaceCullingEnabled = true;
		// Front faces wind counter-clockwise by default (glTF, and our meshes). A mirrored transform (negative determinant) flips the
		// winding on screen, so its draws use a pipeline with clockwise front faces (glTF 2.0, 3.7.4 "Transformations").
		bool m_IsFrontFaceClockwise = false;
		// Straight alpha blending: source alpha and one minus source alpha for colour; one and one minus source alpha for alpha.
		bool m_IsBlendEnabled = false;
		// Native Vulkan with the `bindless` tier only: the layout is the global descriptor heap (set 0) plus PUSH_CONSTANT_BYTES
		// of push constants, instead of the per-stage sets. Creation fails without the tier; callers keep a compat pipeline.
		bool m_IsBindless = false;
		// Samples per pixel of the render passes it draws in: the TextureDesc::m_SampleCount of their attachments.
		u32 m_SampleCount = SINGLE_SAMPLE;
	};

	// ------------------------------------------------------------------------------------------------ backends and tiers
	enum class DeviceBackend : u8
	{
		NONE,
		SDL_GPU, // SDL GPU: Direct3D 12 on Windows by default, Vulkan when pinned or elsewhere (Capabilities::m_Driver says which)
		VULKAN, // native Vulkan 1.3 (Source/Render/Vulkan)
	};

	// Features above the Vulkan 1.3 baseline, probed per device. Each has a fallback path; DeviceDesc::m_DisabledTiers forces the
	// fallback (tests run every golden with each tier off). The SDL GPU backend has none of them.
	enum DeviceFeature : u32
	{
		DEVICE_TIER_BINDLESS = 1u << 0, // descriptor indexing, including non-uniform sampled image indexing
		DEVICE_TIER_BUFFER_ADDRESS = 1u << 1, // buffer device address: shaders read tables through 64-bit pointers
		DEVICE_TIER_INDIRECT_COUNT = 1u << 2, // vkCmdDrawIndexedIndirectCount: the GPU writes the draw count
		DEVICE_TIER_LOCAL_READ = 1u << 3, // VK_KHR_dynamic_rendering_local_read: merged passes read attachments in tile memory
		DEVICE_TIER_TRANSIENT = 1u << 4, // lazily allocated memory for attachments that never leave a render pass
		DEVICE_TIER_ALIASING = 1u << 5, // frame-graph textures with disjoint lifetimes placed in one memory block
		DEVICE_TIER_ASYNC_COMPUTE =
			1u << 6, // a compute-only queue family: culling submitted on it, joined by timeline semaphores
		DEVICE_TIER_TIMESTAMPS = 1u << 7, // GPU timestamps: frame and scope times
		DEVICE_TIER_PIPELINE_CACHE = 1u << 8, // VkPipelineCache loaded from and saved to disk
		DEVICE_TIER_DEBUG_LABELS = 1u << 9, // VK_EXT_debug_utils object names and command labels
		DEVICE_TIER_WAVE_OPS = 1u << 10, // basic and ballot subgroup operations in compute shaders (HLSL wave functions)
		DEVICE_TIER_COUNT = 11,
	};

	// "bindless", "buffer-address", ...; nullptr for an unknown bit
	const char* GetTierName(u32 tierBit);

	u32 ParseTierName(const char* name); // the bit, 0 when unknown

	// "vulkan", "sdlgpu-direct3d12", "sdlgpu-vulkan"
	const char* GetBackendName(DeviceBackend backend, const char* driver);

	// Parses "bindless,indirect-count" (a --disable-tier argument) into tier bits; unknown names are logged and skipped.
	u32 ParseTierList(const char* list);

	// What the device runs on, VkPhysicalDeviceType's values. CPU is a software rasteriser (SwiftShader, as in the Android
	// emulator, llvmpipe, lavapipe): --cull auto takes the CPU path there without building the culling pipelines
	// (RecommendGPUCullingForDevice). UNKNOWN: the backend does not say (SDL GPU) and the name is not a known software one.
	enum class DeviceType : u8
	{
		UNKNOWN,
		OTHER,
		INTEGRATED_GPU,
		DISCRETE_GPU,
		VIRTUAL_GPU,
		CPU,
	};

	// "unknown", "other", "integrated", "discrete", "virtual", "cpu"
	const char* GetDeviceTypeName(DeviceType type);

	// True when `deviceName` holds the name of a known software rasteriser (SOFTWARE_RASTERIZER_NAMES in DeviceCreate.cpp, case
	// ignored); false for null. Only for a backend that reports no device type, or one that reports another type for such a
	// device.
	bool IsSoftwareRasterizerName(const char* deviceName);

	// The type to keep for a device the backend reports as `reportedType` (UNKNOWN when it reports none): CPU when the
	// reported type is CPU or the name is a software rasteriser's, otherwise the reported type.
	DeviceType ClassifyDeviceType(DeviceType reportedType, const char* deviceName);

	// ------------------------------------------------------------------------------------------------ capabilities
	// Probed once at creation. Verified for the backends the golden test covers (see Docs/Benchmarks/Render.md).
	struct Capabilities
	{
		char m_Driver[16] = {}; // graphics API: "direct3d12", "vulkan", "metal", ...
		// adapter name (native Vulkan: deviceName; SDL GPU: SDL_PROP_GPU_DEVICE_NAME_STRING, empty when the driver gives none)
		char m_DeviceName[64] = {};
		char m_FallbackReason[128] = {}; // why native Vulkan was not used when no backend was named
		// native Vulkan: VkPhysicalDeviceProperties::deviceType; SDL GPU reports no type, so CPU only for a known software
		// rasteriser's name, UNKNOWN otherwise (ClassifyDeviceType)
		DeviceType m_DeviceType = DeviceType::UNKNOWN;
		u32 m_ApiVersion = 0; // native Vulkan: the device's VkPhysicalDeviceProperties::apiVersion
		u32 m_Tiers = 0; // DeviceFeature bits that are on (probed and not disabled)
		// DeviceFeature bits the device supports, before DeviceDesc::m_DisabledTiers
		u32 m_ProbedTiers = 0;
		float m_TimestampPeriodNs = 0.0f; // nanoseconds per timestamp tick (timestamps tier)
		// most draws one indirect draw call may take (VkPhysicalDeviceLimits::maxDrawIndirectCount); no limit known = unbounded
		u32 m_MaxDrawIndirectCount = 0xffffffffu;
		bool m_SupportsSpirv = false;
		bool m_SupportsDxil = false;
		// R8G8B8A8_UNORM as a colour target and a sampled texture
		bool m_SupportsRgba8Color = false;
		bool m_SupportsD32FDepth = false; // D32_FLOAT as a depth target that can also be sampled
		bool m_SupportsRgba32FColor = false; // R32G32B32A32_FLOAT as a colour target
		// R16G16B16A16_FLOAT as a colour target (HDR targets)
		bool m_SupportsRgba16FColor = false;
		// B10G11R11_UFLOAT as a blended colour target that is also sampled with linear filtering: the 32-bit HDR target of tile
		// GPUs (ModelViewer.h ChooseViewerHDRFormat)
		bool m_SupportsRg11b10fColor = false;
		bool m_SupportsBC7 = false; // BC7 unorm and sRGB as sampled 2D textures
		bool m_SupportsBC5 = false; // BC5 unorm
		bool m_SupportsBC4 = false; // BC4 unorm
		bool m_SupportsAstc4x4 = false; // ASTC 4x4 unorm and sRGB (LDR)
		bool m_SupportsIndirectDraw = true; // multi-draw indirect with a CPU count (both backends)
		// Sample counts an RGBA8 colour target and the chosen scene depth target can both have (the bit of a count is the
		// count). Native Vulkan: framebufferColorSampleCounts & framebufferDepthSampleCounts; SDL GPU:
		// SDL_GPUTextureSupportsSampleCount for both formats. SINGLE_SAMPLE is always in it.
		u32 m_AttachmentSampleCounts = SINGLE_SAMPLE;
		// A multisampled depth attachment can be resolved with ResolveMode::MAX (DepthAttachment::m_ResolveTexture). Native
		// Vulkan only: VkPhysicalDeviceVulkan12Properties::supportedDepthResolveModes has VK_RESOLVE_MODE_MAX_BIT (only
		// SAMPLE_ZERO is required). SDL GPU cannot resolve depth at all, so it is false there.
		bool m_SupportsDepthResolveMax = false;
		// Largest width or height of a 2D texture: native Vulkan VkPhysicalDeviceLimits::maxImageDimension2D (the guaranteed
		// minimum is 4096, desktops offer 16384 or 32768). SDL GPU reports none: unbounded. CreateTexture refuses a larger one,
		// and model images drop their top mip levels to fit (TopLevelsToDrop).
		u32 m_MaxTextureSide = 0xffffffffu;
	};

	inline bool HasTier(const Capabilities& capabilities, u32 tierBit)
	{
		return (capabilities.m_Tiers & tierBit) != 0;
	}

	// Scene attachments and their pipelines must agree, including the depth sampled by the Hi-Z build.
	[[nodiscard]] constexpr TextureFormat ChooseSceneDepthFormat(const Capabilities& capabilities)
	{
		return capabilities.m_SupportsD32FDepth ? TextureFormat::D32F : TextureFormat::D16;
	}

	// ------------------------------------------------------------------------------------------------ device

	// One frame slot: the frame recorded into it.
	struct FrameSlot
	{
		// Device::m_FrameNumber at the BeginFrame that used this slot; 0 = never used
		u64 m_FrameNumber = 0;
	};

	struct UploadCopy
	{
		u32 m_SourceOffset = 0;
		BufferHandle m_DestinationBuffer;
		u32 m_DestinationOffset = 0;
		u32 m_Size = 0;
		// when set, the copy goes to this texture: a band of rows of one level
		TextureHandle m_DestinationTexture;
		u32 m_TextureWidth = 0; // the level's width (a band always covers whole rows)
		u32 m_TextureHeight = 0; // rows in this band
		// the band's first row in the level (a multiple of the format's block height)
		u32 m_TextureFirstRow = 0;
		u32 m_TextureMip = 0;
		u32 m_TextureLayer = 0; // cube face / array layer
	};

	// A buffer copied to the CPU at the end of the frame (tests, statistics): see QueueBufferReadback.
	struct BufferReadback
	{
		BufferHandle m_Source;
		u32 m_Size = 0;
		std::vector<u8>* m_Destination = nullptr;
	};

	// Mip 0 of a texture copied to the CPU at the end of the frame (readbacks, screenshots, tests): see QueueTextureReadback.
	struct TextureReadback
	{
		TextureHandle m_Source;
		std::vector<u8>* m_Destination = nullptr;
		// An immediate copy owns its staging storage here until EndFrame; deferred requests leave these empty.
		u64 m_StagingBuffer = 0;
		void* m_StagingAllocation = nullptr;
		void* m_Mapped = nullptr;
		u32 m_Size = 0;
	};

	// One named GPU time scope of the last finished frame (timestamps tier).
	struct GPUTiming
	{
		// the string given to BeginGPUTimer (must outlive the frame: a literal)
		const char* m_Name = "";
		double m_Milliseconds = 0.0;
	};

	struct Device
	{
		DeviceBackend m_Backend = DeviceBackend::NONE;
		SDL_GPUDevice* m_Native = nullptr; // SDL GPU backend
		// False when m_Native was adopted from DeviceDesc::m_ExternalSDLGPUDevice: DestroyDevice releases this device's
		// resources on it but leaves the SDL_GPUDevice to its owner (the SDL_Renderer "gpu").
		bool m_OwnsNativeDevice = true;
		vulkan::VulkanDevice* m_Vulkan = nullptr; // native Vulkan backend
		Capabilities m_Capabilities;
		core::HandlePool<BufferResource> m_Buffers;
		core::HandlePool<TextureResource> m_Textures;
		core::HandlePool<ShaderResource> m_Shaders;
		core::HandlePool<GraphicsPipelineResource> m_GraphicsPipelines;
		core::HandlePool<ComputePipelineResource> m_ComputePipelines;
		core::HandlePool<SamplerResource> m_Samplers;
		// queued by QueueBufferReadback, executed by EndFrame
		std::vector<BufferReadback> m_BufferReadbacks;
		// queued by QueueTextureReadback (and EndFrame's own argument)
		std::vector<TextureReadback> m_TextureReadbacks;
		// SDL GPU only: the download buffers of one EndFrame, kept so a frame with readbacks does not allocate them again.
		std::vector<SDL_GPUTransferBuffer*> m_TextureDownloads;
		std::vector<u32> m_TextureDownloadBytes;
		std::vector<SDL_GPUTransferBuffer*> m_BufferDownloads;
		// Frames in flight (FrameSlots.h): the slots, the slot of the open frame and the newest frames begun and completed.
		u32 m_FrameSlotCount = DEFAULT_FRAME_SLOT_COUNT;
		u32 m_CurrentFrameSlot = 0; // slot of the open (or last) frame
		u64 m_FrameNumber = 0; // BeginFrame calls so far, failed ones included
		u64 m_CompletedFrameNumber = 0; // newest frame whose GPU work the CPU saw finish
		FrameSlot m_FrameSlots[FRAME_SLOT_COUNT];
		bool m_OwnsVideoSubsystem = false;

		// Temporary upload ring: persistent CPU-visible memory, mapped for the frame, written by bump allocation.
		// The native Vulkan backend has one ring per frame slot: m_UploadRingMemory is the current slot's.
		SDL_GPUTransferBuffer* m_UploadRing = nullptr; // SDL GPU backend
		u8* m_UploadRingMemory = nullptr;
		u32 m_UploadRingOffset = 0;
		std::vector<UploadCopy> m_PendingCopies;
		SDL_GPUCommandBuffer* m_CommandBuffer = nullptr; // SDL GPU backend
		SDL_GPURenderPass* m_RenderPass = nullptr; // SDL GPU backend: the open render pass
		SDL_GPUComputePass* m_ComputePass = nullptr; // SDL GPU backend: the open compute pass
		bool m_IsRenderPassLabelled = false; // the open render pass pushed a debug group
		u64 m_BytesUploadedThisFrame = 0;
		u32 m_RingFlushesThisFrame = 0;
		u32 m_DrawCallsThisFrame = 0; // draw commands recorded (an indirect multi-draw counts once)
		// Indirect draw commands the backend recorded: a multi-draw counts once, the one-draw-per-call loop of a device with
		// m_MaxDrawIndirectCount 1 counts every call (the number Mali-G78 pays for).
		u32 m_IndirectDrawCallsThisFrame = 0;
		u32 m_DispatchesThisFrame = 0;
		// Native Vulkan: barrier commands recorded this frame, counted where they are recorded: the full barriers
		// (ALL_COMMANDS to ALL_COMMANDS) and the planned transitions' vkCmdPipelineBarrier2 calls (up to two calls a pass:
		// the alias memory barriers, then the image and buffer barriers). Single-image layout transitions and the
		// readback host barrier are not counted. SDL GPU records its barriers inside the driver and leaves this at 0.
		u32 m_BarriersThisFrame = 0;
		// Native Vulkan: resource-set lookups of the frame that found a cached descriptor set, and those that wrote one.
		u32 m_DescriptorSetCacheHitsThisFrame = 0;
		u32 m_DescriptorSetCacheMissesThisFrame = 0;

		// Timestamps tier: GPU time of the last finished frame (BeginFrame to EndFrame) and of its named scopes.
		double m_LastFrameGpuMilliseconds = 0.0;
		std::vector<GPUTiming> m_LastFrameGpuTimings;
		// Time the CPU waited for the GPU in EndFrame, or in an upload larger than the ring, since the device was created.
		// A caller that reports CPU work subtracts what this value grew by while that work ran.
		double m_GpuWaitMilliseconds = 0.0;

		// Planned barriers (DeviceDesc::m_ShouldUsePlannedBarriers). The mismatch count grows when a planned transition's before
		// layout is not the layout the backend tracked for the texture (the backend then trusts its own; tests expect 0).
		bool m_ShouldUsePlannedBarriers = false;
		u32 m_PlannedLayoutMismatchCount = 0;
	};

	struct DeviceDesc
	{
		// "vulkan" (native), "sdlgpu" (SDL GPU, SDL's choice of driver), "direct3d12" or "sdlgpu-vulkan" (SDL GPU, driver pinned);
		// nullptr = probe native Vulkan and fall back to SDL GPU.
		const char* m_Backend = nullptr;
		u32 m_DisabledTiers = 0; // DeviceFeature bits forced off (their fallback paths run)
		// CPU memory of the native Vulkan backend: the driver's allocations (VkAllocationCallbacks over it), VMA's, the bindless
		// slot allocators and the backend's own state. Must be thread-safe (drivers allocate from their own threads) and outlive
		// the device.
		core::Allocator m_Allocator = core::HeapAllocator();
		bool m_IsDebugMode = false; // SDL GPU debug mode; Vulkan validation layer when installed
		// Native Vulkan: the frame graph executor records the transitions its plan computed (RecordTransitions, one
		// vkCmdPipelineBarrier2 per pass with the exact stages, accesses and layouts) instead of a full barrier at every pass
		// boundary and a layout round trip per attachment. On by default; the environment variable PRISMLAB_PLANNED_BARRIERS=0
		// turns it off for any device (the golden tests run both ways). SDL GPU inserts its own barriers and ignores the switch.
		bool m_ShouldUsePlannedBarriers = true;
		// Frames in flight: 0 = DEFAULT_FRAME_SLOT_COUNT, clamped to FRAME_SLOT_COUNT; PRISMLAB_FRAME_SLOTS overrides it.
		u32 m_FrameSlotCount = 0;
		// Draws one indirect draw call may take, lowered below the device's own limit (LimitDrawIndirectCount); 0 = the device's.
		// 1 runs a desktop GPU like Mali-G78: one draw per indirect call and no draw-count draws. PRISMLAB_MAX_DRAW_INDIRECT
		// can only lower it further (logged as a warning).
		u32 m_MaxDrawIndirectCount = 0;
		// Not null: the device adopts this SDL GPU device (not owned; it must outlive the Device) instead of creating one,
		// on the SDL GPU backend whatever m_Backend says. The editor passes the device of SDL's "gpu" renderer here, so that
		// a colour target can be drawn by that renderer with no readback (GetNativeSDLGPUTexture, UI/SDLTextureUpload.h).
		SDL_GPUDevice* m_ExternalSDLGPUDevice = nullptr;
		// Native Vulkan: the folder of vk_pipeline_cache.bin (the VkPipelineCache saved at shutdown and loaded at start).
		// nullptr or empty = the application's preference folder. The copy is taken inside CreateDevice.
		const char* m_PipelineCacheDirectory = nullptr;
		// Native Vulkan: when non-null, enables SDL's Vulkan instance extensions, creates a VkSurfaceKHR for this
		// SDL_WINDOW_VULKAN window, requires a physical device and graphics queue supporting presentation, and enables
		// VK_KHR_swapchain. Not owned; the window must outlive the Device.
		SDL_Window* m_PresentationWindow = nullptr;
	};

	// Returns false (and logs) when no GPU device could be created.
	bool CreateDevice(Device& device, const DeviceDesc& desc);

	// Lowers the probed limit on draws per indirect call to `maxDrawCount`. 0 keeps it, and a higher value changes nothing.
	//
	// Limit of 1, the device's own or a lowered one:
	//   - The indirect-count tier goes too: a device that takes one draw per call cannot let the GPU write the count.
	//   - Mali-G78 reports no multiDrawIndirect, maxDrawIndirectCount 1 and no drawIndirectCount.
	//
	// Who calls it:
	//   - CreateDevice applies DeviceDesc::m_MaxDrawIndirectCount.
	//   - The native Vulkan backend applies 1 when multiDrawIndirect is not enabled.
	void LimitDrawIndirectCount(Capabilities& capabilities, u32 maxDrawCount);

	void DestroyDevice(Device& device);

	const char* GetBackendName(const Device& device);

	u32 GetFrameSlotCount(const Device& device);

	u32 GetCurrentFrameSlot(const Device& device);

	u64 GetCompletedFrameNumber(const Device& device);

	// True when CreateShader and CreateComputePipeline take the SPIR-V blob of a description (both Vulkan paths), false when
	// they take the DXIL blob (SDL GPU on Direct3D 12).
	bool UsesSPIRVShaders(const Device& device);

	// True when the device takes a shader format we produce: SPIR-V (both Vulkan paths) or DXIL (SDL GPU on Direct3D 12). False
	// for a driver with neither (SDL GPU on Metal): a caller refuses to compile shaders for it, with a message, instead of
	// building blobs the device cannot load.
	bool TakesGeneratedShaders(const Device& device);

	// The SDL GPU device behind `device` (owned or adopted); nullptr on native Vulkan or without a device.
	SDL_GPUDevice* GetNativeSDLGPUDevice(const Device& device);

	[[nodiscard]] BufferHandle CreateBuffer(Device& device, const BufferDesc& desc);

	void DestroyBuffer(Device& device, BufferHandle handle);

	[[nodiscard]] TextureHandle CreateTexture(Device& device, const TextureDesc& desc);

	void DestroyTexture(Device& device, TextureHandle handle);

	// The SDL GPU texture of `handle` (SDL GPU backend only): valid until DestroyTexture of the handle. nullptr on native Vulkan
	// or for a handle that holds no texture.
	SDL_GPUTexture* GetNativeSDLGPUTexture(const Device& device, TextureHandle handle);

	// Whether the resource counts of a shader or compute pipeline fit the fixed binding arrays (MAX_BOUND_TEXTURES,
	// MAX_BOUND_STORAGE_BUFFERS, MAX_BOUND_STORAGE_TEXTURES, MAX_UNIFORM_SLOTS). CreateShader and CreateComputePipeline refuse
	// a description that does not (a null handle, an error in the log): the bind calls copy that many entries into those
	// arrays.
	[[nodiscard]] inline bool AreResourceCountsValid(const ShaderDesc& desc)
	{
		return desc.m_SamplerCount <= MAX_BOUND_TEXTURES &&
			desc.m_StorageBufferCount <= MAX_BOUND_STORAGE_BUFFERS &&
			desc.m_UniformBufferCount <= MAX_UNIFORM_SLOTS;
	}

	[[nodiscard]] inline bool AreResourceCountsValid(const ComputePipelineDesc& desc)
	{
		return desc.m_SamplerCount <= MAX_BOUND_TEXTURES &&
			desc.m_ReadOnlyStorageBufferCount <= MAX_BOUND_STORAGE_BUFFERS &&
			desc.m_ReadWriteStorageBufferCount <= MAX_BOUND_STORAGE_BUFFERS &&
			desc.m_ReadWriteStorageTextureCount <= MAX_BOUND_STORAGE_TEXTURES &&
			desc.m_UniformBufferCount <= MAX_UNIFORM_SLOTS;
	}

	[[nodiscard]] ShaderHandle CreateShader(Device& device, const ShaderDesc& desc);

	// Reads the blob of `shader`.`entry` that this device's backend takes (ShaderBlobs.h) and creates the shader from it. `desc`
	// gives the stage and the resource counts; its name, entry point and blob fields are filled here. The blob bytes come from
	// `allocator` and are freed before returning. An empty handle when the blob is missing.
	[[nodiscard]] ShaderHandle CreateShaderFromBlobs
	(
		Device& device,
		core::Allocator allocator,
		const char* directory,
		const char* shader,
		const char* entry,
		ShaderDesc desc
	);

	void DestroyShader(Device& device, ShaderHandle handle);

	[[nodiscard]] GraphicsPipelineHandle CreateGraphicsPipeline(Device& device, const GraphicsPipelineDesc& desc);

	void DestroyGraphicsPipeline(Device& device, GraphicsPipelineHandle handle);

	[[nodiscard]] ComputePipelineHandle CreateComputePipeline(Device& device, const ComputePipelineDesc& desc);

	void DestroyComputePipeline(Device& device, ComputePipelineHandle handle);

	[[nodiscard]] SamplerHandle CreateSampler(Device& device, const SamplerDesc& desc);

	void DestroySampler(Device& device, SamplerHandle handle);

	// Copies the first `size` bytes of `source` into `*destination` when EndFrame has waited for the GPU (the frame's work is
	// done by then).
	void QueueBufferReadback(Device& device, BufferHandle source, u32 size, std::vector<u8>* destination);

	// Copies the tightly packed pixels of mip 0 of `source` (the layout of EndFrame's colour readback) into `*destination` when
	// EndFrame has waited for the GPU. Every queued texture is copied after the frame's passes, in queue order, so a frame may
	// read back several textures (a frame graph's readback passes: QueueFrameGraphReadbacks). Refused (logged) for a texture
	// that does not exist or whose level does not fit a transfer buffer.
	void QueueTextureReadback(Device& device, TextureHandle source, std::vector<u8>* destination);

	inline constexpr u32 INVALID_TEXTURE_READBACK = ~u32{ 0 };

	// Records a distinct mip-0 staging copy now, between passes of an active frame; returns its request index, or invalid.
	// EndFrame owns the staging storage even if no destination is attached. Indices are valid only until EndFrame.
	[[nodiscard]] u32 RecordTextureReadback(Device& device, TextureHandle source);

	// Attaches CPU output to an immediate copy; the destination must remain alive and unmoved through EndFrame.
	[[nodiscard]] bool SetTextureReadbackDestination(Device& device, u32 requestIndex, std::vector<u8>& destination);

	// Bindless tier: the heap index written once when the resource was created (INVALID_BINDLESS_INDEX without the tier).
	// Textures: index into the sampled-image array, and the same index into the sampler array (the texture's own sampler).
	// Buffers with storage usage: index into the storage-buffer array.
	u32 GetBindlessIndex(const Device& device, TextureHandle handle);

	u32 GetBindlessIndex(const Device& device, BufferHandle handle);

	// Buffer-address tier: the buffer's GPU address (0 without the tier).
	u64 GetBufferAddress(const Device& device, BufferHandle handle);

	// Aliasing tier (native Vulkan): textures placed at offsets inside one memory block. The frame-graph executor uses it for
	// transients whose lifetimes do not overlap (FrameGraph.h PlanAliasing).
	struct TextureMemoryRequirements
	{
		u64 m_Size = 0;
		u64 m_Alignment = 1;
		u32 m_MemoryTypeBits = 0;
	};

	struct AliasingBlock
	{
		void* m_Allocation = nullptr; // the backend's allocation (VmaAllocation)
		u64 m_Size = 0;
	};

	// Zero size without the tier.
	TextureMemoryRequirements GetTextureMemoryRequirements(Device& device, const TextureDesc& desc);

	bool CreateAliasingBlock(Device& device, u64 size, u64 alignment, u32 memoryTypeBits, AliasingBlock& block);

	// Checks the allocation's actual memory type as well as its capacity before placing another set of textures.
	[[nodiscard]] bool CanReuseAliasingBlock(const Device& device, const AliasingBlock& block, u64 size, u32 memoryTypeBits);

	// Freed after the GPU is done with the frame (like every destroy inside a frame). Destroy the textures placed in it first.
	void DestroyAliasingBlock(Device& device, AliasingBlock& block);

	[[nodiscard]] TextureHandle CreateAliasedTexture
	(
		Device& device,
		const TextureDesc& desc,
		const AliasingBlock& block,
		u64 offset
	);

	// ------------------------------------------------------------------------------------------------ frame
	// True when an SDL GPU render or compute pass is currently open on `device`. Copy passes (uploads and readbacks) cannot
	// start while a render or compute pass is open.
	[[nodiscard]] inline bool HasOpenSDLPass(const Device& device)
	{
		return device.m_RenderPass != nullptr || device.m_ComputePass != nullptr;
	}

	bool BeginFrame(Device& device);

	// Copies `size` bytes into `destination` at `offset`, through the upload ring. When the ring is full the pending copies are
	// executed first (one extra copy pass) and the ring starts over.
	bool UploadToBuffer(Device& device, BufferHandle destination, u32 offset, const void* data, u32 size);

	// Gives the caller `size` bytes of the ring to fill in place (pack straight into it, no staging vector), recorded as a copy
	// to `destination`. Returns nullptr when `size` exceeds the whole ring.
	void* BeginUploadToBuffer(Device& device, BufferHandle destination, u32 offset, u32 size);

	// Copies tightly packed RGBA8 pixels into mip 0 of an RGBA8 texture through the ring (UploadToTextureLevel).
	bool UploadToTexture(Device& device, TextureHandle destination, const u8* rgba, u32 width, u32 height);

	// One mip level of one layer (cube face): `size` bytes of tightly packed pixels (or blocks) of the texture's format, at least
	// TextureLevelBytes (RenderFormat.h). A level larger than the ring goes in bands of rows, the ring recycled between them.
	// False (and nothing queued) for a stale texture, a short `size`, or a block row larger than the ring. Uploads are recorded
	// outside render and compute passes: a recycle of the ring runs the pending copies at once.
	bool UploadToTextureLevel
	(
		Device& device,
		TextureHandle destination,
		const void* pixels,
		u32 size,
		u32 width,
		u32 height,
		u32 mip,
		u32 layer
	);

	// Runs the pending copies as one copy pass.
	void FlushUploads(Device& device);

	// Submits the frame's command buffer and waits for the GPU.
	//
	// Readback:
	//   - `colorReadback` (optional) is filled with the tightly packed pixels of mip 0 of `readbackTexture`.
	//   - The pixels are those after the frame's passes.
	//   - Sizes are TextureLevelBytes of its format: RGBA8 4, RGBA16F 8, RGBA32F 16 bytes per pixel.
	//   - A block-compressed format gives whole blocks.
	//   - It is queued after the textures of QueueTextureReadback.
	//
	// Returns false:
	//   - When the frame's work was not all submitted and finished.
	//   - Or when a readback could not be delivered.
	//   - That is a source destroyed since the request, a refused `readbackTexture`, or a copy not made or mapped.
	//
	// Failures:
	//   - Every queued destination is emptied first, so one that was not delivered is empty.
	//   - On native Vulkan, a frame that loses recorded work delivers no readbacks.
	bool EndFrame(Device& device, TextureHandle readbackTexture, std::vector<u8>* colorReadback);

	// ------------------------------------------------------------------------------------------------ commands
	// One indexed indirect draw as the GPU reads it (VkDrawIndexedIndirectCommand, SDL_GPUIndexedIndirectDrawCommand). The compute
	// shaders that write it (Cull.hlsl, Particles.hlsl) include this struct from the generated GpuStructs.generated.hlsli.
	//[[meta::struct[.Hlsl = true, .HlslStructured = true]]]
	struct DrawIndexedArguments
	{
		u32 m_IndexCount = 0;
		u32 m_InstanceCount = 0;
		u32 m_FirstIndex = 0;
		i32 m_VertexOffset = 0;
		u32 m_FirstInstance = 0;
	};

	static_assert(sizeof(DrawIndexedArguments) == 20);

	struct ColorAttachment
	{
		TextureHandle m_Texture;
		float m_ClearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		LoadOp m_LoadOp = LoadOp::CLEAR;
		StoreOp m_StoreOp = StoreOp::STORE;
		// Not null: m_Texture is multisampled and its samples are averaged into this single-sample texture of the same format
		// and size when the pass ends (Vulkan dynamic rendering's resolve attachment, SDL GPU's STOREOP_RESOLVE). Every pixel
		// of it is written, so its old contents are never loaded. m_StoreOp still says whether the samples themselves are kept.
		TextureHandle m_ResolveTexture = {};
	};

	struct DepthAttachment
	{
		TextureHandle m_Texture;
		float m_ClearDepth = 1.0f;
		LoadOp m_LoadOp = LoadOp::CLEAR;
		StoreOp m_StoreOp = StoreOp::DONT_CARE;
		// Not null: m_Texture is multisampled and its samples are resolved with m_ResolveMode into this single-sample depth
		// texture of the same format and size when the pass ends (native Vulkan with Capabilities::m_SupportsDepthResolveMax
		// only; refused elsewhere). Every pixel of it is written. m_StoreOp still says whether the samples themselves are kept.
		TextureHandle m_ResolveTexture = {};
		ResolveMode m_ResolveMode = ResolveMode::MAX; // the only depth mode supported
	};

	struct RenderPassDesc
	{
		const char* m_DebugName = ""; // a debug label around the pass (debug-labels tier)
		ColorAttachment m_Colors[MAX_COLOR_ATTACHMENTS];
		u32 m_ColorCount = 0;
		DepthAttachment m_Depth;
		bool m_HasDepth = false;
	};

	// Render pass: viewport and scissor cover the first attachment. Bindings and uniform pushes last until the pass ends.
	bool BeginRenderPass(Device& device, const RenderPassDesc& desc);

	void EndRenderPass(Device& device);

	void BindGraphicsPipeline(Device& device, GraphicsPipelineHandle pipeline);

	// `byteOffsets` (one per buffer) is where each binding starts; nullptr starts every buffer at 0.
	void BindVertexBuffers
	(
		Device& device,
		u32 firstSlot,
		const BufferHandle* buffers,
		u32 count,
		const u32* byteOffsets = nullptr
	);

	void BindIndexBuffer(Device& device, BufferHandle buffer, IndexType indexType);

	void BindVertexStorageBuffers(Device& device, u32 firstSlot, const BufferHandle* buffers, u32 count);

	void BindFragmentStorageBuffers(Device& device, u32 firstSlot, const BufferHandle* buffers, u32 count);

	// Each texture with its own sampler (TextureResource::m_Sampler on SDL GPU; the same sampler kinds on Vulkan).
	void BindFragmentTextures(Device& device, u32 firstSlot, const TextureHandle* textures, u32 count);

	// The same with explicit samplers: `samplers[i]` samples `textures[i]`; an invalid handle keeps the texture's own sampler.
	void BindFragmentTextures
	(
		Device& device,
		u32 firstSlot,
		const TextureHandle* textures,
		const SamplerHandle* samplers,
		u32 count
	);

	// Uniform data for slot `slot` of a stage; it stays bound for the following draws until the next push to that slot.
	void PushVertexUniforms(Device& device, u32 slot, const void* data, u32 size);

	void PushFragmentUniforms(Device& device, u32 slot, const void* data, u32 size);

	void PushComputeUniforms(Device& device, u32 slot, const void* data, u32 size);

	// Bindless pipelines only: up to PUSH_CONSTANT_BYTES for every stage.
	void PushConstants(Device& device, const void* data, u32 size);

	void Draw(Device& device, u32 vertexCount, u32 instanceCount, u32 firstVertex, u32 firstInstance);

	void DrawIndexed(Device& device, u32 indexCount, u32 instanceCount, u32 firstIndex, i32 vertexOffset, u32 firstInstance);

	// `drawCount` tightly packed indexed draws (index count, instance count, first index, vertex offset, first instance).
	void DrawIndexedIndirect(Device& device, BufferHandle arguments, u32 offset, u32 drawCount);

	// The GPU-written draw count at `countBuffer` + `countOffset` (a u32), at most `maxDrawCount` draws. Without the
	// indirect-count tier (and on SDL GPU) this draws `maxDrawCount` commands; the caller fills unused ones with zero instances.
	void DrawIndexedIndirectCount
	(
		Device& device,
		BufferHandle arguments,
		u32 offset,
		BufferHandle countBuffer,
		u32 countOffset,
		u32 maxDrawCount
	);

	// Compute pass: the read-write storage set (set 1) for the whole pass, storage textures (TextureDesc::m_IsComputeWritable)
	// first, then buffers.
	bool BeginComputePass
	(
		Device& device,
		const TextureHandle* readWriteTextures,
		u32 readWriteTextureCount,
		const BufferHandle* readWriteBuffers,
		u32 readWriteBufferCount
	);

	inline bool BeginComputePass(Device& device, const BufferHandle* readWriteBuffers, u32 readWriteBufferCount)
	{
		return BeginComputePass(device, nullptr, 0, readWriteBuffers, readWriteBufferCount);
	}

	void BindComputePipeline(Device& device, ComputePipelineHandle pipeline);

	// Sampled textures of a compute shader (set 0, before the read-only buffers), each with its own sampler.
	void BindComputeTextures(Device& device, u32 firstSlot, const TextureHandle* textures, u32 count);

	void BindComputeStorageBuffers(Device& device, u32 firstSlot, const BufferHandle* readOnly, u32 count);

	void Dispatch(Device& device, u32 groupCountX, u32 groupCountY, u32 groupCountZ);

	void EndComputePass(Device& device);

	// Async-compute tier: the compute passes recorded between these two calls go to the compute queue; the work recorded before
	// is submitted first, and the work recorded after waits for the compute queue (timeline semaphores). Without the tier both
	// calls do nothing and the passes stay in the frame's command buffer.
	void BeginAsyncCompute(Device& device);

	void EndAsyncCompute(Device& device);

	// Debug labels (shown by RenderDoc, PIX and the validation layer); outside render and compute passes or inside them.
	void PushDebugGroup(Device& device, const char* name);

	void PopDebugGroup(Device& device);

	// Errors and warnings the native Vulkan validation layer reported since the device was created (0 on SDL GPU, which has no
	// counter, and without the layer: DeviceDesc::m_IsDebugMode or PRISMLAB_VULKAN_VALIDATION=1). Tests fail when it is above 0.
	u32 GetValidationMessageCount(const Device& device);

	// True when the validation layer is loaded and its message callback is installed on this native Vulkan device. A count of 0
	// from GetValidationMessageCount proves "nothing reported" only when this is true (ValidationProbeGPUTest.cpp shows that the
	// layer reports a deliberate fault).
	bool IsValidationActive(const Device& device);

	// ------------------------------------------------------------------------------------------------ planned barriers
	// One planned transition resolved to a device resource: a texture (m_Buffer null) or a buffer (m_Texture null).
	struct ResourceTransition
	{
		TextureHandle m_Texture;
		BufferHandle m_Buffer;
		ResourceState m_Before;
		ResourceState m_After;
	};

	// True on native Vulkan with DeviceDesc::m_ShouldUsePlannedBarriers (the default; PRISMLAB_PLANNED_BARRIERS=0 turns it off).
	bool IsUsingPlannedBarriers(const Device& device);

	// Between these two calls, render and compute passes leave the synchronization at pass boundaries to RecordTransitions.
	// The frame graph executor brackets its passes.
	//
	// Inside the bracket:
	//   - BeginRenderPass records no full barrier, nor does the first BeginComputePass after a RecordTransitions.
	//   - Attachments stay in their attachment layout after EndRenderPass, and EndComputePass records none.
	//   - A second compute pass inside one graph pass still gets a full barrier.
	//     Its dispatches may read what the first one wrote.
	//
	// Outside the bracket, and on SDL GPU, nothing changes.
	void BeginPlannedBarriers(Device& device);

	void EndPlannedBarriers(Device& device);

	// Records the transitions as one barrier (outside render and compute passes). Does nothing on SDL GPU.
	void RecordTransitions(Device& device, const ResourceTransition* transitions, u32 count);

	// Timestamps tier: a named GPU time scope (outside passes). Results are in Device::m_LastFrameGpuTimings after EndFrame.
	void BeginGPUTimer(Device& device, const char* name);

	void EndGPUTimer(Device& device);
} // namespace render
