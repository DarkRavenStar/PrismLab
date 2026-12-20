// Source/Editor/Tests/RetiredDescriptorAgeTests.cpp
// The age rule that frees the Vulkan UI host's retired panel descriptor sets by submission count
// (Editor/RetiredDescriptorAge.h), without a device.

#include <vector>

#include "doctest/doctest.h"

#include "Editor/RetiredDescriptorAge.h"

namespace
{
	constexpr u32 FRAMES_IN_FLIGHT = 2;
	constexpr u64 RETIRE_COUNT = 10; // submissions made when the set was retired

	// The plain-data shape of editor::VulkanRetiredDescriptor, with a number in place of the Vulkan set.
	struct FakeRetiredDescriptor
	{
		u32 m_Id = 0;
		u64 m_SubmitCountWhenRetired = 0;
	};

	void AddRetired(std::vector<FakeRetiredDescriptor>& retired, u32 id, u64 submitCountWhenRetired)
	{
		retired.push_back(
		{
			.m_Id = id,
			.m_SubmitCountWhenRetired = submitCountWhenRetired,
		});
	}

	// Runs FreeRetiredDescriptors and returns the ids it freed, in the order it freed them; `retired` keeps the rest.
	std::vector<u32> FreeAndCollectIds(std::vector<FakeRetiredDescriptor>& retired, u64 submitCount, bool isWaitingForDevice)
	{
		std::vector<u32> freedIds;

		const auto recordFreed = [&freedIds](const FakeRetiredDescriptor& entry)
		{
			freedIds.push_back(entry.m_Id);
		};

		editor::FreeRetiredDescriptors(retired, submitCount, FRAMES_IN_FLIGHT, isWaitingForDevice, recordFreed);

		return freedIds;
	}
} // namespace

// The frame being built at the retire reads the old texture id, so submission (retire count + 1) is the last that may read the
// set; with two frames in flight it has finished once more than two submissions were made since. Freeing it at exactly two
// would free a set a queued frame can still read; waiting for a device every frame (the old code) never gets here.
TEST_CASE("a retired descriptor is kept for the frames in flight and freed one submission after")
{
	CHECK_FALSE(editor::IsRetiredDescriptorFree(RETIRE_COUNT, RETIRE_COUNT, FRAMES_IN_FLIGHT));
	CHECK_FALSE(editor::IsRetiredDescriptorFree(RETIRE_COUNT, RETIRE_COUNT + 1, FRAMES_IN_FLIGHT));
	CHECK_FALSE(editor::IsRetiredDescriptorFree(RETIRE_COUNT, RETIRE_COUNT + FRAMES_IN_FLIGHT, FRAMES_IN_FLIGHT));
	CHECK(editor::IsRetiredDescriptorFree(RETIRE_COUNT, RETIRE_COUNT + FRAMES_IN_FLIGHT + 1, FRAMES_IN_FLIGHT));
	CHECK(editor::IsRetiredDescriptorFree(RETIRE_COUNT, RETIRE_COUNT + 1000, FRAMES_IN_FLIGHT));
}

TEST_CASE("the age of a retired descriptor follows the number of frames in flight")
{
	constexpr u32 THREE_FRAMES = 3;
	CHECK_FALSE(editor::IsRetiredDescriptorFree(RETIRE_COUNT, RETIRE_COUNT + FRAMES_IN_FLIGHT + 1, THREE_FRAMES));
	CHECK(editor::IsRetiredDescriptorFree(RETIRE_COUNT, RETIRE_COUNT + THREE_FRAMES + 1, THREE_FRAMES));
}

TEST_CASE("no retired descriptor is freed while the frames in flight can still read it")
{
	std::vector<FakeRetiredDescriptor> retired;
	AddRetired(retired, 1, RETIRE_COUNT);
	AddRetired(retired, 2, RETIRE_COUNT);

	// Both sets stay for as long as the submission count is within the frames in flight of the retire.
	for (u64 submitCount = RETIRE_COUNT; submitCount <= RETIRE_COUNT + FRAMES_IN_FLIGHT; ++submitCount)
	{
		const std::vector<u32> freedIds = FreeAndCollectIds(retired, submitCount, false);

		CHECK(freedIds.empty());
		CHECK(retired.size() == 2u);
	}
}

TEST_CASE("a flush frees the retired descriptors old enough and keeps the others in order")
{
	std::vector<FakeRetiredDescriptor> retired;
	AddRetired(retired, 1, RETIRE_COUNT - 2);
	AddRetired(retired, 2, RETIRE_COUNT + 1);
	AddRetired(retired, 3, RETIRE_COUNT - 1);
	AddRetired(retired, 4, RETIRE_COUNT + 2);
	AddRetired(retired, 5, RETIRE_COUNT);

	// At submission count 13 the sets retired at 8, 9 and 10 are free (13 is past 10, 11 and 12); the ones retired at 11 and
	// 12 are not (13 is not past 13 or 14), so they stay in their order with a freed set before each of them.
	const std::vector<u32> freedIds = FreeAndCollectIds(retired, RETIRE_COUNT + FRAMES_IN_FLIGHT + 1, false);

	REQUIRE(freedIds.size() == 3u);
	CHECK(freedIds[0] == 1);
	CHECK(freedIds[1] == 3);
	CHECK(freedIds[2] == 5);
	REQUIRE(retired.size() == 2u);
	CHECK(retired[0].m_Id == 2);
	CHECK(retired[0].m_SubmitCountWhenRetired == RETIRE_COUNT + 1);
	CHECK(retired[1].m_Id == 4);
	CHECK(retired[1].m_SubmitCountWhenRetired == RETIRE_COUNT + 2);
}

TEST_CASE("waiting for the device frees every retired descriptor whatever its age")
{
	std::vector<FakeRetiredDescriptor> retired;
	AddRetired(retired, 1, RETIRE_COUNT);
	AddRetired(retired, 2, RETIRE_COUNT + 5);

	const std::vector<u32> freedIds = FreeAndCollectIds(retired, RETIRE_COUNT, true);

	REQUIRE(freedIds.size() == 2u);
	CHECK(freedIds[0] == 1);
	CHECK(freedIds[1] == 2);
	CHECK(retired.empty());
}

TEST_CASE("freeing an empty retired list frees nothing")
{
	std::vector<FakeRetiredDescriptor> retired;

	const std::vector<u32> freedIds = FreeAndCollectIds(retired, RETIRE_COUNT, false);

	CHECK(freedIds.empty());
	CHECK(retired.empty());
}

TEST_CASE("more retired descriptors than the flush limit make the flush wait for the device")
{
	CHECK_FALSE(editor::ShouldWaitForRetiredDescriptors(0, false));
	CHECK_FALSE(editor::ShouldWaitForRetiredDescriptors(editor::RETIRED_DESCRIPTOR_FULL_FLUSH_LIMIT, false));
	CHECK(editor::ShouldWaitForRetiredDescriptors(editor::RETIRED_DESCRIPTOR_FULL_FLUSH_LIMIT + 1, false));
}

TEST_CASE("a full flush waits for the device even with few retired descriptors")
{
	CHECK(editor::ShouldWaitForRetiredDescriptors(0, true));
	CHECK(editor::ShouldWaitForRetiredDescriptors(1, true));
}
