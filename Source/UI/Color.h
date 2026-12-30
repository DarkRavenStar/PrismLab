// Source/UI/Color.h
// Colours as float RGBA (0 to 1 per channel), the form every palette entry is written in, plus the packed form Dear ImGui's
// draw lists take (ImU32: R in the low byte, A in the high byte) and the few operations the canvas needs on either form.

#pragma once

#include "Core/BasicTypes.h"

namespace ui
{
	struct ColorRGBA
	{
		f32 r = 0.0f;
		f32 g = 0.0f;
		f32 b = 0.0f;
		f32 a = 1.0f;

		bool operator==(const ColorRGBA&) const = default;
	};

	inline constexpr ColorRGBA COLOR_BLACK = { 0.0f, 0.0f, 0.0f, 1.0f };
	inline constexpr ColorRGBA COLOR_WHITE = { 1.0f, 1.0f, 1.0f, 1.0f };

	inline constexpr u32 COLOR_CHANNEL_MAX = 255;
	// Display gamma used to show linear material values on screen.
	inline constexpr f32 DISPLAY_GAMMA = 2.2f;

	// Clamps to [0, 1] and rounds to the nearest 8-bit channel value.
	constexpr u32 PackChannel(f32 channel)
	{
		const f32 clamped = channel < 0.0f ? 0.0f : (channel > 1.0f ? 1.0f : channel);

		return static_cast<u32>(clamped * static_cast<f32>(COLOR_CHANNEL_MAX) + 0.5f);
	}

	// Float RGBA to the packed draw-list form.
	constexpr u32 PackColor(const ColorRGBA& color)
	{
		const u32 packedR = PackChannel(color.r);
		const u32 packedG = PackChannel(color.g);
		const u32 packedB = PackChannel(color.b);
		const u32 packedA = PackChannel(color.a);

		return packedR | (packedG << 8) | (packedB << 16) | (packedA << 24);
	}

	// A linear colour of a material or a light as the screen shows it: display gamma on R, G and B, alpha unchanged.
	u32 PackDisplayColor(const ColorRGBA& linear);

	// Packed draw-list form back to float RGBA.
	constexpr ColorRGBA UnpackColor(u32 packed)
	{
		constexpr f32 INVERSE_CHANNEL_MAX = 1.0f / static_cast<f32>(COLOR_CHANNEL_MAX);

		return
		{
			static_cast<f32>(packed & 0xffu) * INVERSE_CHANNEL_MAX,
			static_cast<f32>((packed >> 8) & 0xffu) * INVERSE_CHANNEL_MAX,
			static_cast<f32>((packed >> 16) & 0xffu) * INVERSE_CHANNEL_MAX,
			static_cast<f32>((packed >> 24) & 0xffu) * INVERSE_CHANNEL_MAX,
		};
	}

	// Whether a colour widget needs Dear ImGui's HDR flag: without it a drag cuts an emission colour to 1. The flag also takes
	// the limits from hue and saturation, so a colour that does not need it goes without.
	constexpr bool HasChannelAboveOne(const ColorRGBA& color)
	{
		return color.r > 1.0f || color.g > 1.0f || color.b > 1.0f;
	}

	// The colour that a Dear ImGui colour widget wrote into `channels`. With the HDR flag its numbers have no limit at all: a
	// channel may be above 1, but not below 0.
	constexpr ColorRGBA PickedColor(const f32 (&channels)[3], f32 alpha)
	{
		return
		{
			.r = channels[0] > 0.0f ? channels[0] : 0.0f,
			.g = channels[1] > 0.0f ? channels[1] : 0.0f,
			.b = channels[2] > 0.0f ? channels[2] : 0.0f,
			.a = alpha,
		};
	}

	constexpr ColorRGBA WithAlpha(const ColorRGBA& color, f32 alpha)
	{
		return { color.r, color.g, color.b, alpha };
	}

	// Alpha replaced on a packed colour (0 to 255).
	constexpr u32 WithAlpha(u32 packed, u32 alpha)
	{
		return (packed & 0x00ffffffu) | (alpha << 24);
	}

	inline constexpr u32 PACKED_BLACK = PackColor(COLOR_BLACK);
	inline constexpr u32 PACKED_WHITE = PackColor(COLOR_WHITE);

	// Blends two packed colours (t = 0 gives a, t = 1 gives b); alpha follows a.
	u32 MixColors(u32 a, u32 b, f32 t);

	// Scales rgb by `factor` (below 1 darkens, above 1 lightens, clamped).
	u32 ScaleBrightness(u32 packed, f32 factor);
} // namespace ui
