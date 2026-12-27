// Source/Render/ImageDecode.h
// Image decoding on stb_image (PNG, JPEG, Radiance .hdr), the one place that compiles it. Host-free.

#pragma once

#include <span>
#include <vector>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"

namespace render
{
	inline constexpr u32 DECODED_RGBA_CHANNELS = 4;
	inline constexpr u32 DECODED_RGB_CHANNELS = 3;

	// Owns decoder output through the supplied allocator. The views contain no allocator state.
	// Do not copy ownership; destroy with the allocator used to decode. The allocator must outlive these buffers.
	struct ImageDecodeBuffers
	{
		std::span<u8> m_Rgba;
		std::span<f32> m_Rgb;
	};

	void DestroyImageDecodeBuffers(core::Allocator allocator, ImageDecodeBuffers& buffers);

	// Replaces both buffers, releasing previous output first. Failure leaves both views empty and dimensions zero.
	// PNG/JPEG and Radiance output retain the decoder's allocation directly, without copying the pixels.
	[[nodiscard]] bool DecodeLdrImage
	(
		const u8* data,
		u64 size,
		u32& width,
		u32& height,
		ImageDecodeBuffers& buffers,
		core::Allocator allocator
	);

	[[nodiscard]] bool DecodeHDRImage
	(
		const u8* data,
		u64 size,
		u32& width,
		u32& height,
		ImageDecodeBuffers& buffers,
		core::Allocator allocator
	);

	// tinyexr's internal allocations still use its own heap; the final RGB buffer uses the supplied allocator.
	[[nodiscard]] bool DecodeEXRImage
	(
		const u8* data,
		u64 size,
		u32& width,
		u32& height,
		ImageDecodeBuffers& buffers,
		core::Allocator allocator
	);

	// Largest width or height any decode accepts (stb_image's STBI_MAX_DIMENSIONS). 16384 is the largest 2D texture desktop GPUs
	// create (Vulkan maxImageDimension2D on current desktop drivers), so a bigger image could not be used anyway.
	inline constexpr u32 MAX_DECODED_IMAGE_SIDE = 16384;

	// Largest pixel count a decode accepts: 8192 x 8192 (256 MiB of RGBA8, 768 MiB of float RGB). Model textures decode in
	// parallel, one job per image, so without a cap a few hundred bytes of PNG header can ask for gigabytes at once.
	inline constexpr u64 MAX_DECODED_IMAGE_PIXELS = u64{ 8192 } * 8192;

	// Largest image file that is read into memory: the largest image as uncompressed float RGBA, 16 bytes a pixel (1 GiB).
	inline constexpr u64 MAX_IMAGE_FILE_BYTES = MAX_DECODED_IMAGE_PIXELS * 16;

	// Width and height from the header of a PNG, JPEG or Radiance .hdr file, without decoding the pixels; false when the bytes are
	// not one of them, a side is 0 or a side exceeds MAX_DECODED_IMAGE_SIDE.
	bool ReadImageSize(const u8* data, u64 size, u32& width, u32& height);

	// stb_image has no per-call allocator, only compile-time macros, so each decode below points a thread-local at `allocator` for the
	// duration of the call (the decoder's scratch and pixel memory come from it; the result is copied out and freed before returning).
	// The allocator must be thread-safe when decodes run on several job threads (HeapAllocator is).
	// 8-bit RGBA from PNG or JPEG bytes; false when the bytes are not one of them or the image has more than
	// MAX_DECODED_IMAGE_PIXELS pixels (checked from the header, before any pixel memory is allocated).
	bool DecodeLdrImage(const u8* data, u64 size, u32& width, u32& height, std::vector<u8>& rgba, core::Allocator allocator);

	// Linear float RGB (3 floats per pixel, row 0 on top) from a Radiance .hdr file's bytes, each value passed through
	// SanitizeEnvironmentTexel (defined below); false for invalid images or ones with more than MAX_DECODED_IMAGE_PIXELS pixels.
	bool DecodeHDRImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb, core::Allocator allocator);

	// Largest radiance an environment texel keeps: the largest finite half-float. A larger value (or an infinity) would turn
	// the tone-mapped sampling in IBL.cpp (pixel / (1 + pixel)) and the spherical-harmonics projection into NaN.
	inline constexpr f32 MAX_ENVIRONMENT_TEXEL = 65504.0f;

	// An environment texel made safe for filtering: NaN and negative values become 0, large ones and infinity are clamped to
	// MAX_ENVIRONMENT_TEXEL.
	inline f32 SanitizeEnvironmentTexel(f32 value)
	{
		// NaN fails every comparison, so the first test catches it together with the negative values
		if (!(value > 0.0f))
		{
			return 0.0f;
		}

		return value < MAX_ENVIRONMENT_TEXEL ? value : MAX_ENVIRONMENT_TEXEL;
	}

	// True when the bytes start with an OpenEXR header whose data window holds at most MAX_DECODED_IMAGE_PIXELS pixels.
	// Reads the header only.
	bool IsEXRWithinPixelLimit(const u8* data, u64 size);

	// Linear float RGB from an OpenEXR file's bytes (scanline or tiled, ZIP/PIZ/RLE/none; half or float channels); false
	// otherwise, and for an image with more than MAX_DECODED_IMAGE_PIXELS pixels (checked from the header).
	bool DecodeEXRImage(const u8* data, u64 size, u32& width, u32& height, std::vector<f32>& rgb);
} // namespace render
