// Source/Render/Vulkan/VulkanRangeChecks.h
// Small pure range rules of the Vulkan backend, header-only so a host-free test can pin them without a GPU: the elapsed ticks
// of two timestamps (only the low timestampValidBits bits of a timestamp are defined) and the vertex slots one bind call may
// write.

#pragma once

#include <algorithm>

#include "Core/BasicTypes.h"

namespace render::vulkan
{
	// Valid bits of a timestamp that need no mask (VkQueueFamilyProperties::timestampValidBits is 36 to 64).
	inline constexpr u32 TIMESTAMP_FULL_BITS = 64;

	// The ticks between two timestamps of a queue with `validBits` valid low bits: the difference modulo 2^validBits, so one wrap
	// of the counter between the two still gives the true elapsed time. The undefined upper bits never take part.
	constexpr u64 ElapsedTimestampTicks(u64 begin, u64 end, u32 validBits)
	{
		const u64 mask = validBits >= TIMESTAMP_FULL_BITS ? ~u64{ 0 } : (u64{ 1 } << validBits) - 1;

		return ((end & mask) - (begin & mask)) & mask;
	}

	// How many of `count` vertex buffers a bind call starting at `firstSlot` may take when the device has `slotCount` slots:
	// 0 when it starts past the last slot or asks for none, else the count cut at the last slot.
	constexpr u32 BoundVertexSlotCount(u32 firstSlot, u32 count, u32 slotCount)
	{
		return firstSlot >= slotCount ? 0u : std::min(count, slotCount - firstSlot);
	}

	// Whether a layout change recorded for a texture slot still belongs to the texture that is in the slot now. A slot is reused
	// with a new generation (and often the driver hands the new image the same handle value as the destroyed one), so the image
	// alone does not prove it: both the image and the generation of the texture must match what was recorded.
	template <typename ImageHandle>
	constexpr bool IsRecordedLayoutOfTexture
	(
		ImageHandle recordedImage,
		u32 recordedGeneration,
		ImageHandle currentImage,
		u32 currentGeneration
	)
	{
		return recordedImage == currentImage && recordedGeneration == currentGeneration;
	}
} // namespace render::vulkan
