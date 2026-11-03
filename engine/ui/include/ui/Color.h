// engine/ui/include/ui/Color.h
// Colours as float RGBA (0 to 1 per channel), the form every palette entry is written in, plus the packed form Dear ImGui's
// draw lists take (ImU32: R in the low byte, A in the high byte) and the few operations the canvas needs on either form.
#pragma once

#include <core/BasicTypes.h>

namespace ui
{
struct ColorRgba
{
    f32 m_Red = 0.0f;
    f32 m_Green = 0.0f;
    f32 m_Blue = 0.0f;
    f32 m_Alpha = 1.0f;

    bool operator==(const ColorRgba&) const = default;
};

constexpr ColorRgba COLOR_BLACK = { 0.0f, 0.0f, 0.0f, 1.0f };
constexpr ColorRgba COLOR_WHITE = { 1.0f, 1.0f, 1.0f, 1.0f };

constexpr u32 COLOR_CHANNEL_MAX = 255;
// Display gamma used to show linear material values on screen.
constexpr f32 DISPLAY_GAMMA = 2.2f;

constexpr u32 PackChannel(f32 channel)
{
    const f32 clamped = channel < 0.0f ? 0.0f : (channel > 1.0f ? 1.0f : channel);
    return static_cast<u32>(clamped * static_cast<f32>(COLOR_CHANNEL_MAX) + 0.5f);
}

// Float RGBA to the packed draw-list form.
constexpr u32 PackColor(const ColorRgba& color)
{
    return PackChannel(color.m_Red) | (PackChannel(color.m_Green) << 8) | (PackChannel(color.m_Blue) << 16) |
           (PackChannel(color.m_Alpha) << 24);
}

// Packed draw-list form back to float RGBA.
constexpr ColorRgba UnpackColor(u32 packed)
{
    constexpr f32 INVERSE_CHANNEL_MAX = 1.0f / static_cast<f32>(COLOR_CHANNEL_MAX);
    return { static_cast<f32>(packed & 0xffu) * INVERSE_CHANNEL_MAX,
             static_cast<f32>((packed >> 8) & 0xffu) * INVERSE_CHANNEL_MAX,
             static_cast<f32>((packed >> 16) & 0xffu) * INVERSE_CHANNEL_MAX,
             static_cast<f32>((packed >> 24) & 0xffu) * INVERSE_CHANNEL_MAX };
}

constexpr ColorRgba WithAlpha(const ColorRgba& color, f32 alpha)
{
    return { color.m_Red, color.m_Green, color.m_Blue, alpha };
}

// Alpha replaced on a packed colour (0 to 255).
constexpr u32 WithAlpha(u32 packed, u32 alpha)
{
    return (packed & 0x00ffffffu) | (alpha << 24);
}

constexpr u32 PACKED_BLACK = PackColor(COLOR_BLACK);
constexpr u32 PACKED_WHITE = PackColor(COLOR_WHITE);

// Blends two packed colours (t = 0 gives a, t = 1 gives b); alpha follows a.
u32 MixColors(u32 a, u32 b, f32 t);
// Scales rgb by `factor` (below 1 darkens, above 1 lightens, clamped).
u32 ScaleBrightness(u32 packed, f32 factor);
}  // namespace ui
