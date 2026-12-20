// Source/Editor/Tests/RetiredDescriptorAgeTests.cpp
// The age rule that frees the Vulkan UI host's retired panel descriptor sets by submission count
// (Editor/RetiredDescriptorAge.h), without a device.

#include "doctest/doctest.h"

#include "Editor/RetiredDescriptorAge.h"

namespace
{
	constexpr u32 FRAMES_IN_FLIGHT = 2;
	constexpr u64 RETIRE_COUNT = 10; // submissions made when the set was retired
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
