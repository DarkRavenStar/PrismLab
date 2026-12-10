// Source/Render/ImageDecode.h
// Image decoding on stb_image (PNG, JPEG, Radiance .hdr), the one place that compiles it. Host-free.

#pragma once

#include <vector>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

namespace render
{
	// Largest width or height any decode accepts (stb_image's STBI_MAX_DIMENSIONS). 16384 is the largest 2D texture desktop GPUs
	// create (Vulkan maxImageDimension2D on current desktop drivers), so a bigger image could not be used anyway.
	inline constexpr u32 MAX_DECODED_IMAGE_SIDE = 16384;

	// Largest pixel count an 8-bit decode accepts: 8192 x 8192, 256 MiB of RGBA. Model textures decode in parallel, one job per
	// image, so without a cap a few hundred bytes of PNG header can ask for gigabytes at once.
	inline constexpr u64 MAX_DECODED_IMAGE_PIXELS = u64{ 8192 } * 8192;

	// Width and height from the header of a PNG, JPEG or Radiance .hdr file, without decoding the pixels; false when the bytes are
	// not one of them or a side exceeds MAX_DECODED_IMAGE_SIDE.
	bool ReadImageSize(const u8* data, u64 size, u32& width, u32& height);

	// stb_image has no per-call allocator, only compile-time macros, so each decode below points a thread-local at `allocator` for the
	// duration of the call (the decoder's scratch and pixel memory come from it; the result is copied out and freed before returning).
	// The allocator must be thread-safe when decodes run on several job threads (HeapAllocator is).
	// 8-bit RGBA from PNG or JPEG bytes; false when the bytes are not one of them or the image has more than
	// MAX_DECODED_IMAGE_PIXELS pixels (checked from the header, before any pixel memory is allocated).
	bool DecodeLdrImage
	(
		const u8* data,
		u64 size,
		u32& width,
		u32& height,
		std::vector<u8>& rgba,
		core::Allocator allocator
	);

	// Linear float RGB (3 floats per pixel, row 0 on top) from a Radiance .hdr file's bytes; false otherwise.
	bool DecodeHdrImage
	(
		const u8* data,
		u64 size,
		u32& width,
		u32& height,
		std::vector<f32>& rgb,
		core::Allocator allocator
	);

	// True when the bytes start with an OpenEXR header whose data window holds at most MAX_DECODED_IMAGE_PIXELS pixels.
	// Reads the header only.
	bool IsExrWithinPixelLimit(const u8* data, u64 size);

	// Linear float RGB from an OpenEXR file's bytes (scanline or tiled, ZIP/PIZ/RLE/none; half or float channels); false
	// otherwise, and for an image with more than MAX_DECODED_IMAGE_PIXELS pixels (checked from the header).
	bool DecodeExrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb);
} // namespace render
