// Source/Render/SampleCount.h
// Multisample anti-aliasing (MSAA) counts as plain numbers: which counts exist, which one a view gets on a device, and the
// value of a --msaa option.
//
// Layout:
//   - A set of counts is a bit mask in which a count's bit is the count itself (bit value 4 = 4 samples).
//   - That is the layout of VkSampleCountFlags, so the native Vulkan limits are used as they are.
//   - SDL GPU's per-count answers are put into the same shape (Capabilities::m_AttachmentSampleCounts).
//   - No SDL or Vulkan header, so the host-free tests check the rules.

#pragma once

#include "Core/BasicTypes.h"

namespace render
{
	// One sample per pixel: no multisampling. Every device and every texture supports it.
	inline constexpr u32 SINGLE_SAMPLE = 1;
	// The most samples a view may ask for (the highest count SDL GPU names, SDL_GPU_SAMPLECOUNT_8).
	inline constexpr u32 MAX_SAMPLE_COUNT = 8;
	// What a view the user looks at asks for when nothing else is said.
	//
	// Who asks:
	//   - The editor's viewports.
	//   - PrismLabRender keeps one sample unless --msaa asks, so its benchmarks stay comparable.
	//   - Libraries (Renderer, MaterialPreview) default to SINGLE_SAMPLE: tests and golden images stay exact unless they ask.
	//
	// Why 4:
	//   - Vulkan requires every device to support 4 samples for colour and depth targets.
	//   - Those are the required limits of framebufferColorSampleCounts and framebufferDepthSampleCounts.
	//   - So 4 is the most a view can ask for everywhere.
	inline constexpr u32 DEFAULT_VIEW_SAMPLE_COUNT = 4;

	// 1, 2, 4 or 8.
	inline bool IsValidSampleCount(u32 count)
	{
		const bool isPowerOfTwo = count != 0 && (count & (count - 1)) == 0;

		return isPowerOfTwo && count <= MAX_SAMPLE_COUNT;
	}

	// The largest count the device supports that is not above `requested` (`supportedCounts` as described at the top). One
	// sample is always possible, so a device without multisampling or a request of 0 or 1 gives 1; a request between two
	// counts (3) is taken as the lower one, and one above MAX_SAMPLE_COUNT as MAX_SAMPLE_COUNT.
	inline u32 ChooseSampleCount(u32 requested, u32 supportedCounts)
	{
		u32 chosen = SINGLE_SAMPLE;

		for (u32 count = SINGLE_SAMPLE * 2; count <= MAX_SAMPLE_COUNT && count <= requested; count *= 2)
		{
			chosen = (supportedCounts & count) != 0 ? count : chosen;
		}

		return chosen;
	}

	// The value of a --msaa option: "1", "2", "4" or "8" (digits only). False for anything else, which leaves `count`.
	inline bool ParseSampleCount(const char* text, u32& count)
	{
		if (text == nullptr || text[0] < '0' || text[0] > '9' || text[1] != 0)
		{
			return false;
		}

		const u32 parsed = static_cast<u32>(text[0] - '0');

		if (!IsValidSampleCount(parsed))
		{
			return false;
		}

		count = parsed;

		return true;
	}
} // namespace render
