// Source/Render/ImageDecodeEXR.cpp
// OpenEXR decoding on tinyexr (vendored, see ThirdParty/tinyexr/README.md); the one place that compiles it.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

#include "ImageDecode.h"

#include "Core/LibraryAllocators.h"
#include "Core/Log.h"

#define TINYEXR_USE_MINIZ 1
#define TINYEXR_USE_THREAD 0
#define TINYEXR_IMPLEMENTATION
#include "tinyexr/tinyexr.h"

namespace
{
	// The value of the header's `compression` attribute (OpenEXR's numbering, 0 NONE to 9 DWAB), -1 when it is not found. The
	// attribute is "compression", 0, "compression", 0, an int size of 1, one byte; tinyexr itself only says "Unknown compression type".
	i32 FindEXRCompression(const u8* data, u64 size)
	{
		constexpr char NEEDLE[] = "compression\0compression\0";
		constexpr size_t NEEDLE_LENGTH = sizeof NEEDLE - 1;
		constexpr size_t HEADER_SEARCH_LIMIT = 4096; // attributes come first in the file
		// past the attribute name, type name and size
		constexpr size_t VALUE_OFFSET = NEEDLE_LENGTH + sizeof(i32);

		const size_t limit = static_cast<size_t>(std::min<u64>(size, HEADER_SEARCH_LIMIT));

		for (size_t i = 0; i + VALUE_OFFSET < limit; ++i)
		{
			if (std::memcmp(data + i, NEEDLE, NEEDLE_LENGTH) == 0)
			{
				return data[i + VALUE_OFFSET];
			}
		}

		return -1;
	}

	const char* EXRCompressionName(i32 compression)
	{
		constexpr const char* NAMES[] = { "NONE", "RLE", "ZIPS", "ZIP", "PIZ",
			"PXR24", "B44", "B44A", "DWAA", "DWAB" };

		const i32 nameCount = static_cast<i32>(std::size(NAMES));
		const bool isKnown = compression >= 0 && compression < nameCount;

		return isKnown ? NAMES[compression] : "unknown";
	}
} // namespace

namespace render
{
	bool IsEXRWithinPixelLimit(const u8* data, u64 size)
	{
		EXRVersion version;

		if (data == nullptr || size == 0)
		{
			return false;
		}

		const int versionResult = ParseEXRVersionFromMemory(&version, data, static_cast<size_t>(size));

		if (versionResult != TINYEXR_SUCCESS)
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
			CORE_LOG_ERROR("render: EXR header not read: %s", error);
			FreeEXRErrorMessage(error);
			const i32 compression = FindEXRCompression(data, size);

			if (compression > TINYEXR_COMPRESSIONTYPE_PIZ)
			{
				CORE_LOG_ERROR
				(
					"render: the file is %s compressed; the vendored tinyexr reads NONE, RLE, ZIPS, ZIP and PIZ "
					"(Source/Render/Environments/ConvertEXR.py re-saves a file losslessly)",
					EXRCompressionName(compression)
				);
			}
		}

		constexpr i64 PIXEL_LIMIT = static_cast<i64>(MAX_DECODED_IMAGE_PIXELS);

		// Each side first, so the product cannot overflow.
		return isParsed &&
			width > 0 &&
			height > 0 &&
			width <= PIXEL_LIMIT &&
			height <= PIXEL_LIMIT &&
			width * height <= PIXEL_LIMIT;
	}

	static bool DecodeEXRPixels(const u8* data, u64 size, f32*& rgba, int& w, int& h)
	{
		const char* error = nullptr;

		// tinyexr limits each side only and allocates from the header's size.
		if (!IsEXRWithinPixelLimit(data, size))
		{
			CORE_LOG_ERROR("render: EXR refused: no readable header, or more pixels than a decode accepts");

			return false;
		}

		if (LoadEXRFromMemory(&rgba, &w, &h, data, static_cast<size_t>(size), &error) != TINYEXR_SUCCESS)
		{
			if (error != nullptr)
			{
				CORE_LOG_ERROR("render: EXR decode failed: %s", error);
				FreeEXRErrorMessage(error);
			}

			std::free(rgba);
			rgba = nullptr;

			return false;
		}

		return true;
	}

	static void SanitizeEXRPixels(const f32* rgba, std::span<f32> rgb)
	{
		const size_t pixelCount = rgb.size() / DECODED_RGB_CHANNELS;

		constexpr u32 RED_CHANNEL = 0;
		constexpr u32 GREEN_CHANNEL = 1;
		constexpr u32 BLUE_CHANNEL = 2;

		for (size_t i = 0; i < pixelCount; ++i)
		{
			f32* target = rgb.data() + i * DECODED_RGB_CHANNELS;
			const f32* source = rgba + i * DECODED_RGBA_CHANNELS;
			target[RED_CHANNEL] = SanitizeEnvironmentTexel(source[RED_CHANNEL]);
			target[GREEN_CHANNEL] = SanitizeEnvironmentTexel(source[GREEN_CHANNEL]);
			target[BLUE_CHANNEL] = SanitizeEnvironmentTexel(source[BLUE_CHANNEL]);
		}
	}

	bool DecodeEXRImage
	(
		const u8* data,
		u64 size,
		u32& width,
		u32& height,
		ImageDecodeBuffers& buffers,
		core::Allocator allocator
	)
	{
		DestroyImageDecodeBuffers(allocator, buffers);
		width = 0;
		height = 0;
		f32* rgba = nullptr;
		int w = 0;
		int h = 0;

		if (!DecodeEXRPixels(data, size, rgba, w, h))
		{
			return false;
		}

		const size_t valueCount = static_cast<size_t>(w) * static_cast<size_t>(h) * DECODED_RGB_CHANNELS;
		f32* rgb = static_cast<f32*>(core::AllocateUnsized(allocator, valueCount * sizeof(f32)));

		if (rgb == nullptr)
		{
			std::free(rgba);

			return false;
		}

		buffers.m_Rgb = { rgb, valueCount };
		SanitizeEXRPixels(rgba, buffers.m_Rgb);
		std::free(rgba);
		width = static_cast<u32>(w);
		height = static_cast<u32>(h);

		return true;
	}

	bool DecodeEXRImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb)
	{
		f32* rgba = nullptr;
		int w = 0;
		int h = 0;

		if (!DecodeEXRPixels(data, size, rgba, w, h))
		{
			return false;
		}

		width = static_cast<u32>(w);
		height = static_cast<u32>(h);
		const size_t valueCount = static_cast<size_t>(w) * static_cast<size_t>(h) * DECODED_RGB_CHANNELS;
		rgb.resize(valueCount);
		SanitizeEXRPixels(rgba, rgb);
		std::free(rgba);

		return true;
	}
} // namespace render
