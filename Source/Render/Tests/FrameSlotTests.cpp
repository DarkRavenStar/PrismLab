// Source/Render/Tests/FrameSlotTests.cpp
// Frame slot counts and which slot a frame uses (FrameSlots.h).
#include <array>

#include "doctest/doctest.h"

#include "Render/FrameSlots.h"

static_assert(render::FRAME_SLOT_COUNT == core::FRAMES_IN_FLIGHT);

TEST_CASE("frame slot counts are clamped")
{
	CHECK(render::ClampFrameSlotCount(0) == render::DEFAULT_FRAME_SLOT_COUNT);
	CHECK(render::ClampFrameSlotCount(1) == 1);
	CHECK(render::ClampFrameSlotCount(2) == 2);
	CHECK(render::ClampFrameSlotCount(3) == render::FRAME_SLOT_COUNT);
}

TEST_CASE("frame numbers select slots")
{
	constexpr std::array<u32, 5> TWO_SLOTS = { 0, 1, 0, 1, 0 };

	for (u64 frame = 1; frame <= TWO_SLOTS.size(); ++frame)
	{
		CHECK(render::GetFrameSlotIndex(frame, 2) == TWO_SLOTS[frame - 1]);
		CHECK(render::GetFrameSlotIndex(frame, 1) == 0);
	}

	CHECK(render::GetFrameSlotIndex(0, 2) == 0);
}

TEST_CASE("finished deferred rows form a prefix")
{
	constexpr std::array<u64, 4> ROW_FRAMES = { 1, 1, 2, 3 };
	constexpr u32 ROW_COUNT = static_cast<u32>(ROW_FRAMES.size());
	CHECK(render::CountFinishedRows(ROW_FRAMES.data(), ROW_COUNT, 0) == 0);
	CHECK(render::CountFinishedRows(ROW_FRAMES.data(), ROW_COUNT, 1) == 2);
	CHECK(render::CountFinishedRows(ROW_FRAMES.data(), ROW_COUNT, 2) == 3);
	CHECK(render::CountFinishedRows(ROW_FRAMES.data(), ROW_COUNT, 3) == 4);
	CHECK
	(
		render::CountFinishedRows(ROW_FRAMES.data(), ROW_COUNT, render::EVERY_FRAME_FINISHED) == 4
	);

	CHECK(render::CountFinishedRows(nullptr, 0, 0) == 0);
}
