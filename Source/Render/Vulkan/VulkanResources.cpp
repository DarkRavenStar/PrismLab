// Source/Render/Vulkan/VulkanResources.cpp
// Native Vulkan backend, resources: buffers, textures (their views and resting layouts), samplers and their slots in
// the bindless heap.

#include <algorithm>

#include "VulkanDeviceParts.h"
#include "VulkanMemory.h"
#include "VulkanTilePolicy.h"
#include "offsetAllocator.hpp"

#include "Core/Log.h"
#include "Core/PendingSlots.h"

namespace
{

	void WriteBindlessTexture(render::vulkan::VulkanDevice& vk, const render::vulkan::VulkanTexture& texture)
	{
		const VkDescriptorImageInfo image =
		{
			.imageView = texture.m_View,
			.imageLayout = texture.m_RestingLayout,
		};

		const VkDescriptorImageInfo sampler =
		{
			.sampler = vk.m_Samplers[static_cast<u32>(texture.m_SamplerType)],
		};

		const VkWriteDescriptorSet writes[2] =
		{
			{
				.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
				.dstSet = vk.m_HeapSet,
				.dstBinding = render::vulkan::BINDLESS_BINDING_TEXTURES,
				.dstArrayElement = texture.m_BindlessIndex,
				.descriptorCount = 1,
				.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
				.pImageInfo = &image,
			},
			{
				.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
				.dstSet = vk.m_HeapSet,
				.dstBinding = render::vulkan::BINDLESS_BINDING_SAMPLERS,
				.dstArrayElement = texture.m_BindlessIndex,
				.descriptorCount = 1,
				.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
				.pImageInfo = &sampler,
			},
		};

		vkUpdateDescriptorSets(vk.m_Device, 2, writes, 0, nullptr);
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

		return isDepth
			? VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL
			: VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	}

	// The same sampler choice as the SDL GPU backend (DeviceResources.cpp), plus clamp-linear for targets SDL leaves
	// without one.
	static render::vulkan::SamplerType ChooseTextureSamplerType
	(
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

		const bool isMaterialImage = render::IsMaterialImageFormat(desc.m_Format);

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
	bool FinishTexture
	(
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
		const bool isSampled = !desc.m_IsTransient &&
			!isMultisampled &&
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

namespace render
{
	namespace vulkan
	{
		// SampleCount.h counts are the VkSampleCountFlagBits values themselves (1, 2, 4, 8); CreateTexture has refused the rest.
		VkSampleCountFlagBits ToVulkanSampleCount(u32 count)
		{
			return static_cast<VkSampleCountFlagBits>(count);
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
				usage = isDepth
					? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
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
			{
				.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
				.flags = isCube
					? static_cast<VkImageCreateFlags>(VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)
					: 0u,
				.imageType = VK_IMAGE_TYPE_2D,
				.format = render::vulkan::ToVulkanFormat(desc.m_Format),
				.extent =
				{
					.width = desc.m_Width,
					.height = desc.m_Height,
					.depth = 1,
				},
				.mipLevels = std::max(1u, desc.m_MipLevels),
				.arrayLayers = isCube ? 6u : 1u,
				.samples = ToVulkanSampleCount(desc.m_SampleCount),
				.tiling = VK_IMAGE_TILING_OPTIMAL,
				.usage = usage,
				.sharingMode = isShared ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
				.queueFamilyIndexCount = isShared ? vk.m_QueueFamilyCount : 0u,
				.pQueueFamilyIndices = isShared ? vk.m_QueueFamilies : nullptr,
				.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
			};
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

		bool CreateVulkanAliasedTexture
		(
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
			item.m_Views[1] = texture.m_AttachmentView != texture.m_View
				? texture.m_AttachmentView
				: VK_NULL_HANDLE;
			DestroyOrDefer(vk, item);
			core::RemovePendingSlot(vk.m_PendingLayoutTextureSlots, handle.m_Index);
			texture = render::vulkan::VulkanTexture{};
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
				.compareOp = desc.m_IsComparison
					? VK_COMPARE_OP_LESS_OR_EQUAL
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
	} // namespace vulkan
} // namespace render
