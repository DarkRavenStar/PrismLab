// Source/Editor/Tests/VulkanDeviceLossTests.cpp
// The rules of Editor/VulkanDeviceLoss.h with waits that return a chosen result, without a device: a lost device is noted from
// a fence wait and from an idle wait, any other failure is a failure and not a loss, and a noted loss makes the editor host
// recover (tear the Vulkan side down and make it again).

#include <vector>

#include "doctest/doctest.h"

#include "Editor/RetiredDescriptorAge.h"
#include "Editor/VulkanDeviceLoss.h"

namespace
{
	constexpr i32 RESULT_OUT_OF_HOST_MEMORY = -1;

	// A fake wait returns the result its `device` points at, so each test chooses the result per call.
	i32 FakeWaitForFence(void* device, const void*)
	{
		return *static_cast<i32*>(device);
	}

	i32 FakeWaitForDeviceIdle(void* device)
	{
		return *static_cast<i32*>(device);
	}

	struct FakeRetiredSet
	{
		u32 m_Id = 0;
		u64 m_SubmitCountWhenRetired = 0;
	};

	constexpr u32 FRAMES_IN_FLIGHT = 2;
	constexpr u64 SUBMIT_COUNT = 10;

	// More sets than the flush limit, all retired long ago, so the flush waits for the device and frees every one of them.
	std::vector<FakeRetiredSet> MakeManyRetiredSets()
	{
		std::vector<FakeRetiredSet> retired;

		for (u32 id = 0; id <= editor::RETIRED_DESCRIPTOR_FULL_FLUSH_LIMIT; ++id)
		{
			retired.push_back({ .m_Id = id, .m_SubmitCountWhenRetired = 0 });
		}

		return retired;
	}

	const editor::VulkanWaitCalls FAKE_CALLS =
	{
		.m_WaitForFence = FakeWaitForFence,
		.m_WaitForDeviceIdle = FakeWaitForDeviceIdle,
	};
} // namespace

TEST_CASE("a fence wait that reports a lost device sets the loss and makes the editor host recover")
{
	i32 result = editor::VULKAN_RESULT_DEVICE_LOST;
	bool isUiHostLost = false;
	i32 fence = 0;

	const bool isWaitDone = editor::WaitForFenceNotingLoss(FAKE_CALLS, &result, &fence, isUiHostLost);

	CHECK_FALSE(isWaitDone);
	CHECK(isUiHostLost);
	CHECK(editor::IsRecoveryNeeded(isUiHostLost, false));
}

TEST_CASE("a fence wait that succeeds, or fails for another reason, does not set the loss")
{
	i32 fence = 0;
	i32 result = editor::VULKAN_RESULT_SUCCESS;
	bool isDeviceLost = false;

	CHECK(editor::WaitForFenceNotingLoss(FAKE_CALLS, &result, &fence, isDeviceLost));
	CHECK_FALSE(isDeviceLost);

	result = RESULT_OUT_OF_HOST_MEMORY;

	CHECK_FALSE(editor::WaitForFenceNotingLoss(FAKE_CALLS, &result, &fence, isDeviceLost));
	CHECK_FALSE(isDeviceLost);
	CHECK_FALSE(editor::IsRecoveryNeeded(isDeviceLost, false));
}

TEST_CASE("a loss that was noted stays noted when a later wait succeeds")
{
	i32 fence = 0;
	i32 result = editor::VULKAN_RESULT_SUCCESS;
	bool isDeviceLost = true;

	CHECK(editor::WaitForFenceNotingLoss(FAKE_CALLS, &result, &fence, isDeviceLost));
	CHECK(isDeviceLost);
	CHECK(editor::WaitForDeviceIdleNotingLoss(FAKE_CALLS, &result, isDeviceLost));
	CHECK(isDeviceLost);
}

TEST_CASE("an idle wait that reports a lost device sets the loss, and what the GPU read may then be freed")
{
	i32 result = editor::VULKAN_RESULT_DEVICE_LOST;
	bool isDeviceLost = false;

	const bool isIdle = editor::WaitForDeviceIdleNotingLoss(FAKE_CALLS, &result, isDeviceLost);

	CHECK_FALSE(isIdle);
	CHECK(isDeviceLost);
	CHECK(editor::IsSafeToFreeAfterIdleWait(isIdle, isDeviceLost));
	CHECK(editor::IsRecoveryNeeded(isDeviceLost, false));
}

TEST_CASE("the recreation after a loss waits while the window is minimized")
{
	CHECK(editor::IsRecoveryWaitingForWindow(true, true));
	CHECK_FALSE(editor::IsRecoveryWaitingForWindow(true, false));
	CHECK_FALSE(editor::IsRecoveryWaitingForWindow(false, true));
}

TEST_CASE("the start waits while the window is minimized, unless nobody can restore it")
{
	CHECK(editor::IsStartWaitingForWindow(false, true, false));
	CHECK_FALSE(editor::IsStartWaitingForWindow(false, false, false));
	CHECK_FALSE(editor::IsStartWaitingForWindow(true, true, false));
	CHECK_FALSE(editor::IsStartWaitingForWindow(false, true, true));
}

TEST_CASE("an idle wait that fails for another reason does not free what the GPU may still read")
{
	i32 result = RESULT_OUT_OF_HOST_MEMORY;
	bool isDeviceLost = false;

	const bool isIdle = editor::WaitForDeviceIdleNotingLoss(FAKE_CALLS, &result, isDeviceLost);

	CHECK_FALSE(isIdle);
	CHECK_FALSE(isDeviceLost);
	CHECK_FALSE(editor::IsSafeToFreeAfterIdleWait(isIdle, isDeviceLost));

	result = editor::VULKAN_RESULT_SUCCESS;
	const bool isIdleAgain = editor::WaitForDeviceIdleNotingLoss(FAKE_CALLS, &result, isDeviceLost);

	CHECK(isIdleAgain);
	CHECK(editor::IsSafeToFreeAfterIdleWait(isIdleAgain, isDeviceLost));
}

TEST_CASE("the editor host recovers when the UI host or the render device saw a loss")
{
	CHECK_FALSE(editor::IsRecoveryNeeded(false, false));
	CHECK(editor::IsRecoveryNeeded(true, false));
	CHECK(editor::IsRecoveryNeeded(false, true));
	CHECK(editor::IsRecoveryNeeded(true, true));
}

TEST_CASE("a flush whose idle wait fails without a loss keeps every retired set")
{
	std::vector<FakeRetiredSet> retired = MakeManyRetiredSets();
	const size_t retiredCount = retired.size();
	i32 result = RESULT_OUT_OF_HOST_MEMORY;
	bool isDeviceLost = false;
	u32 freedCount = 0;

	const auto waitForIdle = [&]()
	{
		return editor::WaitForIdleBeforeFreeing(FAKE_CALLS, &result, isDeviceLost);
	};

	const auto freeSet = [&freedCount](const FakeRetiredSet&)
	{
		++freedCount;
	};

	const bool isFreedAfterWait =
		editor::FlushRetiredDescriptorSets(retired, SUBMIT_COUNT, FRAMES_IN_FLIGHT, false, true, waitForIdle, freeSet);

	CHECK_FALSE(isFreedAfterWait);
	CHECK(freedCount == 0);
	CHECK(retired.size() == retiredCount);
	CHECK_FALSE(isDeviceLost);
}

TEST_CASE("a flush whose idle wait reports a lost device frees every retired set and notes the loss")
{
	std::vector<FakeRetiredSet> retired = MakeManyRetiredSets();
	const size_t retiredCount = retired.size();
	i32 result = editor::VULKAN_RESULT_DEVICE_LOST;
	bool isDeviceLost = false;
	u32 freedCount = 0;

	const auto waitForIdle = [&]()
	{
		return editor::WaitForIdleBeforeFreeing(FAKE_CALLS, &result, isDeviceLost);
	};

	const auto freeSet = [&freedCount](const FakeRetiredSet&)
	{
		++freedCount;
	};

	const bool isFreedAfterWait =
		editor::FlushRetiredDescriptorSets(retired, SUBMIT_COUNT, FRAMES_IN_FLIGHT, false, true, waitForIdle, freeSet);

	CHECK(isFreedAfterWait);
	CHECK(freedCount == retiredCount);
	CHECK(retired.empty());
	CHECK(isDeviceLost);
}

TEST_CASE("a flush that goes idle frees every retired set, and one that needs no wait never asks the device")
{
	std::vector<FakeRetiredSet> retired = MakeManyRetiredSets();
	i32 result = editor::VULKAN_RESULT_SUCCESS;
	bool isDeviceLost = false;
	u32 waitCount = 0;
	u32 freedCount = 0;

	const auto waitForIdle = [&]()
	{
		++waitCount;

		return editor::WaitForIdleBeforeFreeing(FAKE_CALLS, &result, isDeviceLost);
	};

	const auto freeSet = [&freedCount](const FakeRetiredSet&)
	{
		++freedCount;
	};

	const size_t retiredCount = retired.size();

	CHECK(editor::FlushRetiredDescriptorSets(retired, SUBMIT_COUNT, FRAMES_IN_FLIGHT, false, true, waitForIdle, freeSet));
	CHECK(waitCount == 1);
	CHECK(freedCount == retiredCount);

	// a partial flush (few sets, no full flush) waits for nothing and frees only the old enough ones
	std::vector<FakeRetiredSet> fewRetired =
	{
		{ .m_Id = 1, .m_SubmitCountWhenRetired = 0 },
		{ .m_Id = 2, .m_SubmitCountWhenRetired = SUBMIT_COUNT },
	};

	freedCount = 0;

	CHECK_FALSE
	(
		editor::FlushRetiredDescriptorSets(fewRetired, SUBMIT_COUNT, FRAMES_IN_FLIGHT, false, true, waitForIdle, freeSet)
	);

	CHECK(waitCount == 1);
	CHECK(freedCount == 1);
	REQUIRE(fewRetired.size() == 1);
	CHECK(fewRetired[0].m_Id == 2);

	// no device: a full flush frees everything without a wait
	std::vector<FakeRetiredSet> noDeviceRetired = MakeManyRetiredSets();

	CHECK(editor::FlushRetiredDescriptorSets(noDeviceRetired, SUBMIT_COUNT, FRAMES_IN_FLIGHT, true, false, waitForIdle, freeSet)
	);

	CHECK(waitCount == 1);
	CHECK(noDeviceRetired.empty());
}

TEST_CASE("a UI frame is presented only when the host is ready, an image was acquired and the device is not lost")
{
	CHECK(editor::CanPresentUIFrame(true, true, false));
	CHECK_FALSE(editor::CanPresentUIFrame(false, true, false));
	CHECK_FALSE(editor::CanPresentUIFrame(true, false, false));
	CHECK_FALSE(editor::CanPresentUIFrame(true, true, true));
}

TEST_CASE("only a run with a person in front of its window shows an error box")
{
	CHECK(editor::ShouldShowFailureBox(false, false, "windows"));
	CHECK(editor::ShouldShowFailureBox(false, false, nullptr));
	CHECK_FALSE(editor::ShouldShowFailureBox(true, false, "windows"));
	CHECK_FALSE(editor::ShouldShowFailureBox(false, true, "windows"));
	CHECK_FALSE(editor::ShouldShowFailureBox(false, false, "dummy"));
	CHECK_FALSE(editor::ShouldShowFailureBox(false, false, "offscreen"));
}

TEST_CASE("the lost device box offers the work back only when a recovery was written")
{
	const std::string_view withRecovery = editor::DeviceLostMessage(true);
	const std::string_view withoutRecovery = editor::DeviceLostMessage(false);
	CHECK(withRecovery.find("unsaved work back") != std::string_view::npos);
	CHECK(withoutRecovery.find("unsaved") == std::string_view::npos);
}
