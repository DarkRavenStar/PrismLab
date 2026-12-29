// Source/Core/VulkanAllocationCallbacks.h
// VkAllocationCallbacks over one of our Allocators, for vkCreate* calls and VMA.
//
// Use:
//   - For VMA the field is VmaAllocatorCreateInfo::pAllocationCallbacks.
//   - Header-only: include it after the Vulkan headers, in code that already uses Vulkan.
//   - Source/Core itself does not depend on Vulkan.
//
// Memory:
//   - Vulkan frees without a size, so blocks carry the 16-byte header of AllocateUnsized (LibraryAllocators.h).
//   - The allocation scope is ignored: route scopes to different allocators here if a measurement asks for it.
//
// USAGE:
//   #include <vulkan/vulkan.h>                       // or volk.h
//   #include <Core/VulkanAllocationCallbacks.h>
//   core::LibraryAllocator vulkanMemory{ .m_Allocator = core::HeapAllocator() };   // thread-safe: drivers call from any thread
//   const VkAllocationCallbacks callbacks = core::MakeVulkanAllocationCallbacks(vulkanMemory);
//   vkCreateInstance(&info, &callbacks, &instance);   allocatorInfo.pAllocationCallbacks = &callbacks;

#pragma once

#include "Core/LibraryAllocators.h"

#ifndef VK_VERSION_1_0
#error "include the Vulkan headers before Core/VulkanAllocationCallbacks.h"
#endif

namespace core
{
	namespace vulkan_detail
	{
		inline void* VKAPI_PTR Allocate(void* user, size_t size, size_t alignment, VkSystemAllocationScope scope)
		{
			MARK_UNUSED(scope);

			return CallbackAlignedMalloc(user, size, alignment);
		}

		inline void* VKAPI_PTR
		Reallocate(void* user, void* original, size_t size, size_t alignment, VkSystemAllocationScope scope)
		{
			MARK_UNUSED(scope);

			// size 0 frees, as the spec asks
			return CallbackAlignedRealloc(user, original, size, alignment);
		}

		inline void VKAPI_PTR Free(void* user, void* memory)
		{
			CallbackFree(user, memory);
		}
	} // namespace vulkan_detail

	// The adaptor must outlive every Vulkan use of these callbacks; its allocator must be thread-safe.
	inline VkAllocationCallbacks MakeVulkanAllocationCallbacks(LibraryAllocator& adaptor)
	{
		VkAllocationCallbacks callbacks{};
		callbacks.pUserData = &adaptor;
		callbacks.pfnAllocation = vulkan_detail::Allocate;
		callbacks.pfnReallocation = vulkan_detail::Reallocate;
		callbacks.pfnFree = vulkan_detail::Free;

		return callbacks;
	}
} // namespace core
