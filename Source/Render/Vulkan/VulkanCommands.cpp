// Source/Render/Vulkan/VulkanCommands.cpp
// Native Vulkan backend, recording: image layouts, render and compute passes, the compat descriptor-set cache, binds,
// uniform pushes, draws (indirect and indirect-count), dispatches, async compute, labels and timestamps.

#include <algorithm>
#include <cstring>

#include "../FrameDataRing.h"
#include "VulkanCommandsParts.h"
#include "VulkanPresentation.h"
#include "VulkanRangeChecks.h"
#include "VulkanTilePolicy.h"

#include "Core/Log.h"

namespace
{

	// Cached sets given up for one allocation from the cache pool before the set is taken from a frame pool instead.
	constexpr u32 MAX_EVICTIONS_PER_ALLOCATION = 32;

	constexpr u32 INDEXED_INDIRECT_STRIDE = sizeof(VkDrawIndexedIndirectCommand);

	// Textures that were never written still need a defined layout before a draw or dispatch samples them (skipping aliased and
	// transient ones: they are only ever written first, and a transition could clobber memory another image shares). On the async
	// compute queue only the storage textures (concurrent sharing) are touched: the others belong to the graphics queue family.
	void DefineUntouchedLayouts(render::vulkan::VulkanDevice& vk)
	{
		const bool isComputeQueue = vk.m_RecordingQueue == &vk.m_Compute;
		u32 keptCount = 0; // the slots that stay pending move to the front, in their order

		for (const u32 slot : vk.m_PendingLayoutTextureSlots)
		{
			render::vulkan::VulkanTexture& texture = vk.m_Textures[slot];

			// An upload, a pass or a planned barrier has given it a layout since it was listed, or its image is gone.
			if (texture.m_Image == VK_NULL_HANDLE ||
				texture.m_Layout != VK_IMAGE_LAYOUT_UNDEFINED)
			{
				continue;
			}

			if (texture.m_RestingLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
				isComputeQueue)
			{
				// waits for the graphics queue
				vk.m_PendingLayoutTextureSlots[keptCount++] = slot;
				continue;
			}

			Transition(vk, texture, texture.m_RestingLayout);
		}

		vk.m_PendingLayoutTextureSlots.resize(keptCount);
	}

	// Planned barriers: true when the frame graph recorded the transitions of the pass that begins now (RecordVulkanTransitions),
	// so no full barrier is needed here. Consumed: a second pass inside the same graph pass gets the full barrier again.
	bool ConsumePlannedPassEntry(render::vulkan::VulkanDevice& vk)
	{
		const bool isPlanned = vk.m_IsInPlannedBarriers && vk.m_IsPassEntryPlanned;
		vk.m_IsPassEntryPlanned = false;

		return isPlanned;
	}

	// Moves a pass's attachment or storage texture to `layout`. With planned barriers the plan has done it already; a texture in
	// another layout is a planning error: counted (tests expect none) and fixed with a full barrier, so the frame stays correct.
	void TransitionForPass(render::Device& device, render::vulkan::VulkanTexture& texture, VkImageLayout layout, bool isDiscard)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

		if (!vk.m_IsInPlannedBarriers)
		{
			Transition(vk, texture, layout, isDiscard);

			return;
		}

		if (texture.m_Layout != layout)
		{
			++device.m_PlannedLayoutMismatchCount;
			Transition(vk, texture, layout);
		}
	}

	// A new command buffer has nothing bound: what the device tracks as bound is recorded again at the next draw or dispatch.
	// Unlike ResetBindings, the bound resources stay (a compute pass's storage bindings made before it began, say).
	void MarkBindingsUnrecorded(render::vulkan::VulkanDevice& vk)
	{
		vk.m_GraphicsPipeline = render::INVALID_BINDLESS_INDEX;
		vk.m_ComputePipeline = render::INVALID_BINDLESS_INDEX;

		for (render::vulkan::StageBindings& stage : vk.m_Stages)
		{
			stage.m_AreResourcesDirty = true;
			stage.m_AreUniformsDirty = true;
		}
	}

	// At a pass boundary of a frame whose frame-data ring has rolled over: submits the work recorded so far, waits for it
	// and frees what waits for the frame's end, the replaced rings among it, so the rollover count starts again. A frame
	// then loses a uniform push only when one pass needs more than MAX_FRAME_DATA_ROLLOVERS rollovers. Only on the
	// graphics queue (as RecycleVulkanUploadRing); false when the submit or the wait failed.
	bool RecycleRolledOverFrameData(render::Device& device)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

		if (vk.m_FrameDataRolloverCount == 0 || vk.m_RecordingQueue != &vk.m_Graphics || vk.m_CommandBuffer == VK_NULL_HANDLE)
		{
			return true;
		}

		render::vulkan::FlushVulkanUploads(device);
		render::vulkan::CommandQueue& queue = *vk.m_RecordingQueue;

		bool isQueueDrained = SubmitRecording(vk);

		if (isQueueDrained)
		{
			isQueueDrained = WaitForQueue(vk, queue);
		}

		if (!isQueueDrained)
		{
			CORE_LOG_ERROR("render: the frame-data rings could not be recycled (submit or wait failed)");

			return false;
		}

		ResetFrameCommands(vk, GetFrameCommands(vk, queue));

		if (!BeginCommandBuffer(vk, queue))
		{
			return false;
		}

		MarkBindingsUnrecorded(vk);
		// the copies of the upload ring ran in the finished work
		device.m_UploadRingOffset = 0;
		// The GPU is idle, so every queued destroy goes now, the open frame's too: the replaced rings among them.
		RunDeferredDestroys(vk, vk.m_FrameIndex);
		CORE_LOG_INFO("render: %u frame-data ring rollovers were submitted and their rings freed", vk.m_FrameDataRolloverCount);

		vk.m_FrameDataRolloverCount = 0;

		return true;
	}

	// Frees the cached set that has gone unused longest, which gives back its row and its room in the cache pool.
	//
	// Returns:
	//   - False when that set was last bound by a frame that has not completed yet (the open frame, or one still in flight).
	//   - The caller then falls back to a set of the slot's own transient pools.
	//
	// Invariant:
	//   - A set a pending frame has bound is neither freed nor rewritten before the GPU has finished that frame.
	//
	// How the cache decides:
	//   - By the completion watermark m_CompletedFrameIndex (contiguous, advanced from the slots' timeline tokens).
	//   - Not by "not the current frame": with more than one frame in flight an earlier frame may still read the set.
	bool EvictCachedSet(render::vulkan::VulkanDevice& vk)
	{
		const u32 row = EvictOldestCachedSet(vk.m_DescriptorSetCache, vk.m_CompletedFrameIndex);

		if (row == render::NO_CACHED_SET)
		{
			return false;
		}

		vkFreeDescriptorSets(vk.m_Device, vk.m_CachePool, 1, &vk.m_CachedSets[row]);
		vk.m_CachedSets[row] = VK_NULL_HANDLE;

		return true;
	}

	// VK_NULL_HANDLE when the pool has no room.
	VkDescriptorSet TryAllocateSet(render::vulkan::VulkanDevice& vk, VkDescriptorPool pool, VkDescriptorSetLayout layout)
	{
		const VkDescriptorSetAllocateInfo allocate =
		{
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
			.descriptorPool = pool,
			.descriptorSetCount = 1,
			.pSetLayouts = &layout,
		};

		VkDescriptorSet set = VK_NULL_HANDLE;
		const bool isAllocated = vkAllocateDescriptorSets(vk.m_Device, &allocate, &set) == VK_SUCCESS;

		return isAllocated ? set : VK_NULL_HANDLE;
	}

	// A set from the cache pool, with a free row in the table for it. VK_NULL_HANDLE when the sets of the open frame
	// leave no row or no room.
	VkDescriptorSet AllocateCacheableSet(render::vulkan::VulkanDevice& vk, VkDescriptorSetLayout layout)
	{
		const bool isTableFull = vk.m_DescriptorSetCache.m_FreeCachedSets.empty();

		if (isTableFull)
		{
			const bool isEvicted = EvictCachedSet(vk);

			if (!isEvicted)
			{
				return VK_NULL_HANDLE;
			}
		}

		// The pool can fill before the table does: it counts descriptors, and sets differ in how many they hold.
		VkDescriptorSet set = TryAllocateSet(vk, vk.m_CachePool, layout);

		// Each eviction can free more pool room; a refusal (the oldest set is still pending) ends the loop at once.
		for (u32 i = 0; i < MAX_EVICTIONS_PER_ALLOCATION && set == VK_NULL_HANDLE && EvictCachedSet(vk); ++i)
		{
			set = TryAllocateSet(vk, vk.m_CachePool, layout);
		}

		return set;
	}

	// A set that lives until the slot's next BeginFrame, from the current slot's pools. When the pool in use is full the
	// next one is taken, and added on first need: a frame that binds more sets than the cache holds still draws, and when
	// it repeats in the same slot no pool is created.
	VkDescriptorSet AllocateFrameSet(render::vulkan::VulkanDevice& vk, VkDescriptorSetLayout layout)
	{
		render::vulkan::VulkanFrameSlot& slot = vk.m_FrameSlots[vk.m_CurrentFrameSlot];
		VkDescriptorSet set = TryAllocateSet(vk, slot.m_FramePools[vk.m_FramePoolIndex], layout);

		while (set == VK_NULL_HANDLE)
		{
			const bool isNewPool = vk.m_FramePoolIndex + 1 == slot.m_FramePools.size();

			if (!isNewPool)
			{
				set = TryAllocateSet(vk, slot.m_FramePools[++vk.m_FramePoolIndex], layout);

				continue;
			}

			const bool isPoolAdded = AddFrameDescriptorPool(vk, slot);

			if (!isPoolAdded)
			{
				break;
			}

			set = TryAllocateSet(vk, slot.m_FramePools[++vk.m_FramePoolIndex], layout);

			break; // when an empty pool refuses, another one would not do better
		}

		return set;
	}

	// What one resource set binds, in binding order.
	struct SetResources
	{
		const render::TextureHandle* m_Textures = nullptr; // combined image samplers
		// per texture; an invalid handle = the texture's own sampler kind
		const render::SamplerHandle* m_Samplers = nullptr;
		u32 m_TextureCount = 0;
		const render::TextureHandle* m_StorageTextures = nullptr; // storage images (GENERAL layout)
		u32 m_StorageTextureCount = 0;
		const render::BufferHandle* m_Buffers = nullptr; // storage buffers
		u32 m_BufferCount = 0;
	};

	// The descriptor writes of one resource set. The write structs point into the infos, so it is filled in place.
	struct ResourceSetWrites
	{
		VkDescriptorImageInfo m_Images[render::MAX_BOUND_TEXTURES + render::MAX_BOUND_STORAGE_TEXTURES] = {};
		VkDescriptorBufferInfo m_BufferInfos[render::MAX_BOUND_STORAGE_BUFFERS] = {};
		VkWriteDescriptorSet
			m_Writes[render::MAX_BOUND_TEXTURES + render::MAX_BOUND_STORAGE_TEXTURES + render::MAX_BOUND_STORAGE_BUFFERS] = {};
	};

	// The cache key of a resource set: the resources in binding order, then the sampler of each sampled texture.
	static void FillResourceSetKey(render::DescriptorSetKey& key, u32 setLayout, const SetResources& bound)
	{
		const u32 textureCount = bound.m_TextureCount;
		// first binding after the images
		const u32 imageCount = textureCount + bound.m_StorageTextureCount;
		const u32 count = imageCount + bound.m_BufferCount; // descriptor writes
		key.m_SetLayout = setLayout;
		// the cache key adds the sampler of each sampled texture
		key.m_ResourceCount = count + textureCount;
		u64* resources = key.m_Resources;

		for (u32 i = 0; i < textureCount; ++i)
		{
			resources[count + i] = bound.m_Samplers != nullptr
				? render::vulkan::PackSampler(bound.m_Samplers[i])
				: render::vulkan::PackSampler({});
		}

		for (u32 i = 0; i < textureCount; ++i)
		{
			resources[i] = render::vulkan::PackTexture(bound.m_Textures[i]);
		}

		for (u32 i = 0; i < bound.m_StorageTextureCount; ++i)
		{
			resources[textureCount + i] = render::vulkan::PackTexture(bound.m_StorageTextures[i]);
		}

		for (u32 i = 0; i < bound.m_BufferCount; ++i)
		{
			resources[imageCount + i] = render::vulkan::PackBuffer(bound.m_Buffers[i]);
		}
	}

	// The explicit sampler bound beside texture `index` when it is valid, else the sampler kind of the texture itself.
	static VkSampler ChooseSampler
	(
		render::Device& device,
		const SetResources& bound,
		u32 index,
		const render::vulkan::VulkanTexture& texture
	)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

		if (bound.m_Samplers == nullptr)
		{
			return vk.m_Samplers[static_cast<u32>(texture.m_SamplerType)];
		}

		const render::SamplerResource* explicitSampler = core::FindHandlePoolItem(device.m_Samplers, bound.m_Samplers[index]);

		if (explicitSampler == nullptr)
		{
			return vk.m_Samplers[static_cast<u32>(texture.m_SamplerType)];
		}

		return vk.m_ExplicitSamplers[bound.m_Samplers[index].m_Index];
	}

	// The writes of the sampled textures (bindings 0..n); false when one is not a valid texture.
	static bool WriteSampledTextureSet(render::Device& device, const SetResources& bound, ResourceSetWrites& out)
	{
		for (u32 i = 0; i < bound.m_TextureCount; ++i)
		{
			const render::vulkan::VulkanTexture* texture = render::vulkan::FindTexture(device, bound.m_Textures[i]);

			if (texture == nullptr)
			{
				CORE_LOG_ERROR("render: draw samples texture slot %u, which is not a valid texture", i);

				return false;
			}

			const VkSampler sampler = ChooseSampler(device, bound, i, *texture);

			out.m_Images[i] =
			{
				.sampler = sampler,
				.imageView = texture->m_View,
				.imageLayout = texture->m_RestingLayout,
			};

			out.m_Writes[i] =
			{
				.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
				.dstBinding = i,
				.descriptorCount = 1,
				.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
				.pImageInfo = &out.m_Images[i],
			};
		}

		return true;
	}

	// The writes of the storage images, after the sampled textures; false when one is not a valid texture.
	static bool WriteStorageTextureSet(render::Device& device, const SetResources& bound, ResourceSetWrites& out)
	{
		for (u32 i = 0; i < bound.m_StorageTextureCount; ++i)
		{
			const render::vulkan::VulkanTexture* texture = render::vulkan::FindTexture(device, bound.m_StorageTextures[i]);

			if (texture == nullptr)
			{
				CORE_LOG_ERROR("render: storage texture slot %u is not a valid texture", i);

				return false;
			}

			const u32 binding = bound.m_TextureCount + i;
			out.m_Images[binding] =
			{
				.imageView = texture->m_View,
				.imageLayout = VK_IMAGE_LAYOUT_GENERAL,
			};

			out.m_Writes[binding] =
			{
				.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
				.dstBinding = binding,
				.descriptorCount = 1,
				.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
				.pImageInfo = &out.m_Images[binding],
			};
		}

		return true;
	}

	// The writes of the storage buffers, after the images; false when one is not a valid buffer.
	static bool WriteStorageBufferSet(render::Device& device, const SetResources& bound, ResourceSetWrites& out)
	{
		const u32 imageCount = bound.m_TextureCount + bound.m_StorageTextureCount;

		for (u32 i = 0; i < bound.m_BufferCount; ++i)
		{
			const render::vulkan::VulkanBuffer* buffer = render::vulkan::FindBuffer(device, bound.m_Buffers[i]);

			if (buffer == nullptr)
			{
				CORE_LOG_ERROR("render: storage buffer slot %u is not a valid buffer", i);

				return false;
			}

			out.m_BufferInfos[i] =
			{
				.buffer = buffer->m_Buffer,
				.offset = 0,
				.range = VK_WHOLE_SIZE,
			};

			out.m_Writes[imageCount + i] =
			{
				.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
				.dstBinding = imageCount + i,
				.descriptorCount = 1,
				.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
				.pBufferInfo = &out.m_BufferInfos[i],
			};
		}

		return true;
	}

	// The descriptor set of `setLayout` for these resources: from the cache when it was written before (no descriptor
	// writes in steady state), else allocated and written once. Returns VK_NULL_HANDLE when a resource is invalid.
	VkDescriptorSet GetResourceSet(render::Device& device, u32 setLayout, const SetResources& bound)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const u32 count = bound.m_TextureCount + bound.m_StorageTextureCount + bound.m_BufferCount;
		render::DescriptorSetKey key;
		FillResourceSetKey(key, setLayout, bound);
		SweepCachedSets(vk);
		const u32 cachedRow = render::FindCachedSet(vk.m_DescriptorSetCache, key, vk.m_FrameIndex);

		if (cachedRow != render::NO_CACHED_SET)
		{
			++device.m_DescriptorSetCacheHitsThisFrame;

			return vk.m_CachedSets[cachedRow];
		}

		++device.m_DescriptorSetCacheMissesThisFrame;
		ResourceSetWrites resourceWrites;

		const bool hasSampledTextures = WriteSampledTextureSet(device, bound, resourceWrites);

		if (!hasSampledTextures)
		{
			return VK_NULL_HANDLE;
		}

		const bool hasStorageTextures = WriteStorageTextureSet(device, bound, resourceWrites);

		if (!hasStorageTextures)
		{
			return VK_NULL_HANDLE;
		}

		const bool hasStorageBuffers = WriteStorageBufferSet(device, bound, resourceWrites);

		if (!hasStorageBuffers)
		{
			return VK_NULL_HANDLE;
		}

		const VkDescriptorSetLayout layout = vk.m_SetLayouts[setLayout].m_Layout;
		VkDescriptorSet set = AllocateCacheableSet(vk, layout);
		const bool isCacheable = set != VK_NULL_HANDLE;

		if (!isCacheable)
		{
			set = AllocateFrameSet(vk, layout);

			if (set == VK_NULL_HANDLE)
			{
				CORE_LOG_ERROR("render: out of Vulkan descriptor sets");

				return VK_NULL_HANDLE;
			}
		}

		for (u32 i = 0; i < count; ++i)
		{
			resourceWrites.m_Writes[i].dstSet = set;
		}

		vkUpdateDescriptorSets(vk.m_Device, count, resourceWrites.m_Writes, 0, nullptr);

		if (isCacheable)
		{
			const u32 row = render::AddCachedSet(vk.m_DescriptorSetCache, key, vk.m_FrameIndex);
			vk.m_CachedSets[row] = set;
		}

		return set;
	}

	// The shaders read a slot whose last push found no room in the frame-data ring.
	bool IsReadingLostUniform(const render::vulkan::StageBindings& bindings, const render::vulkan::SetLayoutKey& uniformKey)
	{
		const u32 readSlots = (1u << uniformKey.m_UniformCount) - 1;

		return (bindings.m_LostUniformSlots & readSlots) != 0;
	}

	// The stage and the resource and uniform descriptor set indices it binds.
	struct StageSetIndices
	{
		render::vulkan::StageIndex m_Stage;
		u32 m_ResourceSet;
		u32 m_UniformSet;
	};

	// Binds one graphics stage's resource set and uniform set when they changed; false when a resource set could not be made.
	static bool FlushStageBindings
	(
		render::Device& device,
		const render::vulkan::VulkanGraphicsPipeline& pipeline,
		const StageSetIndices& stageSets
	)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		render::vulkan::StageBindings& bindings = vk.m_Stages[stageSets.m_Stage];

		if (IsReadingLostUniform(bindings, pipeline.m_SetKeys[stageSets.m_UniformSet]))
		{
			return false; // the push has logged why
		}

		const render::vulkan::SetLayoutKey& resourceKey = pipeline.m_SetKeys[stageSets.m_ResourceSet];
		const u32 resourceCount = resourceKey.m_SamplerCount + resourceKey.m_StorageBufferCount;

		if (bindings.m_AreResourcesDirty && resourceCount > 0)
		{
			const VkDescriptorSet set = GetResourceSet
			(
				device,
				pipeline.m_SetLayouts[stageSets.m_ResourceSet],
				{
					.m_Textures = bindings.m_Textures,
					.m_Samplers = bindings.m_Samplers,
					.m_TextureCount = resourceKey.m_SamplerCount,
					.m_Buffers = bindings.m_StorageBuffers,
					.m_BufferCount = resourceKey.m_StorageBufferCount,
				}
			);

			if (set == VK_NULL_HANDLE)
			{
				return false;
			}

			vkCmdBindDescriptorSets
			(
				vk.m_CommandBuffer,
				VK_PIPELINE_BIND_POINT_GRAPHICS,
				pipeline.m_Layout,
				stageSets.m_ResourceSet,
				1,
				&set,
				0,
				nullptr
			);
		}

		bindings.m_AreResourcesDirty = false;
		const render::vulkan::SetLayoutEntry& uniformLayout = vk.m_SetLayouts[pipeline.m_SetLayouts[stageSets.m_UniformSet]];

		if (bindings.m_AreUniformsDirty && uniformLayout.m_Key.m_UniformCount > 0)
		{
			vkCmdBindDescriptorSets
			(
				vk.m_CommandBuffer,
				VK_PIPELINE_BIND_POINT_GRAPHICS,
				pipeline.m_Layout,
				stageSets.m_UniformSet,
				1,
				&uniformLayout.m_UniformSet[vk.m_CurrentFrameSlot],
				uniformLayout.m_Key.m_UniformCount,
				bindings.m_UniformOffsets
			);
		}

		bindings.m_AreUniformsDirty = false;

		return true;
	}

	bool FlushGraphicsBindings(render::Device& device)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

		if (vk.m_GraphicsPipeline == render::INVALID_BINDLESS_INDEX)
		{
			CORE_LOG_ERROR("render: draw without a graphics pipeline");

			return false;
		}

		const render::vulkan::VulkanGraphicsPipeline& pipeline = vk.m_GraphicsPipelines[vk.m_GraphicsPipeline];

		if (pipeline.m_IsBindless)
		{
			return true;
		}

		const StageSetIndices stages[2] =
		{
			{
				.m_Stage = render::vulkan::STAGE_VERTEX,
				.m_ResourceSet = render::vulkan::COMPAT_SET_VERTEX_RESOURCES,
				.m_UniformSet = render::vulkan::COMPAT_SET_VERTEX_UNIFORMS,
			},
			{
				.m_Stage = render::vulkan::STAGE_FRAGMENT,
				.m_ResourceSet = render::vulkan::COMPAT_SET_FRAGMENT_RESOURCES,
				.m_UniformSet = render::vulkan::COMPAT_SET_FRAGMENT_UNIFORMS,
			},
		};

		for (const auto& stageSets : stages)
		{
			const bool areStageBindingsFlushed = FlushStageBindings(device, pipeline, stageSets);

			if (!areStageBindingsFlushed)
			{
				return false;
			}
		}

		return true;
	}

	// The bound pipeline reads a vertex slot that a failed bind left pointing at the buffer bound before it.
	bool IsReadingBrokenVertexSlot(const render::vulkan::VulkanDevice& vk)
	{
		return vk.m_GraphicsPipeline != render::INVALID_BINDLESS_INDEX &&
			(vk.m_BrokenVertexSlots & vk.m_GraphicsPipelines[vk.m_GraphicsPipeline].m_VertexSlotMask) != 0;
	}

	// False while a failed bind left a vertex slot the pipeline reads broken (the bind has logged why), else the
	// descriptor sets are bound.
	bool PrepareDraw(render::Device& device)
	{
		const bool isReadingBrokenSlot = IsReadingBrokenVertexSlot(*device.m_Vulkan);

		if (isReadingBrokenSlot)
		{
			return false;
		}

		const bool areBindingsFlushed = FlushGraphicsBindings(device);

		return areBindingsFlushed;
	}

	// The same for an indexed draw, which also needs the last index buffer bind to have worked.
	bool PrepareIndexedDraw(render::Device& device)
	{
		if (device.m_Vulkan->m_IsIndexBindingBroken)
		{
			return false;
		}

		return PrepareDraw(device);
	}

	// Binds the compute pipeline's two resource sets: set 0 holds the sampled textures then the read-only buffers, set 1
	// the read-write storage textures then the read-write buffers. False when a set could not be made.
	static bool BindComputeResourceSets
	(
		render::Device& device,
		const render::vulkan::VulkanComputePipeline& pipeline,
		render::vulkan::StageBindings& bindings
	)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		VkDescriptorSet sets[2] = {};
		const render::vulkan::SetLayoutKey& readOnlyKey = pipeline.m_SetKeys[render::vulkan::COMPUTE_SET_READ_ONLY];
		const render::vulkan::SetLayoutKey& readWriteKey = pipeline.m_SetKeys[render::vulkan::COMPUTE_SET_READ_WRITE];
		const u32 readOnlyCount = readOnlyKey.m_SamplerCount + readOnlyKey.m_StorageBufferCount;
		const u32 readWriteCount = readWriteKey.m_StorageImageCount + readWriteKey.m_StorageBufferCount;

		if (readOnlyCount > 0)
		{
			sets[0] = GetResourceSet
			(
				device,
				pipeline.m_SetLayouts[render::vulkan::COMPUTE_SET_READ_ONLY],
				{
					.m_Textures = bindings.m_Textures,
					.m_Samplers = bindings.m_Samplers,
					.m_TextureCount = readOnlyKey.m_SamplerCount,
					.m_Buffers = bindings.m_StorageBuffers,
					.m_BufferCount = readOnlyKey.m_StorageBufferCount,
				}
			);
		}

		if (readWriteCount > 0)
		{
			if (readWriteKey.m_StorageImageCount > vk.m_ComputeReadWriteTextureCount ||
				readWriteKey.m_StorageBufferCount > vk.m_ComputeReadWriteCount)
			{
				CORE_LOG_ERROR("render: the compute pass binds fewer read-write resources than the pipeline reads");

				return false;
			}

			sets[1] = GetResourceSet
			(
				device,
				pipeline.m_SetLayouts[render::vulkan::COMPUTE_SET_READ_WRITE],
				{
					.m_StorageTextures = vk.m_ComputeReadWriteTextures,
					.m_StorageTextureCount = readWriteKey.m_StorageImageCount,
					.m_Buffers = vk.m_ComputeReadWrite,
					.m_BufferCount = readWriteKey.m_StorageBufferCount,
				}
			);
		}

		if ((readOnlyCount > 0 && sets[0] == VK_NULL_HANDLE) ||
			(readWriteCount > 0 && sets[1] == VK_NULL_HANDLE))
		{
			return false;
		}

		for (u32 set = 0; set < 2; ++set)
		{
			if (sets[set] != VK_NULL_HANDLE)
			{
				vkCmdBindDescriptorSets
				(
					vk.m_CommandBuffer,
					VK_PIPELINE_BIND_POINT_COMPUTE,
					pipeline.m_Layout,
					set,
					1,
					&sets[set],
					0,
					nullptr
				);
			}
		}

		return true;
	}

	bool FlushComputeBindings(render::Device& device)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

		if (vk.m_ComputePipeline == render::INVALID_BINDLESS_INDEX)
		{
			CORE_LOG_ERROR("render: dispatch without a compute pipeline");

			return false;
		}

		const render::vulkan::VulkanComputePipeline& pipeline = vk.m_ComputePipelines[vk.m_ComputePipeline];
		render::vulkan::StageBindings& bindings = vk.m_Stages[render::vulkan::STAGE_COMPUTE];

		if (IsReadingLostUniform(bindings, pipeline.m_SetKeys[render::vulkan::COMPUTE_SET_UNIFORMS]))
		{
			return false; // the push has logged why
		}

		if (bindings.m_AreResourcesDirty)
		{
			if (!BindComputeResourceSets(device, pipeline, bindings))
			{
				return false;
			}

			bindings.m_AreResourcesDirty = false;
		}

		const render::vulkan::SetLayoutEntry& uniformLayout =
			vk.m_SetLayouts[pipeline.m_SetLayouts[render::vulkan::COMPUTE_SET_UNIFORMS]];

		if (bindings.m_AreUniformsDirty && uniformLayout.m_Key.m_UniformCount > 0)
		{
			vkCmdBindDescriptorSets
			(
				vk.m_CommandBuffer,
				VK_PIPELINE_BIND_POINT_COMPUTE,
				pipeline.m_Layout,
				render::vulkan::COMPUTE_SET_UNIFORMS,
				1,
				&uniformLayout.m_UniformSet[vk.m_CurrentFrameSlot],
				uniformLayout.m_Key.m_UniformCount,
				bindings.m_UniformOffsets
			);
		}

		bindings.m_AreUniformsDirty = false;

		return true;
	}

	// Every attachment is checked before the first one is moved, so a refused pass leaves the layouts as they were.
	bool AreAttachmentsValid(render::Device& device, const render::RenderPassDesc& desc)
	{
		if (desc.m_ColorCount > render::MAX_COLOR_ATTACHMENTS)
		{
			// vkCmdBeginRendering would read the attachment array past its end
			constexpr const char* MESSAGE = "render: render pass has %u colour attachments; at most %u are supported";
			CORE_LOG_ERROR(MESSAGE, desc.m_ColorCount, render::MAX_COLOR_ATTACHMENTS);

			return false;
		}

		for (u32 c = 0; c < desc.m_ColorCount && c < render::MAX_COLOR_ATTACHMENTS; ++c)
		{
			if (render::vulkan::FindTexture(device, desc.m_Colors[c].m_Texture) == nullptr)
			{
				CORE_LOG_ERROR("render: render pass colour attachment %u is not a valid texture", c);

				return false;
			}

			const render::TextureHandle resolve = desc.m_Colors[c].m_ResolveTexture;
			const bool isResolveNull = core::IsNullHandle(resolve);
			const bool isResolveFound = render::vulkan::FindTexture(device, resolve) != nullptr;
			const bool isResolveMissing = !isResolveNull && !isResolveFound;

			if (isResolveMissing)
			{
				CORE_LOG_ERROR("render: render pass colour attachment %u resolves into a texture that is not valid", c);

				return false;
			}
		}

		const bool isDepthFound = render::vulkan::FindTexture(device, desc.m_Depth.m_Texture) != nullptr;

		if (desc.m_HasDepth && !isDepthFound)
		{
			CORE_LOG_ERROR("render: render pass depth attachment is not a valid texture");

			return false;
		}

		const render::TextureHandle depthResolve = desc.m_Depth.m_ResolveTexture;
		const bool isDepthResolveNull = core::IsNullHandle(depthResolve);
		const bool isDepthResolveFound = render::vulkan::FindTexture(device, depthResolve) != nullptr;
		const bool isDepthResolveMissing = desc.m_HasDepth && !isDepthResolveNull && !isDepthResolveFound;

		if (isDepthResolveMissing)
		{
			CORE_LOG_ERROR("render: render pass depth attachment resolves into a texture that is not valid");

			return false;
		}

		return true;
	}

	// Ends every open GPU timer scope here (its end timestamp is written now) and leaves the scopes open without a timer, so the
	// matching EndGPUTimer calls write nothing. Used before the graphics command buffer is submitted mid-frame: a scope that
	// ended on the compute queue would never write its end query.
	void CloseOpenGPUTimers(render::vulkan::VulkanDevice& vk)
	{
		if (vk.m_CommandBuffer == VK_NULL_HANDLE)
		{
			return;
		}

		const u32 stackDepth = std::min(vk.m_TimerDepth, render::MAX_GPU_TIMERS);

		for (u32 level = 0; level < stackDepth; ++level)
		{
			const u32 timer = vk.m_TimerStack[level];

			if (timer != render::INVALID_BINDLESS_INDEX)
			{
				vkCmdWriteTimestamp2
				(
					vk.m_CommandBuffer,
					VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
					vk.m_TimestampPool,
					GetSlotQuery(vk, 3 + 2 * timer)
				);

				vk.m_TimerStack[level] = render::INVALID_BINDLESS_INDEX;
			}
		}
	}

	// Empties every handle of `handles` that packs to `packedResource`; true when one was emptied.
	template <typename HandleType, size_t Count>
	bool ClearPackedHandles(HandleType (&handles)[Count], u64 packedResource, u64 (*pack)(HandleType))
	{
		bool wasCleared = false;

		for (HandleType& handle : handles)
		{
			if (pack(handle) == packedResource)
			{
				handle = HandleType{};
				wasCleared = true;
			}
		}

		return wasCleared;
	}
} // namespace

namespace render
{
	namespace vulkan
	{
		void ResetBindings(render::vulkan::VulkanDevice& vk)
		{
			vk.m_GraphicsPipeline = render::INVALID_BINDLESS_INDEX;
			vk.m_ComputePipeline = render::INVALID_BINDLESS_INDEX;

			// Uniform pushes stay for the rest of the command buffer (SDL GPU's rule); only the sets must be bound again.
			for (render::vulkan::StageBindings& stage : vk.m_Stages)
			{
				u32 offsets[render::MAX_UNIFORM_SLOTS] = {};
				std::memcpy(offsets, stage.m_UniformOffsets, sizeof offsets);
				const u32 lostSlots = stage.m_LostUniformSlots;
				stage = render::vulkan::StageBindings{};
				std::memcpy(stage.m_UniformOffsets, offsets, sizeof offsets);
				stage.m_LostUniformSlots = lostSlots;
			}

			vk.m_ComputeReadWriteCount = 0;
			vk.m_ComputeReadWriteTextureCount = 0;
		}

		// Takes the cached sets of every destroyed resource out of the table in one pass and queues them: the open frame or a frame
		// in flight may have bound one, so QueueDeferredDestroy tags each with the open frame and it is freed only once that frame
		// (and every earlier one, m_CompletedFrameIndex) has completed. Runs before every lookup, so no destroyed resource's set is
		// bound again.
		void SweepCachedSets(render::vulkan::VulkanDevice& vk)
		{
			SweepRetiredResources(vk.m_DescriptorSetCache);

			for (const u32 row : vk.m_DescriptorSetCache.m_SweptRows)
			{
				render::vulkan::DeferredDestroy item;
				item.m_CachedSet = vk.m_CachedSets[row];
				render::vulkan::QueueDeferredDestroy(vk, item);
				vk.m_CachedSets[row] = VK_NULL_HANDLE;
			}

			vk.m_DescriptorSetCache.m_SweptRows.clear();
		}

		void ForgetCachedSets(render::vulkan::VulkanDevice& vk, u64 packedResource)
		{
			// The destroyed handle leaves the bound slots, and a stage that held it becomes dirty: the set in the command
			// buffer names the destroyed resource, so the next draw or dispatch must not keep it, rebound or not.
			// Building the new set reports an empty texture or buffer slot and skips the call (GetResourceSet); an empty
			// sampler slot is valid and gets the texture's own sampler.
			for (render::vulkan::StageBindings& stage : vk.m_Stages)
			{
				const bool wasBufferCleared = ClearPackedHandles(stage.m_StorageBuffers, packedResource, PackBuffer);
				const bool wasTextureCleared = ClearPackedHandles(stage.m_Textures, packedResource, PackTexture);
				const bool wasSamplerCleared = ClearPackedHandles(stage.m_Samplers, packedResource, PackSampler);

				if (wasBufferCleared || wasTextureCleared || wasSamplerCleared)
				{
					stage.m_AreResourcesDirty = true;
				}
			}

			// The compute pass's read-write resources are the compute stage's second set, bound for the whole pass.
			const bool wasReadWriteBufferCleared = ClearPackedHandles(vk.m_ComputeReadWrite, packedResource, PackBuffer);
			const bool wasReadWriteTextureCleared =
				ClearPackedHandles(vk.m_ComputeReadWriteTextures, packedResource, PackTexture);

			if (wasReadWriteBufferCleared || wasReadWriteTextureCleared)
			{
				vk.m_Stages[render::vulkan::STAGE_COMPUTE].m_AreResourcesDirty = true;
			}

			if (RetireCachedResource(vk.m_DescriptorSetCache, packedResource))
			{
				SweepCachedSets(vk);
			}
		}

		// ------------------------------------------------------------------------------------------------ render passes
		// The size of a render pass: the first attachment that has one decides.
		struct PassExtent
		{
			u32 m_Width = 0;
			u32 m_Height = 0;
		};

		// A colour attachment with a resolve texture (ColorAttachment::m_ResolveTexture): the texture moves to the colour
		// attachment layout (its old contents are discarded: the resolve writes every pixel) and the rendering info averages
		// the samples into it when the pass ends. The resolve happens inside vkCmdEndRendering, so on a tile GPU the samples
		// are averaged in tile memory and only the single-sample result is written out.
		static void BeginResolveAttachment
		(
			render::Device& device,
			const ColorAttachment& attachment,
			VkRenderingAttachmentInfo& color
		)
		{
			if (core::IsNullHandle(attachment.m_ResolveTexture))
			{
				return;
			}

			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::VulkanTexture* resolve = FindTexture(device, attachment.m_ResolveTexture);
			TransitionForPass(device, *resolve, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, true);
			color.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT; // our colour formats are UNORM or float, never integer
			color.resolveImageView = resolve->m_AttachmentView;
			color.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			vk.m_PassAttachments[vk.m_PassAttachmentCount++] = attachment.m_ResolveTexture;
		}

		// Moves the colour attachments into their layout and fills their rendering infos, one per colour of `desc`.
		static void BeginColorAttachments
		(
			render::Device& device,
			const render::RenderPassDesc& desc,
			VkRenderingAttachmentInfo* colors,
			PassExtent& extent
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			for (u32 c = 0; c < desc.m_ColorCount && c < render::MAX_COLOR_ATTACHMENTS; ++c)
			{
				const ColorAttachment& attachment = desc.m_Colors[c];
				render::vulkan::VulkanTexture* texture = FindTexture(device, attachment.m_Texture);
				const TextureResource* record = core::FindHandlePoolItem(device.m_Textures, attachment.m_Texture);

				TransitionForPass
				(
					device,
					*texture,
					VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
					attachment.m_LoadOp != LoadOp::LOAD
				);

				colors[c] =
				{
					.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
					.imageView = texture->m_AttachmentView,
					.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
					.loadOp = ToVulkanLoadOp(attachment.m_LoadOp),
					.storeOp = ToVulkanStoreOp(attachment.m_StoreOp),
				};

				std::memcpy(colors[c].clearValue.color.float32, attachment.m_ClearColor, sizeof attachment.m_ClearColor);

				vk.m_PassAttachments[vk.m_PassAttachmentCount++] = attachment.m_Texture;
				BeginResolveAttachment(device, attachment, colors[c]);
				extent.m_Width = extent.m_Width == 0 ? record->m_Width : extent.m_Width;
				extent.m_Height = extent.m_Height == 0 ? record->m_Height : extent.m_Height;
			}
		}

		// Moves the depth attachment into its layout and fills its rendering info.
		static void BeginDepthAttachment
		(
			render::Device& device,
			const render::RenderPassDesc& desc,
			VkRenderingAttachmentInfo& depth,
			PassExtent& extent
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::VulkanTexture* texture = FindTexture(device, desc.m_Depth.m_Texture);
			const TextureResource* record = core::FindHandlePoolItem(device.m_Textures, desc.m_Depth.m_Texture);

			TransitionForPass
			(
				device,
				*texture,
				VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
				desc.m_Depth.m_LoadOp != LoadOp::LOAD
			);

			depth.imageView = texture->m_AttachmentView;
			depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
			depth.loadOp = ToVulkanLoadOp(desc.m_Depth.m_LoadOp);
			depth.storeOp = ToVulkanStoreOp(desc.m_Depth.m_StoreOp);
			depth.clearValue.depthStencil.depth = desc.m_Depth.m_ClearDepth;
			vk.m_PassAttachments[vk.m_PassAttachmentCount++] = desc.m_Depth.m_Texture;

			// A depth resolve (DepthAttachment::m_ResolveTexture): like a colour resolve it happens inside vkCmdEndRendering,
			// so a tile GPU writes only the single-sample result. MAX is the one mode we use (BeginRenderPass refuses any other
			// and a device without it): the farthest sample under forward Z.
			if (!core::IsNullHandle(desc.m_Depth.m_ResolveTexture))
			{
				render::vulkan::VulkanTexture* resolve = FindTexture(device, desc.m_Depth.m_ResolveTexture);
				TransitionForPass(device, *resolve, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, true);
				depth.resolveMode = VK_RESOLVE_MODE_MAX_BIT;
				depth.resolveImageView = resolve->m_AttachmentView;
				depth.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
				vk.m_PassAttachments[vk.m_PassAttachmentCount++] = desc.m_Depth.m_ResolveTexture;
			}

			extent.m_Width = extent.m_Width == 0 ? record->m_Width : extent.m_Width;
			extent.m_Height = extent.m_Height == 0 ? record->m_Height : extent.m_Height;
		}

		bool BeginVulkanRenderPass(render::Device& device, const render::RenderPassDesc& desc)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_IsRenderPassOpen || vk.m_IsComputePassOpen)
			{
				CORE_LOG_ERROR("render: a pass is already open");

				return false;
			}

			RecycleRolledOverFrameData(device); // a failure leaves no command buffer, refused below

			if (vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				// A failed submit or section switch (a lost device, for one): the rest of the frame records nothing.
				CORE_LOG_ERROR("render: no command buffer for a render pass");

				return false;
			}

			if (!AreAttachmentsValid(device, desc))
			{
				return false;
			}

			DefineUntouchedLayouts(vk);

			if (!ConsumePlannedPassEntry(vk))
			{
				RecordFullBarrier(device);
			}

			VkRenderingAttachmentInfo colors[render::MAX_COLOR_ATTACHMENTS] = {};
			VkRenderingAttachmentInfo depth =
			{
				.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
			};

			PassExtent extent;
			vk.m_PassAttachmentCount = 0;
			BeginColorAttachments(device, desc, colors, extent);

			if (desc.m_HasDepth)
			{
				BeginDepthAttachment(device, desc, depth, extent);
			}

			const u32 width = extent.m_Width;
			const u32 height = extent.m_Height;
			PushVulkanDebugGroup(device, desc.m_DebugName);
			const VkRenderingInfo info =
			{
				.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
				.renderArea =
				{
					.offset = { .x = 0, .y = 0 },
					.extent = { .width = width, .height = height },
				},
				.layerCount = 1,
				.colorAttachmentCount = desc.m_ColorCount,
				.pColorAttachments = colors,
				.pDepthAttachment = desc.m_HasDepth ? &depth : nullptr,
			};

			vkCmdBeginRendering(vk.m_CommandBuffer, &info);
			// The flipped viewport of SDL GPU's Vulkan driver: +Y up in clip space, as on Direct3D 12, so one shader serves both.
			const VkViewport viewport =
			{
				.x = 0.0f,
				.y = static_cast<float>(height),
				.width = static_cast<float>(width),
				.height = -static_cast<float>(height),
				.minDepth = 0.0f,
				.maxDepth = 1.0f,
			};

			const VkRect2D scissor =
			{
				.offset = { .x = 0, .y = 0 },
				.extent = { .width = width, .height = height },
			};

			vkCmdSetViewport(vk.m_CommandBuffer, 0, 1, &viewport);
			vkCmdSetScissor(vk.m_CommandBuffer, 0, 1, &scissor);
			ResetBindings(vk);
			vk.m_IsRenderPassOpen = true;

			return true;
		}

		void EndVulkanRenderPass(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (!vk.m_IsRenderPassOpen)
			{
				return;
			}

			vkCmdEndRendering(vk.m_CommandBuffer);

			if (device.m_IsRenderPassLabelled)
			{
				PopVulkanDebugGroup(device);
			}

			// With planned barriers the attachments stay where they are: the next pass's planned transitions move them.
			for (u32 i = 0; i < vk.m_PassAttachmentCount && !vk.m_IsInPlannedBarriers; ++i)
			{
				if (render::vulkan::VulkanTexture* texture = FindTexture(device, vk.m_PassAttachments[i]))
				{
					Transition(vk, *texture, texture->m_RestingLayout);
				}
			}

			vk.m_PassAttachmentCount = 0;
			vk.m_IsRenderPassOpen = false;
		}

		void BindVulkanGraphicsPipeline(render::Device& device, GraphicsPipelineHandle handle)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return; // dropped with the rest of the frame (DropRecording)
			}

			if (core::FindHandlePoolItem(device.m_GraphicsPipelines, handle) == nullptr)
			{
				CORE_LOG_ERROR("render: bind of an invalid graphics pipeline");

				return;
			}

			// Already bound: the command buffer keeps the pipeline and its sets, so nothing becomes dirty. ResetBindings
			// (new render pass, new command buffer) makes the slot invalid, so the first bind there is always recorded.
			if (vk.m_GraphicsPipeline == handle.m_Index &&
				vk.m_GraphicsPipelineGeneration == handle.m_Generation)
			{
				return;
			}

			const render::vulkan::VulkanGraphicsPipeline& pipeline = vk.m_GraphicsPipelines[handle.m_Index];
			vkCmdBindPipeline(vk.m_CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.m_Pipeline);

			if (pipeline.m_IsBindless)
			{
				vkCmdBindDescriptorSets
				(
					vk.m_CommandBuffer,
					VK_PIPELINE_BIND_POINT_GRAPHICS,
					pipeline.m_Layout,
					0,
					1,
					&vk.m_HeapSet,
					0,
					nullptr
				);
			}

			vk.m_GraphicsPipeline = handle.m_Index;
			vk.m_GraphicsPipelineGeneration = handle.m_Generation;

			// Another pipeline may have another layout, which disturbs the bound sets: rebind every set at the next draw (the
			// sets themselves come from the cache). Layouts are not compared for compatibility, so every change counts.
			for (u32 stage = render::vulkan::STAGE_VERTEX; stage <= render::vulkan::STAGE_FRAGMENT; ++stage)
			{
				vk.m_Stages[stage].m_AreResourcesDirty = true;
				vk.m_Stages[stage].m_AreUniformsDirty = true;
			}
		}

		void BindVulkanVertexBuffers
		(
			render::Device& device,
			u32 firstSlot,
			const render::BufferHandle* buffers,
			u32 count,
			const u32* byteOffsets
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return;
			}

			VkBuffer native[MAX_VERTEX_SLOTS] = {};
			VkDeviceSize offsets[MAX_VERTEX_SLOTS] = {};

			// the call's slots are firstSlot to firstSlot + boundCount, all below MAX_VERTEX_SLOTS (the arrays and the broken
			// slot mask hold that many); a call that starts past the last slot or binds nothing has nothing to record
			const u32 boundCount = render::vulkan::BoundVertexSlotCount(firstSlot, count, MAX_VERTEX_SLOTS);

			if (boundCount == 0)
			{
				CORE_LOG_ERROR("render: vertex buffer call starts at slot %u with %u buffers", firstSlot, count);

				return;
			}

			const u32 slotBits = ((1u << boundCount) - 1u) << firstSlot;

			for (u32 i = 0; i < boundCount; ++i)
			{
				const render::vulkan::VulkanBuffer* buffer = FindBuffer(device, buffers[i]);

				if (buffer == nullptr)
				{
					CORE_LOG_ERROR("render: vertex buffer slot %u is not a valid buffer", firstSlot + i);

					vk.m_BrokenVertexSlots |= slotBits; // none of the call's slots is bound

					return;
				}

				native[i] = buffer->m_Buffer;
				offsets[i] = byteOffsets != nullptr ? byteOffsets[i] : 0u;
			}

			vkCmdBindVertexBuffers(vk.m_CommandBuffer, firstSlot, boundCount, native, offsets);
			vk.m_BrokenVertexSlots &= ~slotBits;
		}

		void BindVulkanIndexBuffer(render::Device& device, render::BufferHandle handle, IndexType indexType)
		{
			if (device.m_Vulkan->m_CommandBuffer == VK_NULL_HANDLE)
			{
				return;
			}

			const render::vulkan::VulkanBuffer* buffer = FindBuffer(device, handle);

			if (buffer == nullptr)
			{
				CORE_LOG_ERROR("render: index buffer is not a valid buffer");
				device.m_Vulkan->m_IsIndexBindingBroken = true;

				return;
			}

			const VkIndexType nativeType = indexType == IndexType::UINT16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
			vkCmdBindIndexBuffer(device.m_Vulkan->m_CommandBuffer, buffer->m_Buffer, 0, nativeType);
			device.m_Vulkan->m_IsIndexBindingBroken = false;
		}

		void BindVulkanStorageBuffers
		(
			render::Device& device,
			render::vulkan::StageIndex stage,
			u32 firstSlot,
			const render::BufferHandle* buffers,
			u32 count
		)
		{
			render::vulkan::StageBindings& bindings = device.m_Vulkan->m_Stages[stage];

			for (u32 i = 0; i < count && firstSlot + i < render::MAX_BOUND_STORAGE_BUFFERS; ++i)
			{
				render::BufferHandle& bound = bindings.m_StorageBuffers[firstSlot + i];

				if (bound != buffers[i])
				{
					bound = buffers[i];
					bindings.m_AreResourcesDirty = true;
				}
			}
		}

		void BindVulkanTextures
		(
			render::Device& device,
			render::vulkan::StageIndex stage,
			u32 firstSlot,
			const render::TextureHandle* textures,
			const render::SamplerHandle* samplers,
			u32 count
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::StageBindings& bindings = vk.m_Stages[stage];
			const bool isOnComputeQueue = stage == render::vulkan::STAGE_COMPUTE && vk.m_RecordingQueue == &vk.m_Compute;

			for (u32 i = 0; i < count && firstSlot + i < render::MAX_BOUND_TEXTURES; ++i)
			{
				render::TextureHandle& boundTexture = bindings.m_Textures[firstSlot + i];
				render::SamplerHandle& boundSampler = bindings.m_Samplers[firstSlot + i];
				const render::SamplerHandle sampler = samplers != nullptr ? samplers[i] : render::SamplerHandle{};
				render::TextureHandle texture = textures[i];
				// Only compute-writable textures (resting in GENERAL) are shared with the compute queue family (MakeImageInfo).
				// Any other stays unbound, so a dispatch that reads the slot is skipped.
				const render::vulkan::VulkanTexture* native =
					isOnComputeQueue && vk.m_QueueFamilyCount > 1 ? FindTexture(device, texture) : nullptr;

				if (native != nullptr && native->m_RestingLayout != VK_IMAGE_LAYOUT_GENERAL)
				{
					CORE_LOG_ERROR
					(
						"render: texture slot %u: only a compute-writable texture can be read on the async compute queue",
						firstSlot + i
					);

					texture = render::TextureHandle{};
				}

				if (boundTexture != texture || boundSampler != sampler)
				{
					boundTexture = texture;
					boundSampler = sampler;
					bindings.m_AreResourcesDirty = true;
				}
			}
		}

		void PushVulkanUniforms(render::Device& device, render::vulkan::StageIndex stage, u32 slot, const void* data, u32 size)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (slot >= render::MAX_UNIFORM_SLOTS || size > UNIFORM_SECTION_BYTES)
			{
				CORE_LOG_ERROR("render: uniform push to slot %u of %u bytes is out of range", slot, size);

				return;
			}

			render::vulkan::StageBindings& bindings = vk.m_Stages[stage];
			u64 alignedOffset = AlignFrameDataOffset(vk.m_FrameDataOffset, vk.m_UniformAlignment);
			// The descriptor's whole range lies in the ring, however little is pushed.
			u64 requiredBytes = alignedOffset + UNIFORM_SECTION_BYTES;
			// The current slot's ring; a growth or rollover below replaces what it refers to.
			FrameDataRing& ring = GetCurrentFrameDataRing(vk);

			const bool isRingTooSmall = requiredBytes > ring.m_Capacity;
			bool isGrown = false;

			if (isRingTooSmall)
			{
				isGrown = GrowFrameDataRing(vk, requiredBytes);
			}

			const bool needsRollOver = isRingTooSmall && !isGrown;

			if (needsRollOver)
			{
				// A fresh ring of the same size takes the bound slots, and the push follows them.
				if (RollOverFrameDataRing(vk))
				{
					alignedOffset = AlignFrameDataOffset(vk.m_FrameDataOffset, vk.m_UniformAlignment);

					requiredBytes = alignedOffset + UNIFORM_SECTION_BYTES;
				}

				if (requiredBytes > ring.m_Capacity)
				{
					CORE_LOG_ERROR
					(
						"render: the frame-data ring (%u bytes) is full and cannot grow or roll over",
						ring.m_Capacity
					);

					bindings.m_LostUniformSlots |= 1u << slot;
					vk.m_HasLostWork = true;

					return;
				}
			}

			const u32 offset = static_cast<u32>(alignedOffset);
			std::memcpy(ring.m_Memory + offset, data, size);
			vk.m_FrameDataOffset = offset + size;
			ring.m_PeakBytesThisFrame = std::max(ring.m_PeakBytesThisFrame, vk.m_FrameDataOffset);
			vk.m_FrameDataLifetimePeakBytes = std::max(vk.m_FrameDataLifetimePeakBytes, vk.m_FrameDataOffset);

			vk.m_FrameDataLifetimePeakCapacityBytes = std::max(vk.m_FrameDataLifetimePeakCapacityBytes, ring.m_Capacity);

			bindings.m_UniformOffsets[slot] = offset;
			bindings.m_LostUniformSlots &= ~(1u << slot);
			// Always dirty, even for equal data: each push takes a new place in the ring, so the dynamic offset changes.
			bindings.m_AreUniformsDirty = true;
		}

		void PushVulkanConstants(render::Device& device, const void* data, u32 size)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return;
			}

			const bool hasBindlessTier = HasTier(device.m_Capabilities, DEVICE_TIER_BINDLESS);

			if (!hasBindlessTier || size > PUSH_CONSTANT_BYTES)
			{
				CORE_LOG_ERROR("render: push constants need the bindless tier and at most %u bytes", PUSH_CONSTANT_BYTES);

				return;
			}

			vkCmdPushConstants(vk.m_CommandBuffer, vk.m_BindlessPipelineLayout, VK_SHADER_STAGE_ALL, 0, size, data);
		}

		bool VulkanDraw(render::Device& device, u32 vertexCount, u32 instanceCount, u32 firstVertex, u32 firstInstance)
		{
			if (!PrepareDraw(device))
			{
				return false;
			}

			vkCmdDraw(device.m_Vulkan->m_CommandBuffer, vertexCount, instanceCount, firstVertex, firstInstance);

			return true;
		}

		bool VulkanDrawIndexed
		(
			render::Device& device,
			u32 indexCount,
			u32 instanceCount,
			u32 firstIndex,
			i32 vertexOffset,
			u32 firstInstance
		)
		{
			if (!PrepareIndexedDraw(device))
			{
				return false;
			}

			vkCmdDrawIndexed
			(
				device.m_Vulkan->m_CommandBuffer,
				indexCount,
				instanceCount,
				firstIndex,
				vertexOffset,
				firstInstance
			);

			return true;
		}

		// `drawCount` consecutive indexed indirect draws in calls of at most the device's limit (one draw per call on a device
		// without multiDrawIndirect, such as Mali-G78), counted in Device::m_IndirectDrawCallsThisFrame.
		static void RecordIndirectDrawsInCalls(render::Device& device, VkBuffer buffer, u32 offset, u32 drawCount)
		{
			const u64 drawsPerCall = std::max(device.m_Capabilities.m_MaxDrawIndirectCount, 1u);

			for (u64 first = 0; first < drawCount; first += drawsPerCall)
			{
				vkCmdDrawIndexedIndirect
				(
					device.m_Vulkan->m_CommandBuffer,
					buffer,
					static_cast<VkDeviceSize>(offset) + first * INDEXED_INDIRECT_STRIDE,
					static_cast<u32>(std::min<u64>(drawsPerCall, drawCount - first)),
					INDEXED_INDIRECT_STRIDE
				);

				++device.m_IndirectDrawCallsThisFrame;
			}
		}

		bool VulkanDrawIndexedIndirect(render::Device& device, render::BufferHandle arguments, u32 offset, u32 drawCount)
		{
			const render::vulkan::VulkanBuffer* buffer = FindBuffer(device, arguments);

			if (buffer == nullptr)
			{
				return false;
			}

			const bool isDrawPrepared = PrepareIndexedDraw(device);

			if (!isDrawPrepared)
			{
				return false;
			}

			RecordIndirectDrawsInCalls(device, buffer->m_Buffer, offset, drawCount);

			return true;
		}

		bool VulkanDrawIndexedIndirectCount
		(
			render::Device& device,
			render::BufferHandle arguments,
			u32 offset,
			render::BufferHandle countBuffer,
			u32 countOffset,
			u32 maxDrawCount
		)
		{
			const render::vulkan::VulkanBuffer* buffer = FindBuffer(device, arguments);
			const render::vulkan::VulkanBuffer* count = FindBuffer(device, countBuffer);

			if (buffer == nullptr)
			{
				return false;
			}

			const bool isDrawPrepared = PrepareIndexedDraw(device);

			if (!isDrawPrepared)
			{
				return false;
			}

			// The GPU-written count is bounded by maxDrawCount, which must stay within the device's limit on draws per indirect
			// call; past it (or without the tier) every draw up to maxDrawCount is issued in calls the limit allows, the empty
			// ones with zero instances.
			const bool canDrawCount = maxDrawCount <= device.m_Capabilities.m_MaxDrawIndirectCount;

			const bool hasIndirectCountTier = HasTier(device.m_Capabilities, DEVICE_TIER_INDIRECT_COUNT);

			if (count != nullptr && canDrawCount && hasIndirectCountTier)
			{
				vkCmdDrawIndexedIndirectCount
				(
					device.m_Vulkan->m_CommandBuffer,
					buffer->m_Buffer,
					offset,
					count->m_Buffer,
					countOffset,
					maxDrawCount,
					INDEXED_INDIRECT_STRIDE
				);

				++device.m_IndirectDrawCallsThisFrame;

				return true;
			}

			RecordIndirectDrawsInCalls(device, buffer->m_Buffer, offset, maxDrawCount);

			return true;
		}

		// ------------------------------------------------------------------------------------------------ compute
		bool BeginVulkanComputePass
		(
			render::Device& device,
			const render::TextureHandle* readWriteTextures,
			u32 readWriteTextureCount,
			const render::BufferHandle* readWriteBuffers,
			u32 readWriteBufferCount
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_IsRenderPassOpen ||
				vk.m_IsComputePassOpen ||
				readWriteBufferCount > render::MAX_BOUND_STORAGE_BUFFERS ||
				readWriteTextureCount > render::MAX_BOUND_STORAGE_TEXTURES)
			{
				CORE_LOG_ERROR("render: compute pass cannot begin here");

				return false;
			}

			RecycleRolledOverFrameData(device); // a failure leaves no command buffer, refused below

			if (vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				CORE_LOG_ERROR("render: no command buffer for a compute pass");

				return false;
			}

			// every texture is checked before the first one is moved, so a refused pass leaves the layouts and the planned
			// pass entry as they were (the render pass does the same in AreAttachmentsValid)
			for (u32 i = 0; i < readWriteTextureCount; ++i)
			{
				const render::vulkan::VulkanTexture* texture = FindTexture(device, readWriteTextures[i]);

				if (texture == nullptr || texture->m_RestingLayout != VK_IMAGE_LAYOUT_GENERAL)
				{
					CORE_LOG_ERROR("render: read-write texture %u of a compute pass is not a compute-writable texture", i);

					return false;
				}
			}

			DefineUntouchedLayouts(vk);

			for (u32 i = 0; i < readWriteTextureCount; ++i)
			{
				render::vulkan::VulkanTexture* texture = FindTexture(device, readWriteTextures[i]);

				// An aliased storage texture is written first in a frame (a frame-graph transient): its old contents are not needed.
				const bool isFirstWrite = texture->m_IsAliased && texture->m_StorageWriteFrame != vk.m_FrameIndex;

				if (vk.m_IsInPlannedBarriers)
				{
					// the plan discarded a first write already
					TransitionForPass(device, *texture, VK_IMAGE_LAYOUT_GENERAL, false);
				}
				else if (texture->m_Layout == VK_IMAGE_LAYOUT_UNDEFINED || isFirstWrite)
				{
					Transition(vk, *texture, VK_IMAGE_LAYOUT_GENERAL, true);
				}

				texture->m_StorageWriteFrame = vk.m_FrameIndex;
				vk.m_ComputeReadWriteTextures[i] = readWriteTextures[i];
			}

			vk.m_ComputeReadWriteTextureCount = readWriteTextureCount;

			if (!ConsumePlannedPassEntry(vk))
			{
				RecordFullBarrier(device);
			}

			for (u32 i = 0; i < readWriteBufferCount; ++i)
			{
				vk.m_ComputeReadWrite[i] = readWriteBuffers[i];
			}

			vk.m_ComputeReadWriteCount = readWriteBufferCount;
			vk.m_ComputePipeline = render::INVALID_BINDLESS_INDEX;
			vk.m_Stages[render::vulkan::STAGE_COMPUTE].m_AreResourcesDirty = true;
			vk.m_Stages[render::vulkan::STAGE_COMPUTE].m_AreUniformsDirty = true;
			vk.m_IsComputePassOpen = true;

			return true;
		}

		void BindVulkanComputePipeline(render::Device& device, ComputePipelineHandle handle)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return;
			}

			if (core::FindHandlePoolItem(device.m_ComputePipelines, handle) == nullptr)
			{
				CORE_LOG_ERROR("render: bind of an invalid compute pipeline");

				return;
			}

			// Already bound in this pass (BeginVulkanComputePass makes the slot invalid): the pipeline and its sets stay.
			if (vk.m_ComputePipeline == handle.m_Index &&
				vk.m_ComputePipelineGeneration == handle.m_Generation)
			{
				return;
			}

			vkCmdBindPipeline
			(
				vk.m_CommandBuffer,
				VK_PIPELINE_BIND_POINT_COMPUTE,
				vk.m_ComputePipelines[handle.m_Index].m_Pipeline
			);

			vk.m_ComputePipeline = handle.m_Index;
			vk.m_ComputePipelineGeneration = handle.m_Generation;
			vk.m_Stages[render::vulkan::STAGE_COMPUTE].m_AreResourcesDirty = true;
			vk.m_Stages[render::vulkan::STAGE_COMPUTE].m_AreUniformsDirty = true;
		}

		void VulkanDispatch(render::Device& device, u32 groupCountX, u32 groupCountY, u32 groupCountZ)
		{
			if (FlushComputeBindings(device))
			{
				vkCmdDispatch(device.m_Vulkan->m_CommandBuffer, groupCountX, groupCountY, groupCountZ);
			}
		}

		void EndVulkanComputePass(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (!vk.m_IsComputePassOpen)
			{
				return;
			}

			if (!vk.m_IsInPlannedBarriers) // planned: the next graph pass's transitions (or the next compute pass's barrier) follow
			{
				RecordFullBarrier(device);
			}
			vk.m_IsComputePassOpen = false;
		}

		void BeginVulkanAsyncCompute(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			const bool hasAsyncComputeTier = HasTier(device.m_Capabilities, DEVICE_TIER_ASYNC_COMPUTE);

			if (!hasAsyncComputeTier ||
				vk.m_RecordingQueue != &vk.m_Graphics ||
				vk.m_IsRenderPassOpen ||
				vk.m_IsComputePassOpen ||
				vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return;
			}

			CloseOpenGPUTimers(vk);
			// Uploads recorded so far go with the graphics work the compute queue waits for.
			render::vulkan::FlushVulkanUploads(device);

			if (!SubmitRecording(vk))
			{
				ResetBindings(vk); // the rest of the frame records nothing

				return;
			}

			if (!BeginCommandBuffer(vk, vk.m_Compute))
			{
				// No compute command buffer: carry on in a graphics one (the passes then run on the graphics queue).
				BeginCommandBuffer(vk, vk.m_Graphics);
			}

			ResetBindings(vk);
		}

		void EndVulkanAsyncCompute(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_RecordingQueue != &vk.m_Compute)
			{
				return;
			}

			EndVulkanComputePass(device);

			if (!SubmitRecording(vk))
			{
				// The graphics work that follows would read what the compute passes never wrote: none of it is recorded.
				CORE_LOG_ERROR("render: the async-compute section was not submitted; the frame's later work is dropped");

				vk.m_RecordingQueue = &vk.m_Graphics;
				ResetBindings(vk);

				return;
			}

			vk.m_ComputeWaitValue = vk.m_Compute.m_TimelineValue;

			if (!BeginCommandBuffer(vk, vk.m_Graphics))
			{
				CORE_LOG_ERROR
				(
					"render: no graphics command buffer after the async-compute section; the frame's later work is dropped"
				);
			}

			ResetBindings(vk);
		}

		// ------------------------------------------------------------------------------------------------ labels and timers
		void PushVulkanDebugGroup(render::Device& device, const char* name)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (!vk.m_HasDebugUtils || vk.m_CommandBuffer == VK_NULL_HANDLE || name == nullptr || name[0] == 0)
			{
				return;
			}

			const VkDebugUtilsLabelEXT label =
			{
				.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
				.pLabelName = name,
			};

			vkCmdBeginDebugUtilsLabelEXT(vk.m_CommandBuffer, &label);
		}

		void PopVulkanDebugGroup(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_HasDebugUtils && vk.m_CommandBuffer != VK_NULL_HANDLE)
			{
				vkCmdEndDebugUtilsLabelEXT(vk.m_CommandBuffer);
			}
		}

		void BeginVulkanGPUTimer(render::Device& device, const char* name)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_TimestampPool == VK_NULL_HANDLE ||
				vk.m_TimerCount >= render::MAX_GPU_TIMERS ||
				vk.m_TimerDepth >= render::MAX_GPU_TIMERS ||
				vk.m_RecordingQueue != &vk.m_Graphics ||
				vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				// Not timed, but still counted so the matching EndGPUTimer pops this scope and no other. Deeper than the stack holds,
				// only the depth counts (the open scope at the top of the stack keeps its timer).
				if (vk.m_TimerDepth < render::MAX_GPU_TIMERS)
				{
					vk.m_TimerStack[vk.m_TimerDepth] = render::INVALID_BINDLESS_INDEX;
				}

				++vk.m_TimerDepth;

				return;
			}

			const u32 timer = vk.m_TimerCount++;
			vk.m_TimerNames[timer] = name;
			vk.m_TimerStack[vk.m_TimerDepth++] = timer;
			vkCmdWriteTimestamp2
			(
				vk.m_CommandBuffer,
				VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
				vk.m_TimestampPool,
				GetSlotQuery(vk, 2 + 2 * timer)
			);
		}

		void EndVulkanGPUTimer(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_TimerDepth == 0)
			{
				return;
			}

			--vk.m_TimerDepth;
			const u32 timer =
				vk.m_TimerDepth < render::MAX_GPU_TIMERS
					? vk.m_TimerStack[vk.m_TimerDepth]
					: render::INVALID_BINDLESS_INDEX;

			if (timer == render::INVALID_BINDLESS_INDEX ||
				vk.m_RecordingQueue != &vk.m_Graphics ||
				vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return;
			}

			vkCmdWriteTimestamp2
			(
				vk.m_CommandBuffer,
				VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
				vk.m_TimestampPool,
				GetSlotQuery(vk, 3 + 2 * timer)
			);
		}
	} // namespace vulkan

	bool PrepareVulkanTextureForSampling(Device& device, TextureHandle handle, VkImageView& view)
	{
		view = VK_NULL_HANDLE;

		if (device.m_Backend != DeviceBackend::VULKAN || device.m_Vulkan == nullptr)
		{
			return false;
		}

		vulkan::VulkanDevice& vk = *device.m_Vulkan;
		vulkan::VulkanTexture* texture = vulkan::FindTexture(device, handle);
		const TextureResource* record = core::FindHandlePoolItem(device.m_Textures, handle);
		bool isDepth = false;

		if (record != nullptr)
		{
			isDepth = IsDepthFormat(record->m_Format);
		}

		if (texture == nullptr ||
			record == nullptr ||
			vk.m_IsFrameOpen ||
			vk.m_IsDeviceLost ||
			vk.m_HasLostWork ||
			record->m_SampleCount != SINGLE_SAMPLE ||
			isDepth ||
			texture->m_View == VK_NULL_HANDLE ||
			texture->m_IsAliased ||
			!texture->m_CanSample)
		{
			return false;
		}

		if (texture->m_Layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
		{
			if (!BeginFrame(device))
			{
				return false;
			}

			Transition(vk, *texture, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

			if (!EndFrame(device, {}, nullptr))
			{
				return false;
			}
		}

		view = texture->m_View;

		return true;
	}
} // namespace render
