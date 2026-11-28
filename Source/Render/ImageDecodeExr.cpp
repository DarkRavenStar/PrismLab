// Source/Render/ImageDecodeExr.cpp
// OpenEXR decoding on tinyexr (vendored, see thirdparty/tinyexr/README.md); the one place that compiles it.
#include <cstdio>
#include <cstdlib>

#include "ImageDecode.h"

#define TINYEXR_USE_MINIZ 1
#define TINYEXR_USE_THREAD 0
#define TINYEXR_IMPLEMENTATION
#include "tinyexr/tinyexr.h"

namespace render
{
	bool IsExrWithinPixelLimit(const u8* data, u64 size)
	{
		EXRVersion version;
		if (data == nullptr || size == 0 ||
			ParseEXRVersionFromMemory(&version, data, static_cast<size_t>(size)) != TINYEXR_SUCCESS)
		{
			return false;
		}

		EXRHeader header;
		InitEXRHeader(&header);
		const char* error = nullptr;
		const bool isParsed =
			ParseEXRHeaderFromMemory(&header, &version, data, static_cast<size_t>(size), &error) == TINYEXR_SUCCESS;
		// In 64 bits: the corners are 32-bit, so a side can be larger than an int holds.
		const i64 width = i64{ header.data_window.max_x } - header.data_window.min_x + 1;
		const i64 height = i64{ header.data_window.max_y } - header.data_window.min_y + 1;
		FreeEXRHeader(&header);
		if (error != nullptr)
		{
			std::fprintf(stderr, "render: EXR header not read: %s\n", error);
			FreeEXRErrorMessage(error);
		}
		constexpr i64 PIXEL_LIMIT = static_cast<i64>(MAX_DECODED_IMAGE_PIXELS);
		// Each side first, so the product cannot overflow.
		return isParsed && width > 0 && height > 0 && width <= PIXEL_LIMIT && height <= PIXEL_LIMIT &&
			width * height <= PIXEL_LIMIT;
	}

	bool DecodeExrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb)
	{
		float* rgba = nullptr;
		int w = 0;
		int h = 0;
		const char* error = nullptr;
		// tinyexr limits each side only and allocates from the header's size.
		if (!IsExrWithinPixelLimit(data, size))
		{
			std::fprintf(stderr, "render: EXR refused: no readable header, or more pixels than a decode accepts\n");
			return false;
		}
		if (LoadEXRFromMemory(&rgba, &w, &h, data, static_cast<size_t>(size), &error) != TINYEXR_SUCCESS)
		{
			if (error != nullptr)
			{
				std::fprintf(stderr, "render: EXR decode failed: %s\n", error);
				FreeEXRErrorMessage(error);
			}
			return false;
		}
		width = static_cast<u32>(w);
		height = static_cast<u32>(h);
		const size_t pixelCount = static_cast<size_t>(w) * static_cast<size_t>(h);
		rgb.resize(pixelCount * 3);
		for (size_t i = 0; i < pixelCount; ++i)
		{
			rgb[i * 3 + 0] = rgba[i * 4 + 0];
			rgb[i * 3 + 1] = rgba[i * 4 + 1];
			rgb[i * 3 + 2] = rgba[i * 4 + 2];
		}
		std::free(rgba);
		return true;
	}
}  // namespace render
