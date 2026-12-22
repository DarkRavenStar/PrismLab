// Source/Render/Vulkan/VulkanDevice.cpp
// Native Vulkan backend, objects: instance and device creation, the baseline check and the tier probe, VMA, resources,
// compat set layouts (SDL GPU's convention), the bindless heap, pipelines and the on-disk pipeline cache.

#include "VulkanDevice.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "SDL3/SDL.h"
#include "SDL3/SDL_vulkan.h"

#include "../FrameDataRing.h"
#include "VulkanBindlessLimits.h"
#include "VulkanMemory.h"
#include "VulkanPipelineCacheFile.h"
#include "VulkanPresentation.h"
#include "VulkanSPIRV.h"
#include "VulkanTilePolicy.h"
#include "offsetAllocator.hpp"

#include "Core/Log.h"
#include "Core/PendingSlots.h"
#include "Platform/FileWrite.h"

namespace
{

	constexpr u32 REQUIRED_API_VERSION = VK_API_VERSION_1_3;
	constexpr const char* VALIDATION_LAYER = "VK_LAYER_KHRONOS_validation";
	// "1": load the layer without --debug
	constexpr const char* VALIDATION_ENVIRONMENT = "PRISMLAB_VULKAN_VALIDATION";
#if defined(__ANDROID__)
	// The Android emulator's Vulkan driver (vulkan.ranchu.so) crashes inside vkSetDebugUtilsObjectNameEXT although it lists
	// VK_EXT_debug_utils, so on Android object names and labels are used only when validation was asked for.
	constexpr bool USE_DEBUG_UTILS_WITHOUT_VALIDATION = false;
#else
	constexpr bool USE_DEBUG_UTILS_WITHOUT_VALIDATION = true;
#endif
	constexpr u32 BINDLESS_BINDING_TEXTURES = 0;
	constexpr u32 BINDLESS_BINDING_SAMPLERS = 1;
	constexpr u32 BINDLESS_BINDING_BUFFERS = 2;
	// max LOD of the linear samplers (SDL GPU's value)
	constexpr float NO_MIP_CLAMP = 1000.0f;
	constexpr u32 NO_SET_LAYOUT = ~0u; // FindOrCreateSetLayout failed
	// a queue family that was not found (the same value as VK_QUEUE_FAMILY_IGNORED)
	constexpr u32 NO_QUEUE_FAMILY = ~0u;
	// What the wave-ops tier needs in compute shaders: electing one lane is a basic subgroup operation, counting and
	// ranking lanes and reading the first lane's value are ballot operations.
	constexpr VkSubgroupFeatureFlags WAVE_OPS_SUBGROUP_OPERATIONS =
		VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_BALLOT_BIT;

	// OffsetAllocator's memory callbacks (ThirdParty/offset_allocator, local patch) over a core::Allocator.
	void* AllocateFromCore(void* user, size_t size, size_t alignment)
	{
		return core::Allocate(*static_cast<const core::Allocator*>(user), size, alignment);
	}

	void FreeToCore(void* user, void* memory, size_t size, size_t alignment)
	{
		core::Free(*static_cast<const core::Allocator*>(user), memory, size, alignment);
	}

	void WriteReason(char* reason, u32 reasonSize, const char* text)
	{
		if (reason != nullptr && reasonSize > 0)
		{
			std::snprintf(reason, reasonSize, "%s", text);
		}
	}

	bool HasExtension(const std::vector<VkExtensionProperties>& extensions, const char* name)
	{
		for (const VkExtensionProperties& extension : extensions)
		{
			if (std::strcmp(extension.extensionName, name) == 0)
			{
				return true;
			}
		}

		return false;
	}

	VKAPI_ATTR VkBool32 VKAPI_CALL OnValidationMessage(
		VkDebugUtilsMessageSeverityFlagBitsEXT severity,
		VkDebugUtilsMessageTypeFlagsEXT types,
		const VkDebugUtilsMessengerCallbackDataEXT* data,
		void* user
	)
	{
		MARK_UNUSED(types);
		render::vulkan::VulkanDevice* vk = static_cast<render::vulkan::VulkanDevice*>(user);
		vk->m_ValidationMessages.fetch_add(1, std::memory_order_relaxed);

		if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0)
		{
			CORE_LOG_ERROR("vulkan: %s", data->pMessage);
		}
		else
		{
			CORE_LOG_WARNING("vulkan: %s", data->pMessage);
		}

		return VK_FALSE;
	}

	// Queue families: graphics (graphics + compute) and, for the async-compute tier, a compute family without graphics.
	struct QueueChoice
	{
		u32 m_Graphics = NO_QUEUE_FAMILY;
		u32 m_AsyncCompute = NO_QUEUE_FAMILY;
		u32 m_GraphicsTimestampBits = 0;
	};

	// True when the family can present to the surface (always true without a surface).
	bool CanFamilyPresent(VkPhysicalDevice physicalDevice, u32 family, VkSurfaceKHR surface)
	{
		if (surface == VK_NULL_HANDLE)
		{
			return true;
		}

		VkBool32 canPresent = VK_FALSE;
		MARK_UNUSED(vkGetPhysicalDeviceSurfaceSupportKHR(physicalDevice, family, surface, &canPresent));

		return canPresent == VK_TRUE;
	}

	QueueChoice ChooseQueues(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface = VK_NULL_HANDLE)
	{
		u32 count = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &count, nullptr);
		std::vector<VkQueueFamilyProperties> families(count);
		vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &count, families.data());
		QueueChoice choice;

		for (u32 i = 0; i < count; ++i)
		{
			const VkQueueFlags flags = families[i].queueFlags;
			const bool isGraphics = (flags & VK_QUEUE_GRAPHICS_BIT) != 0 && (flags & VK_QUEUE_COMPUTE_BIT) != 0;

			if (isGraphics && choice.m_Graphics == NO_QUEUE_FAMILY)
			{
				const bool canPresent = CanFamilyPresent(physicalDevice, i, surface);

				if (canPresent)
				{
					choice.m_Graphics = i;
					choice.m_GraphicsTimestampBits = families[i].timestampValidBits;
				}
			}

			if ((flags & VK_QUEUE_COMPUTE_BIT) != 0 && (flags & VK_QUEUE_GRAPHICS_BIT) == 0 &&
				choice.m_AsyncCompute == NO_QUEUE_FAMILY)
			{
				choice.m_AsyncCompute = i;
			}
		}

		return choice;
	}

	// Every feature structure the probe reads and the device creation enables, chained once.
	struct FeatureChain
	{
		VkPhysicalDeviceFeatures2 m_Features2 =
		{
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
		};
		VkPhysicalDeviceVulkan11Features m_Vulkan11 =
		{
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
		};
		VkPhysicalDeviceVulkan12Features m_Vulkan12 =
		{
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
		};
		VkPhysicalDeviceVulkan13Features m_Vulkan13 =
		{
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
		};
		VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR m_LocalRead =
		{
			.sType =
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR,
		};
	};

	void LinkFeatureChain(FeatureChain& chain, bool hasLocalRead)
	{
		chain.m_Features2.pNext = &chain.m_Vulkan11;
		chain.m_Vulkan11.pNext = &chain.m_Vulkan12;
		chain.m_Vulkan12.pNext = &chain.m_Vulkan13;
		chain.m_Vulkan13.pNext = hasLocalRead ? &chain.m_LocalRead : nullptr;
		chain.m_LocalRead.pNext = nullptr;
	}

	bool SupportsFormat(VkPhysicalDevice physicalDevice, VkFormat format, VkFormatFeatureFlags wanted)
	{
		VkFormatProperties properties = {};
		vkGetPhysicalDeviceFormatProperties(physicalDevice, format, &properties);

		return (properties.optimalTilingFeatures & wanted) == wanted;
	}

	// A pool for `maxSets` resource sets of the compat layouts.
	bool CreateDescriptorPool(
		render::vulkan::VulkanDevice& vk,
		u32 maxSets,
		VkDescriptorPoolCreateFlags flags,
		VkDescriptorPool* pool
	)
	{
		const VkDescriptorPoolSize poolSizes[] =
		{
			{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, render::vulkan::CACHED_DESCRIPTOR_SETS * 4 },
			{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, render::vulkan::CACHED_DESCRIPTOR_SETS },
			{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, render::vulkan::CACHED_DESCRIPTOR_SETS * 4 },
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
		return key.m_UniformCount > 0 && key.m_SamplerCount == 0 && key.m_StorageImageCount == 0 &&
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
	VkDescriptorSet AllocateUniformSet(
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
	bool AllocateLayoutUniformSets(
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

	u32 FindOrCreateSetLayout(render::vulkan::VulkanDevice& vk, const render::vulkan::SetLayoutKey& key)
	{
		for (u32 i = 0; i < vk.m_SetLayouts.size(); ++i)
		{
			const render::vulkan::SetLayoutKey& have = vk.m_SetLayouts[i].m_Key;

			if (have.m_SamplerCount == key.m_SamplerCount && have.m_StorageImageCount == key.m_StorageImageCount &&
				have.m_StorageBufferCount == key.m_StorageBufferCount && have.m_UniformCount == key.m_UniformCount &&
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

	// Heap slots for CreateBindlessHeap: OffsetAllocator over the slot range, its nodes in our allocator.
	bool CreateBindlessSlotAllocators(render::vulkan::VulkanDevice& vk)
	{
		// The local patch for the allocator callbacks is described in Docs/THIRD_PARTY_NOTICES.md.
		const OffsetAllocator::MemoryCallbacks memory =
		{
			.allocate = AllocateFromCore,
			.free = FreeToCore,
			.user = &vk.m_CpuAllocator,
		};

		vk.m_TextureIndices = core::Create<OffsetAllocator::Allocator>
		(
			vk.m_CpuAllocator,
			render::BINDLESS_TEXTURE_CAPACITY,
			render::BINDLESS_TEXTURE_CAPACITY,
			memory
		);

		vk.m_BufferIndices = core::Create<OffsetAllocator::Allocator>
		(
			vk.m_CpuAllocator,
			render::BINDLESS_BUFFER_CAPACITY,
			render::BINDLESS_BUFFER_CAPACITY,
			memory
		);

		if (vk.m_TextureIndices == nullptr || vk.m_BufferIndices == nullptr)
		{
			return false;
		}

		return true;
	}

	// Creates the bindless set layout; its flags chain lives in this frame until the create call returns.
	static bool CreateBindlessHeapLayout(render::vulkan::VulkanDevice& vk)
	{
		const VkDescriptorBindingFlags flags =
			VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
			VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
		const VkDescriptorBindingFlags bindingFlags[3] = { flags, flags, flags };
		const VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo =
		{
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
			.bindingCount = 3,
			.pBindingFlags = bindingFlags,
		};

		const VkDescriptorSetLayoutBinding bindings[3] =
		{
			{
				.binding = BINDLESS_BINDING_TEXTURES,
				.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
				.descriptorCount = render::BINDLESS_TEXTURE_CAPACITY,
				.stageFlags = VK_SHADER_STAGE_ALL,
			},
			{
				.binding = BINDLESS_BINDING_SAMPLERS,
				.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
				.descriptorCount = render::BINDLESS_TEXTURE_CAPACITY,
				.stageFlags = VK_SHADER_STAGE_ALL,
			},
			{
				.binding = BINDLESS_BINDING_BUFFERS,
				.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
				.descriptorCount = render::BINDLESS_BUFFER_CAPACITY,
				.stageFlags = VK_SHADER_STAGE_ALL,
			},
		};

		const VkDescriptorSetLayoutCreateInfo layoutInfo =
		{
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
			.pNext = &flagsInfo,
			.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
			.bindingCount = 3,
			.pBindings = bindings,
		};

		if (vkCreateDescriptorSetLayout(vk.m_Device, &layoutInfo, vk.m_AllocationCallbacks, &vk.m_HeapLayout) != VK_SUCCESS)
		{
			return false;
		}

		return true;
	}

	bool CreateBindlessHeap(render::vulkan::VulkanDevice& vk)
	{
		if (!CreateBindlessHeapLayout(vk))
		{
			return false;
		}

		const VkDescriptorPoolSize sizes[3] =
		{
			{ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, render::BINDLESS_TEXTURE_CAPACITY },
			{ VK_DESCRIPTOR_TYPE_SAMPLER, render::BINDLESS_TEXTURE_CAPACITY },
			{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, render::BINDLESS_BUFFER_CAPACITY },
		};

		const VkDescriptorPoolCreateInfo poolInfo =
		{
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
			.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
			.maxSets = 1,
			.poolSizeCount = 3,
			.pPoolSizes = sizes,
		};

		if (vkCreateDescriptorPool(vk.m_Device, &poolInfo, vk.m_AllocationCallbacks, &vk.m_HeapPool) != VK_SUCCESS)
		{
			return false;
		}

		const VkDescriptorSetAllocateInfo allocate =
		{
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
			.descriptorPool = vk.m_HeapPool,
			.descriptorSetCount = 1,
			.pSetLayouts = &vk.m_HeapLayout,
		};

		if (vkAllocateDescriptorSets(vk.m_Device, &allocate, &vk.m_HeapSet) != VK_SUCCESS)
		{
			return false;
		}

		const VkPushConstantRange pushRange =
		{
			.stageFlags = VK_SHADER_STAGE_ALL,
			.offset = 0,
			.size = render::PUSH_CONSTANT_BYTES,
		};

		const VkPipelineLayoutCreateInfo pipelineLayoutInfo =
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
			.setLayoutCount = 1,
			.pSetLayouts = &vk.m_HeapLayout,
			.pushConstantRangeCount = 1,
			.pPushConstantRanges = &pushRange,
		};

		if (vkCreatePipelineLayout(vk.m_Device, &pipelineLayoutInfo, vk.m_AllocationCallbacks, &vk.m_BindlessPipelineLayout) !=
			VK_SUCCESS)
		{
			return false;
		}

		if (!CreateBindlessSlotAllocators(vk))
		{
			return false;
		}

		render::vulkan::SetObjectName(vk, VK_OBJECT_TYPE_DESCRIPTOR_SET, reinterpret_cast<u64>(vk.m_HeapSet), "BindlessHeap");

		return true;
	}

	bool CreateQueue(render::vulkan::VulkanDevice& vk, render::vulkan::CommandQueue& queue, u32 family, const char* name)
	{
		queue.m_Family = family;
		vkGetDeviceQueue(vk.m_Device, family, 0, &queue.m_Queue);
		const VkSemaphoreTypeCreateInfo timelineInfo =
		{
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
			.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
			.initialValue = 0,
		};

		const VkSemaphoreCreateInfo semaphoreInfo =
		{
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
			.pNext = &timelineInfo,
		};

		if (vkCreateSemaphore(vk.m_Device, &semaphoreInfo, vk.m_AllocationCallbacks, &queue.m_Timeline) != VK_SUCCESS)
		{
			return false;
		}

		render::vulkan::SetObjectName(vk, VK_OBJECT_TYPE_SEMAPHORE, reinterpret_cast<u64>(queue.m_Timeline), name);

		return true;
	}

	void DestroyQueue(render::vulkan::VulkanDevice& vk, render::vulkan::CommandQueue& queue)
	{
		if (queue.m_Timeline != VK_NULL_HANDLE)
		{
			vkDestroySemaphore(vk.m_Device, queue.m_Timeline, vk.m_AllocationCallbacks);
		}

		queue = render::vulkan::CommandQueue{};
	}

	bool CreateFrameCommands(render::vulkan::VulkanDevice& vk, u32 family, render::vulkan::FrameCommands& commands)
	{
		const VkCommandPoolCreateInfo poolInfo =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
			.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
			.queueFamilyIndex = family,
		};

		if (vkCreateCommandPool(vk.m_Device, &poolInfo, vk.m_AllocationCallbacks, &commands.m_Pool) != VK_SUCCESS)
		{
			return false;
		}

		const VkCommandBufferAllocateInfo allocate =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
			.commandPool = commands.m_Pool,
			.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
			.commandBufferCount = render::vulkan::MAX_COMMAND_BUFFERS_PER_FRAME,
		};

		return vkAllocateCommandBuffers(vk.m_Device, &allocate, commands.m_CommandBuffers) == VK_SUCCESS;
	}

	// The upload ring and the frame-data ring of a slot, persistently mapped and written by the CPU; false when one cannot
	// be created (DestroyFrameSlotObjects takes back the other).
	bool CreateFrameSlotRings(render::vulkan::VulkanDevice& vk, render::vulkan::VulkanFrameSlot& slot)
	{
		if (!CreateFrameDataRing(vk, render::vulkan::FRAME_DATA_RING_BYTES, slot.m_FrameData))
		{
			return false;
		}

		vk.m_FrameDataLifetimePeakCapacityBytes =
			std::max(vk.m_FrameDataLifetimePeakCapacityBytes, slot.m_FrameData.m_Capacity);

		slot.m_UploadRing = CreateMappedBuffer
		(
			vk,
			render::UPLOAD_RING_BYTES,
			VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			&slot.m_UploadRingAllocation,
			reinterpret_cast<void**>(&slot.m_UploadRingMemory),
			"UploadRing"
		);

		return slot.m_UploadRing != VK_NULL_HANDLE;
	}

	// The command pools (their buffers go with them), the frame descriptor pools and the rings of a slot.
	void DestroyFrameSlotObjects(render::vulkan::VulkanDevice& vk, render::vulkan::VulkanFrameSlot& slot)
	{
		if (slot.m_GraphicsCommands.m_Pool != VK_NULL_HANDLE)
		{
			vkDestroyCommandPool(vk.m_Device, slot.m_GraphicsCommands.m_Pool, vk.m_AllocationCallbacks);
		}

		if (slot.m_ComputeCommands.m_Pool != VK_NULL_HANDLE)
		{
			vkDestroyCommandPool(vk.m_Device, slot.m_ComputeCommands.m_Pool, vk.m_AllocationCallbacks);
		}

		for (VkDescriptorPool pool : slot.m_FramePools)
		{
			vkDestroyDescriptorPool(vk.m_Device, pool, vk.m_AllocationCallbacks);
		}

		DestroyFrameDataRing(vk, slot.m_FrameData);
		DestroyMappedBuffer(vk, slot.m_UploadRing, slot.m_UploadRingAllocation);
		slot = render::vulkan::VulkanFrameSlot{};
	}

	VkSampler CreateSampler(
		render::vulkan::VulkanDevice& vk,
		VkFilter filter,
		VkSamplerMipmapMode mipmap,
		VkSamplerAddressMode address,
		float maxLod
	)
	{
		const VkSamplerCreateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
			.magFilter = filter,
			.minFilter = filter,
			.mipmapMode = mipmap,
			.addressModeU = address,
			.addressModeV = address,
			.addressModeW = address,
			.maxLod = maxLod,
		};

		VkSampler sampler = VK_NULL_HANDLE;
		const VkResult result = vkCreateSampler(vk.m_Device, &info, vk.m_AllocationCallbacks, &sampler);

		if (result != VK_SUCCESS)
		{
			CORE_LOG_ERROR("render: vkCreateSampler failed (%d)", static_cast<int>(result));

			return VK_NULL_HANDLE;
		}

		return sampler;
	}

	// Loads the cache file when it is intact and this device's (VulkanPipelineCacheFile.h); anything else starts empty.
	void CreatePipelineCache(render::vulkan::VulkanDevice& vk, bool isEnabled)
	{
		std::vector<u8> data;

		if (isEnabled)
		{
			vk.m_PipelineCachePath = render::vulkan::MakePipelineCachePath(vk.m_PipelineCacheDirectory.c_str());

			data = render::vulkan::LoadPipelineCacheBlob(vk.m_PipelineCachePath, vk.m_Properties);
		}

		vk.m_PipelineCacheLoadedBytes = data.size();
		const VkPipelineCacheCreateInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
			.initialDataSize = data.size(),
			.pInitialData = data.empty() ? nullptr : data.data(),
		};

		if (vkCreatePipelineCache(vk.m_Device, &info, vk.m_AllocationCallbacks, &vk.m_PipelineCache) != VK_SUCCESS)
		{
			vk.m_PipelineCache = VK_NULL_HANDLE;
			vk.m_PipelineCacheLoadedBytes = 0;
		}
	}

	void SavePipelineCache(render::vulkan::VulkanDevice& vk)
	{
		const bool isPathEmpty = vk.m_PipelineCachePath.empty();

		if (vk.m_PipelineCache == VK_NULL_HANDLE || isPathEmpty)
		{
			return;
		}

		size_t size = 0;
		const VkResult sizeResult = vkGetPipelineCacheData(vk.m_Device, vk.m_PipelineCache, &size, nullptr);

		if (sizeResult != VK_SUCCESS || size == 0)
		{
			return;
		}

		std::vector<u8> data(size);

		if (vkGetPipelineCacheData(vk.m_Device, vk.m_PipelineCache, &size, data.data()) == VK_SUCCESS)
		{
			data.resize(size);

			// Atomic (tmp + rename) with a hash footer: a cut file never reaches the driver at the next start.
			if (render::vulkan::SavePipelineCacheBlob(vk.m_PipelineCachePath, data))
			{
				vk.m_PipelineCacheSavedBytes = data.size();
			}
			else
			{
				CORE_LOG_ERROR("render: the pipeline cache could not be saved");
			}
		}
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

	void WriteBindlessTexture(render::vulkan::VulkanDevice& vk, const render::vulkan::VulkanTexture& texture)
	{
		const VkDescriptorImageInfo image = { .imageView = texture.m_View,
			.imageLayout = texture.m_RestingLayout };

		const VkDescriptorImageInfo sampler =
		{
			.sampler = vk.m_Samplers[static_cast<u32>(texture.m_SamplerType)],
		};

		const VkWriteDescriptorSet writes[2] =
		{
			{
				.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
				.dstSet = vk.m_HeapSet,
				.dstBinding = BINDLESS_BINDING_TEXTURES,
				.dstArrayElement = texture.m_BindlessIndex,
				.descriptorCount = 1,
				.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
				.pImageInfo = &image,
			},
			{
				.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
				.dstSet = vk.m_HeapSet,
				.dstBinding = BINDLESS_BINDING_SAMPLERS,
				.dstArrayElement = texture.m_BindlessIndex,
				.descriptorCount = 1,
				.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
				.pImageInfo = &sampler,
			},
		};

		vkUpdateDescriptorSets(vk.m_Device, 2, writes, 0, nullptr);
	}

	// SampleCount.h counts are the VkSampleCountFlagBits values themselves (1, 2, 4, 8); CreateTexture has refused the rest.
	VkSampleCountFlagBits ToVulkanSampleCount(u32 count)
	{
		return static_cast<VkSampleCountFlagBits>(count);
	}

	static VkImageLayout ChooseRestingLayout(const render::TextureDesc& desc, bool isDepth, bool isSampled)
	{
		if (desc.m_IsComputeWritable)
		{
			// written by compute and sampled, with no transition between
			return VK_IMAGE_LAYOUT_GENERAL;
		}

		if (isSampled)
		{
			return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}

		return isDepth ? VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL
			: VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	}

	// The same sampler choice as the SDL GPU backend (Device.cpp), plus clamp-linear for targets SDL leaves without one.
	static render::vulkan::SamplerType ChooseTextureSamplerType(
		const render::TextureDesc& desc,
		bool isDepth,
		bool isCube,
		bool hasMips
	)
	{
		if (isDepth || desc.m_IsComputeWritable)
		{
			return render::vulkan::SamplerType::NEAREST_CLAMP;
		}

		// Material images (glTF samplers repeat by default): the plain and sRGB colour formats and the block-compressed ones.
		bool isMaterialImage = false;

		switch (desc.m_Format)
		{
			case render::TextureFormat::RGBA8:
			case render::TextureFormat::RGBA8_SRGB:
			case render::TextureFormat::BC7:
			case render::TextureFormat::BC7_SRGB:
			case render::TextureFormat::BC5:
			case render::TextureFormat::BC4:
			case render::TextureFormat::ASTC_4X4:
			case render::TextureFormat::ASTC_4X4_SRGB: isMaterialImage = true; break;
			default: break;
		}

		if (isMaterialImage && !isCube)
		{
			return hasMips ? render::vulkan::SamplerType::LINEAR_REPEAT_MIPS : render::vulkan::SamplerType::LINEAR_REPEAT;
		}

		return hasMips ? render::vulkan::SamplerType::LINEAR_CLAMP_MIPS : render::vulkan::SamplerType::LINEAR_CLAMP;
	}

	// Gives the texture a bindless slot, or counts it (and warns once) when the heap is full.
	void AssignBindlessSlot(render::vulkan::VulkanDevice& vk, render::vulkan::VulkanTexture& texture, const char* debugName)
	{
		const OffsetAllocator::Allocation slot = vk.m_TextureIndices->allocate(1);

		if (slot.offset != OffsetAllocator::Allocation::NO_SPACE)
		{
			texture.m_BindlessIndex = slot.offset;
			texture.m_BindlessMetadata = slot.metadata;
			WriteBindlessTexture(vk, texture);

			return;
		}

		if (vk.m_TexturesWithoutBindlessIndex++ == 0)
		{
			CORE_LOG_WARNING("render: bindless heap full; \"%s\" and later textures get no bindless index", debugName);
		}
	}

	// Finishes a texture whose image exists: views, sampler kind, resting layout, bindless slot.
	bool FinishTexture(
		render::Device& device,
		render::TextureHandle handle,
		const render::TextureDesc& desc,
		render::vulkan::VulkanTexture& texture
	)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const bool isDepth = render::IsDepthFormat(desc.m_Format);
		const bool isCube = desc.m_Type == render::TextureType::TEXTURE_CUBE;
		const u32 mips = std::max(1u, desc.m_MipLevels);
		texture.m_Aspect = isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
		texture.m_Format = render::vulkan::ToVulkanFormat(desc.m_Format);
		texture.m_LayerCount = isCube ? 6u : 1u;
		texture.m_Layout = VK_IMAGE_LAYOUT_UNDEFINED;
		// a multisampled texture is an attachment only (MakeImageInfo gives it no sampled usage): no bindless slot either
		const bool isMultisampled = desc.m_SampleCount > render::SINGLE_SAMPLE;
		const bool isSampled = !desc.m_IsTransient && !isMultisampled &&
			(desc.m_IsSampledOnly ||
				(isDepth ? desc.m_IsSampledDepth : desc.m_Format != render::TextureFormat::RGBA32F));

		texture.m_RestingLayout = ChooseRestingLayout(desc, isDepth, isSampled);
		texture.m_SamplerType = ChooseTextureSamplerType(desc, isDepth, isCube, mips > 1);

		const VkImageViewCreateInfo viewInfo =
		{
			.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
			.image = texture.m_Image,
			.viewType = isCube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D,
			.format = texture.m_Format,
			.subresourceRange =
			{
				.aspectMask = texture.m_Aspect,
				.baseMipLevel = 0,
				.levelCount = mips,
				.baseArrayLayer = 0,
				.layerCount = texture.m_LayerCount,
			},
		};

		if (vkCreateImageView(vk.m_Device, &viewInfo, vk.m_AllocationCallbacks, &texture.m_View) != VK_SUCCESS)
		{
			return false;
		}

		if (isCube || mips > 1)
		{
			VkImageViewCreateInfo attachmentInfo = viewInfo;
			attachmentInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
			attachmentInfo.subresourceRange.levelCount = 1;
			attachmentInfo.subresourceRange.layerCount = 1;

			if (vkCreateImageView(vk.m_Device, &attachmentInfo, vk.m_AllocationCallbacks, &texture.m_AttachmentView) !=
				VK_SUCCESS)
			{
				return false;
			}
		}
		else
		{
			texture.m_AttachmentView = texture.m_View;
		}

		render::vulkan::SetObjectName(vk, VK_OBJECT_TYPE_IMAGE, reinterpret_cast<u64>(texture.m_Image), desc.m_DebugName);

		if (isSampled && vk.m_TextureIndices != nullptr)
		{
			AssignBindlessSlot(vk, texture, desc.m_DebugName);
		}

		AddPendingLayoutTexture(vk, handle.m_Index);

		return true;
	}
} // namespace

namespace
{
	// What the instance probe decided: the validation layer to load and whether debug utils are used.
	struct InstanceProbe
	{
		bool m_WantsValidation = false;
		bool m_HasValidation = false;
		bool m_UseDebugUtils = false;
		VkLayerProperties m_ValidationProperties = {};
	};

	// What a physical device supports: the feature chain, the subgroup limits and the optional extension.
	struct DeviceSupport
	{
		FeatureChain m_Features;
		VkPhysicalDeviceSubgroupProperties m_Subgroup =
		{
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES,
		};
		VkPhysicalDeviceVulkan12Properties m_Properties12 =
		{
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES,
		};
		bool m_HasLocalRead = false;
	};

	// Looks the validation layer up among the installed layers and warns when it is missing.
	void FindValidationLayer(InstanceProbe& probe)
	{
		u32 layerCount = 0;
		vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
		std::vector<VkLayerProperties> layers(layerCount);
		vkEnumerateInstanceLayerProperties(&layerCount, layers.data());

		for (const VkLayerProperties& layer : layers)
		{
			const bool isValidationLayer = std::strcmp(layer.layerName, VALIDATION_LAYER) == 0;

			if (!probe.m_HasValidation && isValidationLayer)
			{
				probe.m_HasValidation = true;
				probe.m_ValidationProperties = layer;
			}
		}

		if (!probe.m_HasValidation)
		{
			CORE_LOG_WARNING("render: Vulkan validation requested but %s is not installed", VALIDATION_LAYER);
		}
	}

	// Reads the loader's version, extensions and validation layer; false when the loader is older than 1.3.
	bool ProbeInstance(const render::DeviceDesc& desc, InstanceProbe& probe)
	{
		u32 instanceVersion = VK_API_VERSION_1_0;

		if (vkEnumerateInstanceVersion != nullptr)
		{
			vkEnumerateInstanceVersion(&instanceVersion);
		}

		if (instanceVersion < REQUIRED_API_VERSION)
		{
			return false;
		}

		u32 extensionCount = 0;
		vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr);
		std::vector<VkExtensionProperties> instanceExtensions(extensionCount);
		vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, instanceExtensions.data());

		const bool hasDebugUtils = HasExtension(instanceExtensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

		const char* validationEnvironment = SDL_getenv(VALIDATION_ENVIRONMENT);
		probe.m_WantsValidation =
			desc.m_IsDebugMode ||
			(validationEnvironment != nullptr &&
				std::strcmp(validationEnvironment, "1") == 0);

		if (probe.m_WantsValidation)
		{
			FindValidationLayer(probe);
		}

		probe.m_UseDebugUtils = hasDebugUtils &&
			(desc.m_DisabledTiers & render::DEVICE_TIER_DEBUG_LABELS) == 0 &&
			(USE_DEBUG_UTILS_WITHOUT_VALIDATION || probe.m_WantsValidation);

		return true;
	}

	// Appends `name` to `list` only when not already present.
	void AppendUniqueExtension(std::vector<const char*>& list, const char* name)
	{
		if (name == nullptr)
		{
			return;
		}

		for (const char* existing : list)
		{
			if (std::strcmp(existing, name) == 0)
			{
				return;
			}
		}

		list.push_back(name);
	}

	// vkCreateInstance with the probed layer, debug extension and (when presenting) SDL's surface extensions.
	bool CreateInstance(render::vulkan::VulkanDevice& vk, const InstanceProbe& probe, SDL_Window* presentationWindow)
	{
		std::vector<const char*> enabledInstanceExtensions;

		if (presentationWindow != nullptr)
		{
			Uint32 sdlExtensionCount = 0;
			const char* const* sdlExtensions = SDL_Vulkan_GetInstanceExtensions(&sdlExtensionCount);

			if (sdlExtensions == nullptr || sdlExtensionCount == 0)
			{
				CORE_LOG_INFO("render: SDL_Vulkan_GetInstanceExtensions failed: %s", SDL_GetError());

				return false;
			}

			for (Uint32 i = 0; i < sdlExtensionCount; ++i)
			{
				AppendUniqueExtension(enabledInstanceExtensions, sdlExtensions[i]);
			}
		}

		if (probe.m_UseDebugUtils)
		{
			AppendUniqueExtension(enabledInstanceExtensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
		}

		const VkApplicationInfo application =
		{
			.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
			.pApplicationName = "PrismLab",
			.applicationVersion = 1,
			.pEngineName = "PrismLab",
			.engineVersion = 1,
			.apiVersion = REQUIRED_API_VERSION,
		};

		const VkInstanceCreateInfo instanceInfo =
		{
			.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
			.pApplicationInfo = &application,
			.enabledLayerCount = probe.m_HasValidation ? 1u : 0u,
			.ppEnabledLayerNames = &VALIDATION_LAYER,
			.enabledExtensionCount = static_cast<u32>(enabledInstanceExtensions.size()),
			.ppEnabledExtensionNames =
			enabledInstanceExtensions.empty() ? nullptr : enabledInstanceExtensions.data(),
		};

		const VkResult instanceResult = vkCreateInstance(&instanceInfo, vk.m_AllocationCallbacks, &vk.m_Instance);

		if (instanceResult != VK_SUCCESS)
		{
			CORE_LOG_INFO("render: vkCreateInstance returned %d", static_cast<int>(instanceResult));

			return false;
		}

		return true;
	}

	// Creates the validation messenger when the layer and debug utils are both available, and warns when validation stays off.
	void SetupValidation(render::vulkan::VulkanDevice& vk, const InstanceProbe& probe)
	{
		CORE_ASSERT(vk.m_Instance != VK_NULL_HANDLE);

		vk.m_HasDebugUtils = probe.m_UseDebugUtils &&
			vkSetDebugUtilsObjectNameEXT != nullptr &&
			vkCmdBeginDebugUtilsLabelEXT != nullptr &&
			vkCmdEndDebugUtilsLabelEXT != nullptr;

		if (probe.m_HasValidation && probe.m_UseDebugUtils && vkCreateDebugUtilsMessengerEXT != nullptr)
		{
			const VkDebugUtilsMessengerCreateInfoEXT messengerInfo =
			{
				.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
				.messageSeverity =
					VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
				VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
				.messageType =
				VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
				VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
				.pfnUserCallback = OnValidationMessage,
				.pUserData = &vk,
			};

			const VkResult messengerResult =
				vkCreateDebugUtilsMessengerEXT(vk.m_Instance, &messengerInfo, vk.m_AllocationCallbacks, &vk.m_Messenger);

			vk.m_IsValidationActive = messengerResult == VK_SUCCESS;

			if (vk.m_IsValidationActive)
			{
				const VkLayerProperties& layer = probe.m_ValidationProperties;
				CORE_LOG_INFO
				(
					"render: validation layer %s active (layer version %u, built for Vulkan %u.%u.%u)",
					layer.layerName,
					layer.implementationVersion,
					VK_API_VERSION_MAJOR(layer.specVersion),
					VK_API_VERSION_MINOR(layer.specVersion),
					VK_API_VERSION_PATCH(layer.specVersion)
				);
			}
		}

		if (probe.m_WantsValidation && !vk.m_IsValidationActive)
		{
			CORE_LOG_WARNING
			(
				"render: Vulkan validation requested but not active (%s)",
				probe.m_HasValidation ? "no message callback: VK_EXT_debug_utils is missing"
					: "the layer is not installed"
			);
		}
	}

	// True when `candidate` supports VK_KHR_swapchain and `graphicsFamily` can present to `surface`.
	bool SupportsSurfacePresentation(
		VkPhysicalDevice candidate,
		u32 graphicsFamily,
		VkSurfaceKHR surface,
		const char*& rejection
	)
	{
		u32 extensionCount = 0;
		vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, nullptr);
		std::vector<VkExtensionProperties> extensions(extensionCount);
		vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, extensions.data());

		if (!HasExtension(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
		{
			rejection = "no device supports VK_KHR_swapchain";

			return false;
		}

		VkBool32 isPresentSupported = VK_FALSE;

		const VkResult supportResult =
			vkGetPhysicalDeviceSurfaceSupportKHR(candidate, graphicsFamily, surface, &isPresentSupported);

		if (supportResult != VK_SUCCESS || isPresentSupported != VK_TRUE)
		{
			rejection = "graphics queue family cannot present to the window surface";

			return false;
		}

		u32 formatCount = 0;
		u32 presentModeCount = 0;
		vkGetPhysicalDeviceSurfaceFormatsKHR(candidate, surface, &formatCount, nullptr);
		vkGetPhysicalDeviceSurfacePresentModesKHR(candidate, surface, &presentModeCount, nullptr);

		if (formatCount == 0 || presentModeCount == 0)
		{
			rejection = "window surface reports no formats or present modes";

			return false;
		}

		return true;
	}

	// Physical device: the first discrete GPU that meets the baseline, else the first integrated one that does.
	// Returns VK_NULL_HANDLE and accumulates every rejected device's name and reason into `rejection` when none qualifies.
	VkPhysicalDevice ChoosePhysicalDevice(VkInstance instance, VkSurfaceKHR surface, char* rejection, u32 rejectionSize)
	{
		CORE_ASSERT(instance != VK_NULL_HANDLE);

		if (rejection != nullptr && rejectionSize > 0)
		{
			rejection[0] = '\0';
		}

		u32 physicalCount = 0;
		vkEnumeratePhysicalDevices(instance, &physicalCount, nullptr);
		std::vector<VkPhysicalDevice> physicalDevices(physicalCount);
		vkEnumeratePhysicalDevices(instance, &physicalCount, physicalDevices.data());

		if (physicalDevices.empty())
		{
			WriteReason(rejection, rejectionSize, "no Vulkan device");

			return VK_NULL_HANDLE;
		}

		const auto rejectCandidate = [&](const char* deviceName, const char* candidateReason)
		{
			CORE_LOG_INFO("render: skipped Vulkan device '%s': %s", deviceName, candidateReason);
			render::vulkan::AppendPhysicalDeviceRejection(rejection, rejectionSize, deviceName, candidateReason);
		};

		// without a surface (headless) every device passes
		const auto isSurfaceSupported = [&](VkPhysicalDevice candidate, u32 graphicsQueue, const char*& surfaceRejection)
		{
			if (surface == VK_NULL_HANDLE)
			{
				return true;
			}

			return SupportsSurfacePresentation(candidate, graphicsQueue, surface, surfaceRejection);
		};

		VkPhysicalDevice chosen = VK_NULL_HANDLE;
		bool isChosenDiscrete = false;

		for (VkPhysicalDevice candidate : physicalDevices)
		{
			VkPhysicalDeviceProperties properties = {};
			vkGetPhysicalDeviceProperties(candidate, &properties);

			if (properties.apiVersion < REQUIRED_API_VERSION)
			{
				rejectCandidate(properties.deviceName, "Vulkan API version is below 1.3");
				continue;
			}

			FeatureChain chain;
			LinkFeatureChain(chain, false);
			vkGetPhysicalDeviceFeatures2(candidate, &chain.m_Features2);

			if (!chain.m_Vulkan13.dynamicRendering || !chain.m_Vulkan13.synchronization2 ||
				!chain.m_Vulkan12.timelineSemaphore || !chain.m_Vulkan13.maintenance4 ||
				!chain.m_Features2.features.drawIndirectFirstInstance)
			{
				rejectCandidate
				(
					properties.deviceName,
					"missing dynamic rendering, synchronization2, timeline semaphores, maintenance4 or drawIndirectFirstInstance"
				);

				continue;
			}

			const QueueChoice queues = ChooseQueues(candidate, surface);

			if (queues.m_Graphics == NO_QUEUE_FAMILY)
			{
				const char* queueReason =
					surface != VK_NULL_HANDLE
					? "no graphics, compute and present queue"
					: "no graphics and compute queue";
				rejectCandidate(properties.deviceName, queueReason);
				continue;
			}

			const char* surfaceRejection = nullptr;
			const bool isSurfaceUsable = isSurfaceSupported(candidate, queues.m_Graphics, surfaceRejection);

			if (!isSurfaceUsable)
			{
				rejectCandidate(properties.deviceName, surfaceRejection);
				continue;
			}

			const bool isDiscrete = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;

			if (chosen == VK_NULL_HANDLE || (isDiscrete && !isChosenDiscrete))
			{
				chosen = candidate;
				isChosenDiscrete = isDiscrete;
			}
		}

		return chosen;
	}

	// Reads the chosen device's extensions, features and subgroup/descriptor limits into support.
	void QueryDeviceSupport(VkPhysicalDevice chosen, DeviceSupport& support)
	{
		CORE_ASSERT(chosen != VK_NULL_HANDLE);

		u32 deviceExtensionCount = 0;
		vkEnumerateDeviceExtensionProperties(chosen, nullptr, &deviceExtensionCount, nullptr);

		std::vector<VkExtensionProperties> deviceExtensions(deviceExtensionCount);
		vkEnumerateDeviceExtensionProperties(chosen, nullptr, &deviceExtensionCount, deviceExtensions.data());

		support.m_HasLocalRead = HasExtension(deviceExtensions, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME);

		LinkFeatureChain(support.m_Features, support.m_HasLocalRead);
		vkGetPhysicalDeviceFeatures2(chosen, &support.m_Features.m_Features2);
		support.m_Properties12.pNext = &support.m_Subgroup;
		VkPhysicalDeviceProperties2 properties2 =
		{
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
			.pNext = &support.m_Properties12,
		};

		vkGetPhysicalDeviceProperties2(chosen, &properties2);
	}

	// Tier probe: which optional tiers the chosen device (already stored in vk) supports.
	u32 ProbeTiers(
		const render::vulkan::VulkanDevice& vk,
		const DeviceSupport& support,
		const QueueChoice& queues,
		bool useDebugUtils
	)
	{
		CORE_ASSERT(vk.m_PhysicalDevice != VK_NULL_HANDLE);

		const VkPhysicalDeviceVulkan12Features& f12 = support.m_Features.m_Vulkan12;
		const VkPhysicalDeviceVulkan12Properties& properties12 = support.m_Properties12;
		const VkPhysicalDeviceFeatures& features = support.m_Features.m_Features2.features;
		u32 probed = render::DEVICE_TIER_ALIASING | render::DEVICE_TIER_PIPELINE_CACHE;
		// the per-stage limits too, not only the per-set ones: the layout is visible to every stage
		const render::vulkan::BindlessDescriptorLimits bindlessLimits =
		{
			.m_SetSampledImages = properties12.maxDescriptorSetUpdateAfterBindSampledImages,
			.m_SetSamplers = properties12.maxDescriptorSetUpdateAfterBindSamplers,
			.m_SetStorageBuffers = properties12.maxDescriptorSetUpdateAfterBindStorageBuffers,
			.m_StageSampledImages = properties12.maxPerStageDescriptorUpdateAfterBindSampledImages,
			.m_StageSamplers = properties12.maxPerStageDescriptorUpdateAfterBindSamplers,
			.m_StageStorageBuffers = properties12.maxPerStageDescriptorUpdateAfterBindStorageBuffers,
			.m_StageResources = properties12.maxPerStageUpdateAfterBindResources,
		};

		const bool areBindlessLimitsEnough = render::vulkan::AreBindlessLimitsSufficient(bindlessLimits);

		if (f12.descriptorIndexing && f12.runtimeDescriptorArray && f12.descriptorBindingPartiallyBound &&
			f12.shaderSampledImageArrayNonUniformIndexing &&
			f12.descriptorBindingSampledImageUpdateAfterBind &&
			f12.descriptorBindingStorageBufferUpdateAfterBind &&
			areBindlessLimitsEnough &&
			vk.m_Properties.limits.maxPushConstantsSize >= render::PUSH_CONSTANT_BYTES &&
			features.shaderStorageBufferArrayDynamicIndexing && features.shaderSampledImageArrayDynamicIndexing &&
			features.shaderInt64)
		{
			probed |= render::DEVICE_TIER_BINDLESS;
		}

		if (f12.bufferDeviceAddress && features.shaderInt64 && (probed & render::DEVICE_TIER_BINDLESS) != 0)
		{
			probed |= render::DEVICE_TIER_BUFFER_ADDRESS;
		}

		if (f12.drawIndirectCount)
		{
			probed |= render::DEVICE_TIER_INDIRECT_COUNT;
		}

		if (support.m_HasLocalRead &&
			support.m_Features.m_LocalRead.dynamicRenderingLocalRead)
		{
			probed |= render::DEVICE_TIER_LOCAL_READ;
		}

		if (render::vulkan::HasLazilyAllocatedMemory(vk.m_MemoryProperties))
		{
			probed |= render::DEVICE_TIER_TRANSIENT;
		}

		if (queues.m_AsyncCompute != NO_QUEUE_FAMILY)
		{
			probed |= render::DEVICE_TIER_ASYNC_COMPUTE;
		}

		if (vk.m_Properties.limits.timestampComputeAndGraphics &&
			vk.m_Properties.limits.timestampPeriod > 0.0f &&
			queues.m_GraphicsTimestampBits > 0)
		{
			probed |= render::DEVICE_TIER_TIMESTAMPS;
		}

		if (useDebugUtils)
		{
			probed |= render::DEVICE_TIER_DEBUG_LABELS;
		}

		if ((support.m_Subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0 &&
			(support.m_Subgroup.supportedOperations & WAVE_OPS_SUBGROUP_OPERATIONS) == WAVE_OPS_SUBGROUP_OPERATIONS)
		{
			probed |= render::DEVICE_TIER_WAVE_OPS;
		}

		return probed;
	}

	// Active tiers: the probed ones minus the disabled ones.
	void ResolveTiers(render::Capabilities& capabilities, u32 probed, u32 disabledTiers)
	{
		capabilities.m_ProbedTiers = probed;
		capabilities.m_Tiers = probed & ~disabledTiers;

		// Buffer addresses are only read by the bindless shaders: no bindless, no addresses.
		if (!HasTier(capabilities, render::DEVICE_TIER_BINDLESS))
		{
			capabilities.m_Tiers &= ~render::DEVICE_TIER_BUFFER_ADDRESS;
		}
	}

	// Fills the enabled feature chain: the baseline plus the features of the tiers that are on (a disabled tier behaves like a device without it).
	void BuildEnabledFeatures(FeatureChain& enabled, const FeatureChain& supported, u32 tiers, bool enableLocalRead)
	{
		CORE_ASSERT_MESSAGE
		(
			enabled.m_Features2.pNext == &enabled.m_Vulkan11,
			"the enabled chain must be linked before it is filled"
		);

		const VkPhysicalDeviceVulkan12Features& f12 = supported.m_Vulkan12;
		enabled.m_Features2.features.multiDrawIndirect = supported.m_Features2.features.multiDrawIndirect;
		enabled.m_Features2.features.drawIndirectFirstInstance = VK_TRUE;
		enabled.m_Features2.features.shaderInt64 = supported.m_Features2.features.shaderInt64;
		enabled.m_Features2.features.fragmentStoresAndAtomics = supported.m_Features2.features.fragmentStoresAndAtomics;
		enabled.m_Features2.features.vertexPipelineStoresAndAtomics =
			supported.m_Features2.features.vertexPipelineStoresAndAtomics;
		enabled.m_Features2.features.depthClamp = supported.m_Features2.features.depthClamp;
		enabled.m_Vulkan11.shaderDrawParameters = supported.m_Vulkan11.shaderDrawParameters;
		enabled.m_Vulkan12.timelineSemaphore = VK_TRUE;
		enabled.m_Vulkan12.hostQueryReset = f12.hostQueryReset;
		enabled.m_Vulkan12.scalarBlockLayout = f12.scalarBlockLayout;
		enabled.m_Vulkan12.uniformBufferStandardLayout = f12.uniformBufferStandardLayout;

		if ((tiers & render::DEVICE_TIER_BINDLESS) != 0)
		{
			enabled.m_Features2.features.shaderStorageBufferArrayDynamicIndexing = VK_TRUE;
			enabled.m_Features2.features.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
			enabled.m_Vulkan12.descriptorIndexing = VK_TRUE;
			enabled.m_Vulkan12.runtimeDescriptorArray = VK_TRUE;
			enabled.m_Vulkan12.descriptorBindingPartiallyBound = VK_TRUE;
			enabled.m_Vulkan12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
			enabled.m_Vulkan12.descriptorBindingStorageBufferUpdateAfterBind = VK_TRUE;
			enabled.m_Vulkan12.shaderSampledImageArrayNonUniformIndexing = f12.shaderSampledImageArrayNonUniformIndexing;
			enabled.m_Vulkan12.shaderStorageBufferArrayNonUniformIndexing = f12.shaderStorageBufferArrayNonUniformIndexing;
		}

		enabled.m_Vulkan12.bufferDeviceAddress = (tiers & render::DEVICE_TIER_BUFFER_ADDRESS) ? VK_TRUE : VK_FALSE;
		enabled.m_Vulkan12.drawIndirectCount = (tiers & render::DEVICE_TIER_INDIRECT_COUNT) ? VK_TRUE : VK_FALSE;
		enabled.m_Vulkan13.dynamicRendering = VK_TRUE;
		enabled.m_Vulkan13.synchronization2 = VK_TRUE;
		enabled.m_Vulkan13.maintenance4 = VK_TRUE;
		enabled.m_LocalRead.dynamicRenderingLocalRead = enableLocalRead ? VK_TRUE : VK_FALSE;
	}

	// vkCreateDevice with the graphics queue and, when its tier is on, the async-compute queue.
	bool CreateLogicalDevice(
		render::vulkan::VulkanDevice& vk,
		const FeatureChain& enabled,
		const QueueChoice& queues,
		bool useAsyncCompute,
		bool enableLocalRead,
		bool enableSwapchain
	)
	{
		CORE_ASSERT(vk.m_PhysicalDevice != VK_NULL_HANDLE);
		CORE_ASSERT(queues.m_Graphics != NO_QUEUE_FAMILY);
		CORE_ASSERT(!useAsyncCompute || queues.m_AsyncCompute != NO_QUEUE_FAMILY);

		const float priority = 1.0f;
		const VkDeviceQueueCreateInfo queueInfos[2] =
		{
			{
				.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
				.queueFamilyIndex = queues.m_Graphics,
				.queueCount = 1,
				.pQueuePriorities = &priority,
			},
			// read only with useAsyncCompute (queueCreateInfoCount is 1 otherwise), so NO_QUEUE_FAMILY here is never sent
			{
				.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
				.queueFamilyIndex = queues.m_AsyncCompute,
				.queueCount = 1,
				.pQueuePriorities = &priority,
			},
		};

		const char* enabledDeviceExtensions[2] = {};
		u32 enabledExtensionCount = 0;

		if (enableLocalRead)
		{
			enabledDeviceExtensions[enabledExtensionCount++] = VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME;
		}

		if (enableSwapchain)
		{
			enabledDeviceExtensions[enabledExtensionCount++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
		}

		const VkDeviceCreateInfo deviceInfo =
		{
			.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
			.pNext = &enabled.m_Features2,
			.queueCreateInfoCount = useAsyncCompute ? 2u : 1u,
			.pQueueCreateInfos = queueInfos,
			.enabledExtensionCount = enabledExtensionCount,
			.ppEnabledExtensionNames =
			enabledExtensionCount > 0 ? enabledDeviceExtensions : nullptr,
		};

		return vkCreateDevice(vk.m_PhysicalDevice, &deviceInfo, vk.m_AllocationCallbacks, &vk.m_Device) == VK_SUCCESS;
	}

	bool CreatePresentationSurface(render::vulkan::VulkanDevice& vk, SDL_Window* window)
	{
		if (window == nullptr)
		{
			return true;
		}

		if (!SDL_Vulkan_CreateSurface(window, vk.m_Instance, vk.m_AllocationCallbacks, &vk.m_Surface))
		{
			CORE_LOG_INFO("render: SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());

			return false;
		}

		return true;
	}

	// Creates the queues and the allocator; returns the failure reason, or nullptr on success.
	const char* CreateQueuesAndAllocator(render::vulkan::VulkanDevice& vk, const QueueChoice& queues, u32 tiers)
	{
		CORE_ASSERT(vk.m_Device != VK_NULL_HANDLE);

		if (!CreateQueue(vk, vk.m_Graphics, queues.m_Graphics, "GraphicsTimeline"))
		{
			return "graphics queue setup failed";
		}

		vk.m_QueueFamilies[0] = queues.m_Graphics;

		if ((tiers & render::DEVICE_TIER_ASYNC_COMPUTE) != 0)
		{
			if (!CreateQueue(vk, vk.m_Compute, queues.m_AsyncCompute, "ComputeTimeline"))
			{
				return "compute queue setup failed";
			}

			vk.m_QueueFamilies[1] = queues.m_AsyncCompute;
			vk.m_QueueFamilyCount = 2;
		}

		if (!render::vulkan::CreateAllocator(vk, (tiers & render::DEVICE_TIER_BUFFER_ADDRESS) != 0))
		{
			return "VulkanMemoryAllocator setup failed";
		}

		return nullptr;
	}

	// The graphics commands of a frame slot, and its compute commands when async compute is used.
	bool CreateSlotCommands(
		render::vulkan::VulkanDevice& vk,
		const QueueChoice& queues,
		render::vulkan::VulkanFrameSlot& slot,
		bool useAsyncCompute
	)
	{
		const bool hasGraphicsCommands = CreateFrameCommands(vk, queues.m_Graphics, slot.m_GraphicsCommands);

		if (!hasGraphicsCommands)
		{
			return false;
		}

		if (!useAsyncCompute)
		{
			return true;
		}

		return CreateFrameCommands(vk, queues.m_AsyncCompute, slot.m_ComputeCommands);
	}

	// Descriptor pools: cached sets (freed one by one) here, per-frame sets (reset every frame) with the frame slots.
	// Creates the cache pool and every frame slot's commands, descriptor pool and rings; returns the failure reason, or nullptr.
	const char* CreateFramePools(
		render::Device& device,
		render::vulkan::VulkanDevice& vk,
		const QueueChoice& queues,
		bool useAsyncCompute
	)
	{
		CORE_ASSERT(device.m_FrameSlotCount <= render::FRAME_SLOT_COUNT);

		if (!CreateDescriptorPool
			(
				vk,
				render::vulkan::CACHED_DESCRIPTOR_SETS,
				VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
				&vk.m_CachePool
			))
		{
			return "descriptor pool creation failed";
		}

		for (u32 slotIndex = 0; slotIndex < device.m_FrameSlotCount; ++slotIndex)
		{
			render::vulkan::VulkanFrameSlot& slot = vk.m_FrameSlots[slotIndex];
			slot.m_TimestampFirstQuery = slotIndex * render::vulkan::TIMESTAMP_QUERY_COUNT;

			const bool hasCommands = CreateSlotCommands(vk, queues, slot, useAsyncCompute);

			if (!hasCommands)
			{
				return "command pool setup failed";
			}

			if (!AddFrameDescriptorPool(vk, slot))
			{
				return "descriptor pool creation failed";
			}

			if (!CreateFrameSlotRings(vk, slot))
			{
				return "frame data or upload ring allocation failed";
			}
		}

		return nullptr;
	}

	// Upload ring, descriptor set cache, empty set layout and bindless heap; returns the failure reason, or nullptr.
	const char* CreateCachesAndHeap(render::Device& device, render::vulkan::VulkanDevice& vk, u32 tiers)
	{
		CORE_ASSERT(vk.m_CurrentFrameSlot < render::FRAME_SLOT_COUNT);

		// Until the first BeginFrame, uploads are written into the first slot's ring (and dropped there).
		device.m_UploadRingMemory = vk.m_FrameSlots[vk.m_CurrentFrameSlot].m_UploadRingMemory;

		CreateDescriptorSetCache(vk.m_DescriptorSetCache, render::vulkan::CACHED_DESCRIPTOR_SETS);
		vk.m_CachedSets.assign(render::vulkan::CACHED_DESCRIPTOR_SETS, VK_NULL_HANDLE);

		vk.m_UniformAlignment = std::max<u32>(16u, static_cast<u32>(vk.m_Properties.limits.minUniformBufferOffsetAlignment));

		vk.m_EmptySetLayout = FindOrCreateSetLayout(vk, {});

		if (vk.m_EmptySetLayout == NO_SET_LAYOUT)
		{
			return "empty descriptor set layout creation failed";
		}

		const bool wantsBindless = (tiers & render::DEVICE_TIER_BINDLESS) != 0;

		if (!wantsBindless)
		{
			return nullptr;
		}

		const bool isBindlessHeapCreated = CreateBindlessHeap(vk);

		if (!isBindlessHeapCreated)
		{
			return "bindless heap creation failed";
		}

		return nullptr;
	}

	// The five built-in samplers, indexed by SamplerType. False when one could not be created.
	bool CreateBuiltInSamplers(render::vulkan::VulkanDevice& vk)
	{
		vk.m_Samplers[static_cast<u32>(render::vulkan::SamplerType::NEAREST_CLAMP)] =
			CreateSampler(vk, VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, 0.0f);

		vk.m_Samplers[static_cast<u32>(render::vulkan::SamplerType::LINEAR_REPEAT)] =
			CreateSampler(vk, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT, NO_MIP_CLAMP);

		vk.m_Samplers[static_cast<u32>(render::vulkan::SamplerType::LINEAR_REPEAT_MIPS)] =
			CreateSampler(vk, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT, NO_MIP_CLAMP);

		vk.m_Samplers[static_cast<u32>(render::vulkan::SamplerType::LINEAR_CLAMP)] = CreateSampler
		(
			vk,
			VK_FILTER_LINEAR,
			VK_SAMPLER_MIPMAP_MODE_NEAREST,
			VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
			NO_MIP_CLAMP
		);

		vk.m_Samplers[static_cast<u32>(render::vulkan::SamplerType::LINEAR_CLAMP_MIPS)] = CreateSampler
		(
			vk,
			VK_FILTER_LINEAR,
			VK_SAMPLER_MIPMAP_MODE_LINEAR,
			VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
			NO_MIP_CLAMP
		);

		// SamplerType::NONE (slot 0) has no sampler by design: the check starts at the first real type.
		constexpr u32 FIRST_SAMPLER_TYPE = static_cast<u32>(render::vulkan::SamplerType::NEAREST_CLAMP);
		constexpr u32 SAMPLER_SLOT_COUNT = static_cast<u32>(render::vulkan::SamplerType::SAMPLER_TYPE_COUNT);

		for (u32 type = FIRST_SAMPLER_TYPE; type < SAMPLER_SLOT_COUNT; ++type)
		{
			if (vk.m_Samplers[type] == VK_NULL_HANDLE)
			{
				return false;
			}
		}

		return true;
	}

	// The timestamp query pool (its result is not checked), samplers, pipeline cache and resource tables.
	// A failure reason, or nullptr.
	const char* CreateDeviceResources(render::vulkan::VulkanDevice& vk, u32 tiers, const char* cacheDirectory)
	{
		CORE_ASSERT(vk.m_Device != VK_NULL_HANDLE);

		if ((tiers & render::DEVICE_TIER_TIMESTAMPS) != 0)
		{
			const VkQueryPoolCreateInfo queryInfo =
			{
				.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
				.queryType = VK_QUERY_TYPE_TIMESTAMP,
				.queryCount = render::FRAME_SLOT_COUNT * render::vulkan::TIMESTAMP_QUERY_COUNT,
			};

			vkCreateQueryPool(vk.m_Device, &queryInfo, vk.m_AllocationCallbacks, &vk.m_TimestampPool);
		}

		if (!CreateBuiltInSamplers(vk))
		{
			return "vkCreateSampler failed for a built-in sampler";
		}

		vk.m_PipelineCacheDirectory = cacheDirectory != nullptr ? cacheDirectory : "";
		CreatePipelineCache(vk, (tiers & render::DEVICE_TIER_PIPELINE_CACHE) != 0);
		vk.m_Buffers.resize(render::MAX_BUFFERS);
		vk.m_Textures.resize(render::MAX_TEXTURES);
		vk.m_PendingLayoutTextureSlots.reserve(render::MAX_TEXTURES);
		vk.m_RecordedLayoutChanges.reserve(render::MAX_TEXTURES);
		vk.m_Shaders.resize(render::MAX_SHADERS);
		vk.m_GraphicsPipelines.resize(render::MAX_GRAPHICS_PIPELINES);
		vk.m_ComputePipelines.resize(render::MAX_COMPUTE_PIPELINES);
		vk.m_ExplicitSamplers.resize(render::MAX_SAMPLERS, VK_NULL_HANDLE);

		return nullptr;
	}

	render::DeviceType ToDeviceType(VkPhysicalDeviceType type)
	{
		switch (type)
		{
			case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return render::DeviceType::INTEGRATED_GPU;
			case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return render::DeviceType::DISCRETE_GPU;
			case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return render::DeviceType::VIRTUAL_GPU;
			case VK_PHYSICAL_DEVICE_TYPE_CPU: return render::DeviceType::CPU;
			default: return render::DeviceType::OTHER;
		}
	}

	// The format-support flags of the capabilities (compressed formats: the whole probe, ChooseTextureFormat reads only these flags).
	void FillFormatCapabilities(render::Capabilities& capabilities, VkPhysicalDevice chosen)
	{
		CORE_ASSERT(chosen != VK_NULL_HANDLE);

		constexpr VkFormatFeatureFlags COLOR_FEATURES =
			VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
		capabilities.m_SupportsRgba8Color = SupportsFormat(chosen, VK_FORMAT_R8G8B8A8_UNORM, COLOR_FEATURES);

		constexpr VkFormatFeatureFlags DEPTH_FEATURES =
			VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
		capabilities.m_SupportsD32FDepth = SupportsFormat(chosen, VK_FORMAT_D32_SFLOAT, DEPTH_FEATURES);

		capabilities.m_SupportsRgba32FColor =
			SupportsFormat(chosen, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);

		capabilities.m_SupportsRgba16FColor = SupportsFormat(chosen, VK_FORMAT_R16G16B16A16_SFLOAT, COLOR_FEATURES);

		// The viewer's HDR passes blend into it and the post passes sample it bilinearly.
		constexpr VkFormatFeatureFlags BLENDED_FILTERED_COLOR_FEATURES =
			COLOR_FEATURES | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
		capabilities.m_SupportsRg11b10fColor =
			SupportsFormat(chosen, VK_FORMAT_B10G11R11_UFLOAT_PACK32, BLENDED_FILTERED_COLOR_FEATURES);

		capabilities.m_SupportsIndirectDraw = true;
		// Compressed texture formats (sampled 2D, linear filtering): the whole probe, ChooseTextureFormat reads only these flags.
		constexpr VkFormatFeatureFlags SAMPLED_FEATURES =
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
		capabilities.m_SupportsBC7 = SupportsFormat(chosen, VK_FORMAT_BC7_UNORM_BLOCK, SAMPLED_FEATURES) &&
			SupportsFormat(chosen, VK_FORMAT_BC7_SRGB_BLOCK, SAMPLED_FEATURES);

		capabilities.m_SupportsBC5 = SupportsFormat(chosen, VK_FORMAT_BC5_UNORM_BLOCK, SAMPLED_FEATURES);

		capabilities.m_SupportsBC4 = SupportsFormat(chosen, VK_FORMAT_BC4_UNORM_BLOCK, SAMPLED_FEATURES);

		capabilities.m_SupportsAstc4x4 = SupportsFormat(chosen, VK_FORMAT_ASTC_4x4_UNORM_BLOCK, SAMPLED_FEATURES) &&
			SupportsFormat(chosen, VK_FORMAT_ASTC_4x4_SRGB_BLOCK, SAMPLED_FEATURES);
	}

	// Driver, device name, limits and the format flags of the capabilities.
	void FillCapabilities(render::Capabilities& capabilities, const render::vulkan::VulkanDevice& vk)
	{
		std::snprintf(capabilities.m_Driver, sizeof capabilities.m_Driver, "vulkan");
		// Cut to the capability field (the driver may report up to VK_MAX_PHYSICAL_DEVICE_NAME_SIZE bytes).
		SDL_strlcpy(capabilities.m_DeviceName, vk.m_Properties.deviceName, sizeof capabilities.m_DeviceName);
		const render::DeviceType reportedType = ToDeviceType(vk.m_Properties.deviceType);
		capabilities.m_DeviceType = render::ClassifyDeviceType(reportedType, vk.m_Properties.deviceName);

		capabilities.m_ApiVersion = vk.m_Properties.apiVersion;
		capabilities.m_TimestampPeriodNs = vk.m_Properties.limits.timestampPeriod;
		capabilities.m_MaxDrawIndirectCount = vk.m_Properties.limits.maxDrawIndirectCount;
		capabilities.m_MaxTextureSide = vk.m_Properties.limits.maxImageDimension2D;
		// The counts a colour and a depth attachment both take; the bit of a count is the count, as in SampleCount.h.
		const VkSampleCountFlags attachmentSampleCounts =
			vk.m_Properties.limits.framebufferColorSampleCounts & vk.m_Properties.limits.framebufferDepthSampleCounts;

		capabilities.m_AttachmentSampleCounts = static_cast<u32>(attachmentSampleCounts) | render::SINGLE_SAMPLE;
		capabilities.m_SupportsSpirv = true;
		capabilities.m_SupportsDxil = false;
		FillFormatCapabilities(capabilities, vk.m_PhysicalDevice);
	}
} // namespace

namespace
{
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
	VkPipelineLayout CreatePipelineSetLayouts(
		render::vulkan::VulkanDevice& vk,
		const render::vulkan::SetLayoutKey* keys,
		u32* setLayouts,
		u32 setCount
	)
	{
		for (u32 set = 0; set < setCount; ++set)
		{
			setLayouts[set] = FindOrCreateSetLayout(vk, keys[set]);

			if (setLayouts[set] == NO_SET_LAYOUT)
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

		// Creates logical device, queues, allocator, frame pools, caches, heap and default resources; returns failure reason or nullptr.
		static const char* InitializeVulkanDeviceObjects(
			render::Device& device,
			render::vulkan::VulkanDevice& vk,
			const render::DeviceDesc& desc,
			const QueueChoice& queues,
			const DeviceSupport& support,
			u32 tiers
		)
		{
			FeatureChain enabled;
			const bool enableLocalRead = (tiers & render::DEVICE_TIER_LOCAL_READ) != 0;
			LinkFeatureChain(enabled, enableLocalRead);
			BuildEnabledFeatures(enabled, support.m_Features, tiers, enableLocalRead);
			const bool useAsyncCompute = (tiers & render::DEVICE_TIER_ASYNC_COMPUTE) != 0;
			const bool enableSwapchain = vk.m_Surface != VK_NULL_HANDLE;

			if (!CreateLogicalDevice(vk, enabled, queues, useAsyncCompute, enableLocalRead, enableSwapchain))
			{
				return "vkCreateDevice failed";
			}

			if (const char* why = CreateQueuesAndAllocator(vk, queues, tiers))
			{
				return why;
			}

			if (const char* why = CreateFramePools(device, vk, queues, useAsyncCompute))
			{
				return why;
			}

			if (const char* why = CreateCachesAndHeap(device, vk, tiers))
			{
				return why;
			}

			if (const char* why = CreateDeviceResources(vk, tiers, desc.m_PipelineCacheDirectory))
			{
				return why;
			}

			FillCapabilities(device.m_Capabilities, vk);
			// Only SAMPLE_ZERO is required of supportedDepthResolveModes; MAX is the conservative depth for occlusion culling.
			const VkResolveModeFlags depthResolveModes = support.m_Properties12.supportedDepthResolveModes;
			device.m_Capabilities.m_SupportsDepthResolveMax = (depthResolveModes & VK_RESOLVE_MODE_MAX_BIT) != 0;
			// Logged once per device: whether occlusion culling can run under MSAA here (Renderer.cpp AllowsOcclusion).
			constexpr const char* MESSAGE = "render: '%s' depth resolve modes 0x%x (MAX %s)";
			CORE_LOG_INFO
			(
				MESSAGE,
				device.m_Capabilities.m_DeviceName,
				static_cast<u32>(depthResolveModes),
				device.m_Capabilities.m_SupportsDepthResolveMax ? "yes" : "no"
			);

			// Without multiDrawIndirect an indirect call takes one draw, whatever maxDrawIndirectCount says (Mali-G78).
			if (enabled.m_Features2.features.multiDrawIndirect == VK_FALSE)
			{
				render::LimitDrawIndirectCount(device.m_Capabilities, 1);
			}

			return nullptr;
		}

		// ------------------------------------------------------------------------------------------------ device
		void AppendPhysicalDeviceRejection(char* buffer, u32 bufferSize, const char* deviceName, const char* reason)
		{
			const bool hasBuffer = buffer != nullptr && bufferSize > 0;
			const bool hasReason = reason != nullptr && reason[0] != '\0';

			if (!hasBuffer || !hasReason)
			{
				return;
			}

			const size_t used = std::strlen(buffer);

			if (used + 1 >= bufferSize)
			{
				return;
			}

			const char* separator = used > 0 ? "; " : "";
			const size_t remaining = bufferSize - used;

			if (deviceName != nullptr && deviceName[0] != '\0')
			{
				std::snprintf(buffer + used, remaining, "%s%s: %s", separator, deviceName, reason);
			}
			else
			{
				std::snprintf(buffer + used, remaining, "%s%s", separator, reason);
			}
		}

		bool CreateVulkanDevice(render::Device& device, const render::DeviceDesc& desc, char* reason, u32 reasonSize)
		{
			if (!LoadGlobalFunctions())
			{
				// m_FallbackReason holds 128 characters: the loader logs which call failed and SDL's error
				WriteReason(reason, reasonSize, "cannot open the Vulkan library or load its entry points (see the log)");

				return false;
			}

			InstanceProbe probe;

			if (!ProbeInstance(desc, probe))
			{
				WriteReason(reason, reasonSize, "the Vulkan loader is older than 1.3");
				UnloadFunctions();

				return false;
			}

			render::vulkan::VulkanDevice* vk = core::Create<render::vulkan::VulkanDevice>(desc.m_Allocator);

			if (vk == nullptr)
			{
				WriteReason(reason, reasonSize, "out of memory for the Vulkan device state");
				UnloadFunctions();

				return false;
			}

			device.m_Vulkan = vk;
			vk->m_CpuAllocator = desc.m_Allocator;
			vk->m_LibraryAllocator.m_Allocator = desc.m_Allocator;
			vk->m_CallbackStorage = core::MakeVulkanAllocationCallbacks(vk->m_LibraryAllocator);
			vk->m_AllocationCallbacks = &vk->m_CallbackStorage;
			const auto fail = [&](const char* why)
			{
				WriteReason(reason, reasonSize, why);
				DestroyVulkanDevice(device);

				return false;
			};

			if (!CreateInstance(*vk, probe, desc.m_PresentationWindow))
			{
				return fail("vkCreateInstance failed for Vulkan 1.3");
			}

			if (!LoadInstanceFunctions(vk->m_Instance))
			{
				const PFN_vkDestroyInstance destroyInstance =
					reinterpret_cast<PFN_vkDestroyInstance>(vkGetInstanceProcAddr(vk->m_Instance, "vkDestroyInstance"));

				destroyInstance(vk->m_Instance, vk->m_AllocationCallbacks);
				vk->m_Instance = VK_NULL_HANDLE;

				return fail("Vulkan live instance limit reached");
			}

			SetupValidation(*vk, probe);

			if (!CreatePresentationSurface(*vk, desc.m_PresentationWindow))
			{
				return fail("SDL_Vulkan_CreateSurface failed");
			}

			char rejection[sizeof device.m_Capabilities.m_FallbackReason] = {};
			const VkPhysicalDevice chosen =
				ChoosePhysicalDevice(vk->m_Instance, vk->m_Surface, rejection, static_cast<u32>(sizeof rejection));

			if (chosen == VK_NULL_HANDLE)
			{
				return fail(rejection[0] != '\0' ? rejection : "no Vulkan device");
			}

			vk->m_PhysicalDevice = chosen;
			vkGetPhysicalDeviceProperties(chosen, &vk->m_Properties);
			vkGetPhysicalDeviceMemoryProperties(chosen, &vk->m_MemoryProperties);

			DeviceSupport support;
			QueryDeviceSupport(chosen, support);
			const QueueChoice queues = ChooseQueues(chosen, vk->m_Surface);
			vk->m_TimestampValidBits = queues.m_GraphicsTimestampBits;
			vk->m_DriverWorkarounds =
				render::vulkan::DetectDriverWorkarounds(vk->m_Properties.vendorID, vk->m_Properties.driverVersion);

			const u32 probed = ProbeTiers(*vk, support, queues, probe.m_UseDebugUtils);
			ResolveTiers(device.m_Capabilities, probed, desc.m_DisabledTiers);

			if (const char* why =
					InitializeVulkanDeviceObjects(device, *vk, desc, queues, support, device.m_Capabilities.m_Tiers))
			{
				return fail(why);
			}

			return true;
		}

		// Idles the device, then destroys every live pipeline, shader, sampler, texture and buffer through the device.
		static void DestroyDeviceResources(render::Device& device, render::vulkan::VulkanDevice& vk)
		{
			vkDeviceWaitIdle(vk.m_Device);
			// Idle, or lost: either way nothing the GPU was given is still in use (the Vulkan spec lets a lost device's objects be
			// destroyed), so what was held back after a failed wait goes now.
			vk.m_IsDeviceLost = false;
			RunDeferredDestroys(vk, EVERY_FRAME_FINISHED);

			for (const TextureReadback& request : device.m_TextureReadbacks)
			{
				DestroyMappedBuffer
				(
					vk,
					std::bit_cast<VkBuffer>(request.m_StagingBuffer),
					static_cast<VmaAllocation>(request.m_StagingAllocation)
				);
			}

			device.m_TextureReadbacks.clear();
			SavePipelineCache(vk);

			for (u32 i = 0; i < vk.m_GraphicsPipelines.size(); ++i)
			{
				if (vk.m_GraphicsPipelines[i].m_Pipeline != VK_NULL_HANDLE)
				{
					DestroyVulkanGraphicsPipeline(device, { .m_Index = i, .m_Generation = 0 });
				}
			}

			for (u32 i = 0; i < vk.m_ComputePipelines.size(); ++i)
			{
				if (vk.m_ComputePipelines[i].m_Pipeline != VK_NULL_HANDLE)
				{
					DestroyVulkanComputePipeline(device, { .m_Index = i, .m_Generation = 0 });
				}
			}

			for (u32 i = 0; i < vk.m_Shaders.size(); ++i)
			{
				if (vk.m_Shaders[i].m_Module != VK_NULL_HANDLE)
				{
					DestroyVulkanShader(device, { .m_Index = i, .m_Generation = 0 });
				}
			}

			for (u32 i = 0; i < vk.m_ExplicitSamplers.size(); ++i)
			{
				if (vk.m_ExplicitSamplers[i] != VK_NULL_HANDLE)
				{
					DestroyVulkanSampler(device, { .m_Index = i, .m_Generation = 0 });
				}
			}

			for (u32 i = 0; i < vk.m_Textures.size(); ++i)
			{
				if (vk.m_Textures[i].m_Image != VK_NULL_HANDLE)
				{
					DestroyVulkanTexture(device, { .m_Index = i, .m_Generation = 0 });
				}
			}

			for (u32 i = 0; i < vk.m_Buffers.size(); ++i)
			{
				if (vk.m_Buffers[i].m_Buffer != VK_NULL_HANDLE)
				{
					DestroyVulkanBuffer(device, { .m_Index = i, .m_Generation = 0 });
				}
			}

			RunDeferredDestroys(vk, EVERY_FRAME_FINISHED);
		}

		// Destroys the remaining device-owned handles, the allocator, queues and the VkDevice, in that order.
		static void DestroyDeviceHandles(render::vulkan::VulkanDevice& vk)
		{
			for (VkSampler sampler : vk.m_Samplers)
			{
				if (sampler != VK_NULL_HANDLE)
				{
					vkDestroySampler(vk.m_Device, sampler, vk.m_AllocationCallbacks);
				}
			}

			if (vk.m_TimestampPool != VK_NULL_HANDLE)
			{
				vkDestroyQueryPool(vk.m_Device, vk.m_TimestampPool, vk.m_AllocationCallbacks);
			}

			if (vk.m_PipelineCache != VK_NULL_HANDLE)
			{
				vkDestroyPipelineCache(vk.m_Device, vk.m_PipelineCache, vk.m_AllocationCallbacks);
			}

			if (vk.m_BindlessPipelineLayout != VK_NULL_HANDLE)
			{
				vkDestroyPipelineLayout(vk.m_Device, vk.m_BindlessPipelineLayout, vk.m_AllocationCallbacks);
			}

			core::Destroy(vk.m_CpuAllocator, vk.m_TextureIndices);
			core::Destroy(vk.m_CpuAllocator, vk.m_BufferIndices);

			if (vk.m_HeapPool != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorPool(vk.m_Device, vk.m_HeapPool, vk.m_AllocationCallbacks);
			}

			if (vk.m_HeapLayout != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorSetLayout(vk.m_Device, vk.m_HeapLayout, vk.m_AllocationCallbacks);
			}

			for (const render::vulkan::SetLayoutEntry& entry : vk.m_SetLayouts)
			{
				vkDestroyDescriptorSetLayout(vk.m_Device, entry.m_Layout, vk.m_AllocationCallbacks);
			}

			if (vk.m_CachePool != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorPool(vk.m_Device, vk.m_CachePool, vk.m_AllocationCallbacks);
			}

			for (render::vulkan::VulkanFrameSlot& slot : vk.m_FrameSlots)
			{
				DestroyFrameSlotObjects(vk, slot);
			}

			DestroyAllocator(vk);
			DestroyQueue(vk, vk.m_Graphics);
			DestroyQueue(vk, vk.m_Compute);
			vkDestroyDevice(vk.m_Device, vk.m_AllocationCallbacks);
		}

		void DestroyVulkanDevice(render::Device& device)
		{
			render::vulkan::VulkanDevice* vk = device.m_Vulkan;

			if (vk == nullptr)
			{
				return;
			}

			if (vk->m_Device != VK_NULL_HANDLE)
			{
				DestroyDeviceResources(device, *vk);
				DestroyDeviceHandles(*vk);
			}

			if (vk->m_Surface != VK_NULL_HANDLE && vk->m_Instance != VK_NULL_HANDLE)
			{
				SDL_Vulkan_DestroySurface(vk->m_Instance, vk->m_Surface, vk->m_AllocationCallbacks);
				vk->m_Surface = VK_NULL_HANDLE;
			}

			if (vk->m_Messenger != VK_NULL_HANDLE && vkDestroyDebugUtilsMessengerEXT != nullptr)
			{
				vkDestroyDebugUtilsMessengerEXT(vk->m_Instance, vk->m_Messenger, vk->m_AllocationCallbacks);
			}

			if (vk->m_Instance != VK_NULL_HANDLE)
			{
				ForgetInstance(vk->m_Instance);
				vkDestroyInstance(vk->m_Instance, vk->m_AllocationCallbacks);
			}

			if (vk->m_ValidationMessages > 0)
			{
				CORE_LOG_WARNING("render: the Vulkan validation layer reported %u messages", vk->m_ValidationMessages.load());
			}

			const core::Allocator allocator = vk->m_CpuAllocator;
			core::Destroy(allocator, vk);
			device.m_Vulkan = nullptr;
			device.m_UploadRingMemory = nullptr;
			UnloadFunctions();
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
				vk.m_TextureIndices->free({ .offset = item.m_TextureSlot,
					.metadata = item.m_TextureSlotMetadata });
			}

			if (item.m_BufferSlot != INVALID_BINDLESS_INDEX && vk.m_BufferIndices != nullptr)
			{
				vk.m_BufferIndices->free({ .offset = item.m_BufferSlot,
					.metadata = item.m_BufferSlotMetadata });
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

	} // namespace vulkan
} // namespace render

namespace
{
	void DestroyOrDefer(render::vulkan::VulkanDevice& vk, const render::vulkan::DeferredDestroy& item)
	{
		QueueDeferredDestroy(vk, item);
		// Goes at once when the frame it was last usable in has finished (between frames with one slot), else with
		// that frame.
		RunDeferredDestroys(vk, vk.m_CompletedFrameIndex);
	}
} // namespace

namespace render
{
	namespace vulkan
	{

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

	} // namespace vulkan
} // namespace render

namespace
{
	// Copies every uniform section of the old ring packed from the start of the new one, recording each new offset and the
	// end of the packed data in `cursor`; false (the new ring destroyed) when the sections do not fit in `capacity`.
	bool CopyPackedUniformSections(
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
	static void CopyUniformSectionsInPlace(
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
	static void ApplyPackedUniformOffsets(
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
		// Draws to come read the new ring, so what each slot points at moves over: to the same offsets, or packed at its
		// start. Reading mapped memory is slow, and this happens only when the ring is replaced.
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

		// ------------------------------------------------------------------------------------------------ resources
		bool CreateVulkanBuffer(render::Device& device, render::BufferHandle handle, const BufferDesc& desc)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
			usage |= (desc.m_Usage & BUFFER_USAGE_VERTEX) ? VK_BUFFER_USAGE_VERTEX_BUFFER_BIT : 0;
			usage |= (desc.m_Usage & BUFFER_USAGE_INDEX) ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : 0;
			const bool isStorage =
				(desc.m_Usage & (BUFFER_USAGE_STORAGE_READ | BUFFER_USAGE_COMPUTE_READ | BUFFER_USAGE_COMPUTE_WRITE)) != 0;
			usage |= isStorage ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0;
			usage |= (desc.m_Usage & BUFFER_USAGE_INDIRECT) ? VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT : 0;
			const bool hasAddress = HasTier(device.m_Capabilities, render::DEVICE_TIER_BUFFER_ADDRESS);
			usage |= hasAddress ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0;
			VulkanBuffer& buffer = vk.m_Buffers[handle.m_Index];
			buffer = VulkanBuffer{};

			if (!CreateDeviceBuffer(vk, desc.m_Size, usage, &buffer.m_Buffer, &buffer.m_Allocation))
			{
				CORE_LOG_ERROR("render: Vulkan buffer '%s' (%u bytes) failed", desc.m_DebugName, desc.m_Size);

				return false;
			}

			render::vulkan::SetObjectName(vk, VK_OBJECT_TYPE_BUFFER, reinterpret_cast<u64>(buffer.m_Buffer), desc.m_DebugName);

			if (hasAddress)
			{
				const VkBufferDeviceAddressInfo info =
				{
					.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
					.buffer = buffer.m_Buffer,
				};

				buffer.m_Address = vkGetBufferDeviceAddress(vk.m_Device, &info);
			}

			const OffsetAllocator::Allocation slot =
				(isStorage && vk.m_BufferIndices != nullptr)
				? vk.m_BufferIndices->allocate(1)
				: OffsetAllocator::Allocation{};

			if (vk.m_BufferIndices != nullptr && isStorage && slot.offset != OffsetAllocator::Allocation::NO_SPACE)
			{
				buffer.m_BindlessIndex = slot.offset;
				buffer.m_BindlessMetadata = slot.metadata;
				const VkDescriptorBufferInfo info =
				{
					.buffer = buffer.m_Buffer,
					.offset = 0,
					.range = VK_WHOLE_SIZE,
				};

				const VkWriteDescriptorSet write =
				{
					.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
					.dstSet = vk.m_HeapSet,
					.dstBinding = BINDLESS_BINDING_BUFFERS,
					.dstArrayElement = buffer.m_BindlessIndex,
					.descriptorCount = 1,
					.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
					.pBufferInfo = &info,
				};

				vkUpdateDescriptorSets(vk.m_Device, 1, &write, 0, nullptr);
			}
			else if (vk.m_BufferIndices != nullptr && isStorage && vk.m_BuffersWithoutBindlessIndex++ == 0)
			{
				// the buffer keeps INVALID_BINDLESS_INDEX; a shader indexing it reads out of range
				const char* name = desc.m_DebugName;
				CORE_LOG_ERROR
				(
					"render: bindless buffer heap full; \"%s\" and later storage buffers get no bindless index",
					name
				);
			}

			return true;
		}

		void DestroyVulkanBuffer(render::Device& device, render::BufferHandle handle)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			VulkanBuffer& buffer = vk.m_Buffers[handle.m_Index];

			if (buffer.m_Buffer == VK_NULL_HANDLE)
			{
				return;
			}

			if (handle.m_Generation != 0)
			{
				ForgetCachedSets(vk, render::vulkan::PackBuffer(handle));
			}

			render::vulkan::DeferredDestroy item;
			item.m_Buffer = buffer.m_Buffer;
			item.m_Allocation = buffer.m_Allocation;
			// The slot goes back with the buffer, after the frame's wait. Partially bound: the stale descriptor is never read before
			// the slot is written again.
			item.m_BufferSlot = buffer.m_BindlessIndex;
			item.m_BufferSlotMetadata = buffer.m_BindlessMetadata;
			DestroyOrDefer(vk, item);
			buffer = VulkanBuffer{};
		}

		VkImageCreateInfo MakeImageInfo(const render::vulkan::VulkanDevice& vk, const render::TextureDesc& desc)
		{
			const bool isDepth = render::IsDepthFormat(desc.m_Format);
			const bool isCube = desc.m_Type == render::TextureType::TEXTURE_CUBE;
			VkImageUsageFlags usage = 0;

			if (desc.m_IsTransient)
			{
				usage = isDepth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
					: VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
				usage |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
			}
			else if (desc.m_SampleCount > render::SINGLE_SAMPLE)
			{
				// Multisampled and kept between passes (a later pass loads its samples again): still an attachment only, never
				// sampled or copied; its pixels leave through a resolve (BeginVulkanRenderPass).
				usage = isDepth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
			}
			else if (desc.m_IsSampledOnly)
			{
				usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
			}
			else if (desc.m_IsComputeWritable)
			{
				// Compute writes it; uploads (tests give a kernel known input) and readbacks copy to and from it.
				usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
					VK_IMAGE_USAGE_TRANSFER_DST_BIT;
			}
			else if (isDepth)
			{
				usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
				usage |= desc.m_IsSampledDepth ? VK_IMAGE_USAGE_SAMPLED_BIT : 0;
			}
			else
			{
				usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
				usage |= desc.m_Format != render::TextureFormat::RGBA32F
					? (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)
					: 0;
			}

			// Compute storage textures may be bound on the async compute queue (the cull kernels bind the Hi-Z level slots in every
			// phase): concurrent sharing, like the buffers, instead of queue family ownership transfers.
			const bool isShared = desc.m_IsComputeWritable && vk.m_QueueFamilyCount > 1;

			return
			{ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
					 .flags = isCube
					 	? static_cast<VkImageCreateFlags>(VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)
					 	: 0u,
					 .imageType = VK_IMAGE_TYPE_2D,
					 .format = render::vulkan::ToVulkanFormat(desc.m_Format),
					 .extent = { desc.m_Width, desc.m_Height, 1 },
					 .mipLevels = std::max(1u, desc.m_MipLevels),
					 .arrayLayers = isCube ? 6u : 1u,
					 .samples = ToVulkanSampleCount(desc.m_SampleCount),
					 .tiling = VK_IMAGE_TILING_OPTIMAL,
					 .usage = usage,
					 .sharingMode = isShared ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
					 .queueFamilyIndexCount = isShared ? vk.m_QueueFamilyCount : 0u,
					 .pQueueFamilyIndices = isShared ? vk.m_QueueFamilies : nullptr,
					 .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
		}

		void AddPendingLayoutTexture(render::vulkan::VulkanDevice& vk, u32 slot)
		{
			// Both facts are fixed at creation. A transition of an aliased image could clobber the memory it shares, and a
			// texture that rests in an attachment layout is only ever written first.
			const render::vulkan::VulkanTexture& texture = vk.m_Textures[slot];
			const bool isReadAtRest = texture.m_RestingLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
				texture.m_RestingLayout == VK_IMAGE_LAYOUT_GENERAL;

			if (!texture.m_IsAliased && isReadAtRest)
			{
				core::AddPendingSlot(vk.m_PendingLayoutTextureSlots, slot);
			}
		}

		bool CreateVulkanTexture(render::Device& device, render::TextureHandle handle, const render::TextureDesc& desc)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::VulkanTexture& texture = vk.m_Textures[handle.m_Index];
			texture = render::vulkan::VulkanTexture{};
			texture.m_Generation = handle.m_Generation;
			render::TextureDesc effective = desc;
			// Without the transient tier a transient attachment is an ordinary one (still never sampled).
			const bool isLazy =
				IsLazilyAllocated(desc.m_IsTransient, HasTier(device.m_Capabilities, render::DEVICE_TIER_TRANSIENT));

			effective.m_IsTransient = isLazy;
			const VkImageCreateInfo info = MakeImageInfo(vk, effective);
			texture.m_CanSample = (info.usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;

			if (!CreateImage(vk, info, isLazy, &texture.m_Image, &texture.m_Allocation))
			{
				CORE_LOG_ERROR("render: Vulkan texture '%s' (%ux%u) failed", desc.m_DebugName, desc.m_Width, desc.m_Height);

				return false;
			}

			if (!FinishTexture(device, handle, effective, texture))
			{
				DestroyVulkanTexture(device, handle);

				return false;
			}

			return true;
		}

		bool CreateVulkanAliasedTexture(
			render::Device& device,
			render::TextureHandle handle,
			const render::TextureDesc& desc,
			VmaAllocation allocation,
			u64 offset
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::VulkanTexture& texture = vk.m_Textures[handle.m_Index];
			texture = render::vulkan::VulkanTexture{};
			texture.m_Generation = handle.m_Generation;
			const VkImageCreateInfo info = MakeImageInfo(vk, desc);
			texture.m_CanSample = (info.usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;

			if (!CreateAliasedImage(vk, info, allocation, offset, &texture.m_Image))
			{
				CORE_LOG_ERROR("render: aliased Vulkan texture '%s' failed", desc.m_DebugName);

				return false;
			}

			texture.m_IsAliased = true;

			if (!FinishTexture(device, handle, desc, texture))
			{
				DestroyVulkanTexture(device, handle);

				return false;
			}

			return true;
		}

		void DestroyVulkanTexture(render::Device& device, render::TextureHandle handle)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::VulkanTexture& texture = vk.m_Textures[handle.m_Index];

			if (texture.m_Image == VK_NULL_HANDLE)
			{
				return;
			}

			if (handle.m_Generation != 0)
			{
				ForgetCachedSets(vk, render::vulkan::PackTexture(handle));
			}

			render::vulkan::DeferredDestroy item;
			item.m_Image = texture.m_Image;
			// back with the image, after the frame's wait
			item.m_TextureSlot = texture.m_BindlessIndex;
			item.m_TextureSlotMetadata = texture.m_BindlessMetadata;
			item.m_Allocation = texture.m_IsAliased ? nullptr : texture.m_Allocation;
			item.m_Views[0] = texture.m_View;
			item.m_Views[1] = texture.m_AttachmentView != texture.m_View ? texture.m_AttachmentView
				: VK_NULL_HANDLE;
			DestroyOrDefer(vk, item);
			core::RemovePendingSlot(vk.m_PendingLayoutTextureSlots, handle.m_Index);
			texture = render::vulkan::VulkanTexture{};
		}

		// False (with a log line) for a blob or entry point name the driver must not see: see VulkanSPIRV.h.
		bool IsShaderBlobAcceptable(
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
		static bool CreateGraphicsPipelineLayout(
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
		static void FillGraphicsVertexInput(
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
					.inputRate = desc.m_Slots[i].m_IsPerInstance ? VK_VERTEX_INPUT_RATE_INSTANCE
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
		static void FillGraphicsFixedFunction(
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
				.frontFace = desc.m_IsFrontFaceClockwise ? VK_FRONT_FACE_CLOCKWISE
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

			// Straight alpha blending, the same factors as the SDL GPU backend (Device.cpp).
			states.m_BlendAttachment =
			{
				.blendEnable = desc.m_IsBlendEnabled ? VK_TRUE : VK_FALSE,
				.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
				.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
				.colorBlendOp = VK_BLEND_OP_ADD,
				.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
				.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
				.alphaBlendOp = VK_BLEND_OP_ADD,
				.colorWriteMask =
					VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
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
		static void FillGraphicsPipelineStates(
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

		bool CreateVulkanGraphicsPipeline(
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
				// a draw without a new bind reports it, not the cleared row
				vk.m_GraphicsPipeline = INVALID_BINDLESS_INDEX;
			}
		}

		// Resets the row and builds the compute set layouts and pipeline layout; false (row cleared) on failure.
		static bool CreateComputePipelineLayout(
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

		bool CreateVulkanSampler(render::Device& device, SamplerHandle handle, const SamplerDesc& desc)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			const auto toFilter = [](SamplerFilterMode filter)
			{
				return filter == SamplerFilterMode::NEAREST ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
			};

			const auto toAddress = [](SamplerAddressMode address)
			{
				switch (address)
				{
					case SamplerAddressMode::MIRRORED_REPEAT: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
					case SamplerAddressMode::CLAMP_TO_EDGE: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
					case SamplerAddressMode::REPEAT: break;
				}

				return VK_SAMPLER_ADDRESS_MODE_REPEAT;
			};

			const VkSamplerCreateInfo info =
			{
				.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
				.magFilter = toFilter(desc.m_MagFilter),
				.minFilter = toFilter(desc.m_MinFilter),
				.mipmapMode = desc.m_MipFilter == SamplerFilterMode::NEAREST
				? VK_SAMPLER_MIPMAP_MODE_NEAREST
																			 : VK_SAMPLER_MIPMAP_MODE_LINEAR,
				.addressModeU = toAddress(desc.m_AddressU),
				.addressModeV = toAddress(desc.m_AddressV),
				.addressModeW = toAddress(desc.m_AddressW),
				.compareEnable = desc.m_IsComparison ? VK_TRUE : VK_FALSE,
				.compareOp =
				desc.m_IsComparison ? VK_COMPARE_OP_LESS_OR_EQUAL
				: VK_COMPARE_OP_NEVER,
				.maxLod = desc.m_UsesMips ? VK_LOD_CLAMP_NONE : 0.0f,
			};

			VkSampler sampler = VK_NULL_HANDLE;

			if (vkCreateSampler(vk.m_Device, &info, vk.m_AllocationCallbacks, &sampler) != VK_SUCCESS)
			{
				CORE_LOG_ERROR("render: Vulkan sampler '%s' failed", desc.m_DebugName);

				return false;
			}

			render::vulkan::SetObjectName(vk, VK_OBJECT_TYPE_SAMPLER, reinterpret_cast<u64>(sampler), desc.m_DebugName);

			vk.m_ExplicitSamplers[handle.m_Index] = sampler;

			return true;
		}

		void DestroyVulkanSampler(render::Device& device, SamplerHandle handle)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			VkSampler& sampler = vk.m_ExplicitSamplers[handle.m_Index];

			if (sampler == VK_NULL_HANDLE)
			{
				return;
			}

			if (handle.m_Generation != 0)
			{
				ForgetCachedSets(vk, PackSampler(handle));
			}

			render::vulkan::DeferredDestroy item;
			item.m_Sampler = sampler;
			DestroyOrDefer(vk, item);
			sampler = VK_NULL_HANDLE;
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
				// a dispatch without a new bind reports it, not the cleared row
				vk.m_ComputePipeline = INVALID_BINDLESS_INDEX;
			}
		}
	} // namespace vulkan

	bool FindVulkanPresentationHandles(const render::Device& device, VulkanPresentationHandles& handles)
	{
		handles = VulkanPresentationHandles{};

		if (device.m_Backend != DeviceBackend::VULKAN || device.m_Vulkan == nullptr ||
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
		if (device.m_Backend == DeviceBackend::VULKAN && device.m_Vulkan != nullptr &&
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
