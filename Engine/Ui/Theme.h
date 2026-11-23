// Engine/Ui/Theme.h
// Palette with semantic roles (panels ask for a meaning, never raw RGB), socket and category colours, fonts, ImGui style.
#pragma once

#include "Core/BasicTypes.h"
#include "Ui/Color.h"
#include "Ui/GraphView.h"

struct ImFont;
struct ImGuiStyle;

namespace ui
{
// Role of a colour in the interface: panels ask for a meaning, never for raw RGB.
enum class ColorRole : u8
{
    CANVAS_BACKGROUND,
    CANVAS_DOT,
    CANVAS_DOT_MAJOR,
    PANEL_BACKGROUND,
    TITLE_BACKGROUND,
    POPUP_BACKGROUND,
    WIDGET_BACKGROUND,
    WIDGET_BACKGROUND_HOVERED,
    WIDGET_BACKGROUND_ACTIVE,
    BUTTON,
    BUTTON_HOVERED,
    BORDER,
    NODE_BODY,
    NODE_BODY_DISABLED,
    NODE_BORDER,
    NODE_SHADOW,
    NODE_FIELD,  // inline value field inside a card
    TEXT,
    TEXT_DIMMED,
    ACCENT,
    ACCENT_HOVERED,
    SELECTION,
    ACTIVE_NODE,
    STATUS_ERROR,
    STATUS_WARNING,
    STATUS_OK,
    OVERLAY_BACKGROUND,  // minimap, zoom buttons, status pill
    STRING_COUNT,
};

u32 ThemeColor(ColorRole role);
u32 SocketColor(SocketType type);
u32 NodeCategoryColor(NodeCategory category);
// Frame hue by nesting level: violet, teal, amber.
u32 FrameColor(u8 level);
const char* SocketTypeName(SocketType type);
const char* NodeCategoryName(NodeCategory category);

struct MsdfTextBackend;

struct Fonts
{
    ImFont* m_Regular = nullptr;
    ImFont* m_Bold = nullptr;
    ImFont* m_Monospace = nullptr;
    // Optional crisp-at-any-zoom text for the node canvas (Ui/MsdfCanvasText.h): one backend per font above, set by the host when its
    // renderer can run the MSDF shader. Null = the canvas draws that font with ImGui's bitmap glyphs.
    const MsdfTextBackend* m_MsdfRegular = nullptr;
    const MsdfTextBackend* m_MsdfBold = nullptr;
    const MsdfTextBackend* m_MsdfMonospace = nullptr;
};

// What one UI instance owns beyond Dear ImGui's own context: its fonts. Plain data, so a test or a second window holds its own;
// the application creates one next to its ImGui context and makes it current (SetCurrentContext), as ImGui does with its context.
struct Context
{
    Fonts m_Fonts;
};

// The context the calls without a `Context&` parameter use; never null. Until SetCurrentContext is called it is a built-in one.
Context& GetCurrentContext();
// Makes `context` current; nullptr goes back to the built-in one. The caller keeps `context` alive while it is current.
void SetCurrentContext(Context* context);

constexpr f32 UI_FONT_SIZE = 16.0f;

// Loads the bundled fonts (see FontSources); an entry that is missing falls back to the regular font, or to ImGui's default. Dear ImGui 1.93 bakes glyphs per size on demand, so any size passed to PushFont stays sharp.
// Call after ImGui::CreateContext and before the first frame.
void LoadFonts();

// Font file contents held by the caller (the memory must outlive the ImGui context). Empty entries use the fallback above.
struct FontSources
{
    const void* m_RegularData = nullptr;
    i32 m_RegularSize = 0;
    const void* m_BoldData = nullptr;
    i32 m_BoldSize = 0;
    const void* m_MonospaceData = nullptr;
    i32 m_MonospaceSize = 0;
};

// Same, with bundled fonts (thirdparty/fonts) read by the host, so every platform renders the same.
void LoadFonts(const FontSources& sources);  // into the current context
void LoadFonts(Context& context, const FontSources& sources);
const Fonts& GetFonts();  // of the current context
const Fonts& GetFonts(Context& context);
// Gives the canvas MSDF text backends (Ui/MsdfCanvasText.h) for the regular, bold and monospace font; nullptr keeps ImGui's bitmap glyphs for that font.
void SetMsdfText(const MsdfTextBackend* regular, const MsdfTextBackend* bold, const MsdfTextBackend* monospace);  // current context
void SetMsdfText(Context& context, const MsdfTextBackend* regular, const MsdfTextBackend* bold, const MsdfTextBackend* monospace);

// Fills an ImGuiStyle (geometry and colours) from the palette.
void ApplyStyle(ImGuiStyle& style);
}  // namespace ui
