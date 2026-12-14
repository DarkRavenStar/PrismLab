// Source/Core/SRGBConversion.h
// The sRGB transfer function for 8-bit channels, shared by the two mip filters (BuildImageMipChain in ModelAsset.h and
// BuildMipChain in TextureCompression.h), so both average colour in linear light and round it the same way.

#pragma once

#include <array>

#include "Core/BasicTypes.h"

namespace core
{
	inline constexpr u32 SRGB_DECODE_TABLE_SIZE = 256; // one entry per 8-bit value

	// The linear value (0..1) of every sRGB-encoded 8-bit value.
	const std::array<f32, SRGB_DECODE_TABLE_SIZE>& SRGBDecodeTable();

	// The sRGB-encoded 8-bit value of a linear value; input outside 0..1 is clamped.
	u8 LinearToSRGB8(f32 linear);
} // namespace core
