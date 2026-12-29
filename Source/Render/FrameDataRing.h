// Source/Render/FrameDataRing.h
// The sizes of the native Vulkan backend's frame-data ring.
//
// How it works:
//   - The ring is the buffer that uniform pushes are written into, one after another, from its start in every frame.
//   - When a push does not fit, the backend moves to a larger ring and keeps it, so a frame that fits takes no new memory.
//   - A ring that cannot grow is replaced by a fresh one of the same size.
//
// Host-free, tested without a GPU.

#pragma once

#include <algorithm>

#include "Core/Assert.h"
#include "Core/BasicTypes.h"

namespace render
{
	// Where a push starts after `usedBytes`: rounded up to `alignment`, a power of two.
	inline u64 AlignFrameDataOffset(u64 usedBytes, u64 alignment)
	{
		CORE_ASSERT(alignment != 0 && (alignment & (alignment - 1)) == 0);

		return (usedBytes + alignment - 1) & ~(alignment - 1);
	}

	// The size a ring of `capacity` bytes grows to so that it holds `requiredBytes`: doubled until it does, and no larger
	// than `maximumCapacity`. 0 when not even that holds them.
	inline u32 ComputeFrameDataCapacity(u32 capacity, u64 requiredBytes, u32 maximumCapacity)
	{
		if (requiredBytes > maximumCapacity)
		{
			return 0;
		}

		u64 grown = std::max<u64>(capacity, 1);

		while (grown < requiredBytes)
		{
			grown *= 2;
		}

		return static_cast<u32>(std::min<u64>(grown, maximumCapacity));
	}
} // namespace render
