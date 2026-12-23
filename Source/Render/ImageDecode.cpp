// Source/Render/ImageDecode.cpp

#include "ImageDecode.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>

#include "Core/LibraryAllocators.h"

namespace
{
	// The allocator of the decode running on this thread (set by StbiAllocatorScope); stb_image's macros cannot carry a user pointer.
	thread_local core::LibraryAllocator* t_StbiAllocator = nullptr;

	// The largest single block the decode running on this thread may ask for; a larger one fails as if memory ran out.
	thread_local u64 t_StbiLargestBlock = UINT64_MAX;

	core::Allocator CurrentStbiAllocator()
	{
		return t_StbiAllocator != nullptr ? t_StbiAllocator->m_Allocator : core::HeapAllocator();
	}

	void* StbiAllocate(size_t size)
	{
		return size <= t_StbiLargestBlock ? core::AllocateUnsized(CurrentStbiAllocator(), size) : nullptr;
	}

	void* StbiReallocate(void* memory, size_t newSize)
	{
		return newSize <= t_StbiLargestBlock ? core::ReallocateUnsized(CurrentStbiAllocator(), memory, newSize) : nullptr;
	}

	void StbiFree(void* memory)
	{
		core::FreeUnsized(CurrentStbiAllocator(), memory);
	}

	// Points the thread's stb_image allocator at `allocator` until the end of the scope.
	struct StbiAllocatorScope
	{
		explicit StbiAllocatorScope(core::Allocator allocator)
			: m_Adaptor{ .m_Allocator = allocator }
			, m_Previous(t_StbiAllocator)
			, m_PreviousLargestBlock(t_StbiLargestBlock)
		{
			t_StbiAllocator = &m_Adaptor;
		}

		~StbiAllocatorScope()
		{
			t_StbiAllocator = m_Previous;
			t_StbiLargestBlock = m_PreviousLargestBlock;
		}

		StbiAllocatorScope(const StbiAllocatorScope&) = delete;
		StbiAllocatorScope& operator=(const StbiAllocatorScope&) = delete;

		core::LibraryAllocator m_Adaptor;
		core::LibraryAllocator* m_Previous;
		u64 m_PreviousLargestBlock;
	};

	constexpr u64 LDR_SLACK_BYTES = u64{ 4 } << 20; // small pictures: a JPEG decode rounds both sides up to whole blocks
	constexpr u64 OUTPUT_BYTES_PER_PIXEL = 8; // RGBA at 16 bits a channel, which a decode may build whatever the file holds

	// stb_image grows its zlib buffer as long as a PNG's stream goes on, however small the picture: a file of 1 MB can fill 1 GB.
	// No block of an honest decode passes twice the picture's own bytes (the zlib buffer starts at that size and doubles when a
	// stream carries a few more) or twice the file (the compressed bytes are collected in a buffer that doubles).
	u64 LargestLdrBlock(u64 width, u64 height, u64 bytesPerPixel, u64 fileBytes)
	{
		const u64 pictureBytes = width * height * std::max(2 * bytesPerPixel, OUTPUT_BYTES_PER_PIXEL);

		return pictureBytes + 2 * height + 2 * fileBytes + LDR_SLACK_BYTES;
	}

	constexpr u8 PNG_SIGNATURE[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	constexpr u64 PNG_CHUNK_HEADER_BYTES = 8; // the length (big-endian), then the type
	constexpr u64 PNG_CHUNK_CHECKSUM_BYTES = 4;

	// stb_image reserves a PNG data chunk's stated length before it reads the chunk, so a few bytes could ask for gigabytes.
	// False when a chunk of a PNG, up to IEND, states more bytes than the file still holds; true for any other file.
	bool DoPNGChunksFitTheData(const u8* data, u64 size)
	{
		if (size < sizeof(PNG_SIGNATURE))
		{
			return true;
		}

		const bool isPNG = std::memcmp(data, PNG_SIGNATURE, sizeof(PNG_SIGNATURE)) == 0;
		u64 offset = sizeof(PNG_SIGNATURE);

		while (isPNG && offset + PNG_CHUNK_HEADER_BYTES <= size)
		{
			const u8* const header = data + offset;
			const u32 length = (u32{ header[0] } << 24) | (u32{ header[1] } << 16) | (u32{ header[2] } << 8) | u32{ header[3] };

			if (length > size - offset - PNG_CHUNK_HEADER_BYTES)
			{
				return false;
			}

			const bool isLast = std::memcmp(header + 4, "IEND", 4) == 0;
			offset = isLast ? size : offset + PNG_CHUNK_HEADER_BYTES + length + PNG_CHUNK_CHECKSUM_BYTES;
		}

		return true;
	}
} // namespace

#define STBI_MALLOC(size) StbiAllocate(size)
#define STBI_REALLOC(memory, newSize) StbiReallocate(memory, newSize)
#define STBI_FREE(memory) StbiFree(memory)
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_HDR
#define STBI_NO_STDIO
#define STBI_MAX_DIMENSIONS render::MAX_DECODED_IMAGE_SIDE
#include "stb/stb_image.h"

namespace render
{
	bool ReadImageSize(const u8* data, u64 size, u32& width, u32& height)
	{
		if (data == nullptr || size == 0 || size > INT_MAX) // stb_image takes the length as an int
		{
			return false;
		}
		int w = 0;
		int h = 0;
		int channels = 0;

		if (stbi_info_from_memory(data, static_cast<int>(size), &w, &h, &channels) == 0)
		{
			return false;
		}

		// stb_image takes a side of 0 (and a negative one) from a damaged .hdr header.
		if (w <= 0 || h <= 0)
		{
			return false;
		}

		width = static_cast<u32>(w);
		height = static_cast<u32>(h);

		return true;
	}

	void DestroyImageDecodeBuffers(core::Allocator allocator, ImageDecodeBuffers& buffers)
	{
		// stb_image allocations carry the size header installed by LibraryAllocators.
		core::FreeUnsized(allocator, buffers.m_Rgba.data());
		core::FreeUnsized(allocator, buffers.m_Rgb.data());
		buffers = {};
	}

	bool DecodeLdrImage(
		const u8* data,
		u64 size,
		u32& width,
		u32& height,
		ImageDecodeBuffers& buffers,
		core::Allocator allocator
	)
	{
		DestroyImageDecodeBuffers(allocator, buffers);
		StbiAllocatorScope scope(allocator);
		width = 0;
		height = 0;
		u32 headerWidth = 0;
		u32 headerHeight = 0;
		const bool isSizeRead = ReadImageSize(data, size, headerWidth, headerHeight);
		const bool isWithinLimit = isSizeRead && u64{ headerWidth } * headerHeight <= MAX_DECODED_IMAGE_PIXELS;

		if (!isWithinLimit)
		{
			return false;
		}

		const bool areChunksInTheFile = DoPNGChunksFitTheData(data, size);

		if (!areChunksInTheFile)
		{
			return false;
		}

		int w = 0;
		int h = 0;
		int channels = 0;

		if (stbi_info_from_memory(data, static_cast<int>(size), &w, &h, &channels) == 0)
		{
			return false;
		}

		const bool is16Bit = stbi_is_16_bit_from_memory(data, static_cast<int>(size)) != 0;
		const u64 bytesPerPixel = static_cast<u64>(channels) * (is16Bit ? 2 : 1);
		t_StbiLargestBlock = LargestLdrBlock(headerWidth, headerHeight, bytesPerPixel, size);
		u8* pixels = stbi_load_from_memory(data, static_cast<int>(size), &w, &h, &channels, DECODED_RGBA_CHANNELS);

		if (pixels == nullptr)
		{
			return false;
		}

		width = static_cast<u32>(w);
		height = static_cast<u32>(h);
		const size_t valueCount = static_cast<size_t>(w) * static_cast<size_t>(h) * DECODED_RGBA_CHANNELS;
		buffers.m_Rgba = { pixels, valueCount };

		return true;
	}

	bool DecodeHDRImage(
		const u8* data,
		u64 size,
		u32& width,
		u32& height,
		ImageDecodeBuffers& buffers,
		core::Allocator allocator
	)
	{
		DestroyImageDecodeBuffers(allocator, buffers);
		StbiAllocatorScope scope(allocator);
		width = 0;
		height = 0;
		u32 headerWidth = 0;
		u32 headerHeight = 0;
		const bool hasSize = ReadImageSize(data, size, headerWidth, headerHeight);
		const bool isWithinLimit = hasSize && u64{ headerWidth } * headerHeight <= MAX_DECODED_IMAGE_PIXELS;

		if (!isWithinLimit)
		{
			return false;
		}

		if (!stbi_is_hdr_from_memory(data, static_cast<int>(size)))
		{
			return false;
		}

		int w = 0;
		int h = 0;
		int channels = 0;
		f32* pixels = stbi_loadf_from_memory(data, static_cast<int>(size), &w, &h, &channels, DECODED_RGB_CHANNELS);

		if (pixels == nullptr)
		{
			return false;
		}

		width = static_cast<u32>(w);
		height = static_cast<u32>(h);
		const size_t valueCount = static_cast<size_t>(w) * static_cast<size_t>(h) * DECODED_RGB_CHANNELS;

		// Clamp in place: retained RGBE output needs no second pixel buffer.
		for (size_t i = 0; i < valueCount; ++i)
		{
			pixels[i] = SanitizeEnvironmentTexel(pixels[i]);
		}

		buffers.m_Rgb = { pixels, valueCount };

		return true;
	}

	bool DecodeLdrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<u8>& rgba, core::Allocator allocator)
	{
		ImageDecodeBuffers buffers;
		u32 decodedWidth = 0;
		u32 decodedHeight = 0;

		if (!DecodeLdrImage(data, size, decodedWidth, decodedHeight, buffers, allocator))
		{
			return false;
		}

		rgba.assign(buffers.m_Rgba.begin(), buffers.m_Rgba.end());
		width = decodedWidth;
		height = decodedHeight;
		DestroyImageDecodeBuffers(allocator, buffers);

		return true;
	}

	bool DecodeHDRImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb, core::Allocator allocator)
	{
		u32 headerWidth = 0;
		u32 headerHeight = 0;

		const bool hasSize = ReadImageSize(data, size, headerWidth, headerHeight);

		if (!hasSize || u64{ headerWidth } * headerHeight > MAX_DECODED_IMAGE_PIXELS)
		{
			return false;
		}

		StbiAllocatorScope scope(allocator);

		if (!stbi_is_hdr_from_memory(data, static_cast<int>(size)))
		{
			return false;
		}

		int w = 0;
		int h = 0;
		int channels = 0;
		f32* pixels = stbi_loadf_from_memory(data, static_cast<int>(size), &w, &h, &channels, 3);

		if (pixels == nullptr)
		{
			return false;
		}

		width = static_cast<u32>(w);
		height = static_cast<u32>(h);
		const size_t valueCount = static_cast<size_t>(w) * static_cast<size_t>(h) * 3;
		rgb.resize(valueCount);

		// RGBE exponents reach about 1e38, far past a half float: clamp like the EXR decode does
		for (size_t i = 0; i < valueCount; ++i)
		{
			rgb[i] = SanitizeEnvironmentTexel(pixels[i]);
		}

		stbi_image_free(pixels);

		return true;
	}
} // namespace render
