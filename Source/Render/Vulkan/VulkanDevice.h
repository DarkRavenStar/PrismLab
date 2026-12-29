// Source/Render/Vulkan/VulkanDevice.h
// Native Vulkan 1.3 backend of render::Device.
//
// Access:
//   - Internal: only the Device*.cpp files, the frame-graph executor and the Vulkan sources include it.
//
// Resources:
//   - The native objects of each resource live in arrays indexed by the resource's HandlePool slot.
//   - So a Device handle names both the shared record (size, format) and the Vulkan objects.
//
// Binding:
//   - Compat layouts mirror SDL GPU's sets (see Device.h) so every SPIR-V blob runs on both backends.
//   - Descriptor sets for a tuple of resources are written once and cached.
//   - The cache is DescriptorSetCache.h: a fixed capacity, the set unused longest goes first.
//   - Bindless pipelines use one global heap set plus push constants.
//
// Synchronisation:
//   - One frame in flight (EndFrame waits for the GPU with any frame slot count).
//   - A full memory barrier at the start of a frame while an earlier one is still in flight.
//   - Pass-boundary memory barriers.
//   - One tracked layout per image.
//   - Attachments move to the attachment layout for a pass and back to their resting layout after it.
//   - Compute storage textures rest in GENERAL, where they are both written and sampled.

#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "../DescriptorSetCache.h"
#include "../Device.h"
#include "VulkanDriverWorkarounds.h"
#include "VulkanLoader.h"

#include "Core/BasicTypes.h"
#include "Core/VulkanAllocationCallbacks.h" // after the Vulkan headers (VulkanLoader.h)

namespace OffsetAllocator
{
	class Allocator;
} // namespace OffsetAllocator

VK_DEFINE_HANDLE(VmaAllocator)
VK_DEFINE_HANDLE(VmaAllocation)

namespace render
{
	struct FrameStats;

	namespace vulkan
	{
		// Uniform pushes of one frame: a slot's frame-data ring at creation, and the size it never grows beyond.
		inline constexpr u32 FRAME_DATA_RING_BYTES = 8u * 1024u * 1024u;
		inline constexpr u32 MAX_FRAME_DATA_RING_BYTES = 256u * 1024u * 1024u;
		// Rollovers between two waits. Each replaced ring is held until the GPU has finished with it, so this bounds what a frame
		// holds. A pass that begins after a rollover submits the recorded work and waits, which frees the replaced rings and starts
		// the count again (RecycleRolledOverFrameData): only one pass that needs more rollovers than this loses a push.
		inline constexpr u32 MAX_FRAME_DATA_ROLLOVERS = 4;
		// range of each dynamic uniform descriptor (the size SDL GPU uses)
		inline constexpr u32 UNIFORM_SECTION_BYTES = 4096;
		inline constexpr u32 CACHED_DESCRIPTOR_SETS = 4096; // rows of the resource-set cache
		// sets of each pool for sets that live one frame
		inline constexpr u32 FRAME_DESCRIPTOR_SETS = 4096;
		inline constexpr u32 SHADER_STAGE_COUNT = 3; // vertex, fragment, compute (StageIndex)
		// Uniform-only set layouts that can exist (a stage and a count of uniform slots), each with one set in the pool of
		// every frame-data ring.
		inline constexpr u32 UNIFORM_ONLY_SET_CAPACITY = SHADER_STAGE_COUNT * MAX_UNIFORM_SLOTS;
		inline constexpr u32 MAX_COMMAND_BUFFERS_PER_FRAME = 16;
		// Timestamp queries of one frame slot: frame begin/end, then begin/end per scope.
		inline constexpr u32 TIMESTAMP_QUERY_COUNT = 2 + 2 * MAX_GPU_TIMERS;

		// the key of a texture or a buffer in the descriptor-set cache and its eviction lists: the generation and the
		// index, with the top bit set for a texture so that a texture and a buffer of the same slot differ
		inline constexpr u64 TEXTURE_KEY_BIT = u64{ 1 } << 63;

		inline u64 PackTexture(render::TextureHandle handle)
		{
			return TEXTURE_KEY_BIT | (static_cast<u64>(handle.m_Generation) << 32) | handle.m_Index;
		}

		inline u64 PackBuffer(render::BufferHandle handle)
		{
			return (static_cast<u64>(handle.m_Generation) << 32) | handle.m_Index;
		}

		enum class SamplerType : u8
		{
			NONE,
			NEAREST_CLAMP, // sampled depth (shadow maps, Hi-Z build) and compute-written float data (Hi-Z levels): exact texels
			LINEAR_REPEAT, // model images (glTF default wrap)
			LINEAR_REPEAT_MIPS,
			LINEAR_CLAMP, // environment, lookup tables, frame-graph targets
			LINEAR_CLAMP_MIPS,
			SAMPLER_TYPE_COUNT,
		};

		struct VulkanBuffer
		{
			VkBuffer m_Buffer = VK_NULL_HANDLE;
			VmaAllocation m_Allocation = nullptr;
			VkDeviceAddress m_Address = 0;
			u32 m_BindlessIndex = INVALID_BINDLESS_INDEX;
			u32 m_BindlessMetadata = 0; // OffsetAllocator node of the heap slot (needed to free it)
		};

		struct VulkanTexture
		{
			VkImage m_Image = VK_NULL_HANDLE;
			// generation of the texture handle that created this image; with the slot it names one life of the texture
			u32 m_Generation = 0;
			VkImageView m_View = VK_NULL_HANDLE; // sampling: 2D or cube, every mip
			// render target: 2D, mip 0, layer 0 (same as m_View when that fits)
			VkImageView m_AttachmentView = VK_NULL_HANDLE;
			VmaAllocation m_Allocation = nullptr;
			// tracked current layout of every subresource
			VkImageLayout m_Layout = VK_IMAGE_LAYOUT_UNDEFINED;
			VkImageLayout m_RestingLayout = VK_IMAGE_LAYOUT_UNDEFINED; // layout between passes
			VkImageAspectFlags m_Aspect = 0;
			VkFormat m_Format = VK_FORMAT_UNDEFINED;
			u32 m_LayerCount = 1;
			u32 m_BindlessIndex = INVALID_BINDLESS_INDEX;
			u32 m_BindlessMetadata = 0;
			SamplerType m_SamplerType = SamplerType::NONE;
			// memory belongs to an aliasing block (not freed with the image)
			bool m_IsAliased = false;
			// Actual sampled usage of the image, independent of its resting layout.
			bool m_CanSample = false;
			// Aliased storage textures: the frame (VulkanDevice::m_FrameIndex) of the last storage write. The first write of a frame
			// discards the old contents (another image may have used the memory since).
			u64 m_StorageWriteFrame = 0;
			// Index in VulkanDevice::m_RecordedLayoutChanges of this texture's first recorded change. It goes stale when
			// that list is cleared; SetTrackedLayout checks the entry it names (slot and image) before it trusts it.
			u32 m_FirstLayoutChange = ~0u;
		};

		struct VulkanShader
		{
			VkShaderModule m_Module = VK_NULL_HANDLE;
			char m_EntryPoint[64] = {};
			u32 m_SamplerCount = 0;
			u32 m_StorageBufferCount = 0;
			u32 m_UniformBufferCount = 0;
		};

		// Set indices of the compat layouts (SDL GPU convention).
		enum CompatSet : u32
		{
			COMPAT_SET_VERTEX_RESOURCES = 0,
			COMPAT_SET_VERTEX_UNIFORMS = 1,
			COMPAT_SET_FRAGMENT_RESOURCES = 2,
			COMPAT_SET_FRAGMENT_UNIFORMS = 3,
			COMPAT_SET_COUNT = 4,
		};

		enum ComputeSet : u32
		{
			COMPUTE_SET_READ_ONLY = 0,
			COMPUTE_SET_READ_WRITE = 1,
			COMPUTE_SET_UNIFORMS = 2,
			COMPUTE_SET_COUNT = 3,
		};

		// What one set layout holds, in binding order (combined image samplers, storage images, storage buffers, dynamic uniform
		// buffers): the SPIR-V numbering SDL GPU uses inside each set.
		struct SetLayoutKey
		{
			u32 m_SamplerCount = 0;
			// compute read-write set: storage textures before the read-write buffers
			u32 m_StorageImageCount = 0;
			u32 m_StorageBufferCount = 0;
			u32 m_UniformCount = 0;
			VkShaderStageFlags m_Stages = 0;
		};

		struct SetLayoutEntry
		{
			SetLayoutKey m_Key;
			VkDescriptorSetLayout m_Layout = VK_NULL_HANDLE;
			// Uniform-only layouts: one set per frame slot with objects, indexed by the slot, over that slot's frame-data ring.
			// A slot's set is written anew when its ring is replaced.
			VkDescriptorSet m_UniformSet[FRAME_SLOT_COUNT] = {};
		};

		struct VulkanGraphicsPipeline
		{
			VkPipeline m_Pipeline = VK_NULL_HANDLE;
			VkPipelineLayout m_Layout = VK_NULL_HANDLE;
			u32 m_SetLayouts[COMPAT_SET_COUNT] = {}; // indices into VulkanDevice::m_SetLayouts
			SetLayoutKey m_SetKeys[COMPAT_SET_COUNT];
			u32 m_VertexSlotMask = 0; // one bit per vertex buffer slot the pipeline reads
			bool m_IsBindless = false;
		};

		struct VulkanComputePipeline
		{
			VkPipeline m_Pipeline = VK_NULL_HANDLE;
			VkPipelineLayout m_Layout = VK_NULL_HANDLE;
			u32 m_SetLayouts[COMPUTE_SET_COUNT] = {};
			SetLayoutKey m_SetKeys[COMPUTE_SET_COUNT];
		};

		// Objects whose last use may still be in the recorded command buffer: destroyed after the frame's wait.
		struct DeferredDestroy
		{
			VkBuffer m_Buffer = VK_NULL_HANDLE;
			VkImage m_Image = VK_NULL_HANDLE;
			VkImageView m_Views[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
			VmaAllocation m_Allocation = nullptr;
			VkPipeline m_Pipeline = VK_NULL_HANDLE;
			VkPipelineLayout m_PipelineLayout = VK_NULL_HANDLE;
			VkShaderModule m_Module = VK_NULL_HANDLE;
			VkDescriptorSet m_CachedSet = VK_NULL_HANDLE;
			// of a replaced frame-data ring, with its uniform sets
			VkDescriptorPool m_DescriptorPool = VK_NULL_HANDLE;
			VkSampler m_Sampler = VK_NULL_HANDLE;
			VmaAllocation m_AliasingBlock = nullptr; // freed after the images placed in it
			// Bindless heap slots, freed with the image or buffer: a slot reused at once would let a resource created later in the
			// same frame rewrite a descriptor that recorded commands still read (the heap is UPDATE_AFTER_BIND, not
			// UPDATE_UNUSED_WHILE_PENDING).
			u32 m_TextureSlot = INVALID_BINDLESS_INDEX;
			u32 m_TextureSlotMetadata = 0; // OffsetAllocator node of the slot
			u32 m_BufferSlot = INVALID_BINDLESS_INDEX;
			u32 m_BufferSlotMetadata = 0;
		};

		// State recorded per stage between draws: what is bound, and whether the descriptor sets must be bound again. A
		// bind call sets the resource flag only when a bound handle changes; a pipeline change, a new pass and the
		// destruction of a bound resource set it too.
		struct StageBindings
		{
			BufferHandle m_StorageBuffers[MAX_BOUND_STORAGE_BUFFERS];
			TextureHandle m_Textures[MAX_BOUND_TEXTURES];
			// per texture slot; invalid = the texture's own sampler kind
			SamplerHandle m_Samplers[MAX_BOUND_TEXTURES];
			u32 m_UniformOffsets[MAX_UNIFORM_SLOTS] = {};
			// A bit for each uniform slot whose last push found no room in the ring: draws and dispatches that read one are skipped.
			u32 m_LostUniformSlots = 0;
			bool m_AreResourcesDirty = true;
			bool m_AreUniformsDirty = true;
		};

		// The buffer uniform pushes are bumped into (persistently mapped, written by the CPU) and the pool of the uniform-only
		// sets that point at it. Each frame slot has its own. Another ring replaces all of it: a larger one
		// (GrowFrameDataRing) or, when it cannot grow, a fresh one of the same size (RollOverFrameDataRing).
		struct FrameDataRing
		{
			VkBuffer m_Buffer = VK_NULL_HANDLE;
			VmaAllocation m_Allocation = nullptr;
			u8* m_Memory = nullptr;
			VkDescriptorPool m_SetPool = VK_NULL_HANDLE;
			u32 m_Capacity = 0; // bytes of m_Buffer
			u32 m_PeakBytesThisFrame = 0;
			u32 m_RolloversThisFrame = 0;
		};

		struct CommandQueue
		{
			VkQueue m_Queue = VK_NULL_HANDLE;
			u32 m_Family = 0;
			VkSemaphore m_Timeline = VK_NULL_HANDLE;
			u64 m_TimelineValue = 0; // last value signalled by a submission
		};

		// An image layout the recording command buffer changes. The tracked layout moves at record time, so a submission
		// that is refused puts the previous one back (the GPU never made the change).
		struct RecordedLayoutChange
		{
			u32 m_TextureSlot = 0;
			// the slot may hold another texture by the time the layout is put back; a reused slot gets a new generation, and a
			// driver may hand a new image the handle value of a destroyed one, so both are kept
			VkImage m_Image = VK_NULL_HANDLE;
			u32 m_TextureGeneration = 0;
			VkImageLayout m_PreviousLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		};

		// Failures a test orders, each one consumed by the next operation it names. All clear outside tests.
		struct VulkanFaults
		{
			bool m_ShouldFailGraphicsSubmit = false;
			bool m_ShouldFailComputeSubmit = false;
			bool m_ShouldFailMappedBufferAllocation = false;
			bool m_ShouldFailSetLayout = false;
		};

		// The command buffers one frame records for one queue, from a pool that is reset as a whole.
		struct FrameCommands
		{
			VkCommandPool m_Pool = VK_NULL_HANDLE;
			VkCommandBuffer m_CommandBuffers[MAX_COMMAND_BUFFERS_PER_FRAME] = {};
			u32 m_UsedCommandBuffers = 0;
		};

		// What one frame slot (FrameSlots.h) records with and writes into. BeginVulkanFrame starts the current slot's objects
		// and rings over; the other slot's stay as its frame left them.
		struct VulkanFrameSlot
		{
			FrameCommands m_GraphicsCommands;
			FrameCommands m_ComputeCommands; // async-compute tier; otherwise empty
			// Pools of the sets the cache cannot take (the open frame has used every row): they live until the slot's next
			// BeginFrame resets them. A pool is added when the earlier ones are full, and kept for later frames.
			std::vector<VkDescriptorPool> m_FramePools;
			// Frame data: uniform pushes, bump-allocated, host-visible, read through dynamic uniform descriptors.
			FrameDataRing m_FrameData;
			// Upload ring: UPLOAD_RING_BYTES, persistently mapped. While the slot is the current one,
			// Device::m_UploadRingMemory is m_UploadRingMemory.
			VkBuffer m_UploadRing = VK_NULL_HANDLE;
			VmaAllocation m_UploadRingAllocation = nullptr;
			u8* m_UploadRingMemory = nullptr;
			// the slot's TIMESTAMP_QUERY_COUNT queries of VulkanDevice::m_TimestampPool
			u32 m_TimestampFirstQuery = 0;
			// Completion tokens of the frame that recorded into the slot last: the timeline value of the last ACCEPTED graphics and
			// compute submission (0 = none), set only after vkQueueSubmit2 succeeded, never for a failed submit. The slot's pools and
			// rings may be reset once both values are reached (WaitForSlotTokens); m_FrameIndex is that frame's
			// VulkanDevice::m_FrameIndex, which AdvanceCompletedFrames turns into m_CompletedFrameIndex.
			u64 m_GraphicsToken = 0;
			u64 m_ComputeToken = 0;
			u64 m_FrameIndex = 0;
		};

		struct VulkanDevice
		{
			VkInstance m_Instance = VK_NULL_HANDLE;
			VkDebugUtilsMessengerEXT m_Messenger = VK_NULL_HANDLE;
			VkSurfaceKHR m_Surface = VK_NULL_HANDLE;
			VkPhysicalDevice m_PhysicalDevice = VK_NULL_HANDLE;
			VkDevice m_Device = VK_NULL_HANDLE;
			VmaAllocator m_Allocator = nullptr;
			// CPU memory (DeviceDesc::m_Allocator): the driver and VMA allocate through m_AllocationCallbacks, which point at
			// m_CallbackStorage over m_LibraryAllocator (Core/VulkanAllocationCallbacks.h).
			core::Allocator m_CpuAllocator = core::HeapAllocator();
			core::LibraryAllocator m_LibraryAllocator;
			VkAllocationCallbacks m_CallbackStorage = {};
			const VkAllocationCallbacks* m_AllocationCallbacks = nullptr;
			VkPhysicalDeviceProperties m_Properties = {};
			// driver bugs worked around on this device, decided from m_Properties when the device is created
			DriverWorkarounds m_DriverWorkarounds;
			VkPhysicalDeviceMemoryProperties m_MemoryProperties = {};
			CommandQueue m_Graphics;
			CommandQueue m_Compute; // async-compute tier: a compute-only family; otherwise unused
			// One row per slot; only the first Device::m_FrameSlotCount have Vulkan objects.
			VulkanFrameSlot m_FrameSlots[FRAME_SLOT_COUNT];
			u32 m_CurrentFrameSlot = 0; // Device::m_CurrentFrameSlot of the open (or last) frame
			// graphics, compute: concurrent sharing for buffers when they differ
			u32 m_QueueFamilies[2] = {};
			u32 m_QueueFamilyCount = 1;
			// Errors and warnings reported by the validation layer since creation. Atomic: the layer calls back on the thread that
			// made the Vulkan call. Pipelines are created on the recording thread; creating them on other threads would
			// also need a lock around the device's pipeline pools and set layouts, which have none.
			std::atomic<u32> m_ValidationMessages{ 0 };
			// The validation layer is loaded and its message callback is installed, so m_ValidationMessages can count (a count of 0
			// means "nothing reported" only when this is true).
			bool m_IsValidationActive = false;
			// VK_EXT_debug_utils enabled on this instance (names and labels)
			bool m_HasDebugUtils = false;

			// Resources, indexed by HandlePool slot.
			std::vector<VulkanBuffer> m_Buffers;
			std::vector<VulkanTexture> m_Textures;
			// Slots of m_Textures that may still need their first layout (Core/PendingSlots.h; MAX_TEXTURES reserved), so a pass
			// does not scan the table. A slot leaves at the next pass that finds or gives it a layout, or with its texture.
			// No lock, like the tables: textures are created and destroyed on the recording thread only.
			std::vector<u32> m_PendingLayoutTextureSlots;
			std::vector<VulkanShader> m_Shaders;
			std::vector<VulkanGraphicsPipeline> m_GraphicsPipelines;
			std::vector<VulkanComputePipeline> m_ComputePipelines;
			VkSampler m_Samplers[static_cast<u32>(SamplerType::SAMPLER_TYPE_COUNT)] = {};
			std::vector<VkSampler> m_ExplicitSamplers; // Device::m_Samplers slots (CreateSampler)
			VkPipelineCache m_PipelineCache = VK_NULL_HANDLE;
			std::string m_PipelineCachePath;
			// DeviceDesc::m_PipelineCacheDirectory; empty = the preference folder
			std::string m_PipelineCacheDirectory;
			// blob bytes the cache was created with (0: cold start)
			u64 m_PipelineCacheLoadedBytes = 0;
			u64 m_PipelineCacheSavedBytes = 0; // blob bytes the last successful save wrote

			// Compat binding.
			std::vector<SetLayoutEntry> m_SetLayouts;
			u32 m_EmptySetLayout = 0;
			// cached resource sets (freed individually)
			VkDescriptorPool m_CachePool = VK_NULL_HANDLE;
			// A resource set is written once for one tuple of resources (immutable bind groups) and reused every
			// frame; it is freed, never rewritten. The table says which row holds which tuple, m_CachedSets has the row's set.
			DescriptorSetCache m_DescriptorSetCache;
			// CACHED_DESCRIPTOR_SETS rows, VK_NULL_HANDLE where empty
			std::vector<VkDescriptorSet> m_CachedSets;
			// the pool of the current slot's m_FramePools that sets are taken from now
			u32 m_FramePoolIndex = 0;

			// Bindless heap.
			VkDescriptorSetLayout m_HeapLayout = VK_NULL_HANDLE;
			VkDescriptorPool m_HeapPool = VK_NULL_HANDLE;
			VkDescriptorSet m_HeapSet = VK_NULL_HANDLE;
			VkPipelineLayout m_BindlessPipelineLayout = VK_NULL_HANDLE;
			// Heap ranges come from Aaltonen's OffsetAllocator (O(1) allocate and free, ThirdParty/offset_allocator); one slot per
			// resource, ranges (a material's texture table) use the same call with a size.
			OffsetAllocator::Allocator* m_TextureIndices = nullptr;
			OffsetAllocator::Allocator* m_BufferIndices = nullptr;
			// textures created while the heap was full (logged once, on the first)
			u32 m_TexturesWithoutBindlessIndex = 0;
			// storage buffers created while the heap was full (logged once, on the first)
			u32 m_BuffersWithoutBindlessIndex = 0;

			// bytes the open frame has used of its slot's frame-data ring
			u32 m_FrameDataOffset = 0;
			// since the frame began or the last recycle, at most MAX_FRAME_DATA_ROLLOVERS
			u32 m_FrameDataRolloverCount = 0;
			u32 m_FrameDataLifetimePeakBytes = 0;
			u32 m_FrameDataLifetimePeakCapacityBytes = 0;
			u32 m_FrameDataLifetimePeakRollovers = 0;
			// Work of the open frame is missing (a uniform push found no room after growth and rollover, or a submission was
			// refused): EndFrame returns false and copies out no readback.
			bool m_HasLostWork = false;
			u32 m_UniformAlignment = 256;
			VulkanFaults m_Faults;
			// The layout changes of the command buffer being recorded, emptied when it is submitted.
			std::vector<RecordedLayoutChange> m_RecordedLayoutChanges;

			// Timestamps.
			// FRAME_SLOT_COUNT ranges of TIMESTAMP_QUERY_COUNT queries
			VkQueryPool m_TimestampPool = VK_NULL_HANDLE;
			u32 m_TimestampCount = 0; // written this frame
			const char* m_TimerNames[MAX_GPU_TIMERS] = {};
			u32 m_TimerStack[MAX_GPU_TIMERS] = {};
			u32 m_TimerDepth = 0;
			u32 m_TimerCount = 0;
			// valid low bits of a timestamp on the graphics queue family (VkQueueFamilyProperties::timestampValidBits)
			u32 m_TimestampValidBits = 0;

			// Recording state.
			// m_Graphics, or m_Compute inside BeginAsyncCompute
			CommandQueue* m_RecordingQueue = nullptr;
			VkCommandBuffer m_CommandBuffer = VK_NULL_HANDLE;
			bool m_IsFrameOpen = false;
			// A wait on the graphics timeline failed (device lost, out of memory): the GPU may still read what was submitted, so the
			// deferred destroys stay queued (DestroyVulkanDevice runs them after vkDeviceWaitIdle) and no new frame begins.
			bool m_IsDeviceLost = false;
			bool m_IsRenderPassOpen = false;
			// Set by a bind that named a dead buffer: the command buffer still holds the one bound before, so draws that would
			// read it are skipped until a bind of that slot succeeds.
			u32 m_BrokenVertexSlots = 0; // one bit per vertex buffer slot
			bool m_IsIndexBindingBroken = false;
			bool m_IsComputePassOpen = false;
			// the next graphics submission waits for this compute timeline value
			u64 m_ComputeWaitValue = 0;
			// the open pass's attachments: every colour and its resolve texture, the depth and its resolve texture (moved to
			// rest when the pass ends)
			TextureHandle m_PassAttachments[2 * MAX_COLOR_ATTACHMENTS + 2];
			u32 m_PassAttachmentCount = 0;
			u32 m_GraphicsPipeline = INVALID_BINDLESS_INDEX; // slot of the bound pipeline
			u32 m_ComputePipeline = INVALID_BINDLESS_INDEX;
			// Handle generations of the two bound pipelines: slot and generation together tell a rebind of the same pipeline
			// from a new pipeline created in a destroyed one's slot. Meaningful only while the slot above is valid.
			u32 m_GraphicsPipelineGeneration = 0;
			u32 m_ComputePipelineGeneration = 0;
			StageBindings m_Stages[SHADER_STAGE_COUNT]; // indexed by StageIndex
			BufferHandle m_ComputeReadWrite[MAX_BOUND_STORAGE_BUFFERS];
			u32 m_ComputeReadWriteCount = 0;
			TextureHandle m_ComputeReadWriteTextures[MAX_BOUND_STORAGE_TEXTURES];
			u32 m_ComputeReadWriteTextureCount = 0;
			u64 m_FrameIndex = 0; // counts BeginVulkanFrame calls
			// newest m_FrameIndex such that it and EVERY earlier frame have finished (all their accepted graphics and compute
			// submissions, partial ones included). Contiguous, not merely the newest finished: cached descriptor sets, deferred destroys
			// and rings are released against it.
			u64 m_CompletedFrameIndex = 0;
			std::vector<DeferredDestroy> m_DeferredDestroys;
			// Per row of m_DeferredDestroys: the m_FrameIndex after whose completion the row may go (never decreasing).
			std::vector<u64> m_DeferredDestroyFrames;
			// The window's own submissions (the editor's UI pass) also sample device textures, outside the frame accounting
			// above: BeginVulkanExternalFrame numbers one as it is submitted, FinishVulkanExternalFrame says up to which one
			// has finished. A row also waits for the next one to be numbered (its draw data may name the resource) and so for
			// every one before it. Nothing is counted, and no row waits, until the first BeginVulkanExternalFrame.
			u64 m_ExternalFrameBegun = 0;
			u64 m_ExternalFrameCompleted = 0;
			bool m_HasExternalFrames = false;
			// Per row of m_DeferredDestroys: the external frame after whose completion the row may go (0 = none; never decreasing).
			std::vector<u64> m_DeferredDestroyExternalFrames;
			// Planned barriers (BeginPlannedBarriers): inside the bracket, pass boundaries are synchronized by RecordTransitions;
			// m_IsPassEntryPlanned says the transitions for the next pass were just recorded (consumed by the next Begin*Pass).
			bool m_IsInPlannedBarriers = false;
			bool m_IsPassEntryPlanned = false;
			// scratch of RecordVulkanTransitions, kept to reuse its memory
			std::vector<VkMemoryBarrier2> m_PlannedMemoryBarriers;
			std::vector<VkImageMemoryBarrier2> m_PlannedImageBarriers;
			std::vector<VkBufferMemoryBarrier2> m_PlannedBufferBarriers;
		};

		// The frame-data ring of the open (or last) frame's slot: pushes write it, and the uniform sets bound for that slot
		// read it.
		inline FrameDataRing& GetCurrentFrameDataRing(VulkanDevice& vk)
		{
			return vk.m_FrameSlots[vk.m_CurrentFrameSlot].m_FrameData;
		}

		enum StageIndex : u32
		{
			STAGE_VERTEX = 0,
			STAGE_FRAGMENT = 1,
			STAGE_COMPUTE = 2,
		};

		// -------------------------------------------------------------------------------------- the device and its resources
		// Appends one skipped physical device and its reason ("<name>: <reason>", separated by "; ") into `buffer`, preserving
		// earlier candidates' reasons instead of keeping only the last device's. Truncates cleanly at `bufferSize`.
		void AppendPhysicalDeviceRejection(char* buffer, u32 bufferSize, const char* deviceName, const char* reason);

		// Creates the instance and device, probes the baseline and the tiers into device.m_Capabilities. On failure writes the
		// reason (shown by --caps when the probe falls back to SDL GPU) and leaves the device empty.
		bool CreateVulkanDevice(Device& device, const DeviceDesc& desc, char* reason, u32 reasonSize);

		void DestroyVulkanDevice(Device& device);

		// Resource creation for a pool slot the caller has allocated; false on failure (the caller frees the slot).
		bool CreateVulkanBuffer(Device& device, BufferHandle handle, const BufferDesc& desc);

		void DestroyVulkanBuffer(Device& device, BufferHandle handle);

		bool CreateVulkanTexture(Device& device, TextureHandle handle, const TextureDesc& desc);

		void DestroyVulkanTexture(Device& device, TextureHandle handle);

		// Call when the texture in `slot` is left in UNDEFINED. It is listed only if a pass owes it a first layout: it is not
		// aliased and it rests in a layout shaders read it in.
		void AddPendingLayoutTexture(VulkanDevice& vk, u32 slot);

		// Aliasing tier: a texture placed at `offset` inside `allocation` (memory owned by the caller).
		bool CreateVulkanAliasedTexture
		(
			Device& device,
			TextureHandle handle,
			const TextureDesc& desc,
			VmaAllocation allocation,
			u64 offset
		);

		bool CreateVulkanShader(Device& device, ShaderHandle handle, const ShaderDesc& desc);

		void DestroyVulkanShader(Device& device, ShaderHandle handle);

		bool CreateVulkanGraphicsPipeline(Device& device, GraphicsPipelineHandle handle, const GraphicsPipelineDesc& desc);

		void DestroyVulkanGraphicsPipeline(Device& device, GraphicsPipelineHandle handle);

		bool CreateVulkanComputePipeline(Device& device, ComputePipelineHandle handle, const ComputePipelineDesc& desc);

		bool CreateVulkanSampler(Device& device, SamplerHandle handle, const SamplerDesc& desc);

		void DestroyVulkanSampler(Device& device, SamplerHandle handle);

		// The cache key word of an explicit sampler (textures and buffers have their own tags).
		inline u64 PackSampler(SamplerHandle handle)
		{
			return (u64{ 1 } << 62) | (static_cast<u64>(handle.m_Generation) << 32) | handle.m_Index;
		}

		void DestroyVulkanComputePipeline(Device& device, ComputePipelineHandle handle);

		void SetObjectName(const VulkanDevice& vk, VkObjectType type, u64 object, const char* name);

		// Appends a pool to the slot's m_FramePools; false when it cannot be created.
		bool AddFrameDescriptorPool(VulkanDevice& vk, VulkanFrameSlot& slot);

		// Replaces a frame pool by a new empty one (the old pool is destroyed), for drivers where vkResetDescriptorPool leaks;
		// false (the pool kept as it was) when the new one cannot be created.
		bool ReplaceFrameDescriptorPool(VulkanDevice& vk, VkDescriptorPool& pool);

		// Replaces the current slot's frame-data ring by one that holds `requiredBytes`, with that slot's uniform sets over it,
		// and marks the stages' uniforms to be bound again. The uniform slots keep their offsets and data. The old ring and its
		// sets go after the frame's wait; the other frame slots keep theirs. False, with the old ring still in place, when that
		// is more than MAX_FRAME_DATA_RING_BYTES or a Vulkan object cannot be created.
		bool GrowFrameDataRing(VulkanDevice& vk, u64 requiredBytes);

		// The same replacement at the current capacity, with every stage's uniform slots packed at the new ring's start; used
		// when the ring cannot grow. False, with the old ring still in place, when the frame has had MAX_FRAME_DATA_ROLLOVERS,
		// a Vulkan object cannot be created or the slots do not fit.
		bool RollOverFrameDataRing(VulkanDevice& vk);

		VkFormat ToVulkanFormat(TextureFormat format);

		// The image create info CreateVulkanTexture would use (aliasing: memory requirements of a texture before placing it).
		VkImageCreateInfo MakeImageInfo(const VulkanDevice& vk, const TextureDesc& desc);

		// Queues `item` behind the open (or last) frame: freed once that frame finished (RunDeferredDestroys).
		void QueueDeferredDestroy(VulkanDevice& vk, const DeferredDestroy& item);

		// Frees the queued rows whose frame is at most `completedFrame`; nothing while the device is lost.
		void RunDeferredDestroys(VulkanDevice& vk, u64 completedFrame);

		// ----------------------------------------------------------------------------------- frames, recording and transfers
		bool BeginVulkanFrame(Device& device);

		void CopyFrameDataStats(const VulkanDevice& vk, FrameStats& stats);

		// copies Device::m_TextureReadbacks and m_BufferReadbacks, submits, waits
		bool EndVulkanFrame(Device& device);

		[[nodiscard]] bool RecordVulkanTextureReadback(Device& device, TextureReadback& request);

		void FlushVulkanUploads(Device& device);

		// The current slot's upload ring is full: record the pending copies, submit, wait, reset the slot's command pool, start a
		// new command buffer and the ring over. False when the submit, the wait or the new command buffer failed (the upload is then
		// refused).
		bool RecycleVulkanUploadRing(Device& device);

		bool BeginVulkanRenderPass(Device& device, const RenderPassDesc& desc);

		void EndVulkanRenderPass(Device& device);

		void BindVulkanGraphicsPipeline(Device& device, GraphicsPipelineHandle pipeline);

		void BindVulkanVertexBuffers
		(
			Device& device,
			u32 firstSlot,
			const BufferHandle* buffers,
			u32 count,
			const u32* byteOffsets
		);

		void BindVulkanIndexBuffer(Device& device, BufferHandle buffer, IndexType indexType);

		void BindVulkanStorageBuffers(Device& device, StageIndex stage, u32 firstSlot, const BufferHandle* buffers, u32 count);

		// `samplers` may be nullptr (every texture with its own sampler kind).
		void BindVulkanTextures
		(
			Device& device,
			StageIndex stage,
			u32 firstSlot,
			const TextureHandle* textures,
			const SamplerHandle* samplers,
			u32 count
		);

		void PushVulkanUniforms(Device& device, StageIndex stage, u32 slot, const void* data, u32 size);

		void PushVulkanConstants(Device& device, const void* data, u32 size);

		// The draws return false when nothing was recorded (a broken binding, no pipeline, a lost uniform slot).
		bool VulkanDraw(Device& device, u32 vertexCount, u32 instanceCount, u32 firstVertex, u32 firstInstance);

		bool VulkanDrawIndexed
		(
			Device& device,
			u32 indexCount,
			u32 instanceCount,
			u32 firstIndex,
			i32 vertexOffset,
			u32 firstInstance
		);

		bool VulkanDrawIndexedIndirect(Device& device, BufferHandle arguments, u32 offset, u32 drawCount);

		bool VulkanDrawIndexedIndirectCount
		(
			Device& device,
			BufferHandle arguments,
			u32 offset,
			BufferHandle countBuffer,
			u32 countOffset,
			u32 maxDrawCount
		);

		bool BeginVulkanComputePass
		(
			Device& device,
			const TextureHandle* readWriteTextures,
			u32 readWriteTextureCount,
			const BufferHandle* readWriteBuffers,
			u32 readWriteBufferCount
		);

		void BindVulkanComputePipeline(Device& device, ComputePipelineHandle pipeline);

		void VulkanDispatch(Device& device, u32 groupCountX, u32 groupCountY, u32 groupCountZ);

		void EndVulkanComputePass(Device& device);

		void BeginVulkanAsyncCompute(Device& device);

		void EndVulkanAsyncCompute(Device& device);

		void PushVulkanDebugGroup(Device& device, const char* name);

		void PopVulkanDebugGroup(Device& device);

		void BeginVulkanGPUTimer(Device& device, const char* name);

		void EndVulkanGPUTimer(Device& device);

		void BeginVulkanPlannedBarriers(Device& device);

		void EndVulkanPlannedBarriers(Device& device);

		void RecordVulkanTransitions(Device& device, const ResourceTransition* transitions, u32 count);

		// Called when a resource (packed handle) is destroyed: empties the stage and compute read-write slots that hold it,
		// marks their stages dirty and lists it for the cache's next sweep, which removes the cached descriptor sets naming it
		// before another set is looked up.
		void ForgetCachedSets(VulkanDevice& vk, u64 packedResource);
	} // namespace vulkan
} // namespace render
