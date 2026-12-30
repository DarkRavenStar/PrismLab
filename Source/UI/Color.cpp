// Source/UI/Color.cpp
// Operations on packed colours (see Color.h).

#include "UI/Color.h"

#include <algorithm>
#include <cmath>

namespace ui
{
	u32 PackDisplayColor(const ColorRGBA& linear)
	{
		const auto encode = [](f32 channel)
		{
			return std::pow(std::clamp(channel, 0.0f, 1.0f), 1.0f / DISPLAY_GAMMA);
		};

		return PackColor
		(
			{
				.r = encode(linear.r),
				.g = encode(linear.g),
				.b = encode(linear.b),
				.a = linear.a,
			}
		);
	}

	u32 MixColors(u32 a, u32 b, f32 t)
	{
		u32 result = a & 0xff000000u;

		for (u32 shift = 0; shift < 24; shift += 8)
		{
			const f32 channelA = static_cast<f32>((a >> shift) & 0xffu);
			const f32 channelB = static_cast<f32>((b >> shift) & 0xffu);
			result |= static_cast<u32>(channelA + (channelB - channelA) * t + 0.5f) << shift;
		}

		return result;
	}

	u32 ScaleBrightness(u32 packed, f32 factor)
	{
		u32 out = packed & 0xff000000u;

		for (u32 shift = 0; shift < 24; shift += 8)
		{
			const f32 channel = static_cast<f32>((packed >> shift) & 0xffu) * factor;
			out |= static_cast<u32>(std::clamp(channel, 0.0f, 255.0f) + 0.5f) << shift;
		}

		return out;
	}
}  // namespace ui
