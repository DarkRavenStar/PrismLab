// Source/Render/Vulkan/VulkanDevice.cpp
// Native Vulkan backend, objects that live across frames: descriptor pools, the frame-data ring, destroys that wait for
// their frame, object names, the presentation surface and external frames.

#include <algorithm>
#include <cstring>

#include "SDL3/SDL.h"
#include "SDL3/SDL_vulkan.h"

#include "../FrameDataRing.h"
#include "VulkanDeviceParts.h"
#include "VulkanMemory.h"
#include "VulkanPresentation.h"
#include "offsetAllocator.hpp"

#include "Core/Log.h"

namespace
{

	// Copies every uniform section of the old ring packed from the start of the new one, recording each new offset and the
	// end of the packed data in `cursor`; false (the new ring destroyed) when the sections do not fit in `capacity`.
	bool CopyPackedUniformSections
	(
		render::vulkan::VulkanDevice& vk,
		const render::vulkan::FrameDataRing& ring,
		render::vulkan::FrameDataRing& grown,
		u32 capacity,
		u32 (&packedOffsets)[render::vulkan::SHADER_STAGE_COUNT][render::MAX_UNIFORM_SLOTS],
		u64& cursor
	)
	{
		// One flat loop over every (stage, slot) pair, stage-major.
		const u32 sectionCount = render::vulkan::SHADER_STAGE_COUNT * render::MAX_UNIFORM_SLOTS;

		for (u32 sectionIndex = 0; sectionIndex < sectionCount; ++sectionIndex)
		{
			const u32 stageIndex = sectionIndex / render::MAX_UNIFORM_SLOTS;
			const u32 slot = sectionIndex % render::MAX_UNIFORM_SLOTS;
			cursor = render::AlignFrameDataOffset(cursor, vk.m_UniformAlignment);

			if (cursor + render::vulkan::UNIFORM_SECTION_BYTES > capacity)
			{
				DestroyFrameDataRing(vk, grown);

				return false;
			}

			packedOffsets[stageIndex][slot] = static_cast<u32>(cursor);
			std::memcpy
			(
				grown.m_Memory + cursor,
				ring.m_Memory + vk.m_Stages[stageIndex].m_UniformOffsets[slot],
				render::vulkan::UNIFORM_SECTION_BYTES
			);

			cursor += render::vulkan::UNIFORM_SECTION_BYTES;
		}

		return true;
	}

	// Copies each uniform section to the same offset in the grown ring.
	static void CopyUniformSectionsInPlace
	(
		const render::vulkan::VulkanDevice& vk,
		const render::vulkan::FrameDataRing& ring,
		render::vulkan::FrameDataRing& grown
	)
	{
		for (const render::vulkan::StageBindings& stage : vk.m_Stages)
		{
			for (const u32 offset : stage.m_UniformOffsets)
			{
				const u8* old = ring.m_Memory + offset;
				std::memcpy(grown.m_Memory + offset, old, render::vulkan::UNIFORM_SECTION_BYTES);
			}
		}
	}

	// Points every stage's uniform slots at their packed offsets and moves the frame-data cursor there.
	static void ApplyPackedUniformOffsets
	(
		render::vulkan::VulkanDevice& vk,
		const u32 (&packedOffsets)[render::vulkan::SHADER_STAGE_COUNT][render::MAX_UNIFORM_SLOTS],
		u64 cursor
	)
	{
		for (u32 stageIndex = 0; stageIndex < render::vulkan::SHADER_STAGE_COUNT; ++stageIndex)
		{
			for (u32 slot = 0; slot < render::MAX_UNIFORM_SLOTS; ++slot)
			{
				vk.m_Stages[stageIndex].m_UniformOffsets[slot] = packedOffsets[stageIndex][slot];
			}
		}

		vk.m_FrameDataOffset = static_cast<u32>(cursor);
	}

	bool ReplaceFrameDataRing(render::vulkan::VulkanDevice& vk, u32 capacity, bool arePackedSlots)
	{
		render::vulkan::FrameDataRing grown;

		if (!CreateFrameDataRing(vk, capacity, grown))
		{
			return false;
		}

		// Only the current slot's ring and sets are replaced: the other slots' frames go on reading theirs.
		render::vulkan::FrameDataRing& ring = GetCurrentFrameDataRing(vk);

		// Every new set before anything is replaced, in the order of the layouts.
		VkDescriptorSet sets[render::vulkan::UNIFORM_ONLY_SET_CAPACITY] = {};
		u32 setCount = 0;

		for (const render::vulkan::SetLayoutEntry& entry : vk.m_SetLayouts)
		{
			if (!IsUniformOnly(entry.m_Key))
			{
				continue;
			}

			const VkDescriptorSet set = setCount < render::vulkan::UNIFORM_ONLY_SET_CAPACITY
				? AllocateUniformSet(vk, grown, entry.m_Layout, entry.m_Key.m_UniformCount)
				: VK_NULL_HANDLE;

			if (set == VK_NULL_HANDLE)
			{
				DestroyFrameDataRing(vk, grown);

				return false;
			}

			sets[setCount++] = set;
		}

		// Recorded commands go on reading the old ring through the old sets.
		const u32 flushSize = std::min(vk.m_FrameDataOffset, ring.m_Capacity);
		FlushMapped(vk, ring.m_Allocation, 0, flushSize);
		// Later draws read the new ring, so the data of each uniform slot is copied to it: to the same offsets, or packed at
		// its start. Reading mapped memory is slow, and this happens only when the ring is replaced.
		u32 packedOffsets[render::vulkan::SHADER_STAGE_COUNT][render::MAX_UNIFORM_SLOTS] = {};
		u64 cursor = 0;

		if (arePackedSlots)
		{
			if (!CopyPackedUniformSections(vk, ring, grown, capacity, packedOffsets, cursor))
			{
				return false;
			}
		}
		else
		{
			CopyUniformSectionsInPlace(vk, ring, grown);
		}

		grown.m_PeakBytesThisFrame = ring.m_PeakBytesThisFrame;
		grown.m_RolloversThisFrame = ring.m_RolloversThisFrame;
		vk.m_FrameDataLifetimePeakCapacityBytes = std::max(vk.m_FrameDataLifetimePeakCapacityBytes, capacity);

		render::vulkan::DeferredDestroy old;
		old.m_Buffer = ring.m_Buffer;
		old.m_Allocation = ring.m_Allocation;
		old.m_DescriptorPool = ring.m_SetPool;
		ring = grown;

		if (arePackedSlots)
		{
			ApplyPackedUniformOffsets(vk, packedOffsets, cursor);
		}

		u32 nextSet = 0;

		for (render::vulkan::SetLayoutEntry& entry : vk.m_SetLayouts)
		{
			if (IsUniformOnly(entry.m_Key))
			{
				entry.m_UniformSet[vk.m_CurrentFrameSlot] = sets[nextSet++];
			}
		}

		for (render::vulkan::StageBindings& stage : vk.m_Stages)
		{
			stage.m_AreUniformsDirty = true;
		}

		DestroyOrDefer(vk, old);

		return true;
	}
} // namespace

namespace render
{
	namespace vulkan
	{
		// A pool for `maxSets` resource sets of the compat layouts.
		bool CreateDescriptorPool
		(
			render::vulkan::VulkanDevice& vk,
			u32 maxSets,
			VkDescriptorPoolCreateFlags flags,
			VkDescriptorPool* pool
		)
		{
			const VkDescriptorPoolSize poolSizes[] =
			{
				{
					.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
					.descriptorCount = render::vulkan::CACHED_DESCRIPTOR_SETS * 4,
				},
				{ .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = render::vulkan::CACHED_DESCRIPTOR_SETS },
				{ .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = render::vulkan::CACHED_DESCRIPTOR_SETS * 4 },
			};

			const VkDescriptorPoolCreateInfo info =
			{
				.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
				.flags = flags,
				.maxSets = maxSets,
				.poolSizeCount = static_cast<u32>(sizeof poolSizes / sizeof poolSizes[0]),
				.pPoolSizes = poolSizes,
			};

			return vkCreateDescriptorPool(vk.m_Device, &info, vk.m_AllocationCallbacks, pool) == VK_SUCCESS;
		}

		bool IsUniformOnly(const render::vulkan::SetLayoutKey& key)
		{
			return key.m_UniformCount > 0 &&
				key.m_SamplerCount == 0 &&
				key.m_StorageImageCount == 0 &&
				key.m_StorageBufferCount == 0;
		}

		void DestroyFrameDataRing(render::vulkan::VulkanDevice& vk, render::vulkan::FrameDataRing& ring)
		{
			if (ring.m_SetPool != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorPool(vk.m_Device, ring.m_SetPool, vk.m_AllocationCallbacks);
			}

			DestroyMappedBuffer(vk, ring.m_Buffer, ring.m_Allocation);
			ring = render::vulkan::FrameDataRing{};
		}

		// A ring of `capacity` bytes with an empty pool for the uniform-only sets; false, with nothing left behind, on failure.
		bool CreateFrameDataRing(render::vulkan::VulkanDevice& vk, u32 capacity, render::vulkan::FrameDataRing& ring)
		{
			ring.m_Buffer = CreateMappedBuffer
			(
				vk,
				capacity,
				VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
				&ring.m_Allocation,
				reinterpret_cast<void**>(&ring.m_Memory),
				"FrameData"
			);

			if (ring.m_Buffer == VK_NULL_HANDLE)
			{
				return false;
			}

			const VkDescriptorPoolSize poolSize =
			{
				.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
				.descriptorCount = render::vulkan::UNIFORM_ONLY_SET_CAPACITY * render::MAX_UNIFORM_SLOTS,
			};

			const VkDescriptorPoolCreateInfo info =
			{
				.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
				.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, // a layout that fails gives its sets back
				.maxSets = render::vulkan::UNIFORM_ONLY_SET_CAPACITY,
				.poolSizeCount = 1,
				.pPoolSizes = &poolSize,
			};

			if (vkCreateDescriptorPool(vk.m_Device, &info, vk.m_AllocationCallbacks, &ring.m_SetPool) != VK_SUCCESS)
			{
				ring.m_SetPool = VK_NULL_HANDLE;
				DestroyFrameDataRing(vk, ring);

				return false;
			}

			ring.m_Capacity = capacity;

			return true;
		}

		// The one set of a uniform-only layout: every binding points at the ring's buffer, and draws pass dynamic offsets.
		VkDescriptorSet AllocateUniformSet
		(
			render::vulkan::VulkanDevice& vk,
			const render::vulkan::FrameDataRing& ring,
			VkDescriptorSetLayout layout,
			u32 uniformCount
		)
		{
			const VkDescriptorSetAllocateInfo allocate =
			{
				.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
				.descriptorPool = ring.m_SetPool,
				.descriptorSetCount = 1,
				.pSetLayouts = &layout,
			};

			VkDescriptorSet set = VK_NULL_HANDLE;

			if (vkAllocateDescriptorSets(vk.m_Device, &allocate, &set) != VK_SUCCESS)
			{
				return VK_NULL_HANDLE;
			}

			VkDescriptorBufferInfo buffers[render::MAX_UNIFORM_SLOTS] = {};
			VkWriteDescriptorSet writes[render::MAX_UNIFORM_SLOTS] = {};

			for (u32 i = 0; i < uniformCount; ++i)
			{
				buffers[i] =
				{
					.buffer = ring.m_Buffer,
					.offset = 0,
					.range = render::vulkan::UNIFORM_SECTION_BYTES,
				};

				writes[i] =
				{
					.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
					.dstSet = set,
					.dstBinding = i,
					.descriptorCount = 1,
					.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
					.pBufferInfo = &buffers[i],
				};
			}

			vkUpdateDescriptorSets(vk.m_Device, uniformCount, writes, 0, nullptr);

			return set;
		}

		VkFormat ToVulkanFormat(render::TextureFormat format)
		{
			switch (format)
			{
				case render::TextureFormat::RGBA8: return VK_FORMAT_R8G8B8A8_UNORM;
				case render::TextureFormat::RGBA8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
				case render::TextureFormat::RGBA16F: return VK_FORMAT_R16G16B16A16_SFLOAT;
				case render::TextureFormat::RGBA32F: return VK_FORMAT_R32G32B32A32_SFLOAT;
				case render::TextureFormat::D32F: return VK_FORMAT_D32_SFLOAT;
				case render::TextureFormat::D16: return VK_FORMAT_D16_UNORM;
				case render::TextureFormat::R32F: return VK_FORMAT_R32_SFLOAT;
				case render::TextureFormat::BC7: return VK_FORMAT_BC7_UNORM_BLOCK;
				case render::TextureFormat::BC7_SRGB: return VK_FORMAT_BC7_SRGB_BLOCK;
				case render::TextureFormat::BC5: return VK_FORMAT_BC5_UNORM_BLOCK;
				case render::TextureFormat::BC4: return VK_FORMAT_BC4_UNORM_BLOCK;
				case render::TextureFormat::ASTC_4X4: return VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
				case render::TextureFormat::ASTC_4X4_SRGB: return VK_FORMAT_ASTC_4x4_SRGB_BLOCK;
				case render::TextureFormat::RG16F: return VK_FORMAT_R16G16_SFLOAT;
				case render::TextureFormat::RG11B10F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
				case render::TextureFormat::NONE: break;
			}

			return VK_FORMAT_UNDEFINED;
		}

		void SetObjectName(const render::vulkan::VulkanDevice& vk, VkObjectType type, u64 object, const char* name)
		{
			if (!vk.m_HasDebugUtils || name == nullptr || name[0] == 0 || vk.m_Device == VK_NULL_HANDLE)
			{
				return;
			}

			const VkDebugUtilsObjectNameInfoEXT info =
			{
				.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
				.objectType = type,
				.objectHandle = object,
				.pObjectName = name,
			};

			vkSetDebugUtilsObjectNameEXT(vk.m_Device, &info);
		}

		void QueueDeferredDestroy(render::vulkan::VulkanDevice& vk, const render::vulkan::DeferredDestroy& item)
		{
			CORE_ASSERT(vk.m_DeferredDestroyFrames.empty() ||
				vk.m_DeferredDestroyFrames.back() <= vk.m_FrameIndex);

			vk.m_DeferredDestroys.push_back(item);
			vk.m_DeferredDestroyFrames.push_back(vk.m_FrameIndex);
			// the next external pass may hold the resource in its draw data, the ones before it may be in flight
			vk.m_DeferredDestroyExternalFrames.push_back(vk.m_HasExternalFrames ? vk.m_ExternalFrameBegun + 1 : 0);
		}

		// Destroys the Vulkan objects one queued item holds (its images and buffers, not its slots or aliasing block).
		static void DestroyDeferredHandles(render::vulkan::VulkanDevice& vk, const render::vulkan::DeferredDestroy& item)
		{
			if (item.m_Pipeline != VK_NULL_HANDLE)
			{
				vkDestroyPipeline(vk.m_Device, item.m_Pipeline, vk.m_AllocationCallbacks);
			}

			if (item.m_PipelineLayout != VK_NULL_HANDLE)
			{
				vkDestroyPipelineLayout(vk.m_Device, item.m_PipelineLayout, vk.m_AllocationCallbacks);
			}

			if (item.m_Module != VK_NULL_HANDLE)
			{
				vkDestroyShaderModule(vk.m_Device, item.m_Module, vk.m_AllocationCallbacks);
			}

			if (item.m_CachedSet != VK_NULL_HANDLE)
			{
				vkFreeDescriptorSets(vk.m_Device, vk.m_CachePool, 1, &item.m_CachedSet);
			}

			if (item.m_DescriptorPool != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorPool(vk.m_Device, item.m_DescriptorPool, vk.m_AllocationCallbacks);
			}

			if (item.m_Sampler != VK_NULL_HANDLE)
			{
				vkDestroySampler(vk.m_Device, item.m_Sampler, vk.m_AllocationCallbacks);
			}

			for (VkImageView view : item.m_Views)
			{
				if (view != VK_NULL_HANDLE)
				{
					vkDestroyImageView(vk.m_Device, view, vk.m_AllocationCallbacks);
				}
			}

			if (item.m_Image != VK_NULL_HANDLE)
			{
				DestroyImage(vk, item.m_Image, item.m_Allocation);
			}
			else if (item.m_Buffer != VK_NULL_HANDLE)
			{
				DestroyMappedBuffer(vk, item.m_Buffer, item.m_Allocation);
			}
		}

		// Frees the aliasing block and bindless slots one queued item holds.
		static void FreeDeferredSlots(render::vulkan::VulkanDevice& vk, const render::vulkan::DeferredDestroy& item)
		{
			FreeAliasingBlock(vk, item.m_AliasingBlock);

			if (item.m_TextureSlot != INVALID_BINDLESS_INDEX && vk.m_TextureIndices != nullptr)
			{
				vk.m_TextureIndices->free
				(
					{
						.offset = item.m_TextureSlot,
						.metadata = item.m_TextureSlotMetadata,
					}
				);
			}

			if (item.m_BufferSlot != INVALID_BINDLESS_INDEX && vk.m_BufferIndices != nullptr)
			{
				vk.m_BufferIndices->free
				(
					{
						.offset = item.m_BufferSlot,
						.metadata = item.m_BufferSlotMetadata,
					}
				);
			}
		}

		void RunDeferredDestroys(render::vulkan::VulkanDevice& vk, u64 completedFrame)
		{
			if (vk.m_IsDeviceLost)
			{
				// the GPU may still use them; DestroyVulkanDevice runs them after vkDeviceWaitIdle
				return;
			}

			const u32 rowCount = static_cast<u32>(vk.m_DeferredDestroyFrames.size());
			u32 count = CountFinishedRows(vk.m_DeferredDestroyFrames.data(), rowCount, completedFrame);

			// Also the external passes: the rows are in queue order, so the ones that may go are still a prefix. The device
			// destroy and the idle wait free everything, whatever the external passes did.
			if (completedFrame != EVERY_FRAME_FINISHED)
			{
				count = CountFinishedRows(vk.m_DeferredDestroyExternalFrames.data(), count, vk.m_ExternalFrameCompleted);
			}

			for (u32 row = 0; row < count; ++row)
			{
				const render::vulkan::DeferredDestroy& item = vk.m_DeferredDestroys[row];
				DestroyDeferredHandles(vk, item);
			}

			// Blocks last: the images placed in them were destroyed above (a block is queued after its images).
			for (u32 row = 0; row < count; ++row)
			{
				const render::vulkan::DeferredDestroy& item = vk.m_DeferredDestroys[row];
				FreeDeferredSlots(vk, item);
			}

			vk.m_DeferredDestroys.erase(vk.m_DeferredDestroys.begin(), vk.m_DeferredDestroys.begin() + count);

			vk.m_DeferredDestroyFrames.erase(vk.m_DeferredDestroyFrames.begin(), vk.m_DeferredDestroyFrames.begin() + count);
			vk.m_DeferredDestroyExternalFrames.erase
			(
				vk.m_DeferredDestroyExternalFrames.begin(),
				vk.m_DeferredDestroyExternalFrames.begin() + count
			);
		}

		void DestroyOrDefer(render::vulkan::VulkanDevice& vk, const render::vulkan::DeferredDestroy& item)
		{
			QueueDeferredDestroy(vk, item);
			// Goes at once when the frame it was last usable in has finished (between frames with one slot), else with
			// that frame.
			RunDeferredDestroys(vk, vk.m_CompletedFrameIndex);
		}

		bool AddFrameDescriptorPool(render::vulkan::VulkanDevice& vk, render::vulkan::VulkanFrameSlot& slot)
		{
			VkDescriptorPool pool = VK_NULL_HANDLE;

			if (!CreateDescriptorPool(vk, FRAME_DESCRIPTOR_SETS, 0, &pool))
			{
				return false;
			}

			slot.m_FramePools.push_back(pool);

			return true;
		}

		bool ReplaceFrameDescriptorPool(render::vulkan::VulkanDevice& vk, VkDescriptorPool& pool)
		{
			VkDescriptorPool replacement = VK_NULL_HANDLE;

			if (!CreateDescriptorPool(vk, FRAME_DESCRIPTOR_SETS, 0, &replacement))
			{
				return false;
			}

			// The frame that used the old pool has finished (BeginVulkanFrame waited for the slot's tokens), so none of its sets is
			// still in use.
			vkDestroyDescriptorPool(vk.m_Device, pool, vk.m_AllocationCallbacks);
			pool = replacement;

			return true;
		}

		bool GrowFrameDataRing(render::vulkan::VulkanDevice& vk, u64 requiredBytes)
		{
			const u32 capacity =
				ComputeFrameDataCapacity(GetCurrentFrameDataRing(vk).m_Capacity, requiredBytes, MAX_FRAME_DATA_RING_BYTES);

			if (capacity == 0)
			{
				return false;
			}

			const bool isReplaced = ReplaceFrameDataRing(vk, capacity, false);

			if (!isReplaced)
			{
				return false;
			}

			CORE_LOG_INFO("render: the frame-data ring grew to %u bytes", capacity);

			return true;
		}

		bool RollOverFrameDataRing(render::vulkan::VulkanDevice& vk)
		{
			if (vk.m_FrameDataRolloverCount >= MAX_FRAME_DATA_ROLLOVERS)
			{
				return false;
			}

			const u32 capacity = GetCurrentFrameDataRing(vk).m_Capacity;

			if (!ReplaceFrameDataRing(vk, capacity, true))
			{
				return false;
			}

			++vk.m_FrameDataRolloverCount;
			render::vulkan::FrameDataRing& ring = GetCurrentFrameDataRing(vk);
			++ring.m_RolloversThisFrame;
			vk.m_FrameDataLifetimePeakRollovers = std::max(vk.m_FrameDataLifetimePeakRollovers, ring.m_RolloversThisFrame);

			CORE_LOG_INFO("render: the frame-data ring rolled over at %u bytes", capacity);

			return true;
		}
	} // namespace vulkan

	bool FindVulkanPresentationHandles(const render::Device& device, VulkanPresentationHandles& handles)
	{
		handles = VulkanPresentationHandles{};

		if (device.m_Backend != DeviceBackend::VULKAN ||
			device.m_Vulkan == nullptr ||
			device.m_Vulkan->m_Surface == VK_NULL_HANDLE)
		{
			return false;
		}

		const vulkan::VulkanDevice& vk = *device.m_Vulkan;
		handles.m_Instance = vk.m_Instance;
		handles.m_PhysicalDevice = vk.m_PhysicalDevice;
		handles.m_Device = vk.m_Device;
		handles.m_Surface = vk.m_Surface;
		handles.m_GraphicsQueue = vk.m_Graphics.m_Queue;
		handles.m_GraphicsQueueFamily = vk.m_Graphics.m_Family;
		handles.m_PipelineCache = vk.m_PipelineCache;
		handles.m_AllocationCallbacks = vk.m_AllocationCallbacks;
		handles.m_ApiVersion = vk.m_Properties.apiVersion;

		return true;
	}

	void ReleaseVulkanPresentationSurface(Device& device)
	{
		if (device.m_Backend != DeviceBackend::VULKAN || device.m_Vulkan == nullptr)
		{
			return;
		}

		vulkan::VulkanDevice& vk = *device.m_Vulkan;

		if (vk.m_Surface != VK_NULL_HANDLE)
		{
			SDL_Vulkan_DestroySurface(vk.m_Instance, vk.m_Surface, vk.m_AllocationCallbacks);
			vk.m_Surface = VK_NULL_HANDLE;
		}
	}

	bool RecreateVulkanPresentationSurface(Device& device, SDL_Window* window)
	{
		if (device.m_Backend != DeviceBackend::VULKAN || device.m_Vulkan == nullptr || window == nullptr)
		{
			return false;
		}

		ReleaseVulkanPresentationSurface(device);
		vulkan::VulkanDevice& vk = *device.m_Vulkan;
		VkSurfaceKHR surface = VK_NULL_HANDLE;

		// fails quietly while Android has no native window yet; the caller tries again next frame
		if (!SDL_Vulkan_CreateSurface(window, vk.m_Instance, vk.m_AllocationCallbacks, &surface))
		{
			return false;
		}

		VkBool32 canPresent = VK_FALSE;
		const VkResult supportResult =
			vkGetPhysicalDeviceSurfaceSupportKHR(vk.m_PhysicalDevice, vk.m_Graphics.m_Family, surface, &canPresent);

		if (supportResult != VK_SUCCESS || canPresent != VK_TRUE)
		{
			CORE_LOG_ERROR("render: graphics queue cannot present to the new surface (%d)", static_cast<int>(supportResult));
			SDL_Vulkan_DestroySurface(vk.m_Instance, surface, vk.m_AllocationCallbacks);

			return false;
		}

		vk.m_Surface = surface;

		return true;
	}

	VkImageView GetVulkanTextureView(const render::Device& device, render::TextureHandle handle)
	{
		if (device.m_Backend != DeviceBackend::VULKAN || device.m_Vulkan == nullptr)
		{
			return VK_NULL_HANDLE;
		}

		const bool isHandleValid = core::IsHandleValid(device.m_Textures, handle);

		if (!isHandleValid)
		{
			return VK_NULL_HANDLE;
		}

		return device.m_Vulkan->m_Textures[handle.m_Index].m_View;
	}

	VkImageLayout GetVulkanTextureLayout(const render::Device& device, render::TextureHandle handle)
	{
		if (device.m_Backend != DeviceBackend::VULKAN || device.m_Vulkan == nullptr)
		{
			return VK_IMAGE_LAYOUT_UNDEFINED;
		}

		const bool isHandleValid = core::IsHandleValid(device.m_Textures, handle);

		if (!isHandleValid)
		{
			return VK_IMAGE_LAYOUT_UNDEFINED;
		}

		return device.m_Vulkan->m_Textures[handle.m_Index].m_Layout;
	}

	u64 BeginVulkanExternalFrame(render::Device& device)
	{
		if (device.m_Backend != DeviceBackend::VULKAN || device.m_Vulkan == nullptr)
		{
			return 0;
		}

		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		vk.m_HasExternalFrames = true;
		++vk.m_ExternalFrameBegun;

		return vk.m_ExternalFrameBegun;
	}

	void FinishVulkanExternalFrame(render::Device& device, u64 frame)
	{
		if (device.m_Backend != DeviceBackend::VULKAN || device.m_Vulkan == nullptr)
		{
			return;
		}

		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const bool isEveryPassFinished = frame == EVERY_EXTERNAL_FRAME_FINISHED;
		vk.m_ExternalFrameCompleted = std::max(vk.m_ExternalFrameCompleted, std::min(frame, vk.m_ExternalFrameBegun));

		if (isEveryPassFinished)
		{
			// Every pass so far has finished (the caller waited for the device to be idle). A resource destroyed since the last
			// pass is tagged for the next one, which holds nothing of it either, so it goes now; the counter keeps its value so
			// that a resource destroyed after this call still waits for the pass that follows.
			const u64 completedPasses = vk.m_ExternalFrameCompleted;
			vk.m_ExternalFrameCompleted = completedPasses + 1;
			render::vulkan::RunDeferredDestroys(vk, vk.m_CompletedFrameIndex);
			vk.m_ExternalFrameCompleted = completedPasses;

			return;
		}

		render::vulkan::RunDeferredDestroys(vk, vk.m_CompletedFrameIndex);
	}

	void WaitVulkanDeviceIdle(render::Device& device)
	{
		if (device.m_Backend == DeviceBackend::VULKAN &&
			device.m_Vulkan != nullptr &&
			device.m_Vulkan->m_Device != VK_NULL_HANDLE)
		{
			vkDeviceWaitIdle(device.m_Vulkan->m_Device);
		}
	}

	bool IsVulkanDeviceLost(const render::Device& device)
	{
		return device.m_Backend == DeviceBackend::VULKAN && device.m_Vulkan != nullptr && device.m_Vulkan->m_IsDeviceLost;
	}

	void InjectVulkanDeviceLoss(render::Device& device)
	{
		if (device.m_Backend == DeviceBackend::VULKAN && device.m_Vulkan != nullptr)
		{
			device.m_Vulkan->m_IsDeviceLost = true;
		}
	}
} // namespace render
