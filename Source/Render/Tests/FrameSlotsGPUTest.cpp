// Source/Render/Tests/FrameSlotsGPUTest.cpp
// Slot selection and completion tracking on a real device, per backend.
#include <array>
#include <cstdio>
#include <vector>

#include "SDL3/SDL.h"

#include "GPUTestSupport.h"

#include "Render/Device.h"
#include "Render/Vulkan/VulkanDevice.h"

using namespace render;

namespace
{
	u32 g_FailureCount = 0;

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	void CheckFrames(Device& device, u32 expectedSlots, const char* label)
	{
		constexpr std::array<u32, 5> TWO_SLOT_SEQUENCE = { 0, 1, 0, 1, 0 };
		Check(GetFrameSlotCount(device) == expectedSlots, label);

		for (u64 frameNumber = 1; frameNumber <= TWO_SLOT_SEQUENCE.size(); ++frameNumber)
		{
			const bool began = BeginFrame(device);
			Check(began, "BeginFrame");

			if (!began)
			{
				continue;
			}

			const u32 expectedSlot = expectedSlots == 2 ? TWO_SLOT_SEQUENCE[frameNumber - 1] : 0;
			Check(GetCurrentFrameSlot(device) == expectedSlot, "current frame slot");
			const bool ended = EndFrame(device, {}, nullptr);
			Check(ended, "EndFrame");
			Check(GetCompletedFrameNumber(device) == frameNumber, "completed frame number");
		}
	}

	void CheckRowsMatch(const Device& device)
	{
		const vulkan::VulkanDevice& vk = *device.m_Vulkan;
		Check
		(
			vk.m_DeferredDestroys.size() == vk.m_DeferredDestroyFrames.size(),
			"deferred destroy rows match"
		);
	}

	// A destroy inside an open frame waits for that frame; one between frames goes at once. Native Vulkan only.
	void CheckDeferredDestroys(Device& device)
	{
		if (device.m_Backend != DeviceBackend::VULKAN)
		{
			return;
		}

		constexpr u32 BUFFER_BYTES = 16;
		const BufferDesc desc{
			.m_DebugName = "deferred destroy",
			.m_Size = BUFFER_BYTES,
			.m_Usage = BUFFER_USAGE_STORAGE_READ,
		};

		const BufferHandle inFrame = CreateBuffer(device, desc);
		const bool hasOpenFrame = !core::IsNullHandle(inFrame) && BeginFrame(device);
		Check(hasOpenFrame, "buffer created and frame begun");

		if (hasOpenFrame)
		{
			DestroyBuffer(device, inFrame);
			CheckRowsMatch(device);
			Check(!device.m_Vulkan->m_DeferredDestroys.empty(), "in-frame destroy remains queued");
			Check(EndFrame(device, {}, nullptr), "deferred destroy frame ends");
			CheckRowsMatch(device);
			Check(device.m_Vulkan->m_DeferredDestroys.empty(), "in-frame destroy completes");
		}

		const BufferHandle betweenFrames = CreateBuffer(device, desc);
		Check(!core::IsNullHandle(betweenFrames), "second buffer created");

		if (!core::IsNullHandle(betweenFrames))
		{
			DestroyBuffer(device, betweenFrames);
			CheckRowsMatch(device);
			Check
			(
				device.m_Vulkan->m_DeferredDestroys.empty(),
				"between-frame destroy completes at once"
			);
		}
	}

	// the begin and end timestamps every frame writes first in its range
	constexpr u32 FRAME_QUERY_COUNT = 2;
	// GPU work of a frame, so its GPU time is above 0 ms
	constexpr u32 TIMED_UPLOAD_BYTES = 4u * 1024u * 1024u;

	// The frame begin and end timestamps in the query range of `slot`, read without waiting; false when they are not both
	// there.
	bool ReadFrameTimestamps(
		const vulkan::VulkanDevice& vk,
		u32 slot,
		std::array<u64, FRAME_QUERY_COUNT>& ticks
	)
	{
		const VkResult read = vkGetQueryPoolResults
		(
			vk.m_Device,
			vk.m_TimestampPool,
			slot * vulkan::TIMESTAMP_QUERY_COUNT,
			FRAME_QUERY_COUNT,
			sizeof ticks,
			ticks.data(),
			sizeof(u64),
			VK_QUERY_RESULT_64_BIT
		);

		return read == VK_SUCCESS;
	}

	// Begins a frame with GPU work in it: an upload of `data` to `destination`.
	bool BeginFrameWithUpload(Device& device, BufferHandle destination, const std::vector<u8>& data)
	{
		if (!BeginFrame(device))
		{
			return false;
		}

		const bool isQueued =
			UploadToBuffer(device, destination, 0, data.data(), static_cast<u32>(data.size()));

		FlushUploads(device);

		return isQueued;
	}

	// Each of the two slots has command pools and descriptor pools no other slot uses.
	void CheckSlotsOwnTheirPools(const vulkan::VulkanDevice& vk)
	{
		const vulkan::VulkanFrameSlot& first = vk.m_FrameSlots[0];
		const vulkan::VulkanFrameSlot& second = vk.m_FrameSlots[1];
		const VkCommandPool firstPool = first.m_GraphicsCommands.m_Pool;
		const VkCommandPool secondPool = second.m_GraphicsCommands.m_Pool;
		Check
		(
			firstPool != VK_NULL_HANDLE && secondPool != VK_NULL_HANDLE && firstPool != secondPool,
			"each slot has its own graphics command pool"
		);

		if (vk.m_Compute.m_Queue != VK_NULL_HANDLE)
		{
			const VkCommandPool firstCompute = first.m_ComputeCommands.m_Pool;
			const VkCommandPool secondCompute = second.m_ComputeCommands.m_Pool;
			Check
			(
				firstCompute != VK_NULL_HANDLE && secondCompute != VK_NULL_HANDLE &&
					firstCompute != secondCompute,
				"each slot has its own compute command pool"
			);
		}

		Check
		(
			!first.m_FramePools.empty() && !second.m_FramePools.empty() &&
				first.m_FramePools.front() != second.m_FramePools.front(),
			"each slot has its own frame descriptor pools"
		);
	}

	// Native Vulkan with two slots: a frame records into its slot's own command buffers and timestamp queries, so the next
	// frame leaves them as they are until the slot comes back.
	void CheckSlotsKeepTheirFrame(Device& device)
	{
		if (device.m_Backend != DeviceBackend::VULKAN)
		{
			return;
		}

		const vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const BufferHandle buffer = CreateBuffer
		(
			device,
			{
				.m_DebugName = "frame slot upload",
				.m_Size = TIMED_UPLOAD_BYTES,
				.m_Usage = BUFFER_USAGE_STORAGE_READ,
			}
		);

		const std::vector<u8> data(TIMED_UPLOAD_BYTES, 0);
		const bool hasTimestamps = vk.m_TimestampPool != VK_NULL_HANDLE;
		std::array<u64, FRAME_QUERY_COUNT> firstTicks = {};
		std::array<u64, FRAME_QUERY_COUNT> ticks = {};
		CheckSlotsOwnTheirPools(vk);

		// Frame 1, slot 0.
		Check
		(
			!core::IsNullHandle(buffer) && BeginFrameWithUpload(device, buffer, data),
			"frame 1 begins"
		);

		const VkCommandBuffer firstCommandBuffer = vk.m_CommandBuffer;
		Check(EndFrame(device, {}, nullptr), "frame 1 ends");
		const u32 firstUsedBuffers = vk.m_FrameSlots[0].m_GraphicsCommands.m_UsedCommandBuffers;

		if (hasTimestamps)
		{
			Check
			(
				ReadFrameTimestamps(vk, 0, firstTicks),
				"frame 1 writes its timestamps to the range of slot 0"
			);

			Check
			(
				device.m_LastFrameGpuMilliseconds > 0.0,
				"frame 1 takes more than 0 ms on the GPU"
			);
		}

		// Frame 2, slot 1.
		Check(BeginFrameWithUpload(device, buffer, data), "frame 2 begins");
		Check
		(
			vk.m_CommandBuffer != firstCommandBuffer,
			"frame 2 records into another command buffer than frame 1"
		);

		Check
		(
			firstUsedBuffers > 0 &&
				vk.m_FrameSlots[0].m_GraphicsCommands.m_UsedCommandBuffers == firstUsedBuffers,
			"frame 2 does not reset the command pool of frame 1"
		);

		Check(EndFrame(device, {}, nullptr), "frame 2 ends");

		if (hasTimestamps)
		{
			const bool isKept = ReadFrameTimestamps(vk, 0, ticks) && ticks == firstTicks;
			Check(isKept, "frame 2 leaves the timestamps of frame 1");
		}

		// Frame 3: slot 0 comes back. The reset of its queries is recorded and not yet submitted, so frame 1's results are
		// still there.
		Check(BeginFrameWithUpload(device, buffer, data), "frame 3 begins");
		Check
		(
			vk.m_CommandBuffer == firstCommandBuffer,
			"frame 3 records into the command buffer of slot 0 again"
		);

		if (hasTimestamps)
		{
			const bool isRead = ReadFrameTimestamps(vk, 0, ticks) && ticks == firstTicks;
			Check
			(
				isRead && ticks[1] > ticks[0],
				"frame 1's GPU time is above 0 ms at its slot's return"
			);
		}

		Check(EndFrame(device, {}, nullptr), "frame 3 ends");
		DestroyBuffer(device, buffer);
		Check(GetValidationMessageCount(device) == 0, "no validation messages");
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);

	// The environment wins over a requested slot count (a whole run switched with it), and this program is about the
	// requested count: it drops the variable from its own environment.
	if (!SDL_UnsetEnvironmentVariable(SDL_GetEnvironment(), FRAME_SLOTS_ENVIRONMENT))
	{
		std::printf
		(
			"FAIL: cannot drop %s from the environment: %s\n",
			FRAME_SLOTS_ENVIRONMENT,
			SDL_GetError()
		);

		return 1;
	}

	gputest::CommonOptions options;

	for (int i = 1; i < argc; ++i)
	{
		gputest::ParseCommonOption(argc, argv, i, options);
	}

	Device requestedDevice;
	options.m_FrameSlotCount = 2;

	if (!gputest::CreateTestDevice(requestedDevice, options))
	{
		return gputest::EXIT_SKIPPED;
	}

	const u32 requestedSlots = requestedDevice.m_Backend == DeviceBackend::VULKAN ? 2 : 1;
	CheckFrames(requestedDevice, requestedSlots, "requested frame slot count");
	CheckDeferredDestroys(requestedDevice);
	DestroyDevice(requestedDevice);

	// A device of its own, so its first frame is the first one slot 0 records.
	Device slotDevice;

	if (!gputest::CreateTestDevice(slotDevice, options))
	{
		return g_FailureCount == 0 ? gputest::EXIT_SKIPPED : gputest::FinishTest(g_FailureCount);
	}

	CheckSlotsKeepTheirFrame(slotDevice);
	DestroyDevice(slotDevice);

	options.m_FrameSlotCount = 0;
	Device defaultDevice;

	if (!gputest::CreateTestDevice(defaultDevice, options))
	{
		return g_FailureCount == 0 ? gputest::EXIT_SKIPPED : gputest::FinishTest(g_FailureCount);
	}

	CheckFrames(defaultDevice, 1, "default frame slot count");
	DestroyDevice(defaultDevice);

	return gputest::FinishTest(g_FailureCount);
}
