// Source/Render/FrameSlots.h
// Frames in flight as plain numbers: how many slots a device keeps, which slot a frame uses. No SDL or Vulkan header, so the
// host-free tests check the rules. Device.h keeps the rows (FrameSlot).

#pragma once

#include "Core/BasicTypes.h"
#include "Core/MemoryContext.h"

namespace render
{
	// Most frame slots a device keeps; the core frame arenas have as many, so frame memory and GPU frames come round together.
	inline constexpr u32 FRAME_SLOT_COUNT = core::FRAMES_IN_FLIGHT;
	// Slots of a device created without a request: one frame, which EndFrame waits for.
	inline constexpr u32 DEFAULT_FRAME_SLOT_COUNT = 1;
	// Environment variable that sets the slot count of every device ("1" or "2"), like PRISMLAB_PLANNED_BARRIERS.
	inline constexpr const char* FRAME_SLOTS_ENVIRONMENT = "PRISMLAB_FRAME_SLOTS";

	// 0 (not asked) gives the default; anything above FRAME_SLOT_COUNT gives FRAME_SLOT_COUNT.
	inline u32 ClampFrameSlotCount(u32 requested)
	{
		if (requested == 0)
		{
			return DEFAULT_FRAME_SLOT_COUNT;
		}

		return requested < FRAME_SLOT_COUNT ? requested : FRAME_SLOT_COUNT;
	}

	// Rows queued in frame order wait for their frame to finish: the leading rows whose frame is at most `completedFrame` may go.
	// `rowFrames` never decreases (asserted where rows are queued), so the rows that may go are always a prefix.
	inline u32 CountFinishedRows(const u64* rowFrames, u32 rowCount, u64 completedFrame)
	{
		u32 count = 0;

		while (count < rowCount && rowFrames[count] <= completedFrame)
		{
			++count;
		}

		return count;
	}

	// RunDeferredDestroys with this frees every row (after vkDeviceWaitIdle).
	inline constexpr u64 EVERY_FRAME_FINISHED = ~0ull;

	// The slot of frame `frameNumber` (1 for the first frame).
	inline u32 GetFrameSlotIndex(u64 frameNumber, u32 slotCount)
	{
		return frameNumber == 0 ? 0 : static_cast<u32>((frameNumber - 1) % slotCount);
	}
} // namespace render
