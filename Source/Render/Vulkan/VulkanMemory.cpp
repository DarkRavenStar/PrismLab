// Source/Render/Vulkan/VulkanMemory.cpp
// VulkanMemoryAllocator: the implementation is compiled here (dynamic function loading: VMA fetches the entry points it needs
// through the instance and device proc-address functions our loader got from SDL).

#include "VulkanMemory.h"

#include <utility>

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push, 0)
#elif defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wparentheses"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wcast-function-type"
#pragma GCC diagnostic ignored "-Wuseless-cast"
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#endif
#include "vk_mem_alloc.h"
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#elif defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace render
{
	namespace vulkan
	{
		bool CreateAllocator(VulkanDevice& vk, bool useBufferAddresses)
		{
			VmaVulkanFunctions functions = {};
			functions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
			functions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
			VmaAllocatorCreateInfo info = {};
			info.flags = useBufferAddresses ? VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT : 0;
			info.physicalDevice = vk.m_PhysicalDevice;
			info.device = vk.m_Device;
			info.instance = vk.m_Instance;
			info.vulkanApiVersion = VK_API_VERSION_1_3;
			info.pVulkanFunctions = &functions;
			info.pAllocationCallbacks = vk.m_AllocationCallbacks;

			return vmaCreateAllocator(&info, &vk.m_Allocator) == VK_SUCCESS;
		}

		void DestroyAllocator(VulkanDevice& vk)
		{
			if (vk.m_Allocator != nullptr)
			{
				vmaDestroyAllocator(vk.m_Allocator);
				vk.m_Allocator = nullptr;
			}
		}

		bool CreateDeviceBuffer
		(
			VulkanDevice& vk,
			u64 size,
			VkBufferUsageFlags usage,
			VkBuffer* buffer,
			VmaAllocation* allocation
		)
		{
			const bool isShared = vk.m_QueueFamilyCount > 1;
			const VkBufferCreateInfo info =
			{
				.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
				.size = size,
				.usage = usage,
				.sharingMode = isShared ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
				.queueFamilyIndexCount = isShared ? vk.m_QueueFamilyCount : 0u,
				.pQueueFamilyIndices = isShared ? vk.m_QueueFamilies : nullptr,
			};

			VmaAllocationCreateInfo allocationInfo = {};
			allocationInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

			return vmaCreateBuffer(vk.m_Allocator, &info, &allocationInfo, buffer, allocation, nullptr) == VK_SUCCESS;
		}

		VkBuffer CreateMappedBuffer
		(
			VulkanDevice& vk,
			u64 size,
			VkBufferUsageFlags usage,
			VmaAllocation* allocation,
			void** mapped,
			const char* name,
			bool isReadback,
			u32 memoryTypeBits
		)
		{
			if (std::exchange(vk.m_Faults.m_ShouldFailMappedBufferAllocation, false))
			{
				return VK_NULL_HANDLE;
			}

			// Concurrent when the async compute queue exists: the frame-data ring is read by both queues.
			const bool isShared = vk.m_QueueFamilyCount > 1;
			const VkBufferCreateInfo info =
			{
				.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
				.size = size,
				.usage = usage,
				.sharingMode = isShared ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
				.queueFamilyIndexCount = isShared ? vk.m_QueueFamilyCount : 0u,
				.pQueueFamilyIndices = isShared ? vk.m_QueueFamilies : nullptr,
			};

			VmaAllocationCreateInfo allocationInfo = {};
			allocationInfo.usage = VMA_MEMORY_USAGE_AUTO;
			allocationInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
				(isReadback
					? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
					: VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);

			allocationInfo.memoryTypeBits = memoryTypeBits;

			VkBuffer buffer = VK_NULL_HANDLE;
			VmaAllocationInfo result = {};

			if (vmaCreateBuffer(vk.m_Allocator, &info, &allocationInfo, &buffer, allocation, &result) != VK_SUCCESS)
			{
				return VK_NULL_HANDLE;
			}

			*mapped = result.pMappedData;
			SetObjectName(vk, VK_OBJECT_TYPE_BUFFER, reinterpret_cast<u64>(buffer), name);

			return buffer;
		}

		void DestroyMappedBuffer(VulkanDevice& vk, VkBuffer buffer, VmaAllocation allocation)
		{
			if (buffer != VK_NULL_HANDLE)
			{
				vmaDestroyBuffer(vk.m_Allocator, buffer, allocation);
			}
		}

		void FlushMapped(VulkanDevice& vk, VmaAllocation allocation, u64 offset, u64 size)
		{
			vmaFlushAllocation(vk.m_Allocator, allocation, offset, size);
		}

		void InvalidateMapped(VulkanDevice& vk, VmaAllocation allocation)
		{
			vmaInvalidateAllocation(vk.m_Allocator, allocation, 0, VK_WHOLE_SIZE);
		}

		bool CreateImage
		(
			VulkanDevice& vk,
			const VkImageCreateInfo& info,
			bool isLazy,
			VkImage* image,
			VmaAllocation* allocation
		)
		{
			VmaAllocationCreateInfo allocationInfo = {};
			allocationInfo.usage = isLazy
				? VMA_MEMORY_USAGE_GPU_LAZILY_ALLOCATED
				: VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

			if (vmaCreateImage(vk.m_Allocator, &info, &allocationInfo, image, allocation, nullptr) == VK_SUCCESS)
			{
				return true;
			}

			if (!isLazy)
			{
				return false;
			}

			allocationInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

			return vmaCreateImage(vk.m_Allocator, &info, &allocationInfo, image, allocation, nullptr) == VK_SUCCESS;
		}

		void DestroyImage(VulkanDevice& vk, VkImage image, VmaAllocation allocation)
		{
			if (allocation != nullptr)
			{
				vmaDestroyImage(vk.m_Allocator, image, allocation);
			}
			else
			{
				// Aliased image: the memory belongs to the aliasing block.
				vkDestroyImage(vk.m_Device, image, vk.m_AllocationCallbacks);
			}
		}

		VkMemoryRequirements GetImageMemoryRequirements(VulkanDevice& vk, const VkImageCreateInfo& info)
		{
			const VkDeviceImageMemoryRequirements query =
			{
				.sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS,
				.pCreateInfo = &info,
			};

			VkMemoryRequirements2 requirements =
			{
				.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
			};

			// maintenance4 (Vulkan 1.3 core): no image needed for the query
			vkGetDeviceImageMemoryRequirements(vk.m_Device, &query, &requirements);

			return requirements.memoryRequirements;
		}

		VmaAllocation AllocateAliasingBlock(VulkanDevice& vk, const VkMemoryRequirements& requirements)
		{
			VmaAllocationCreateInfo allocationInfo = {};
			allocationInfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;
			allocationInfo.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
			VmaAllocation allocation = nullptr;

			if (vmaAllocateMemory(vk.m_Allocator, &requirements, &allocationInfo, &allocation, nullptr) != VK_SUCCESS)
			{
				return nullptr;
			}

			return allocation;
		}

		bool IsAliasingMemoryCompatible(const VulkanDevice& vk, VmaAllocation allocation, u32 memoryTypeBits)
		{
			VmaAllocationInfo info = {};
			vmaGetAllocationInfo(vk.m_Allocator, allocation, &info);

			return (memoryTypeBits & (1u << info.memoryType)) != 0;
		}

		void FreeAliasingBlock(VulkanDevice& vk, VmaAllocation allocation)
		{
			if (allocation != nullptr)
			{
				vmaFreeMemory(vk.m_Allocator, allocation);
			}
		}

		bool CreateAliasedImage
		(
			VulkanDevice& vk,
			const VkImageCreateInfo& info,
			VmaAllocation block,
			u64 offset,
			VkImage* image
		)
		{
			return vmaCreateAliasingImage2(vk.m_Allocator, block, offset, &info, image) == VK_SUCCESS;
		}
	} // namespace vulkan
} // namespace render
