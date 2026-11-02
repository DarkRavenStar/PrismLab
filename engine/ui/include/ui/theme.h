// engine/ui/include/ui/theme.h
// Palette with semantic roles (panels ask for a meaning, never raw RGB), socket and category colours, fonts, ImGui style.
#pragma once

#include <core/types.h>
#include <ui/color.h>
#include <ui/graph_view.h>

struct ImFont;
struct ImGuiStyle;

namespace ui
{
// Role of a colour in the interface: panels ask for a meaning, never for raw RGB.
enum class UiColor : u8
{
    CANVAS_BG,
    CANVAS_DOT,
    CANVAS_DOT_MAJOR,
    PANEL_BG,
    TITLE_BG,
    POPUP_BG,
    FRAME_BG,
    FRAME_BG_HOVER,
    FRAME_BG_ACTIVE,
    BUTTON,
    BUTTON_HOVER,
    BORDER,
    NODE_BODY,
    NODE_BODY_DISABLED,
    NODE_BORDER,
    NODE_SHADOW,
    NODE_FIELD,  // inline value field inside a card
    TEXT,
    TEXT_DIM,
    ACCENT,
    ACCENT_HOVER,
    SELECTION,
    ACTIVE_NODE,
    STATUS_ERROR,
    STATUS_WARNING,
    STATUS_OK,
    OVERLAY_BG,  // minimap, zoom buttons, status pill
    COUNT,
};

u32 Color(UiColor role);
u32 SocketColor(SocketType type);
u32 CategoryColor(Category category);
// Frame hue by nesting level: violet, teal, amber.
u32 FrameHue(u8 level);
const char* SocketTypeName(SocketType type);
const char* CategoryName(Category category);

struct Fonts
{
    ImFont* m_Ui = nullptr;
    ImFont* m_UiBold = nullptr;
    ImFont* m_Mono = nullptr;
};

constexpr f32 FONT_SIZE_UI = 16.0f;

// Loads the bundled fonts (see FontSources); an entry that is missing falls back to the regular font, or to ImGui's default. Dear ImGui 1.93 bakes glyphs per size on demand, so any size passed to PushFont stays sharp.
// Call after ImGui::CreateContext and before the first frame.
void LoadFonts();

// Font file contents held by the caller (the memory must outlive the ImGui context). Empty entries use the fallback above.
struct FontSources
{
    const void* m_UiData = nullptr;
    i32 m_UiSize = 0;
    const void* m_BoldData = nullptr;
    i32 m_BoldSize = 0;
    const void* m_MonoData = nullptr;
    i32 m_MonoSize = 0;
};

// Same, with bundled fonts (thirdparty/fonts) read by the host, so every platform renders the same.
void LoadFonts(const FontSources& sources);
const Fonts& GetFonts();

// Fills an ImGuiStyle (geometry and colours) from the palette.
void ApplyStyle(ImGuiStyle& style);
}  // namespace ui
