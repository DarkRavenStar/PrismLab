// Source/Render/ImageDecode.cpp

#include "ImageDecode.h"

#include <climits>

#include "Core/LibraryAllocators.h"

namespace
{
	// The allocator of the decode running on this thread (set by StbiAllocatorScope); stb_image's macros cannot carry a user pointer.
	thread_local core::LibraryAllocator* t_StbiAllocator = nullptr;

	core::Allocator CurrentStbiAllocator()
	{
		return t_StbiAllocator != nullptr ? t_StbiAllocator->m_Allocator : core::HeapAllocator();
	}

	void* StbiAllocate(size_t size)
	{
		return core::AllocateUnsized(CurrentStbiAllocator(), size);
	}

	void* StbiReallocate(void* memory, size_t newSize)
	{
		return core::ReallocateUnsized(CurrentStbiAllocator(), memory, newSize);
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
		{
			t_StbiAllocator = &m_Adaptor;
		}

		~StbiAllocatorScope()
		{
			t_StbiAllocator = m_Previous;
		}

		StbiAllocatorScope(const StbiAllocatorScope&) = delete;
		StbiAllocatorScope& operator=(const StbiAllocatorScope&) = delete;

		core::LibraryAllocator m_Adaptor;
		core::LibraryAllocator* m_Previous;
	};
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

		int w = 0;
		int h = 0;
		int channels = 0;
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
