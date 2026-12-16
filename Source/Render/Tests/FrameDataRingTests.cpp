// Source/Render/Tests/FrameDataRingTests.cpp
// The sizes of the frame-data ring (FrameDataRing.h): where a push starts, how far the ring grows for a push that does
// not fit, and when no ring can hold it.

#include "doctest/doctest.h"

#include "Render/FrameDataRing.h"

namespace
{
	constexpr u32 CAPACITY = 1024;
	constexpr u32 MAXIMUM_CAPACITY = 8 * CAPACITY;
	constexpr u64 ALIGNMENT = 256;
} // namespace

TEST_CASE("FrameDataOffsetIsRoundedUpToTheAlignment")
{
	CHECK(render::AlignFrameDataOffset(0, ALIGNMENT) == 0);
	CHECK(render::AlignFrameDataOffset(1, ALIGNMENT) == ALIGNMENT);
	CHECK(render::AlignFrameDataOffset(ALIGNMENT, ALIGNMENT) == ALIGNMENT);
	CHECK(render::AlignFrameDataOffset(ALIGNMENT + 1, ALIGNMENT) == 2 * ALIGNMENT);
	// Past 32 bits the offset does not wrap to the start of the ring.
	CHECK(render::AlignFrameDataOffset(0xffffffffull, ALIGNMENT) == 0x100000000ull);
}

TEST_CASE("FrameDataRingDoublesUntilThePushFits")
{
	CHECK(render::ComputeFrameDataCapacity(CAPACITY, CAPACITY, MAXIMUM_CAPACITY) == CAPACITY);
	CHECK(render::ComputeFrameDataCapacity(CAPACITY, CAPACITY + 1, MAXIMUM_CAPACITY) == 2 * CAPACITY);
	CHECK(render::ComputeFrameDataCapacity(CAPACITY, 2 * CAPACITY + 1, MAXIMUM_CAPACITY) == 4 * CAPACITY);
	CHECK(render::ComputeFrameDataCapacity(CAPACITY, MAXIMUM_CAPACITY, MAXIMUM_CAPACITY) == MAXIMUM_CAPACITY);
}

TEST_CASE("FrameDataRingStopsAtItsMaximumAndRefusesWhatCannotFit")
{
	// A maximum that no doubling lands on is still reached.
	constexpr u32 UNEVEN_MAXIMUM = 3 * CAPACITY;
	CHECK(render::ComputeFrameDataCapacity(CAPACITY, 2 * CAPACITY + 1, UNEVEN_MAXIMUM) == UNEVEN_MAXIMUM);
	CHECK(render::ComputeFrameDataCapacity(CAPACITY, UNEVEN_MAXIMUM + 1, UNEVEN_MAXIMUM) == 0);
	CHECK(render::ComputeFrameDataCapacity(CAPACITY, 0x100000000ull, MAXIMUM_CAPACITY) == 0);
	// Doubling past 32 bits stops at the maximum.
	CHECK(render::ComputeFrameDataCapacity(0x80000000u, 0x80000001ull, 0xffffffffu) == 0xffffffffu);
}
