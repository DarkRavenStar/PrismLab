// Source/Render/Vulkan/VulkanFrames.cpp
// Native Vulkan backend, frames: begin and end of a frame, command buffers, submissions and waits (timeline semaphores),
// completed frames and the GPU timings read back.

#include <algorithm>
#include <utility>
#include <vector>

#include "../Cull.h"
#include "VulkanCommandsParts.h"
#include "VulkanMemory.h"
#include "VulkanRangeChecks.h"

#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{

	constexpr u64 WAIT_FOREVER = ~0ull;

	constexpr double NANOSECONDS_PER_MILLISECOND = 1.0e6;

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
	u32 ChooseSubmitWait
	(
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
			device.m_LastFrameGpuTimings.push_back
			(
				{
					.m_Name = vk.m_TimerNames[t],
					.m_Milliseconds = static_cast<double>(elapsed) * period,
				}
			);
		}

		PROFILE_PLOT("gpu frame ms", device.m_LastFrameGpuMilliseconds);
	}
} // namespace

namespace render
{
	namespace vulkan
	{
		// What the current frame slot records for `queue`.
		render::vulkan::FrameCommands& GetFrameCommands
		(
			render::vulkan::VulkanDevice& vk,
			const render::vulkan::CommandQueue& queue
		)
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

			const bool isFailureOrdered = std::exchange
			(
				isCompute
					? vk.m_Faults.m_ShouldFailComputeSubmit
					: vk.m_Faults.m_ShouldFailGraphicsSubmit,
				false
			);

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

		bool WaitForQueue(render::vulkan::VulkanDevice& vk, const render::vulkan::CommandQueue& queue)
		{
			return WaitForQueueValue(vk, queue, queue.m_TimelineValue);
		}

		// Moves m_CompletedFrameIndex over every frame whose slot has reached both of its tokens, oldest first, and stops at the
		// first frame still in flight: the index stays contiguous. The open frame never counts. Never blocks.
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
	} // namespace vulkan
} // namespace render
