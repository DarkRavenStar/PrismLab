// Source/Core/SrgbConversion.cpp
#include "Core/SrgbConversion.h"

#include <algorithm>
#include <cmath>

namespace
{
	constexpr u32 SRGB_ENCODE_TABLE_SIZE = 4096; // linear -> sRGB lookup resolution
	constexpr f32 SRGB_CHANNEL_MAX = 255.0f;

	f32 SrgbToLinear(f32 encoded)
	{
		return encoded <= 0.04045f ? encoded / 12.92f : std::pow((encoded + 0.055f) / 1.055f, 2.4f);
	}

	f32 LinearToSrgb(f32 linear)
	{
		return linear <= 0.0031308f ? linear * 12.92f
									: 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
	}
} // namespace

namespace core
{
	const std::array<f32, SRGB_DECODE_TABLE_SIZE>& SrgbDecodeTable()
	{
		static const std::array<f32, SRGB_DECODE_TABLE_SIZE> table = []
		{
			std::array<f32, SRGB_DECODE_TABLE_SIZE> values = {};

			for (u32 i = 0; i < values.size(); ++i)
			{
				values[i] = SrgbToLinear(static_cast<f32>(i) / SRGB_CHANNEL_MAX);
			}

			return values;
		}();

		return table;
	}

	u8 LinearToSrgb8(f32 linear)
	{
		static const std::array<u8, SRGB_ENCODE_TABLE_SIZE + 1> table = []
		{
			std::array<u8, SRGB_ENCODE_TABLE_SIZE + 1> values = {};

			for (u32 i = 0; i < values.size(); ++i)
			{
				const f32 encoded =
					LinearToSrgb(static_cast<f32>(i) / static_cast<f32>(SRGB_ENCODE_TABLE_SIZE));

				values[i] =
					static_cast<u8>(std::lround(std::clamp(encoded, 0.0f, 1.0f) * SRGB_CHANNEL_MAX)
					);
			}

			return values;
		}();

		const f32 clamped = std::clamp(linear, 0.0f, 1.0f);

		return table[static_cast<size_t>
		(
			std::lround(clamped * static_cast<f32>(SRGB_ENCODE_TABLE_SIZE))
		)];
	}
} // namespace core
