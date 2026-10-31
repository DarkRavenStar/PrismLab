// src/ui/theme.h
// Dark editor theme: palette as hex values and ApplyTheme, which fills an ImGuiStyle (geometry and colours).
#pragma once

#include "kit/base/types.h"

struct ImGuiStyle;

namespace prismlab::ui
{
    // 0xRRGGBB values. Three neutral steps separate layers; one accent (blue) marks interactive focus.
constexpr u32 COLOR_CANVAS = 0x141417;
constexpr u32 COLOR_PANEL = 0x1c1c20;
constexpr u32 COLOR_FRAME = 0x2a2a30;
constexpr u32 COLOR_BORDER = 0x34343b;
constexpr u32 COLOR_TEXT = 0xe6e6ea;
constexpr u32 COLOR_TEXT_DISABLED = 0x8a8a94;
constexpr u32 COLOR_ACCENT = 0x3d8bfd;
constexpr u32 COLOR_ACCENT_HOVER = 0x5a9dff;
constexpr u32 COLOR_DATA_TEAL = 0x3fd1a6;

void ApplyTheme(ImGuiStyle& style);
}  // namespace prismlab::ui
