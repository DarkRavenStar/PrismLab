// Source/Editor/FrameCapturePixels.h
// The pixels of a native Vulkan frame capture on their way to a picture file.
//
// What it does:
//   - The copy of the swapchain image holds four-byte pixels in the swapchain's byte order.
//   - On a turned display (Android) it holds the picture sideways.
//   - This turns them into the upright RGBA8 picture the frame sequence writer takes (FrameSequence.h).
//   - Pure functions, no Vulkan and no SDL, so the tests run without a window.
//
// Colour needs no conversion:
//   - An _SRGB swapchain format stores the encoded values (the hardware encodes on write).
//   - A _UNORM one gets them encoded by the shaders.
//   - So the bytes of the copy are what the display shows, as in the SDL path.

#pragma once

#include "Core/BasicTypes.h"
#include "Editor/PreRotation.h"

namespace editor
{
	// The byte order of one four-byte swapchain pixel in memory.
	enum class CapturedByteOrder : u8
	{
		BGRA, // B8G8R8A8: blue first (the usual desktop swapchain format)
		RGBA, // R8G8B8A8
	};

	inline constexpr u32 CAPTURED_BYTES_PER_PIXEL = 4;

	// A picture file has no transparency: the alpha of the capture (whatever the swapchain holds) is written as opaque.
	inline constexpr u8 CAPTURED_OPAQUE_ALPHA = 0xFF;

	// Writes the upright picture of `source` (tightly packed `swapchainSize` pixels of `order`, turned by `rotation`) to
	// `destination` as RGBA bytes with CAPTURED_OPAQUE_ALPHA, `destinationPitch` bytes per row, and returns the
	// picture's size (`swapchainSize` with the axes swapped on a quarter turn). `destination` holds that many rows of
	// `destinationPitch` bytes.
	PixelSize ConvertCapturedPixels
	(
		const u8* source,
		PixelSize swapchainSize,
		CapturedByteOrder order,
		SurfaceRotation rotation,
		u8* destination,
		u32 destinationPitch
	);
} // namespace editor
