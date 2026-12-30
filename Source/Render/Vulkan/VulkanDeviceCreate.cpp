// Source/Render/Vulkan/VulkanDeviceCreate.cpp
// Native Vulkan backend, the device itself: the logical device, queues, frame slots, bindless heap, built-in samplers
// and pipeline cache, and the destroy of everything the device owns.

#include <algorithm>
#include <bit>
#include <vector>

#include "SDL3/SDL.h"
#include "SDL3/SDL_vulkan.h"

#include "VulkanDeviceParts.h"
#include "VulkanMemory.h"
#include "VulkanPipelineCacheFile.h"
#include "offsetAllocator.hpp"

#include "Core/Log.h"

namespace
{

	// max LOD of the linear samplers (SDL GPU's value)
	constexpr float NO_MIP_CLAMP = 1000.0f;

	// OffsetAllocator's memory callbacks (ThirdParty/offset_allocator, local patch) over a core::Allocator.
	void* AllocateFromCore(void* user, size_t size, size_t alignment)
	{
		return core::Allocate(*static_cast<const core::Allocator*>(user), size, alignment);
	}

	void FreeToCore(void* user, void* memory, size_t size, size_t alignment)
	{
		core::Free(*static_cast<const core::Allocator*>(user), memory, size, alignment);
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
				.binding = render::vulkan::BINDLESS_BINDING_TEXTURES,
				.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
				.descriptorCount = render::BINDLESS_TEXTURE_CAPACITY,
				.stageFlags = VK_SHADER_STAGE_ALL,
			},
			{
				.binding = render::vulkan::BINDLESS_BINDING_SAMPLERS,
				.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
				.descriptorCount = render::BINDLESS_TEXTURE_CAPACITY,
				.stageFlags = VK_SHADER_STAGE_ALL,
			},
			{
				.binding = render::vulkan::BINDLESS_BINDING_BUFFERS,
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
			{ .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = render::BINDLESS_TEXTURE_CAPACITY },
			{ .type = VK_DESCRIPTOR_TYPE_SAMPLER, .descriptorCount = render::BINDLESS_TEXTURE_CAPACITY },
			{ .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = render::BINDLESS_BUFFER_CAPACITY },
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

	VkSampler CreateSampler
	(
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

	// Fills the enabled feature chain: the baseline plus the features of the tiers that are on (a disabled tier behaves like a device without it).
	void BuildEnabledFeatures
	(
		render::vulkan::FeatureChain& enabled,
		const render::vulkan::FeatureChain& supported,
		u32 tiers,
		bool enableLocalRead
	)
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
	bool CreateLogicalDevice
	(
		render::vulkan::VulkanDevice& vk,
		const render::vulkan::FeatureChain& enabled,
		const render::vulkan::QueueChoice& queues,
		bool useAsyncCompute,
		bool enableLocalRead,
		bool enableSwapchain
	)
	{
		CORE_ASSERT(vk.m_PhysicalDevice != VK_NULL_HANDLE);
		CORE_ASSERT(queues.m_Graphics != render::vulkan::NO_QUEUE_FAMILY);
		CORE_ASSERT(!useAsyncCompute || queues.m_AsyncCompute != render::vulkan::NO_QUEUE_FAMILY);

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
			.ppEnabledExtensionNames = enabledExtensionCount > 0 ? enabledDeviceExtensions : nullptr,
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
	const char* CreateQueuesAndAllocator(render::vulkan::VulkanDevice& vk, const render::vulkan::QueueChoice& queues, u32 tiers)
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
	bool CreateSlotCommands
	(
		render::vulkan::VulkanDevice& vk,
		const render::vulkan::QueueChoice& queues,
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
	const char* CreateFramePools
	(
		render::Device& device,
		render::vulkan::VulkanDevice& vk,
		const render::vulkan::QueueChoice& queues,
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

		if (vk.m_EmptySetLayout == render::vulkan::NO_SET_LAYOUT)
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
} // namespace

namespace render
{
	namespace vulkan
	{
		// Creates logical device, queues, allocator, frame pools, caches, heap and default resources; returns failure reason or nullptr.
		static const char* InitializeVulkanDeviceObjects
		(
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
	} // namespace vulkan
} // namespace render
