// Source/Render/Vulkan/VulkanTilePolicy.h
// How the native Vulkan backend keeps attachments in tile memory, as pure functions so a test can pin them without a GPU.
//
// Load / store ops:
//   - Device.h's LoadOp / StoreOp map one to one.
//   - A store is only ever STORE when the frame graph found a later reader (FrameGraph.cpp DeriveStoreOp).
//   - So an attachment nobody reads again never leaves tile memory.
//
// Lazily allocated memory:
//   - A transient attachment is never sampled and never stored.
//   - It gets VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT memory where a memory type has it (tile GPUs: ARM Mali, Apple, Adreno).
//   - Where none does (desktop GPUs), it gets ordinary device-local memory.
//     There the same image is created without the transient usage bit.

#pragma once

#include "volk.h"

#include "Render/Device.h"

namespace render::vulkan
{
	constexpr VkAttachmentLoadOp ToVulkanLoadOp(LoadOp op)
	{
		switch (op)
		{
			case LoadOp::LOAD: return VK_ATTACHMENT_LOAD_OP_LOAD;
			case LoadOp::CLEAR: return VK_ATTACHMENT_LOAD_OP_CLEAR;
			case LoadOp::DONT_CARE: break;
		}

		return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	}

	constexpr VkAttachmentStoreOp ToVulkanStoreOp(StoreOp op)
	{
		return op == StoreOp::STORE
			? VK_ATTACHMENT_STORE_OP_STORE
			: VK_ATTACHMENT_STORE_OP_DONT_CARE;
	}

	// True when some memory type of the device is lazily allocated (the DEVICE_TIER_TRANSIENT probe).
	inline bool HasLazilyAllocatedMemory(const VkPhysicalDeviceMemoryProperties& memory)
	{
		for (u32 i = 0; i < memory.memoryTypeCount; ++i)
		{
			if ((memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) != 0)
			{
				return true;
			}
		}

		return false;
	}

	// Whether a texture the frame graph marked transient is allocated lazily: only when the device has lazy memory. Without it
	// the texture is an ordinary attachment (still never sampled).
	constexpr bool IsLazilyAllocated(bool isTransientRequested, bool hasLazyMemory)
	{
		return isTransientRequested && hasLazyMemory;
	}
} // namespace render::vulkan
