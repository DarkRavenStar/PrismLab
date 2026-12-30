// Source/Editor/FrameCapturePixels.cpp
// See FrameCapturePixels.h.

#include "Editor/FrameCapturePixels.h"

namespace
{
	// Byte positions of the colour channels inside one four-byte swapchain pixel.
	struct ChannelOffsets
	{
		u32 m_Red;
		u32 m_Green;
		u32 m_Blue;
	};

	constexpr ChannelOffsets OFFSETS_OF_BGRA =
	{
		.m_Red = 2,
		.m_Green = 1,
		.m_Blue = 0,
	};

	constexpr ChannelOffsets OFFSETS_OF_RGBA =
	{
		.m_Red = 0,
		.m_Green = 1,
		.m_Blue = 2,
	};

	// Output channel order: always R, G, B, A.
	constexpr u32 OUTPUT_RED = 0;
	constexpr u32 OUTPUT_GREEN = 1;
	constexpr u32 OUTPUT_BLUE = 2;
	constexpr u32 OUTPUT_ALPHA = 3;

	void WriteOutputPixel(const u8* sourcePixel, const ChannelOffsets& offsets, u8* destinationPixel)
	{
		destinationPixel[OUTPUT_RED] = sourcePixel[offsets.m_Red];
		destinationPixel[OUTPUT_GREEN] = sourcePixel[offsets.m_Green];
		destinationPixel[OUTPUT_BLUE] = sourcePixel[offsets.m_Blue];
		destinationPixel[OUTPUT_ALPHA] = editor::CAPTURED_OPAQUE_ALPHA;
	}
} // namespace

namespace editor
{
	PixelSize ConvertCapturedPixels
	(
		const u8* source,
		PixelSize swapchainSize,
		CapturedByteOrder order,
		SurfaceRotation rotation,
		u8* destination,
		u32 destinationPitch
	)
	{
		// SwapchainSizeOfDisplay also gives the display size of a swapchain: a quarter turn swaps the axes in either
		// direction.
		const PixelSize display = SwapchainSizeOfDisplay(swapchainSize, rotation);
		const ChannelOffsets& offsets = order == CapturedByteOrder::BGRA ? OFFSETS_OF_BGRA : OFFSETS_OF_RGBA;
		const size_t sourcePitch = static_cast<size_t>(swapchainSize.m_Width) * CAPTURED_BYTES_PER_PIXEL;
		const bool isTurned = NeedsPreRotation(rotation);

		for (u32 v = 0; v < swapchainSize.m_Height; ++v)
		{
			const u8* sourceRow = source + static_cast<size_t>(v) * sourcePitch;

			for (u32 u = 0; u < swapchainSize.m_Width; ++u)
			{
				const Pixel shown =
					isTurned
						? DisplayPixelOfSwapchainPixel({ .x = u, .y = v }, display, rotation)
						: Pixel{ .x = u, .y = v };

				u8* destinationPixel = destination + static_cast<size_t>(shown.y) * destinationPitch +
					static_cast<size_t>(shown.x) * CAPTURED_BYTES_PER_PIXEL;

				WriteOutputPixel(sourceRow + static_cast<size_t>(u) * CAPTURED_BYTES_PER_PIXEL, offsets, destinationPixel);
			}
		}

		return display;
	}
} // namespace editor
