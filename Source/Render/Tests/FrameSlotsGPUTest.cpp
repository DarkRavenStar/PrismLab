// Source/Render/Tests/FrameSlotsGPUTest.cpp
// Slot selection and completion tracking on a real device, per backend.
// prismlab_render_frame_slots_gpu_tests [--backend BACKEND]: exit 0 = pass, 1 = fail, 77 = skipped.

#include <array>
#include <cstdio>
#include <vector>

#include "SDL3/SDL.h"

#include "GPUTestSupport.h"

#include "Profile/Profile.h"
#include "Render/Device.h"
#include "Render/Vulkan/VulkanDevice.h"
#include "Render/Vulkan/VulkanPresentation.h"

namespace r = render;

namespace
{
	u32 g_FailureCount = 0;

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	void CheckFrames(render::Device& device, u32 expectedSlots, const char* label)
	{
		constexpr std::array<u32, 5> TWO_SLOT_SEQUENCE = { 0, 1, 0, 1, 0 };
		Check(render::GetFrameSlotCount(device) == expectedSlots, label);

		for (u64 frameNumber = 1; frameNumber <= TWO_SLOT_SEQUENCE.size(); ++frameNumber)
		{
			const bool began = render::BeginFrame(device);
			Check(began, "BeginFrame");

			if (!began)
			{
				continue;
			}

			const u32 expectedSlot = expectedSlots == 2 ? TWO_SLOT_SEQUENCE[frameNumber - 1] : 0;
			Check(render::GetCurrentFrameSlot(device) == expectedSlot, "current frame slot");
			const bool ended = render::EndFrame(device, {}, nullptr);
			Check(ended, "EndFrame");
			Check(render::GetCompletedFrameNumber(device) == frameNumber, "completed frame number");
		}
	}

	void CheckRowsMatch(const render::Device& device)
	{
		const render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		Check(vk.m_DeferredDestroys.size() == vk.m_DeferredDestroyFrames.size(), "deferred destroy rows match");
		Check(vk.m_DeferredDestroys.size() == vk.m_DeferredDestroyExternalFrames.size(), "external frame rows match");
	}

	// A texture past the device's size limit and a shader with more resources than the binding arrays hold are refused with
	// a null handle, not left to the driver or to an overrun.
	void CheckResourceLimits(render::Device& device)
	{
		const u32 side = device.m_Capabilities.m_MaxTextureSide;
		Check(side >= 1, "the device reports a texture size limit");

		if (side < 0xffffffffu)
		{
			const render::TextureHandle tooWide = render::CreateTexture(device, { .m_Width = side + 1, .m_Height = 1 });
			Check(core::IsNullHandle(tooWide), "a texture wider than the limit is refused");
			const render::TextureHandle tooTall = render::CreateTexture(device, { .m_Width = 1, .m_Height = side + 1 });
			Check(core::IsNullHandle(tooTall), "a texture taller than the limit is refused");
		}

		render::ShaderDesc shader;
		shader.m_UniformBufferCount = render::MAX_UNIFORM_SLOTS + 1;
		Check(core::IsNullHandle(render::CreateShader(device, shader)), "a shader with too many uniform buffers is refused");
		render::ComputePipelineDesc compute;
		compute.m_ReadWriteStorageTextureCount = render::MAX_BOUND_STORAGE_TEXTURES + 1;
		Check
		(
			core::IsNullHandle(render::CreateComputePipeline(device, compute)),
			"a compute pipeline with too many images is refused"
		);
	}

	// The window's UI pass samples device textures outside the device's frames: a destroy made while a pass
	// is open stays queued until that pass has finished, though the device's own frame is long done. Native Vulkan only.
	void CheckExternalFrames(render::Device& device, const render::BufferDesc& desc)
	{
		render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const render::BufferHandle earlier = render::CreateBuffer(device, desc);
		const render::BufferHandle later = render::CreateBuffer(device, desc);
		Check(!core::IsNullHandle(earlier) && !core::IsNullHandle(later), "external frame buffers created");

		const u64 first = render::BeginVulkanExternalFrame(device);
		Check(first == 1, "the first external frame is number 1");
		// pass 1 is in flight and pass 2, not submitted yet, may hold the buffer in its draw data: the device keeps it past its
		// own frames
		render::DestroyBuffer(device, earlier);
		CheckRowsMatch(device);
		Check(vk.m_DeferredDestroys.size() == 1, "a destroy between external frames stays queued");
		const u64 second = render::BeginVulkanExternalFrame(device);
		Check(second == 2, "the second external frame is number 2");
		render::DestroyBuffer(device, later);
		Check(vk.m_DeferredDestroys.size() == 2, "a second destroy stays queued too");
		render::FinishVulkanExternalFrame(device, first);
		CheckRowsMatch(device);
		Check(vk.m_DeferredDestroys.size() == 2, "finishing pass 1 frees nothing: pass 2 may still read the first");
		render::FinishVulkanExternalFrame(device, second);
		CheckRowsMatch(device);
		Check(vk.m_DeferredDestroys.size() == 1, "finishing pass 2 frees the first, not the one pass 3 may read");
		const u64 third = render::BeginVulkanExternalFrame(device);
		render::FinishVulkanExternalFrame(device, third + 100);
		CheckRowsMatch(device);
		Check(vk.m_DeferredDestroys.empty(), "finishing pass 3 frees the rest");
		// a number past the last one given out finishes no pass that was not submitted
		Check(vk.m_ExternalFrameCompleted == third, "a finish is clamped to the passes that were numbered");

		// after a wait for an idle device, what was destroyed since the last pass goes too, and the counter does not move
		const render::BufferHandle afterIdle = render::CreateBuffer(device, desc);
		Check(!core::IsNullHandle(afterIdle), "buffer for the idle wait created");
		render::DestroyBuffer(device, afterIdle);
		CheckRowsMatch(device);
		Check(vk.m_DeferredDestroys.size() == 1, "a destroy after the last pass stays queued for the next pass");
		render::FinishVulkanExternalFrame(device, render::EVERY_EXTERNAL_FRAME_FINISHED);
		CheckRowsMatch(device);
		Check(vk.m_DeferredDestroys.empty(), "waiting for an idle device frees what was destroyed since the last pass");
		Check(vk.m_ExternalFrameCompleted == third, "the idle finish does not number a pass that was not submitted");
	}

	// A destroy inside an open frame waits for that frame; one between frames goes at once. Native Vulkan only.
	void CheckDeferredDestroys(render::Device& device)
	{
		if (device.m_Backend != render::DeviceBackend::VULKAN)
		{
			return;
		}

		constexpr u32 BUFFER_BYTES = 16;
		const render::BufferDesc desc
		{
			.m_DebugName = "deferred destroy",
			.m_Size = BUFFER_BYTES,
			.m_Usage = render::BUFFER_USAGE_STORAGE_READ,
		};

		const render::BufferHandle inFrame = render::CreateBuffer(device, desc);
		const bool hasOpenFrame = !core::IsNullHandle(inFrame) && render::BeginFrame(device);
		Check(hasOpenFrame, "buffer created and frame begun");

		if (hasOpenFrame)
		{
			render::DestroyBuffer(device, inFrame);
			CheckRowsMatch(device);
			Check(!device.m_Vulkan->m_DeferredDestroys.empty(), "in-frame destroy remains queued");
			Check(render::EndFrame(device, {}, nullptr), "deferred destroy frame ends");
			CheckRowsMatch(device);
			Check(device.m_Vulkan->m_DeferredDestroys.empty(), "in-frame destroy completes");
		}

		const render::BufferHandle betweenFrames = render::CreateBuffer(device, desc);
		Check(!core::IsNullHandle(betweenFrames), "second buffer created");

		if (!core::IsNullHandle(betweenFrames))
		{
			render::DestroyBuffer(device, betweenFrames);
			CheckRowsMatch(device);
			Check(device.m_Vulkan->m_DeferredDestroys.empty(), "between-frame destroy completes at once");
		}

		CheckExternalFrames(device, desc);
		CheckResourceLimits(device);
	}

	// the begin and end timestamps every frame writes first in its range
	constexpr u32 FRAME_QUERY_COUNT = 2;
	// GPU work of a frame, so its GPU time is above 0 ms
	constexpr u32 TIMED_UPLOAD_BYTES = 4u * 1024u * 1024u;

	// The frame begin and end timestamps in the query range of `slot`, read without waiting; false when they are not both
	// there.
	bool ReadFrameTimestamps(const render::vulkan::VulkanDevice& vk, u32 slot, std::array<u64, FRAME_QUERY_COUNT>& ticks)
	{
		const VkResult read = vkGetQueryPoolResults
		(
			vk.m_Device,
			vk.m_TimestampPool,
			slot * render::vulkan::TIMESTAMP_QUERY_COUNT,
			FRAME_QUERY_COUNT,
			sizeof ticks,
			ticks.data(),
			sizeof(u64),
			VK_QUERY_RESULT_64_BIT
		);

		return read == VK_SUCCESS;
	}

	// Begins a frame with GPU work in it: an upload of `data` to `destination`.
	bool BeginFrameWithUpload(render::Device& device, render::BufferHandle destination, const std::vector<u8>& data)
	{
		if (!render::BeginFrame(device))
		{
			return false;
		}

		const bool isQueued = render::UploadToBuffer(device, destination, 0, data.data(), static_cast<u32>(data.size()));

		render::FlushUploads(device);

		return isQueued;
	}

	// Each of the two slots has command pools and descriptor pools no other slot uses.
	void CheckSlotsOwnTheirPools(const render::vulkan::VulkanDevice& vk)
	{
		const render::vulkan::VulkanFrameSlot& first = vk.m_FrameSlots[0];
		const render::vulkan::VulkanFrameSlot& second = vk.m_FrameSlots[1];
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
				firstCompute != VK_NULL_HANDLE && secondCompute != VK_NULL_HANDLE && firstCompute != secondCompute,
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
	void CheckSlotsKeepTheirFrame(render::Device& device)
	{
		if (device.m_Backend != render::DeviceBackend::VULKAN)
		{
			return;
		}

		const render::vulkan::VulkanDevice& vk = *device.m_Vulkan;
		const render::BufferHandle buffer = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "frame slot upload",
				.m_Size = TIMED_UPLOAD_BYTES,
				.m_Usage = render::BUFFER_USAGE_STORAGE_READ,
			}
		);

		const std::vector<u8> data(TIMED_UPLOAD_BYTES, 0);
		const bool hasTimestamps = vk.m_TimestampPool != VK_NULL_HANDLE;
		std::array<u64, FRAME_QUERY_COUNT> firstTicks = {};
		std::array<u64, FRAME_QUERY_COUNT> ticks = {};
		CheckSlotsOwnTheirPools(vk);

		// Frame 1, slot 0.
		Check(!core::IsNullHandle(buffer) && BeginFrameWithUpload(device, buffer, data), "frame 1 begins");

		const VkCommandBuffer firstCommandBuffer = vk.m_CommandBuffer;
		const double waitBefore = device.m_GpuWaitMilliseconds;
		const u64 endStart = profile::CurrentTimeMicroseconds();
		Check(render::EndFrame(device, {}, nullptr), "frame 1 ends");
		const double endMilliseconds = static_cast<double>(profile::CurrentTimeMicroseconds() - endStart) * 0.001;
		const double frameWait = device.m_GpuWaitMilliseconds - waitBefore;
		Check(frameWait > 0.0 && frameWait <= endMilliseconds, "the wait for the GPU is counted, and only the wait");
		const u32 firstUsedBuffers = vk.m_FrameSlots[0].m_GraphicsCommands.m_UsedCommandBuffers;

		if (hasTimestamps)
		{
			Check(ReadFrameTimestamps(vk, 0, firstTicks), "frame 1 writes its timestamps to the range of slot 0");

			Check(device.m_LastFrameGpuMilliseconds > 0.0, "frame 1 takes more than 0 ms on the GPU");
		}

		// Frame 2, slot 1.
		Check(BeginFrameWithUpload(device, buffer, data), "frame 2 begins");
		Check(vk.m_CommandBuffer != firstCommandBuffer, "frame 2 records into another command buffer than frame 1");

		Check
		(
			firstUsedBuffers > 0 &&
				vk.m_FrameSlots[0].m_GraphicsCommands.m_UsedCommandBuffers == firstUsedBuffers,
			"frame 2 does not reset the command pool of frame 1"
		);

		Check(render::EndFrame(device, {}, nullptr), "frame 2 ends");

		if (hasTimestamps)
		{
			const bool isKept = ReadFrameTimestamps(vk, 0, ticks) && ticks == firstTicks;
			Check(isKept, "frame 2 leaves the timestamps of frame 1");
		}

		// Frame 3: slot 0 comes back. The reset of its queries is recorded and not yet submitted, so frame 1's results are
		// still there.
		Check(BeginFrameWithUpload(device, buffer, data), "frame 3 begins");
		Check(vk.m_CommandBuffer == firstCommandBuffer, "frame 3 records into the command buffer of slot 0 again");

		if (hasTimestamps)
		{
			const bool isRead = ReadFrameTimestamps(vk, 0, ticks) && ticks == firstTicks;
			Check(isRead && ticks[1] > ticks[0], "frame 1's GPU time is above 0 ms at its slot's return");
		}

		Check(render::EndFrame(device, {}, nullptr), "frame 3 ends");
		render::DestroyBuffer(device, buffer);
		Check(render::gputest::HasNoValidationMessages(device), "no validation messages");
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);

	// The environment wins over a requested slot count (a whole run switched with it), and this program is about the
	// requested count: it drops the variable from its own environment.
	if (!SDL_UnsetEnvironmentVariable(SDL_GetEnvironment(), render::FRAME_SLOTS_ENVIRONMENT))
	{
		std::printf("FAIL: cannot drop %s from the environment: %s\n", render::FRAME_SLOTS_ENVIRONMENT, SDL_GetError());

		return 1;
	}

	render::gputest::CommonOptions options;

	for (int i = 1; i < argc; ++i)
	{
		render::gputest::ParseCommonOption(argc, argv, i, options);
	}

	render::Device requestedDevice;
	options.m_FrameSlotCount = 2;

	if (!render::gputest::CreateTestDevice(requestedDevice, options))
	{
		return render::gputest::EXIT_SKIPPED;
	}

	const u32 requestedSlots = requestedDevice.m_Backend == render::DeviceBackend::VULKAN ? 2 : 1;
	CheckFrames(requestedDevice, requestedSlots, "requested frame slot count");
	CheckDeferredDestroys(requestedDevice);
	render::DestroyDevice(requestedDevice);

	// A device of its own, so its first frame is the first one slot 0 records.
	render::Device slotDevice;

	if (!render::gputest::CreateTestDevice(slotDevice, options))
	{
		return g_FailureCount == 0 ? render::gputest::EXIT_SKIPPED : render::gputest::FinishTest(g_FailureCount);
	}

	CheckSlotsKeepTheirFrame(slotDevice);
	render::DestroyDevice(slotDevice);

	options.m_FrameSlotCount = 0;
	render::Device defaultDevice;

	if (!render::gputest::CreateTestDevice(defaultDevice, options))
	{
		return g_FailureCount == 0 ? render::gputest::EXIT_SKIPPED : render::gputest::FinishTest(g_FailureCount);
	}

	CheckFrames(defaultDevice, 1, "default frame slot count");
	render::DestroyDevice(defaultDevice);

	return render::gputest::FinishTest(g_FailureCount);
}
