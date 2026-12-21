// Source/Render/Vulkan/VulkanMemory.h
// The backend's memory calls, over VulkanMemoryAllocator (ThirdParty/vma). Only VulkanMemory.cpp includes vk_mem_alloc.h,
// so its warnings and its size stay in one translation unit.

#pragma once

#include "VulkanDevice.h"

#include "Core/BasicTypes.h"

namespace render
{
	namespace vulkan
	{
		// Returns false if allocator creation fails; buffer addresses require the corresponding device feature.
		bool CreateAllocator(VulkanDevice& vk, bool useBufferAddresses);

		// Release allocations before destroying their allocator.
		void DestroyAllocator(VulkanDevice& vk);

		// Device-local buffer; concurrent sharing between the graphics and compute families when the async-compute queue exists.
		bool CreateDeviceBuffer
		(
			VulkanDevice& vk,
			u64 size,
			VkBufferUsageFlags usage,
			VkBuffer* buffer,
			VmaAllocation* allocation
		);

		// CPU-visible, persistently mapped buffer (upload ring, frame data, readback). `isReadback` picks cached memory for CPU reads.
		// Nonzero `memoryTypeBits` restricts memory placement, including tests that require non-coherent memory.
		VkBuffer CreateMappedBuffer
		(
			VulkanDevice& vk,
			u64 size,
			VkBufferUsageFlags usage,
			VmaAllocation* allocation,
			void** mapped,
			const char* name,
			bool isReadback = false,
			u32 memoryTypeBits = 0
		);

		void DestroyMappedBuffer(VulkanDevice& vk, VkBuffer buffer, VmaAllocation allocation);

		// Makes CPU writes visible to the GPU (non-coherent memory) / GPU writes visible to the CPU.
		void FlushMapped(VulkanDevice& vk, VmaAllocation allocation, u64 offset, u64 size);

		void InvalidateMapped(VulkanDevice& vk, VmaAllocation allocation);

		// `isLazy`: transient attachment in lazily allocated memory (falls back to device-local when no such type exists).
		bool CreateImage
		(
			VulkanDevice& vk,
			const VkImageCreateInfo& info,
			bool isLazy,
			VkImage* image,
			VmaAllocation* allocation
		);

		void DestroyImage(VulkanDevice& vk, VkImage image, VmaAllocation allocation);

		// Aliasing tier: one device-local block that several images are placed into, and the placement call.
		VkMemoryRequirements GetImageMemoryRequirements(VulkanDevice& vk, const VkImageCreateInfo& info);

		// Returns null on allocation failure; free the block after destroying its aliased images.
		VmaAllocation AllocateAliasingBlock(VulkanDevice& vk, const VkMemoryRequirements& requirements);

		[[nodiscard]] bool IsAliasingMemoryCompatible(const VulkanDevice& vk, VmaAllocation allocation, u32 memoryTypeBits);

		void FreeAliasingBlock(VulkanDevice& vk, VmaAllocation allocation);

		// The block owns the memory; `offset` is in bytes and must satisfy the image's memory requirements.
		bool CreateAliasedImage
		(
			VulkanDevice& vk,
			const VkImageCreateInfo& info,
			VmaAllocation block,
			u64 offset,
			VkImage* image
		);
	} // namespace vulkan
} // namespace render
