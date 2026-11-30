// Source/Render/Tests/FrameSlotsGpuTest.cpp
// Slot selection and completion tracking on a real device, per backend.
#include <array>
#include <cstdio>

#include "SDL3/SDL.h"

#include "GpuTestSupport.h"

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
		Check(vk.m_DeferredDestroys.size() == vk.m_DeferredDestroyFrames.size(), "deferred destroy rows match");
	}

	// A destroy inside an open frame waits for that frame; one between frames goes at once. Native Vulkan only.
	void CheckDeferredDestroys(Device& device)
	{
		if (device.m_Backend != DeviceBackend::VULKAN)
		{
			return;
		}

		constexpr u32 BUFFER_BYTES = 16;
		const BufferDesc desc
		{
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
			Check(device.m_Vulkan->m_DeferredDestroys.empty(), "between-frame destroy completes at once");
		}
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	if (SDL_getenv(FRAME_SLOTS_ENVIRONMENT) != nullptr)
	{
		std::printf("SKIP: %s overrides the requested frame slot count\n", FRAME_SLOTS_ENVIRONMENT);
		return gputest::EXIT_SKIPPED;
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

	options.m_FrameSlotCount = 0;
	Device defaultDevice;
	if (!gputest::CreateTestDevice(defaultDevice, options))
	{
		return gputest::EXIT_SKIPPED;
	}
	CheckFrames(defaultDevice, 1, "default frame slot count");
	DestroyDevice(defaultDevice);
	return gputest::FinishTest(g_FailureCount);
}
