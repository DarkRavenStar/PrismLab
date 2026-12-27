// Source/Render/Vulkan/VulkanCommands.cpp
// Native Vulkan backend, recording: frames and submissions (timeline semaphores), uploads, image layouts, render and compute
// passes, the compat descriptor-set cache, draws (indirect and indirect-count), async compute, labels and timestamps.

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <utility>

#include "../Cull.h"
#include "../FrameDataRing.h"
#include "../TextureUploadRegions.h"
#include "VulkanDevice.h"
#include "VulkanMemory.h"
#include "VulkanPresentation.h"
#include "VulkanRangeChecks.h"
#include "VulkanTilePolicy.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{

	// Cached sets given up for one allocation from the cache pool before the set is taken from a frame pool instead.
	constexpr u32 MAX_EVICTIONS_PER_ALLOCATION = 32;
	constexpr u32 INDEXED_INDIRECT_STRIDE = sizeof(VkDrawIndexedIndirectCommand);
	constexpr u64 WAIT_FOREVER = ~0ull;
	constexpr double NANOSECONDS_PER_MILLISECOND = 1.0e6;

	void FullBarrier(VkCommandBuffer commandBuffer)
	{
		const VkMemoryBarrier2 barrier =
		{
			.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
			.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
			.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
			.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
			.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
		};

		const VkDependencyInfo dependency =
		{
			.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.memoryBarrierCount = 1,
			.pMemoryBarriers = &barrier,
		};

		vkCmdPipelineBarrier2(commandBuffer, &dependency);
	}

	// A full barrier into the open command buffer, counted in Device::m_BarriersThisFrame.
	void RecordFullBarrier(render::Device& device)
	{
		++device.m_BarriersThisFrame;
		FullBarrier(device.m_Vulkan->m_CommandBuffer);
	}

	// The CPU reads the readback buffers after the frame's wait: the copies' writes are made visible to those reads.
	void HostReadBarrier(VkCommandBuffer commandBuffer)
	{
		const VkMemoryBarrier2 barrier =
		{
			.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
			.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
			.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
			.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
			.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
		};

		const VkDependencyInfo dependency =
		{
			.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.memoryBarrierCount = 1,
			.pMemoryBarriers = &barrier,
		};

		vkCmdPipelineBarrier2(commandBuffer, &dependency);
	}

	// The tracked layout of `texture` (a row of vk.m_Textures) after a barrier recorded into the open command buffer.
	void SetTrackedLayout(render::vulkan::VulkanDevice& vk, render::vulkan::VulkanTexture& texture, VkImageLayout layout)
	{
		const u32 textureSlot = static_cast<u32>(&texture - vk.m_Textures.data());

		// Only the first change of a texture is kept (it holds the layout to restore). The texture names that entry, so
		// the lookup is O(1); a stale index (the list was cleared since) does not name an entry of this texture (its slot, image
		// and generation).
		if (texture.m_FirstLayoutChange < vk.m_RecordedLayoutChanges.size())
		{
			const render::vulkan::RecordedLayoutChange& first = vk.m_RecordedLayoutChanges[texture.m_FirstLayoutChange];

			const bool isOfThisTexture = render::vulkan::IsRecordedLayoutOfTexture
			(
				first.m_Image,
				first.m_TextureGeneration,
				texture.m_Image,
				texture.m_Generation
			);

			if (first.m_TextureSlot == textureSlot && isOfThisTexture)
			{
				texture.m_Layout = layout;

				return;
			}
		}

		texture.m_FirstLayoutChange = static_cast<u32>(vk.m_RecordedLayoutChanges.size());
		vk.m_RecordedLayoutChanges.push_back(
		{
			.m_TextureSlot = textureSlot,
			.m_Image = texture.m_Image,
			.m_TextureGeneration = texture.m_Generation,
			.m_PreviousLayout = texture.m_Layout,
		});

		texture.m_Layout = layout;
	}

	// The recorded barriers will never run: every texture still there goes back to the layout it had before them, newest
	// change first. One that is back in UNDEFINED is listed again as waiting for its first layout.
	void RestoreRecordedLayouts(render::vulkan::VulkanDevice& vk)
	{
		for (size_t i = vk.m_RecordedLayoutChanges.size(); i > 0; --i)
		{
			const render::vulkan::RecordedLayoutChange& change = vk.m_RecordedLayoutChanges[i - 1];
			render::vulkan::VulkanTexture& texture = vk.m_Textures[change.m_TextureSlot];

			if (!render::vulkan::IsRecordedLayoutOfTexture
				(
					change.m_Image,
					change.m_TextureGeneration,
					texture.m_Image,
					texture.m_Generation
				))
			{
				continue;
			}

			texture.m_Layout = change.m_PreviousLayout;

			if (change.m_PreviousLayout == VK_IMAGE_LAYOUT_UNDEFINED)
			{
				render::vulkan::AddPendingLayoutTexture(vk, change.m_TextureSlot);
			}
		}

		vk.m_RecordedLayoutChanges.clear();
	}

	// Moves every subresource of the image to `layout`. `isDiscard`: the old contents are not needed (layout UNDEFINED as source).
	void Transition(
		render::vulkan::VulkanDevice& vk,
		render::vulkan::VulkanTexture& texture,
		VkImageLayout layout,
		bool isDiscard = false
	)
	{
		if (texture.m_Layout == layout && !isDiscard)
		{
			return;
		}

		const VkImageMemoryBarrier2 barrier =
		{
			.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
			.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
			.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
			.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
			.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
			.oldLayout = isDiscard ? VK_IMAGE_LAYOUT_UNDEFINED : texture.m_Layout,
			.newLayout = layout,
			.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.image = texture.m_Image,
			.subresourceRange =
			{
				.aspectMask = texture.m_Aspect,
				.baseMipLevel = 0,
				.levelCount = VK_REMAINING_MIP_LEVELS,
				.baseArrayLayer = 0,
				.layerCount = VK_REMAINING_ARRAY_LAYERS,
			},
		};

		const VkDependencyInfo dependency =
		{
			.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.imageMemoryBarrierCount = 1,
			.pImageMemoryBarriers = &barrier,
		};

		vkCmdPipelineBarrier2(vk.m_CommandBuffer, &dependency);
		SetTrackedLayout(vk, texture, layout);
	}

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

	render::vulkan::VulkanTexture* FindTexture(render::Device& device, render::TextureHandle handle)
	{
		if (core::FindHandlePoolItem(device.m_Textures, handle) == nullptr)
		{
			return nullptr;
		}

		render::vulkan::VulkanTexture& texture = device.m_Vulkan->m_Textures[handle.m_Index];

		return texture.m_Image != VK_NULL_HANDLE ? &texture : nullptr;
	}

	render::vulkan::VulkanBuffer* FindBuffer(render::Device& device, render::BufferHandle handle)
	{
		if (core::FindHandlePoolItem(device.m_Buffers, handle) == nullptr)
		{
			return nullptr;
		}

		render::vulkan::VulkanBuffer& buffer = device.m_Vulkan->m_Buffers[handle.m_Index];

		return buffer.m_Buffer != VK_NULL_HANDLE ? &buffer : nullptr;
	}

	// What the current frame slot records for `queue`.
	render::vulkan::FrameCommands& GetFrameCommands(render::vulkan::VulkanDevice& vk, const render::vulkan::CommandQueue& queue)
	{
		render::vulkan::VulkanFrameSlot& slot = vk.m_FrameSlots[vk.m_CurrentFrameSlot];

		return &queue == &vk.m_Compute ? slot.m_ComputeCommands : slot.m_GraphicsCommands;
	}

	// All the command buffers of `commands` can be recorded again. The GPU must have finished the ones submitted.
	void ResetFrameCommands(render::vulkan::VulkanDevice& vk, render::vulkan::FrameCommands& commands)
	{
		vkResetCommandPool(vk.m_Device, commands.m_Pool, 0);
		commands.m_UsedCommandBuffers = 0;
	}

	// Query `query` of the current slot's range of the timestamp pool.
	u32 GetSlotQuery(const render::vulkan::VulkanDevice& vk, u32 query)
	{
		return vk.m_FrameSlots[vk.m_CurrentFrameSlot].m_TimestampFirstQuery + query;
	}

	// Takes the queue's next command buffer of the frame and begins it. False (and logged) when the frame used all of them or
	// the begin failed; vk.m_CommandBuffer is then VK_NULL_HANDLE, so callers must check before recording into it.
	bool BeginCommandBuffer(render::vulkan::VulkanDevice& vk, render::vulkan::CommandQueue& queue)
	{
		vk.m_RecordingQueue = &queue;
		// Vertex and index bindings last as long as the command buffer, across its render passes, so a failed bind is
		// forgotten only here, not in ResetBindings.
		vk.m_BrokenVertexSlots = 0;
		vk.m_IsIndexBindingBroken = false;
		render::vulkan::FrameCommands& commands = GetFrameCommands(vk, queue);

		if (commands.m_UsedCommandBuffers >= render::vulkan::MAX_COMMAND_BUFFERS_PER_FRAME)
		{
			CORE_LOG_ERROR
			(
				"render: more than %u Vulkan command buffers in one frame",
				render::vulkan::MAX_COMMAND_BUFFERS_PER_FRAME
			);

			vk.m_CommandBuffer = VK_NULL_HANDLE;

			return false;
		}

		vk.m_CommandBuffer = commands.m_CommandBuffers[commands.m_UsedCommandBuffers++];
		const VkCommandBufferBeginInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
			.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
		};

		if (vkBeginCommandBuffer(vk.m_CommandBuffer, &info) != VK_SUCCESS)
		{
			CORE_LOG_ERROR("render: vkBeginCommandBuffer failed");
			vk.m_CommandBuffer = VK_NULL_HANDLE;

			return false;
		}

		return true;
	}

	// What the recording command buffer holds will never run: the frame is missing work, and what was tracked while
	// recording it is put back. Nothing records into it again.
	void DropRecording(render::vulkan::VulkanDevice& vk)
	{
		vk.m_CommandBuffer = VK_NULL_HANDLE;
		vk.m_HasLostWork = true;
		RestoreRecordedLayouts(vk);
	}

	// What a submission waits for: a compute submission the graphics work before it, a graphics submission the compute work it
	// depends on. Returns the wait count (0 or 1). `isWaitingOnCompute` tells the caller to clear the compute wait once the
	// submit is accepted: a refused submit never waited, so the next graphics submit still has to.
	u32 ChooseSubmitWait(
		render::vulkan::VulkanDevice& vk,
		bool isCompute,
		VkSemaphoreSubmitInfo& wait,
		bool& isWaitingOnCompute
	)
	{
		wait =
		{
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
			.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
		};

		if (isCompute && vk.m_Graphics.m_TimelineValue > 0)
		{
			wait.semaphore = vk.m_Graphics.m_Timeline;
			wait.value = vk.m_Graphics.m_TimelineValue;

			return 1;
		}

		if (!isCompute && vk.m_ComputeWaitValue > 0)
		{
			wait.semaphore = vk.m_Compute.m_Timeline;
			wait.value = vk.m_ComputeWaitValue;
			isWaitingOnCompute = true;

			return 1;
		}

		return 0;
	}

	// Ends the recording command buffer and submits it to its queue, signalling the next timeline value. A graphics submission
	// waits for the compute work it depends on (async-compute tier); a compute submission waits for the graphics work before it.
	// On failure the recording is dropped (DropRecording).
	bool SubmitRecording(render::vulkan::VulkanDevice& vk)
	{
		render::vulkan::CommandQueue& queue = *vk.m_RecordingQueue;

		if (vkEndCommandBuffer(vk.m_CommandBuffer) != VK_SUCCESS)
		{
			CORE_LOG_ERROR("render: vkEndCommandBuffer failed");
			DropRecording(vk);

			return false;
		}

		FlushMapped(vk, GetCurrentFrameDataRing(vk).m_Allocation, 0, vk.m_FrameDataOffset);
		const bool isCompute = &queue == &vk.m_Compute;
		bool isWaitingOnCompute = false;
		VkSemaphoreSubmitInfo wait = {};
		const u32 waitCount = ChooseSubmitWait(vk, isCompute, wait, isWaitingOnCompute);

		// The queue's value moves on only once the submission is accepted: a value no submission signals would make every later
		// wait on it hang.
		const u64 signalValue = queue.m_TimelineValue + 1;
		const VkSemaphoreSubmitInfo signal =
		{
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
			.semaphore = queue.m_Timeline,
			.value = signalValue,
			.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
		};

		const VkCommandBufferSubmitInfo commandInfo =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
			.commandBuffer = vk.m_CommandBuffer,
		};

		const VkSubmitInfo2 submit =
		{
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
			.waitSemaphoreInfoCount = waitCount,
			.pWaitSemaphoreInfos = &wait,
			.commandBufferInfoCount = 1,
			.pCommandBufferInfos = &commandInfo,
			.signalSemaphoreInfoCount = 1,
			.pSignalSemaphoreInfos = &signal,
		};

		const bool isFailureOrdered =
			std::exchange(isCompute ? vk.m_Faults.m_ShouldFailComputeSubmit
				: vk.m_Faults.m_ShouldFailGraphicsSubmit, false);

		const VkResult submitted =
			isFailureOrdered
			? VK_ERROR_OUT_OF_DEVICE_MEMORY
			: vkQueueSubmit2(queue.m_Queue, 1, &submit, VK_NULL_HANDLE);

		if (submitted != VK_SUCCESS)
		{
			CORE_LOG_ERROR("render: vkQueueSubmit2 failed (VkResult %d)", static_cast<int>(submitted));

			vk.m_IsDeviceLost |= submitted == VK_ERROR_DEVICE_LOST;
			DropRecording(vk);

			return false;
		}

		vk.m_CommandBuffer = VK_NULL_HANDLE;
		vk.m_RecordedLayoutChanges.clear();
		queue.m_TimelineValue = signalValue;

		if (isWaitingOnCompute)
		{
			vk.m_ComputeWaitValue = 0;
		}

		// the open frame's slot learns what to wait for before it is reused (only an accepted submit has a value to wait for)
		if (vk.m_IsFrameOpen)
		{
			render::vulkan::VulkanFrameSlot& slot = vk.m_FrameSlots[vk.m_CurrentFrameSlot];
			(isCompute ? slot.m_ComputeToken : slot.m_GraphicsToken) = signalValue;
			slot.m_FrameIndex = vk.m_FrameIndex;
		}

		return true;
	}

	// Waits until the queue has finished everything submitted to it. On failure the device is marked lost: the deferred
	// destroys are held back (RunDeferredDestroys) because the GPU may still read those objects.
	bool WaitForQueueValue(render::vulkan::VulkanDevice& vk, const render::vulkan::CommandQueue& queue, u64 value)
	{
		const VkSemaphoreWaitInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
			.semaphoreCount = 1,
			.pSemaphores = &queue.m_Timeline,
			.pValues = &value,
		};

		const VkResult waited = vkWaitSemaphores(vk.m_Device, &info, WAIT_FOREVER);

		if (waited != VK_SUCCESS)
		{
			CORE_LOG_ERROR
			(
				"render: waiting for a queue failed (VkResult %d); the device is treated as lost",
				static_cast<int>(waited)
			);

			vk.m_IsDeviceLost = true;

			return false;
		}

		return true;
	}

	bool WaitForQueue(render::vulkan::VulkanDevice& vk, const render::vulkan::CommandQueue& queue)
	{
		return WaitForQueueValue(vk, queue, queue.m_TimelineValue);
	}

	bool WaitForGraphics(render::vulkan::VulkanDevice& vk)
	{
		return WaitForQueue(vk, vk.m_Graphics);
	}

	// True when `queue`'s timeline has reached `token` (0 = nothing was submitted).
	bool HasReachedToken(render::vulkan::VulkanDevice& vk, const render::vulkan::CommandQueue& queue, u64 token)
	{
		if (token == 0 || queue.m_Timeline == VK_NULL_HANDLE)
		{
			return true;
		}

		u64 value = 0;
		const VkResult result = vkGetSemaphoreCounterValue(vk.m_Device, queue.m_Timeline, &value);

		return result == VK_SUCCESS && value >= token;
	}

	// True when frame `frame` (not the open one) has finished: its slot reached both tokens, or no slot holds it any more
	// (a newer frame reused the slot only after waiting for it, or the frame submitted nothing).
	bool IsFrameComplete(render::vulkan::VulkanDevice& vk, u64 frame)
	{
		for (const render::vulkan::VulkanFrameSlot& slot : vk.m_FrameSlots)
		{
			if (slot.m_FrameIndex != frame)
			{
				continue;
			}

			const bool isGraphicsReached = HasReachedToken(vk, vk.m_Graphics, slot.m_GraphicsToken);

			if (!isGraphicsReached)
			{
				return false;
			}

			return HasReachedToken(vk, vk.m_Compute, slot.m_ComputeToken);
		}

		return true;
	}

	// Moves m_CompletedFrameIndex over every frame whose slot has reached both of its tokens, oldest first, and stops at the first
	// frame still in flight: the index stays contiguous. The open frame never counts. Never blocks.
	void AdvanceCompletedFrames(render::vulkan::VulkanDevice& vk)
	{
		while (true)
		{
			const u64 next = vk.m_CompletedFrameIndex + 1;
			const bool isClosed = next < vk.m_FrameIndex || (next == vk.m_FrameIndex && !vk.m_IsFrameOpen);

			if (!isClosed)
			{
				return;
			}

			const bool isComplete = IsFrameComplete(vk, next);

			if (!isComplete)
			{
				return;
			}

			vk.m_CompletedFrameIndex = next;
		}
	}

	// Blocks until both tokens of `slot` are reached, so its pools, rings and query range may be reset. False (device marked lost) when
	// a wait fails: the slot must not be reset then.
	bool WaitForSlotTokens(render::vulkan::VulkanDevice& vk, const render::vulkan::VulkanFrameSlot& slot)
	{
		if (slot.m_GraphicsToken != 0)
		{
			const bool isGraphicsDone = WaitForQueueValue(vk, vk.m_Graphics, slot.m_GraphicsToken);

			if (!isGraphicsDone)
			{
				return false;
			}
		}

		if (slot.m_ComputeToken == 0)
		{
			return true;
		}

		return WaitForQueueValue(vk, vk.m_Compute, slot.m_ComputeToken);
	}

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

	// Frees the cached set that has gone unused longest, which gives back its row and its room in the cache pool. False
	// when that set was last bound by a frame that has not completed yet (the open frame, or one still in flight).
	// Invariant: a set a pending frame has bound is neither freed nor rewritten before the GPU has finished that frame.
	// The cache decides by the completion watermark m_CompletedFrameIndex (contiguous, advanced from the slots' timeline
	// tokens), not by "not the current frame": with more than one frame in flight an earlier frame may still read the set.
	// The caller then falls back to a set of the slot's own transient pools.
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
			resources[count + i] = bound.m_Samplers != nullptr ? render::vulkan::PackSampler(bound.m_Samplers[i])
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
	static VkSampler ChooseSampler(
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
			const render::vulkan::VulkanTexture* texture = FindTexture(device, bound.m_Textures[i]);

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
			const render::vulkan::VulkanTexture* texture = FindTexture(device, bound.m_StorageTextures[i]);

			if (texture == nullptr)
			{
				CORE_LOG_ERROR("render: storage texture slot %u is not a valid texture", i);

				return false;
			}

			const u32 binding = bound.m_TextureCount + i;
			out.m_Images[binding] = { .imageView = texture->m_View,
				.imageLayout = VK_IMAGE_LAYOUT_GENERAL };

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
			const render::vulkan::VulkanBuffer* buffer = FindBuffer(device, bound.m_Buffers[i]);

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
	static bool FlushStageBindings(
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
	static bool BindComputeResourceSets(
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

	struct PendingReadback
	{
		VkBuffer m_Buffer = VK_NULL_HANDLE;
		VmaAllocation m_Allocation = nullptr;
		void* m_Mapped = nullptr;
		u32 m_Size = 0;
		std::vector<u8>* m_Destination = nullptr;
	};

	PendingReadback CreateReadback(render::vulkan::VulkanDevice& vk, u32 size, std::vector<u8>* destination)
	{
		PendingReadback readback;
		readback.m_Size = size;
		readback.m_Destination = destination;

		readback.m_Buffer = CreateMappedBuffer
		(
			vk,
			size,
			VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			&readback.m_Allocation,
			&readback.m_Mapped,
			"Readback",
			true
		);

		return readback;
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
			if (FindTexture(device, desc.m_Colors[c].m_Texture) == nullptr)
			{
				CORE_LOG_ERROR("render: render pass colour attachment %u is not a valid texture", c);

				return false;
			}

			const render::TextureHandle resolve = desc.m_Colors[c].m_ResolveTexture;
			const bool isResolveNull = core::IsNullHandle(resolve);
			const bool isResolveFound = FindTexture(device, resolve) != nullptr;
			const bool isResolveMissing = !isResolveNull && !isResolveFound;

			if (isResolveMissing)
			{
				CORE_LOG_ERROR("render: render pass colour attachment %u resolves into a texture that is not valid", c);

				return false;
			}
		}

		const bool isDepthFound = FindTexture(device, desc.m_Depth.m_Texture) != nullptr;

		if (desc.m_HasDepth && !isDepthFound)
		{
			CORE_LOG_ERROR("render: render pass depth attachment is not a valid texture");

			return false;
		}

		const render::TextureHandle depthResolve = desc.m_Depth.m_ResolveTexture;
		const bool isDepthResolveNull = core::IsNullHandle(depthResolve);
		const bool isDepthResolveFound = FindTexture(device, depthResolve) != nullptr;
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
} // namespace

namespace
{
	// Reads the finished frame's timestamp queries into the device's GPU timings (whole frame and each timer scope).
	void ReadFrameGPUTimings(render::Device& device, render::vulkan::VulkanDevice& vk)
	{
		// Each query is read as a (value, available) pair, without WAIT_BIT: the frame's wait already finished every written
		// query, and a query that was never written (a scope cut short) must read as missing, not block forever.
		constexpr u32 QUERY_RESULT_WORDS = 2;
		u64 results[QUERY_RESULT_WORDS * render::vulkan::TIMESTAMP_QUERY_COUNT] = {};
		const u32 queryCount = 2 + 2 * vk.m_TimerCount;
		const VkResult read = vkGetQueryPoolResults
		(
			vk.m_Device,
			vk.m_TimestampPool,
			GetSlotQuery(vk, 0),
			queryCount,
			sizeof results,
			results,
			QUERY_RESULT_WORDS * sizeof(u64),
			VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT
		);

		if (read == VK_ERROR_DEVICE_LOST)
		{
			// The device is gone, which is more than missing timings: the next frame must not begin on it.
			vk.m_IsDeviceLost = true;
		}

		const auto isAvailable = [&](u32 query)
		{
			return results[QUERY_RESULT_WORDS * query + 1] != 0;
		};

		// the elapsed ticks between two queries; only the low timestampValidBits bits of a timestamp are defined
		const auto elapsedTicks = [&](u32 beginQuery, u32 endQuery)
		{
			const u64 begin = results[QUERY_RESULT_WORDS * beginQuery];
			const u64 end = results[QUERY_RESULT_WORDS * endQuery];

			return render::vulkan::ElapsedTimestampTicks(begin, end, vk.m_TimestampValidBits);
		};

		// VK_NOT_READY: some queries are unavailable, the rest are valid.
		bool hasFrameTimestamps = read == VK_SUCCESS || read == VK_NOT_READY;

		if (hasFrameTimestamps)
		{
			hasFrameTimestamps = isAvailable(0);
		}

		if (hasFrameTimestamps)
		{
			hasFrameTimestamps = isAvailable(1);
		}

		if (!hasFrameTimestamps)
		{
			return;
		}

		const double period = device.m_Capabilities.m_TimestampPeriodNs / NANOSECONDS_PER_MILLISECOND;
		device.m_LastFrameGpuMilliseconds = static_cast<double>(elapsedTicks(0, 1)) * period;

		for (u32 t = 0; t < vk.m_TimerCount; ++t)
		{
			// the end query is read only when the begin query was written
			if (!isAvailable(2 + 2 * t))
			{
				continue;
			}

			if (!isAvailable(3 + 2 * t))
			{
				continue; // a scope whose end was never written
			}

			const u64 elapsed = elapsedTicks(2 + 2 * t, 3 + 2 * t);
			device.m_LastFrameGpuTimings.push_back({ .m_Name = vk.m_TimerNames[t],
													 .m_Milliseconds = static_cast<double>(elapsed) * period });
		}

		PROFILE_PLOT("gpu frame ms", device.m_LastFrameGpuMilliseconds);
	}
} // namespace

// ------------------------------------------------------------------------------------------------ planned barriers
// The frame graph's planned transitions (ResourceState.h) in Vulkan's synchronization2 terms: one vkCmdPipelineBarrier2 per
// graph pass with an image barrier per texture row and a buffer barrier per buffer row, instead of a full barrier at every
// pass boundary. The values map one to one; ALL_COMMANDS and MEMORY_* are the conservative entry and exit states.
namespace
{
	struct StageBit
	{
		render::PipelineStageFlags m_Stage;
		VkPipelineStageFlags2 m_Vulkan;
	};

	VkPipelineStageFlags2 ToVulkanStages(render::PipelineStageFlags stages)
	{
		constexpr StageBit STAGE_BITS[] =
		{
			{ .m_Stage = render::PipelineStageFlags::DRAW_INDIRECT,
				.m_Vulkan = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT },
			{ .m_Stage = render::PipelineStageFlags::VERTEX_INPUT,
				.m_Vulkan = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT },
			{ .m_Stage = render::PipelineStageFlags::VERTEX_SHADER,
				.m_Vulkan = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT },
			{ .m_Stage = render::PipelineStageFlags::FRAGMENT_SHADER,
				.m_Vulkan = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT },
			{
				.m_Stage = render::PipelineStageFlags::EARLY_FRAGMENT_TESTS,
				.m_Vulkan = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT,
			},
			{
				.m_Stage = render::PipelineStageFlags::LATE_FRAGMENT_TESTS,
				.m_Vulkan = VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
			},
			{
				.m_Stage = render::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
				.m_Vulkan = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
			},
			{ .m_Stage = render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Vulkan = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT },
			{ .m_Stage = render::PipelineStageFlags::COPY,
				.m_Vulkan = VK_PIPELINE_STAGE_2_COPY_BIT },
			{ .m_Stage = render::PipelineStageFlags::ALL_COMMANDS,
				.m_Vulkan = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT },
		};

		VkPipelineStageFlags2 result = VK_PIPELINE_STAGE_2_NONE;

		for (const StageBit& bit : STAGE_BITS)
		{
			result |= HasFlag(stages, bit.m_Stage) ? bit.m_Vulkan : VK_PIPELINE_STAGE_2_NONE;
		}

		return result;
	}

	struct AccessBit
	{
		render::AccessFlags m_Access;
		VkAccessFlags2 m_Vulkan;
	};

	VkAccessFlags2 ToVulkanAccess(render::AccessFlags access)
	{
		constexpr AccessBit ACCESS_BITS[] =
		{
			{ .m_Access = render::AccessFlags::INDIRECT_COMMAND_READ,
				.m_Vulkan = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT },
			{ .m_Access = render::AccessFlags::INDEX_READ, .m_Vulkan = VK_ACCESS_2_INDEX_READ_BIT },
			{ .m_Access = render::AccessFlags::VERTEX_ATTRIBUTE_READ,
				.m_Vulkan = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT },
			{ .m_Access = render::AccessFlags::UNIFORM_READ,
				.m_Vulkan = VK_ACCESS_2_UNIFORM_READ_BIT },
			{ .m_Access = render::AccessFlags::SHADER_SAMPLED_READ,
				.m_Vulkan = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT },
			{ .m_Access = render::AccessFlags::SHADER_STORAGE_READ,
				.m_Vulkan = VK_ACCESS_2_SHADER_STORAGE_READ_BIT },
			{ .m_Access = render::AccessFlags::SHADER_STORAGE_WRITE,
				.m_Vulkan = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT },
			{ .m_Access = render::AccessFlags::COLOR_ATTACHMENT_READ,
				.m_Vulkan = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT },
			{ .m_Access = render::AccessFlags::COLOR_ATTACHMENT_WRITE,
				.m_Vulkan = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT },
			{
				.m_Access = render::AccessFlags::DEPTH_ATTACHMENT_READ,
				.m_Vulkan = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
			},
			{
				.m_Access = render::AccessFlags::DEPTH_ATTACHMENT_WRITE,
				.m_Vulkan = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
			},
			{ .m_Access = render::AccessFlags::TRANSFER_READ,
				.m_Vulkan = VK_ACCESS_2_TRANSFER_READ_BIT },
			{ .m_Access = render::AccessFlags::TRANSFER_WRITE,
				.m_Vulkan = VK_ACCESS_2_TRANSFER_WRITE_BIT },
			{ .m_Access = render::AccessFlags::MEMORY_READ,
				.m_Vulkan = VK_ACCESS_2_MEMORY_READ_BIT },
			{ .m_Access = render::AccessFlags::MEMORY_WRITE,
				.m_Vulkan = VK_ACCESS_2_MEMORY_WRITE_BIT },
		};

		VkAccessFlags2 result = VK_ACCESS_2_NONE;

		for (const AccessBit& bit : ACCESS_BITS)
		{
			result |= HasFlag(access, bit.m_Access) ? bit.m_Vulkan : VK_ACCESS_2_NONE;
		}

		return result;
	}

	// The Vulkan layout of a planned layout for this texture. A compute-writable texture rests in GENERAL and its descriptors are
	// written with GENERAL, so it is sampled in GENERAL too.
	VkImageLayout ToVulkanLayout(render::TextureLayout layout, const render::vulkan::VulkanTexture& texture)
	{
		switch (layout)
		{
			case render::TextureLayout::UNDEFINED: return VK_IMAGE_LAYOUT_UNDEFINED;
			case render::TextureLayout::EXTERNAL: return texture.m_RestingLayout;
			case render::TextureLayout::COLOR_ATTACHMENT: return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			case render::TextureLayout::DEPTH_ATTACHMENT: return VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
			case render::TextureLayout::SHADER_READ:
				return texture.m_RestingLayout == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL
																		  : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			case render::TextureLayout::STORAGE: return VK_IMAGE_LAYOUT_GENERAL;
			case render::TextureLayout::TRANSFER_SOURCE: return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			case render::TextureLayout::TRANSFER_DESTINATION: return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		}

		return VK_IMAGE_LAYOUT_UNDEFINED;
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

		void CopyFrameDataStats(const render::vulkan::VulkanDevice& vk, FrameStats& stats)
		{
			stats.m_FrameDataSlotCount = 0;

			for (u32 slot = 0; slot < FRAME_SLOT_COUNT; ++slot)
			{
				const FrameDataRing& ring = vk.m_FrameSlots[slot].m_FrameData;
				stats.m_FrameDataPeakBytes[slot] = ring.m_PeakBytesThisFrame;
				stats.m_FrameDataCapacityBytes[slot] = ring.m_Capacity;
				stats.m_FrameDataRollovers[slot] = ring.m_RolloversThisFrame;
				stats.m_FrameDataSlotCount += ring.m_Capacity != 0 ? 1u : 0u;
			}

			stats.m_FrameDataLifetimePeakBytes = vk.m_FrameDataLifetimePeakBytes;
			stats.m_FrameDataLifetimePeakCapacityBytes = vk.m_FrameDataLifetimePeakCapacityBytes;
			stats.m_FrameDataLifetimePeakRollovers = vk.m_FrameDataLifetimePeakRollovers;
		}

		// ------------------------------------------------------------------------------------------------ frame
		// Resets the slot's timestamp queries and writes the frame-start one (nothing without a timestamp pool).
		static void WriteFrameStartTimestamp(render::vulkan::VulkanDevice& vk, const render::vulkan::VulkanFrameSlot& slot)
		{
			if (vk.m_TimestampPool == VK_NULL_HANDLE)
			{
				return;
			}

			vkCmdResetQueryPool
			(
				vk.m_CommandBuffer,
				vk.m_TimestampPool,
				slot.m_TimestampFirstQuery,
				render::vulkan::TIMESTAMP_QUERY_COUNT
			);

			vkCmdWriteTimestamp2
			(
				vk.m_CommandBuffer,
				VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
				vk.m_TimestampPool,
				GetSlotQuery(vk, 0)
			);

			vk.m_TimestampCount = 1;
		}

		bool BeginVulkanFrame(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			device.m_BarriersThisFrame = 0; // BeginFrame resets the other counters; this one is native Vulkan's only

			if (vk.m_IsDeviceLost)
			{
				CORE_LOG_ERROR("render: the Vulkan device is lost; no new frame");

				return false;
			}

			SweepCachedSets(vk); // before the destroys run, so the swept sets are freed with them
			AdvanceCompletedFrames(vk);
			RunDeferredDestroys(vk, vk.m_CompletedFrameIndex);
			// Only this frame's slot starts over, once the frame that used it last has finished: the wait is over at once while
			// EndFrame still waits for its own frame, and blocks only when frames overlap. A failed wait leaves the slot alone.
			render::vulkan::VulkanFrameSlot& slot = vk.m_FrameSlots[device.m_CurrentFrameSlot];

			if (!WaitForSlotTokens(vk, slot))
			{
				CORE_LOG_ERROR("render: the frame slot's previous frame could not be waited for; no new frame");

				return false;
			}

			++vk.m_FrameIndex;
			vk.m_CurrentFrameSlot = device.m_CurrentFrameSlot;
			slot.m_GraphicsToken = 0;
			slot.m_ComputeToken = 0;
			slot.m_FrameIndex = vk.m_FrameIndex;
			device.m_UploadRingMemory = slot.m_UploadRingMemory;
			ResetFrameCommands(vk, slot.m_GraphicsCommands);

			if (slot.m_ComputeCommands.m_Pool != VK_NULL_HANDLE)
			{
				ResetFrameCommands(vk, slot.m_ComputeCommands);
			}

			// a new pool for each one on the drivers whose reset leaks memory; a pool that cannot be replaced is reset
			for (VkDescriptorPool& pool : slot.m_FramePools)
			{
				if (!vk.m_DriverWorkarounds.m_ShouldReplaceFramePools)
				{
					vkResetDescriptorPool(vk.m_Device, pool, 0);

					continue;
				}

				const bool isReplaced = ReplaceFrameDescriptorPool(vk, pool);

				if (!isReplaced)
				{
					vkResetDescriptorPool(vk.m_Device, pool, 0);
				}
			}

			vk.m_FramePoolIndex = 0;
			vk.m_FrameDataOffset = 0;
			slot.m_FrameData.m_PeakBytesThisFrame = 0;
			slot.m_FrameData.m_RolloversThisFrame = 0;
			vk.m_FrameDataRolloverCount = 0;
			vk.m_HasLostWork = false;
			vk.m_RecordedLayoutChanges.clear();
			vk.m_ComputeWaitValue = 0;

			for (render::vulkan::StageBindings& stage : vk.m_Stages)
			{
				stage = render::vulkan::StageBindings{};
			}

			vk.m_TimestampCount = 0;
			vk.m_TimerCount = 0;
			vk.m_TimerDepth = 0;
			vk.m_IsRenderPassOpen = false;
			vk.m_IsComputePassOpen = false;
			ResetBindings(vk);

			if (!BeginCommandBuffer(vk, vk.m_Graphics))
			{
				return false;
			}

			vk.m_IsFrameOpen = true;

			// Every frame reuses the same cull outputs, indirect arguments and aliased transient textures, which no pass orders
			// against another frame. When every earlier frame has completed (the host waited on its timeline value before this
			// submission, which orders and makes visible all of its accesses) nothing is left to order; while an earlier frame is
			// still in flight the barrier keeps ordering the shared objects.
			if (vk.m_CompletedFrameIndex + 1 < vk.m_FrameIndex)
			{
				RecordFullBarrier(device);
			}

			WriteFrameStartTimestamp(vk, slot);

			return true;
		}

		// Records the copy of one upload into its destination buffer; a stale destination skips it.
		static void RecordBufferUpload(
			render::Device& device,
			const render::vulkan::VulkanFrameSlot& frameSlot,
			const UploadCopy& copy
		)
		{
			const render::vulkan::VulkanBuffer* destination = FindBuffer(device, copy.m_DestinationBuffer);

			if (destination == nullptr)
			{
				return;
			}

			const VkBufferCopy region =
			{
				.srcOffset = copy.m_SourceOffset,
				.dstOffset = copy.m_DestinationOffset,
				.size = copy.m_Size,
			};

			vkCmdCopyBuffer(device.m_Vulkan->m_CommandBuffer, frameSlot.m_UploadRing, destination->m_Buffer, 1, &region);
		}

		// Records the copy of one upload into its destination texture; a stale destination skips it.
		static void RecordTextureUpload(
			render::Device& device,
			const render::vulkan::VulkanFrameSlot& frameSlot,
			const UploadCopy& copy
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::VulkanTexture* texture = FindTexture(device, copy.m_DestinationTexture);

			if (texture == nullptr)
			{
				return;
			}

			Transition(vk, *texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			// Row length and image height 0: the band is tightly packed. Giving the pixel width instead breaks the VkBufferImageCopy
			// rule for block-compressed formats (a multiple of the block width) on mips such as 10x6 or 2x1. The band starts at
			// its first row and covers whole rows; the last band of a block-compressed level ends at the level's bottom edge.
			const VkBufferImageCopy region =
			{
				.bufferOffset = copy.m_SourceOffset,
				.bufferRowLength = 0,
				.bufferImageHeight = 0,
				.imageSubresource =
				{
					.aspectMask = texture->m_Aspect,
					.mipLevel = copy.m_TextureMip,
					.baseArrayLayer = copy.m_TextureLayer,
					.layerCount = 1,
				},
				.imageOffset = { 0, static_cast<i32>(copy.m_TextureFirstRow), 0 },
				.imageExtent = { copy.m_TextureWidth, copy.m_TextureHeight, 1 },
			};

			vkCmdCopyBufferToImage
			(
				vk.m_CommandBuffer,
				frameSlot.m_UploadRing,
				texture->m_Image,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				1,
				&region
			);
		}

		void FlushVulkanUploads(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			const bool isCopyListEmpty = device.m_PendingCopies.empty();

			if (isCopyListEmpty || vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return;
			}

			// Copies are recorded on the graphics queue between passes: its family owns the images, and copies are not allowed inside
			// dynamic rendering. An async-compute section flushes the uploads before it starts (BeginVulkanAsyncCompute).
			CORE_ASSERT(vk.m_RecordingQueue == &vk.m_Graphics && !vk.m_IsRenderPassOpen && !vk.m_IsComputePassOpen);

			const render::vulkan::VulkanFrameSlot& frameSlot = vk.m_FrameSlots[vk.m_CurrentFrameSlot];
			FlushMapped(vk, frameSlot.m_UploadRingAllocation, 0, device.m_UploadRingOffset);
			// earlier reads of the destinations finish before the copies overwrite them
			RecordFullBarrier(device);

			for (const UploadCopy& copy : device.m_PendingCopies)
			{
				if (core::IsNullHandle(copy.m_DestinationTexture))
				{
					RecordBufferUpload(device, frameSlot, copy);

					continue;
				}

				RecordTextureUpload(device, frameSlot, copy);
			}

			for (const UploadCopy& copy : device.m_PendingCopies)
			{
				if (render::vulkan::VulkanTexture* texture = FindTexture(device, copy.m_DestinationTexture))
				{
					Transition(vk, *texture, texture->m_RestingLayout);
				}
			}

			RecordFullBarrier(device);
			device.m_PendingCopies.clear();
			++device.m_RingFlushesThisFrame;
		}

		bool RecycleVulkanUploadRing(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			// Only on the graphics queue, outside passes (see FlushVulkanUploads). Inside an async-compute section the submission
			// below would go to the compute queue while the wait is on the graphics timeline, and the ring would be reused too early.
			CORE_ASSERT(vk.m_RecordingQueue == &vk.m_Graphics && !vk.m_IsRenderPassOpen && !vk.m_IsComputePassOpen);

			if (vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return false;
			}

			render::vulkan::FlushVulkanUploads(device);
			render::vulkan::CommandQueue& queue = *vk.m_RecordingQueue;
			bool isDone = SubmitRecording(vk);

			if (isDone)
			{
				const u64 waitStart = profile::CurrentTimeMicroseconds();
				isDone = WaitForQueue(vk, queue);
				device.m_GpuWaitMilliseconds += static_cast<double>(profile::CurrentTimeMicroseconds() - waitStart) * 0.001;
			}

			if (!isDone)
			{
				CORE_LOG_ERROR("render: the upload ring could not be recycled (submit or wait failed)");

				return false;
			}

			AdvanceCompletedFrames(vk);
			// Everything this queue was given this frame is finished, so its command buffers can be reused: a frame may recycle the
			// ring any number of times. The timestamp reset and the frame-start timestamp were in the first buffer and have
			// executed; later timestamps go into the new buffers.
			ResetFrameCommands(vk, GetFrameCommands(vk, queue));

			if (!BeginCommandBuffer(vk, queue))
			{
				return false;
			}

			ResetBindings(vk);
			device.m_UploadRingOffset = 0;

			return true;
		}

		// After a submit that failed or a frame with nothing to record into: wait for all earlier work, so the deferred
		// destroys may run, or mark the device lost when even that wait fails.
		static void WaitIdleForDeferredDestroys(render::vulkan::VulkanDevice& vk)
		{
			if (vkDeviceWaitIdle(vk.m_Device) != VK_SUCCESS)
			{
				vk.m_IsDeviceLost = true; // RunDeferredDestroys then holds the destroys back
			}
			else
			{
				vk.m_CompletedFrameIndex = vk.m_FrameIndex;
			}
		}

		bool RecordVulkanTextureReadback(Device& device, TextureReadback& request)
		{
			VulkanDevice& vk = *device.m_Vulkan;
			VulkanTexture* texture = FindTexture(device, request.m_Source);
			const TextureResource* record = core::FindHandlePoolItem(device.m_Textures, request.m_Source);

			if (texture == nullptr || record == nullptr || !vk.m_IsFrameOpen || vk.m_CommandBuffer == VK_NULL_HANDLE ||
				vk.m_RecordingQueue != &vk.m_Graphics || vk.m_IsRenderPassOpen || vk.m_IsComputePassOpen)
			{
				return false;
			}

			FlushVulkanUploads(device);
			const u32 size = static_cast<u32>(TextureLevelBytes(record->m_Format, record->m_Width, record->m_Height));
			const PendingReadback readback = CreateReadback(vk, size, request.m_Destination);

			if (readback.m_Buffer == VK_NULL_HANDLE)
			{
				return false;
			}

			const VkImageLayout previous = texture->m_Layout;
			Transition(vk, *texture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
			const VkBufferImageCopy region =
			{
				.imageSubresource =
				{
					.aspectMask = texture->m_Aspect,
					.mipLevel = 0,
					.baseArrayLayer = 0,
					.layerCount = 1,
				},
				.imageExtent = { record->m_Width, record->m_Height, 1 },
			};

			vkCmdCopyImageToBuffer
			(
				vk.m_CommandBuffer,
				texture->m_Image,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				readback.m_Buffer,
				1,
				&region
			);

			// This copy can be submitted before EndFrame by a ring recycle or a queue switch.
			HostReadBarrier(vk.m_CommandBuffer);

			// Planned copy passes stay in TRANSFER_SRC for the next planned transition; standalone copies restore rest.
			Transition(vk, *texture, previous == VK_IMAGE_LAYOUT_UNDEFINED ? texture->m_RestingLayout : previous);
			request.m_StagingBuffer = std::bit_cast<u64>(readback.m_Buffer);
			request.m_StagingAllocation = readback.m_Allocation;
			request.m_Mapped = readback.m_Mapped;
			request.m_Size = size;

			return true;
		}

		// Moves ownership of immediate copies to the finishing list, including when recording was dropped later.
		static void CollectRecordedReadbacks(Device& device, std::vector<PendingReadback>& readbacks)
		{
			for (TextureReadback& request : device.m_TextureReadbacks)
			{
				if (request.m_StagingBuffer == 0)
				{
					continue;
				}

				readbacks.push_back({
					.m_Buffer = std::bit_cast<VkBuffer>(request.m_StagingBuffer),
					.m_Allocation = static_cast<VmaAllocation>(request.m_StagingAllocation),
					.m_Mapped = request.m_Mapped,
					.m_Size = request.m_Size,
					.m_Destination = request.m_Destination,
				});

				request.m_StagingBuffer = 0;
			}
		}

		// Deferred requests are recorded at frame end; immediate requests already own a staging copy.
		static bool RecordTextureReadbacks(Device& device, std::vector<PendingReadback>& readbacks)
		{
			bool isEveryReadbackRecorded = true;

			for (TextureReadback& request : device.m_TextureReadbacks)
			{
				if (request.m_StagingBuffer != 0)
				{
					continue; // an immediate request already owns its staging copy
				}

				const bool isRecorded = RecordVulkanTextureReadback(device, request);

				if (!isRecorded)
				{
					CORE_LOG_ERROR("render: a texture readback could not be recorded");
					isEveryReadbackRecorded = false;
				}
			}

			CollectRecordedReadbacks(device, readbacks);
			device.m_TextureReadbacks.clear();

			return isEveryReadbackRecorded;
		}

		// Queued buffer readbacks, after a full barrier. False when a request got no bytes.
		static bool RecordBufferReadbacks(
			render::Device& device,
			render::vulkan::VulkanDevice& vk,
			std::vector<PendingReadback>& readbacks
		)
		{
			bool isEveryReadbackRecorded = true;

			if (device.m_BufferReadbacks.empty())
			{
				return true;
			}

			RecordFullBarrier(device);

			for (const BufferReadback& request : device.m_BufferReadbacks)
			{
				if (request.m_Size == 0)
				{
					continue; // nothing was asked for
				}

				const render::vulkan::VulkanBuffer* source = FindBuffer(device, request.m_Source);

				if (source == nullptr)
				{
					CORE_LOG_ERROR("render: a buffer readback was skipped, its buffer no longer exists");

					isEveryReadbackRecorded = false;
					continue;
				}

				PendingReadback readback = CreateReadback(vk, request.m_Size, request.m_Destination);

				if (readback.m_Buffer == VK_NULL_HANDLE)
				{
					CORE_LOG_ERROR("render: a buffer readback of %u bytes could not be allocated, skipped", request.m_Size);

					isEveryReadbackRecorded = false;
					continue;
				}

				const VkBufferCopy region =
				{
					.srcOffset = 0,
					.dstOffset = 0,
					.size = request.m_Size,
				};

				vkCmdCopyBuffer(vk.m_CommandBuffer, source->m_Buffer, readback.m_Buffer, 1, &region);

				readbacks.push_back(readback);
			}

			device.m_BufferReadbacks.clear();

			return isEveryReadbackRecorded;
		}

		// Hands the readback bytes to their destinations once the frame is done, then frees (or defers) each staging buffer.
		static void FinishReadbacks(
			render::vulkan::VulkanDevice& vk,
			std::vector<PendingReadback>& readbacks,
			bool isSubmitted,
			bool isDone
		)
		{
			for (PendingReadback& readback : readbacks)
			{
				// A frame that is missing work would copy out whatever the missing work should have overwritten.
				if (isDone && !vk.m_HasLostWork && readback.m_Destination != nullptr && readback.m_Mapped != nullptr)
				{
					InvalidateMapped(vk, readback.m_Allocation);
					const u8* bytes = static_cast<const u8*>(readback.m_Mapped);
					readback.m_Destination->assign(bytes, bytes + readback.m_Size);
				}

				if (vk.m_IsDeviceLost || (isSubmitted && !isDone))
				{
					// A failed wait can leave an earlier submission writing this buffer, so it waits with the rest.
					render::vulkan::DeferredDestroy item;
					item.m_Buffer = readback.m_Buffer;
					item.m_Allocation = readback.m_Allocation;
					render::vulkan::QueueDeferredDestroy(vk, item);
					continue;
				}

				DestroyMappedBuffer(vk, readback.m_Buffer, readback.m_Allocation);
			}
		}

		bool EndVulkanFrame(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_RecordingQueue == &vk.m_Compute)
			{
				EndVulkanAsyncCompute(device);
			}

			// Reused on this thread; immediate copies join the same finishing list as deferred requests.
			thread_local std::vector<PendingReadback> readbacks;
			readbacks.clear();

			if (vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				CollectRecordedReadbacks(device, readbacks);

				// A failed recycle or section switch left nothing to record into: the frame is lost, but the device stays usable.
				CORE_LOG_ERROR("render: the frame has no command buffer to end");
				device.m_BufferReadbacks.clear();
				device.m_TextureReadbacks.clear();
				vk.m_IsFrameOpen = false;
				WaitIdleForDeferredDestroys(vk);
				FinishReadbacks(vk, readbacks, false, false);
				RunDeferredDestroys(vk, vk.m_CompletedFrameIndex);

				return false;
			}

			// false: a queued request gets no bytes, so the frame reports failure
			bool isEveryReadbackRecorded = RecordTextureReadbacks(device, readbacks);
			isEveryReadbackRecorded = RecordBufferReadbacks(device, vk, readbacks) && isEveryReadbackRecorded;

			RecordFullBarrier(device);

			if (!readbacks.empty())
			{
				HostReadBarrier(vk.m_CommandBuffer);
			}

			while (vk.m_TimerDepth > 0)
			{
				EndVulkanGPUTimer(device);
			}

			if (vk.m_TimestampPool != VK_NULL_HANDLE)
			{
				vkCmdWriteTimestamp2
				(
					vk.m_CommandBuffer,
					VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,
					vk.m_TimestampPool,
					GetSlotQuery(vk, 1)
				);

				vk.m_TimestampCount = std::max(vk.m_TimestampCount, 2u);
			}

			const bool isSubmitted = SubmitRecording(vk);
			bool isDone = false;

			if (isSubmitted)
			{
				const u64 waitStart = profile::CurrentTimeMicroseconds();
				isDone = WaitForGraphics(vk);
				device.m_GpuWaitMilliseconds += static_cast<double>(profile::CurrentTimeMicroseconds() - waitStart) * 0.001;
			}

			if (isDone)
			{
				device.m_CompletedFrameNumber = device.m_FrameNumber;
				vk.m_CompletedFrameIndex = vk.m_FrameIndex;
			}

			if (!isSubmitted)
			{
				// The last submission failed, but work submitted earlier in the frame (before a ring recycle or an async-compute
				// section) may still run: the deferred destroys below may go only once that work is done.
				WaitIdleForDeferredDestroys(vk);
			}

			vk.m_IsFrameOpen = false;
			FinishReadbacks(vk, readbacks, isSubmitted, isDone);
			device.m_LastFrameGpuTimings.clear();

			if (isDone && vk.m_TimestampPool != VK_NULL_HANDLE)
			{
				ReadFrameGPUTimings(device, vk);
			}

			RunDeferredDestroys(vk, vk.m_CompletedFrameIndex);

			return isDone && !vk.m_HasLostWork && isEveryReadbackRecorded;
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
		static void BeginResolveAttachment(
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
		static void BeginColorAttachments(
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
		static void BeginDepthAttachment(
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
			VkRenderingAttachmentInfo depth = { .sType =
				VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };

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
					{ 0, 0 },
					{ width, height },
				},
				.layerCount = 1,
				.colorAttachmentCount = desc.m_ColorCount,
				.pColorAttachments = colors,
				.pDepthAttachment = desc.m_HasDepth ? &depth : nullptr,
			};

			vkCmdBeginRendering(vk.m_CommandBuffer, &info);
			// The flipped viewport of SDL GPU's Vulkan driver: +Y up in clip space, as on Direct3D 12, so one shader serves both.
			const VkViewport viewport =
			{ .x = 0.0f,
										  .y = static_cast<float>(height),
										  .width = static_cast<float>(width),
										  .height = -static_cast<float>(height),
										  .minDepth = 0.0f,
										  .maxDepth = 1.0f };

			const VkRect2D scissor =
			{
				{ 0, 0 },
				{ width, height },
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

		void BindVulkanVertexBuffers(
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

		void BindVulkanStorageBuffers(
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

		void BindVulkanTextures(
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

		bool VulkanDrawIndexed(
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

		bool VulkanDrawIndexedIndirectCount(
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
		bool BeginVulkanComputePass(
			render::Device& device,
			const render::TextureHandle* readWriteTextures,
			u32 readWriteTextureCount,
			const render::BufferHandle* readWriteBuffers,
			u32 readWriteBufferCount
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_IsRenderPassOpen || vk.m_IsComputePassOpen || readWriteBufferCount > render::MAX_BOUND_STORAGE_BUFFERS ||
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

			if (!hasAsyncComputeTier || vk.m_RecordingQueue != &vk.m_Graphics ||
				vk.m_IsRenderPassOpen ||
				vk.m_IsComputePassOpen || vk.m_CommandBuffer == VK_NULL_HANDLE)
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

			const VkDebugUtilsLabelEXT label = { .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
				.pLabelName = name };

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

			if (vk.m_TimestampPool == VK_NULL_HANDLE || vk.m_TimerCount >= render::MAX_GPU_TIMERS ||
				vk.m_TimerDepth >= render::MAX_GPU_TIMERS || vk.m_RecordingQueue != &vk.m_Graphics ||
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
				vk.m_TimerDepth < render::MAX_GPU_TIMERS ? vk.m_TimerStack[vk.m_TimerDepth]
				: render::INVALID_BINDLESS_INDEX;

			if (timer == render::INVALID_BINDLESS_INDEX || vk.m_RecordingQueue != &vk.m_Graphics ||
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

		void BeginVulkanPlannedBarriers(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			vk.m_IsInPlannedBarriers = true;
			vk.m_IsPassEntryPlanned = false;
		}

		void EndVulkanPlannedBarriers(render::Device& device)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			vk.m_IsInPlannedBarriers = false;
			vk.m_IsPassEntryPlanned = false;
		}

		// The stages and accesses one planned transition waits for and then blocks.
		struct TransitionScope
		{
			VkPipelineStageFlags2 m_SrcStages;
			VkAccessFlags2 m_SrcAccess;
			VkPipelineStageFlags2 m_DstStages;
			VkAccessFlags2 m_DstAccess;
		};

		// Plans the image barrier of a texture row; false when the row names no live texture.
		static bool PlanTextureBarrier(
			render::Device& device,
			const ResourceTransition& transition,
			const TransitionScope& scope
		)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::VulkanTexture* texture =
				core::IsNullHandle(transition.m_Texture)
				? nullptr
				: FindTexture(device, transition.m_Texture);

			if (texture == nullptr)
			{
				return false;
			}

			// The plan's before layout should be the layout this backend tracked; if not, the tracked one is the truth (the
			// barrier stays valid) and the disagreement is counted. UNDEFINED discards and needs no agreement.
			VkImageLayout oldLayout = ToVulkanLayout(transition.m_Before.m_Layout, *texture);

			if (oldLayout != VK_IMAGE_LAYOUT_UNDEFINED && oldLayout != texture->m_Layout)
			{
				++device.m_PlannedLayoutMismatchCount;
				oldLayout = texture->m_Layout;
			}

			const VkImageLayout newLayout = ToVulkanLayout(transition.m_After.m_Layout, *texture);

			vk.m_PlannedImageBarriers.push_back(
			{
				.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
				.srcStageMask = scope.m_SrcStages,
				.srcAccessMask = scope.m_SrcAccess,
				.dstStageMask = scope.m_DstStages,
				.dstAccessMask = scope.m_DstAccess,
				.oldLayout = oldLayout,
				.newLayout = newLayout,
				.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
				.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
				.image = texture->m_Image,
				.subresourceRange =
				{
					.aspectMask = texture->m_Aspect,
					.baseMipLevel = 0,
					.levelCount = VK_REMAINING_MIP_LEVELS,
					.baseArrayLayer = 0,
					.layerCount = VK_REMAINING_ARRAY_LAYERS,
				},
			});

			SetTrackedLayout(vk, *texture, newLayout);

			// The frame graph's texture rows never end in UNDEFINED; a caller's own row could.
			if (newLayout == VK_IMAGE_LAYOUT_UNDEFINED)
			{
				render::vulkan::AddPendingLayoutTexture(vk, transition.m_Texture.m_Index);
			}

			return true;
		}

		// Plans the buffer barrier of a buffer row; returns true if the row named a buffer handle.
		static bool PlanBufferBarrier(
			render::Device& device,
			const ResourceTransition& transition,
			const TransitionScope& scope
		)
		{
			if (core::IsNullHandle(transition.m_Buffer))
			{
				return false;
			}

			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
			render::vulkan::VulkanBuffer* buffer = FindBuffer(device, transition.m_Buffer);

			if (buffer != nullptr)
			{
				vk.m_PlannedBufferBarriers.push_back(
				{
					.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
					.srcStageMask = scope.m_SrcStages,
					.srcAccessMask = scope.m_SrcAccess,
					.dstStageMask = scope.m_DstStages,
					.dstAccessMask = scope.m_DstAccess,
					.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
					.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
					.buffer = buffer->m_Buffer,
					.offset = 0,
					.size = VK_WHOLE_SIZE,
				});
			}

			return true;
		}

		// Plans a global memory barrier when a transition names neither texture nor buffer (e.g. physical memory aliasing).
		static void PlanMemoryBarrier(render::vulkan::VulkanDevice& vk, const TransitionScope& scope)
		{
			if (scope.m_SrcStages == VK_PIPELINE_STAGE_2_NONE &&
				scope.m_DstStages == VK_PIPELINE_STAGE_2_NONE)
			{
				return;
			}

			vk.m_PlannedMemoryBarriers.push_back(
			{
				.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
				.srcStageMask = scope.m_SrcStages,
				.srcAccessMask = scope.m_SrcAccess,
				.dstStageMask = scope.m_DstStages,
				.dstAccessMask = scope.m_DstAccess,
			});
		}

		// An image barrier with no source stage waits for the planned memory barriers' destination stages (or everything).
		static void OrderImageBarriersAfterAliasing(render::vulkan::VulkanDevice& vk)
		{
			VkPipelineStageFlags2 aliasDstStages = VK_PIPELINE_STAGE_2_NONE;

			for (const VkMemoryBarrier2& barrier : vk.m_PlannedMemoryBarriers)
			{
				aliasDstStages |= barrier.dstStageMask;
			}

			for (VkImageMemoryBarrier2& imageBarrier : vk.m_PlannedImageBarriers)
			{
				if (imageBarrier.srcStageMask == VK_PIPELINE_STAGE_2_NONE)
				{
					imageBarrier.srcStageMask =
						aliasDstStages != VK_PIPELINE_STAGE_2_NONE
						? aliasDstStages
						: VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
				}
			}
		}

		void RecordVulkanTransitions(render::Device& device, const ResourceTransition* transitions, u32 count)
		{
			render::vulkan::VulkanDevice& vk = *device.m_Vulkan;

			if (vk.m_IsRenderPassOpen || vk.m_IsComputePassOpen)
			{
				CORE_LOG_ERROR("render: planned transitions recorded inside a pass");

				return;
			}

			if (vk.m_CommandBuffer == VK_NULL_HANDLE)
			{
				return;
			}

			// even with no rows: the plan says the next pass needs no barrier
			vk.m_IsPassEntryPlanned = true;
			vk.m_PlannedMemoryBarriers.clear();
			vk.m_PlannedImageBarriers.clear();
			vk.m_PlannedBufferBarriers.clear();

			for (u32 i = 0; i < count; ++i)
			{
				const ResourceTransition& transition = transitions[i];
				const TransitionScope scope =
				{
					.m_SrcStages = ToVulkanStages(transition.m_Before.m_Stages),
					.m_SrcAccess = ToVulkanAccess(transition.m_Before.m_Access),
					.m_DstStages = ToVulkanStages(transition.m_After.m_Stages),
					.m_DstAccess = ToVulkanAccess(transition.m_After.m_Access),
				};

				const bool wasTexturePlanned = PlanTextureBarrier(device, transition, scope);

				if (wasTexturePlanned)
				{
					continue;
				}

				const bool wasBufferPlanned = PlanBufferBarrier(device, transition, scope);

				if (wasBufferPlanned)
				{
					continue;
				}

				const bool isTextureNull = core::IsNullHandle(transition.m_Texture);
				const bool isBufferNull = core::IsNullHandle(transition.m_Buffer);

				if (isTextureNull && isBufferNull)
				{
					PlanMemoryBarrier(vk, scope);
				}
			}

			const bool isMemoryPlanEmpty = vk.m_PlannedMemoryBarriers.empty();
			const bool isImagePlanEmpty = vk.m_PlannedImageBarriers.empty();
			const bool isBufferPlanEmpty = vk.m_PlannedBufferBarriers.empty();

			if (isMemoryPlanEmpty && isImagePlanEmpty && isBufferPlanEmpty)
			{
				return;
			}

			// Emit physical-memory aliasing barriers BEFORE image/buffer barriers so a new aliased image's
			// UNDEFINED layout transition is strictly ordered after the prior occupant's accesses.
			if (!isMemoryPlanEmpty)
			{
				const VkDependencyInfo memoryDependency =
				{
					.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
					.memoryBarrierCount = static_cast<u32>(vk.m_PlannedMemoryBarriers.size()),
					.pMemoryBarriers = vk.m_PlannedMemoryBarriers.data(),
				};

				++device.m_BarriersThisFrame;
				vkCmdPipelineBarrier2(vk.m_CommandBuffer, &memoryDependency);

				OrderImageBarriersAfterAliasing(vk);
			}

			if (isImagePlanEmpty && isBufferPlanEmpty)
			{
				return;
			}

			const VkDependencyInfo dependency =
			{
				.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
				.bufferMemoryBarrierCount = static_cast<u32>(vk.m_PlannedBufferBarriers.size()),
				.pBufferMemoryBarriers = vk.m_PlannedBufferBarriers.data(),
				.imageMemoryBarrierCount = static_cast<u32>(vk.m_PlannedImageBarriers.size()),
				.pImageMemoryBarriers = vk.m_PlannedImageBarriers.data(),
			};

			++device.m_BarriersThisFrame;
			vkCmdPipelineBarrier2(vk.m_CommandBuffer, &dependency);
		}
	} // namespace vulkan
} // namespace render

namespace render
{
	bool PrepareVulkanTextureForSampling(Device& device, TextureHandle handle, VkImageView& view)
	{
		view = VK_NULL_HANDLE;

		if (device.m_Backend != DeviceBackend::VULKAN || device.m_Vulkan == nullptr)
		{
			return false;
		}

		vulkan::VulkanDevice& vk = *device.m_Vulkan;
		vulkan::VulkanTexture* texture = FindTexture(device, handle);
		const TextureResource* record = core::FindHandlePoolItem(device.m_Textures, handle);
		bool isDepth = false;

		if (record != nullptr)
		{
			isDepth = IsDepthFormat(record->m_Format);
		}

		if (texture == nullptr || record == nullptr || vk.m_IsFrameOpen || vk.m_IsDeviceLost || vk.m_HasLostWork ||
			record->m_SampleCount != SINGLE_SAMPLE || isDepth ||
			texture->m_View == VK_NULL_HANDLE || texture->m_IsAliased ||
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
