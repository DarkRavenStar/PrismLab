// Source/Editor/Tests/FrameCapturePixelsTests.cpp
// The pixels of a native Vulkan frame capture (Editor/FrameCapturePixels.h): the byte order is swapped to RGBA, the alpha is
// made opaque, a turned display is turned back upright (checked against the forward turn written out here), and the output
// pitch is honoured.

#include <cstddef>
#include <vector>

#include "doctest/doctest.h"

#include "Editor/FrameCapturePixels.h"

namespace
{
	// The sides differ, so a swapped axis shows.
	constexpr editor::PixelSize PICTURE_SIZE =
	{
		.m_Width = 5,
		.m_Height = 3,
	};

	// A byte that no pixel value of the tests can equal: it marks row padding that must stay untouched.
	constexpr u8 PADDING_MARK = 0xA5;
	constexpr u32 EXTRA_PITCH_BYTES = 8;
	constexpr u8 TRANSPARENT_ALPHA = 0x10;

	constexpr editor::SurfaceRotation ROTATIONS[] =
	{
		editor::SurfaceRotation::NONE,
		editor::SurfaceRotation::CLOCKWISE_90,
		editor::SurfaceRotation::CLOCKWISE_180,
		editor::SurfaceRotation::CLOCKWISE_270,
	};

	// The four bytes of the swapchain pixel (x, y), all different from each other and from every other pixel's first byte.
	void PixelBytes(u32 x, u32 y, u8 (&bytes)[4])
	{
		bytes[0] = static_cast<u8>(x * 10 + 1);
		bytes[1] = static_cast<u8>(y * 10 + 2);
		bytes[2] = static_cast<u8>(x * 10 + y + 3);
		bytes[3] = TRANSPARENT_ALPHA;
	}

	std::vector<u8> MakeSwapchainPicture(editor::PixelSize size)
	{
		std::vector<u8> bytes(static_cast<size_t>(size.m_Width) * size.m_Height * editor::CAPTURED_BYTES_PER_PIXEL);

		for (u32 y = 0; y < size.m_Height; ++y)
		{
			for (u32 x = 0; x < size.m_Width; ++x)
			{
				u8 pixel[4];
				PixelBytes(x, y, pixel);
				const size_t offset = (static_cast<size_t>(y) * size.m_Width + x) * editor::CAPTURED_BYTES_PER_PIXEL;

				for (u32 channel = 0; channel < editor::CAPTURED_BYTES_PER_PIXEL; ++channel)
				{
					bytes[offset + channel] = pixel[channel];
				}
			}
		}

		return bytes;
	}

	// Where the upright picture's pixel (x, y) of a `display`-sized picture lands in the swapchain image after the content
	// is turned `rotation` clockwise: the forward rule, (x, y) -> (H - 1 - y, x) for a quarter turn.
	editor::Pixel SwapchainPixelOfUpright(editor::Pixel upright, editor::PixelSize display, editor::SurfaceRotation rotation)
	{
		switch (rotation)
		{
			case editor::SurfaceRotation::CLOCKWISE_90: return { .x = display.m_Height - 1u - upright.y, .y = upright.x };

			case editor::SurfaceRotation::CLOCKWISE_180:
				return { .x = display.m_Width - 1u - upright.x, .y = display.m_Height - 1u - upright.y };

			case editor::SurfaceRotation::CLOCKWISE_270: return { .x = upright.y, .y = display.m_Width - 1u - upright.x };

			case editor::SurfaceRotation::NONE: break;
		}

		return upright;
	}
} // namespace

TEST_CASE("ConvertCapturedPixelsSwapsBlueGreenRedToRedGreenBlue")
{
	const std::vector<u8> source = MakeSwapchainPicture(PICTURE_SIZE);
	const u32 pitch = PICTURE_SIZE.m_Width * editor::CAPTURED_BYTES_PER_PIXEL;
	std::vector<u8> output(static_cast<size_t>(pitch) * PICTURE_SIZE.m_Height);

	const editor::PixelSize size = editor::ConvertCapturedPixels
	(
		source.data(),
		PICTURE_SIZE,
		editor::CapturedByteOrder::BGRA,
		editor::SurfaceRotation::NONE,
		output.data(),
		pitch
	);

	CHECK(size.m_Width == PICTURE_SIZE.m_Width);
	CHECK(size.m_Height == PICTURE_SIZE.m_Height);

	for (u32 y = 0; y < PICTURE_SIZE.m_Height; ++y)
	{
		for (u32 x = 0; x < PICTURE_SIZE.m_Width; ++x)
		{
			u8 pixel[4];
			PixelBytes(x, y, pixel);
			const u8* result = output.data() + static_cast<size_t>(y) * pitch + static_cast<size_t>(x) * 4u;

			CHECK(result[0] == pixel[2]); // the BGRA pixel's third byte is red
			CHECK(result[1] == pixel[1]);
			CHECK(result[2] == pixel[0]);
			CHECK(result[3] == editor::CAPTURED_OPAQUE_ALPHA);
		}
	}
}

TEST_CASE("ConvertCapturedPixelsKeepsRedGreenBlueOrderAndMakesAlphaOpaque")
{
	const std::vector<u8> source = MakeSwapchainPicture(PICTURE_SIZE);
	const u32 pitch = PICTURE_SIZE.m_Width * editor::CAPTURED_BYTES_PER_PIXEL;
	std::vector<u8> output(static_cast<size_t>(pitch) * PICTURE_SIZE.m_Height);

	editor::ConvertCapturedPixels
	(
		source.data(),
		PICTURE_SIZE,
		editor::CapturedByteOrder::RGBA,
		editor::SurfaceRotation::NONE,
		output.data(),
		pitch
	);

	for (size_t pixel = 0; pixel < output.size() / 4u; ++pixel)
	{
		CHECK(output[pixel * 4u + 0] == source[pixel * 4u + 0]);
		CHECK(output[pixel * 4u + 1] == source[pixel * 4u + 1]);
		CHECK(output[pixel * 4u + 2] == source[pixel * 4u + 2]);
		CHECK(output[pixel * 4u + 3] == editor::CAPTURED_OPAQUE_ALPHA);
	}
}

TEST_CASE("ConvertCapturedPixelsHonoursTheOutputPitch")
{
	const std::vector<u8> source = MakeSwapchainPicture(PICTURE_SIZE);
	const u32 pitch = PICTURE_SIZE.m_Width * editor::CAPTURED_BYTES_PER_PIXEL + EXTRA_PITCH_BYTES;
	std::vector<u8> output(static_cast<size_t>(pitch) * PICTURE_SIZE.m_Height, PADDING_MARK);

	editor::ConvertCapturedPixels
	(
		source.data(),
		PICTURE_SIZE,
		editor::CapturedByteOrder::RGBA,
		editor::SurfaceRotation::NONE,
		output.data(),
		pitch
	);

	for (u32 y = 0; y < PICTURE_SIZE.m_Height; ++y)
	{
		const u8* row = output.data() + static_cast<size_t>(y) * pitch;
		const u32 usedBytes = PICTURE_SIZE.m_Width * editor::CAPTURED_BYTES_PER_PIXEL;

		for (u32 byte = 0; byte < usedBytes; ++byte)
		{
			const bool isAlpha = byte % editor::CAPTURED_BYTES_PER_PIXEL == editor::CAPTURED_BYTES_PER_PIXEL - 1;
			const u8 expected = isAlpha ? editor::CAPTURED_OPAQUE_ALPHA : source[static_cast<size_t>(y) * usedBytes + byte];
			CHECK(row[byte] == expected);
		}

		for (u32 padding = usedBytes; padding < pitch; ++padding)
		{
			CHECK(row[padding] == PADDING_MARK);
		}
	}
}

TEST_CASE("ConvertCapturedPixelsTurnsATurnedDisplayBackUpright")
{
	for (const editor::SurfaceRotation rotation : ROTATIONS)
	{
		// the swapchain image of a turned display has the picture's sides swapped
		const editor::PixelSize swapchain = editor::SwapchainSizeOfDisplay(PICTURE_SIZE, rotation);
		const std::vector<u8> source = MakeSwapchainPicture(swapchain);
		const u32 pitch = PICTURE_SIZE.m_Width * editor::CAPTURED_BYTES_PER_PIXEL;
		std::vector<u8> output(static_cast<size_t>(pitch) * PICTURE_SIZE.m_Height);

		const editor::PixelSize size = editor::ConvertCapturedPixels
		(
			source.data(),
			swapchain,
			editor::CapturedByteOrder::RGBA,
			rotation,
			output.data(),
			pitch
		);

		REQUIRE(size.m_Width == PICTURE_SIZE.m_Width);
		REQUIRE(size.m_Height == PICTURE_SIZE.m_Height);

		for (u32 y = 0; y < PICTURE_SIZE.m_Height; ++y)
		{
			for (u32 x = 0; x < PICTURE_SIZE.m_Width; ++x)
			{
				const editor::Pixel from = SwapchainPixelOfUpright({ .x = x, .y = y }, PICTURE_SIZE, rotation);
				u8 expected[4];
				PixelBytes(from.x, from.y, expected);
				const u8* result = output.data() + static_cast<size_t>(y) * pitch + static_cast<size_t>(x) * 4u;

				CHECK(result[0] == expected[0]);
				CHECK(result[1] == expected[1]);
				CHECK(result[2] == expected[2]);
			}
		}
	}
}
