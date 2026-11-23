// Engine/Ui/Theme.cpp
// Palette, semantic colour lookup, fonts and ImGui style. Neutral greys, data-type colours and node category
// header colours.
#include "Ui/Theme.h"

#include <algorithm>
#include <cstdio>

#include "imgui.h"

namespace
{
using namespace ui;

constexpr ColorRgba PALETTE[static_cast<u32>(ColorRole::STRING_COUNT)] = {
    { 0.078f, 0.078f, 0.09f, 1.0f },  // CANVAS_BG
    { 0.18f, 0.18f, 0.208f, 1.0f },  // CANVAS_DOT
    { 0.231f, 0.231f, 0.267f, 1.0f },  // CANVAS_DOT_MAJOR
    { 0.11f, 0.11f, 0.125f, 1.0f },  // PANEL_BG
    { 0.094f, 0.094f, 0.106f, 1.0f },  // TITLE_BG
    { 0.137f, 0.137f, 0.157f, 0.98f },  // POPUP_BG
    { 0.165f, 0.165f, 0.188f, 1.0f },  // FRAME_BG
    { 0.2f, 0.2f, 0.227f, 1.0f },  // FRAME_BG_HOVER
    { 0.231f, 0.231f, 0.267f, 1.0f },  // FRAME_BG_ACTIVE
    { 0.173f, 0.173f, 0.2f, 1.0f },  // BUTTON
    { 0.216f, 0.216f, 0.247f, 1.0f },  // BUTTON_HOVER
    { 0.204f, 0.204f, 0.231f, 1.0f },  // BORDER
    { 0.149f, 0.149f, 0.169f, 0.961f },  // NODE_BODY
    { 0.122f, 0.122f, 0.137f, 0.784f },  // NODE_BODY_DISABLED
    { 0.227f, 0.227f, 0.259f, 1.0f },  // NODE_BORDER
    { 0.0f, 0.0f, 0.0f, 0.353f },  // NODE_SHADOW
    { 0.102f, 0.102f, 0.118f, 1.0f },  // NODE_FIELD
    { 0.902f, 0.902f, 0.918f, 1.0f },  // TEXT
    { 0.604f, 0.604f, 0.643f, 1.0f },  // TEXT_DIM
    { 0.239f, 0.545f, 0.992f, 1.0f },  // ACCENT
    { 0.353f, 0.616f, 1.0f, 1.0f },  // ACCENT_HOVER
    { 1.0f, 1.0f, 1.0f, 1.0f },  // SELECTION
    { 0.929f, 0.62f, 0.361f, 1.0f },  // ACTIVE_NODE
    { 1.0f, 0.42f, 0.42f, 1.0f },  // STATUS_ERROR
    { 1.0f, 0.761f, 0.278f, 1.0f },  // STATUS_WARNING
    { 0.22f, 0.851f, 0.663f, 1.0f },  // STATUS_OK
    { 0.125f, 0.125f, 0.141f, 0.922f },  // OVERLAY_BG
};

constexpr ColorRgba SOCKET_COLORS[static_cast<u32>(SocketType::STRING_COUNT)] = {
    { 0.631f, 0.631f, 0.631f, 1.0f },  // FLOAT
    { 0.388f, 0.388f, 0.78f, 1.0f },  // VECTOR
    { 0.78f, 0.78f, 0.161f, 1.0f },  // COLOR
    { 0.349f, 0.549f, 0.361f, 1.0f },  // INT
    { 0.8f, 0.651f, 0.839f, 1.0f },  // BOOL
    { 0.388f, 0.78f, 0.388f, 1.0f },  // SHADER
    { 0.392f, 0.71f, 0.965f, 1.0f },  // TEXTURE
    { 0.506f, 0.78f, 0.518f, 1.0f },  // MASK
    { 0.439f, 0.698f, 1.0f, 1.0f },  // STRING
    { 1.0f, 0.42f, 0.42f, 1.0f },  // UNKNOWN
};

constexpr ColorRgba CATEGORY_COLORS[static_cast<u32>(NodeCategory::STRING_COUNT)] = {
    { 0.541f, 0.184f, 0.271f, 1.0f },  // OUTPUT
    { 0.184f, 0.373f, 0.561f, 1.0f },  // INPUT
    { 0.702f, 0.329f, 0.102f, 1.0f },  // TEXTURE
    { 0.431f, 0.29f, 0.651f, 1.0f },  // COLOR
    { 0.247f, 0.247f, 0.659f, 1.0f },  // VECTOR
    { 0.18f, 0.541f, 0.243f, 1.0f },  // SHADER
    { 0.373f, 0.478f, 0.165f, 1.0f },  // UTILITY
    { 0.424f, 0.412f, 0.435f, 1.0f },  // LAYOUT
};

constexpr u32 FRAME_COLOR_COUNT = 3;
constexpr ColorRgba FRAME_COLORS[FRAME_COLOR_COUNT] = { { 0.561f, 0.42f, 0.839f, 1.0f },
                                                        { 0.184f, 0.71f, 0.627f, 1.0f },
                                                        { 0.878f, 0.647f, 0.227f, 1.0f } };

constexpr const char* SOCKET_TYPE_NAMES[static_cast<u32>(SocketType::STRING_COUNT)] = {
    "Float", "Vector", "Color", "Int", "Bool", "Shader", "Texture", "Mask", "String", "Unknown",
};

constexpr const char* CATEGORY_NAMES[static_cast<u32>(NodeCategory::STRING_COUNT)] = {
    "Output", "Input", "Texture", "Color", "Vector", "Shader", "Utility", "Layout",
};

Context g_BuiltInContext;
Context* g_CurrentContext = nullptr;  // nullptr: g_BuiltInContext

ImVec4 ToImVec4(ColorRole role)
{
    return ImGui::ColorConvertU32ToFloat4(ThemeColor(role));
}

ImVec4 ToImVec4(ColorRole role, f32 alpha)
{
    ImVec4 color = ToImVec4(role);
    color.w = alpha;
    return color;
}

// Font from memory owned by the caller, or nullptr when `data` is empty.
ImFont* AddFontFromMemory(const void* data, i32 size)
{
    if (!data || size <= 0)
    {
        return nullptr;
    }
    ImFontConfig config;
    config.FontDataOwnedByAtlas = false;
    return ImGui::GetIO().Fonts->AddFontFromMemoryTTF(const_cast<void*>(data), size, 0.0f, &config);
}
}  // namespace

namespace ui
{
u32 ThemeColor(ColorRole role)
{
    return PackColor(PALETTE[static_cast<u32>(role)]);
}

u32 SocketColor(SocketType type)
{
    return PackColor(SOCKET_COLORS[static_cast<u32>(type)]);
}

u32 NodeCategoryColor(NodeCategory category)
{
    return PackColor(CATEGORY_COLORS[static_cast<u32>(category)]);
}

u32 FrameColor(u8 level)
{
    return PackColor(FRAME_COLORS[level % FRAME_COLOR_COUNT]);
}

const char* SocketTypeName(SocketType type)
{
    return SOCKET_TYPE_NAMES[static_cast<u32>(type)];
}

const char* NodeCategoryName(NodeCategory category)
{
    return CATEGORY_NAMES[static_cast<u32>(category)];
}

void LoadFonts()
{
    LoadFonts(FontSources{});
}

Context& GetCurrentContext()
{
    return g_CurrentContext ? *g_CurrentContext : g_BuiltInContext;
}

void SetCurrentContext(Context* context)
{
    g_CurrentContext = context;
}

void LoadFonts(const FontSources& sources)
{
    LoadFonts(GetCurrentContext(), sources);
}

void LoadFonts(Context& context, const FontSources& sources)
{
    ImGuiIO& io = ImGui::GetIO();
    ImFont* regular = AddFontFromMemory(sources.m_RegularData, sources.m_RegularSize);
    if (!regular)
    {
        regular = io.Fonts->AddFontDefault();
    }
    ImFont* bold = AddFontFromMemory(sources.m_BoldData, sources.m_BoldSize);
    ImFont* monospace = AddFontFromMemory(sources.m_MonospaceData, sources.m_MonospaceSize);
    io.FontDefault = regular;
    context.m_Fonts.m_Regular = regular;
    context.m_Fonts.m_Bold = bold ? bold : regular;
    context.m_Fonts.m_Monospace = monospace ? monospace : regular;
}

const Fonts& GetFonts()
{
    return GetFonts(GetCurrentContext());
}

const Fonts& GetFonts(Context& context)
{
    if (!context.m_Fonts.m_Regular)
    {
        ImFont* font = ImGui::GetFont();
        context.m_Fonts.m_Regular = font;
        context.m_Fonts.m_Bold = font;
        context.m_Fonts.m_Monospace = font;
    }
    return context.m_Fonts;
}

void SetMsdfText(const MsdfTextBackend* regular, const MsdfTextBackend* bold, const MsdfTextBackend* monospace)
{
    SetMsdfText(GetCurrentContext(), regular, bold, monospace);
}

void SetMsdfText(Context& context, const MsdfTextBackend* regular, const MsdfTextBackend* bold, const MsdfTextBackend* monospace)
{
    context.m_Fonts.m_MsdfRegular = regular;
    context.m_Fonts.m_MsdfBold = bold;
    context.m_Fonts.m_MsdfMonospace = monospace;
}

void ApplyStyle(ImGuiStyle& style)
{
    style.FontSizeBase = UI_FONT_SIZE;
    style.WindowRounding = 6.0f;
    style.ChildRounding = 6.0f;
    style.FrameRounding = 5.0f;
    style.PopupRounding = 8.0f;
    style.ScrollbarRounding = 8.0f;
    style.GrabRounding = 5.0f;
    style.TabRounding = 5.0f;
    style.WindowPadding = ImVec2(10.0f, 10.0f);
    style.FramePadding = ImVec2(8.0f, 5.0f);
    style.ItemSpacing = ImVec2(8.0f, 6.0f);
    style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
    style.IndentSpacing = 14.0f;
    style.ScrollbarSize = 11.0f;
    style.GrabMinSize = 10.0f;
    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;
    style.TabBorderSize = 0.0f;
    style.TabBarBorderSize = 1.0f;
    style.WindowTitleAlign = ImVec2(0.0f, 0.5f);
    style.SeparatorTextBorderSize = 1.0f;
    style.DockingSeparatorSize = 2.0f;

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_Text] = ToImVec4(ColorRole::TEXT);
    colors[ImGuiCol_TextDisabled] = ToImVec4(ColorRole::TEXT_DIMMED);
    colors[ImGuiCol_WindowBg] = ToImVec4(ColorRole::PANEL_BACKGROUND);
    colors[ImGuiCol_ChildBg] = ToImVec4(ColorRole::PANEL_BACKGROUND, 0.0f);
    colors[ImGuiCol_PopupBg] = ToImVec4(ColorRole::POPUP_BACKGROUND);
    colors[ImGuiCol_Border] = ToImVec4(ColorRole::BORDER);
    colors[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_FrameBg] = ToImVec4(ColorRole::WIDGET_BACKGROUND);
    colors[ImGuiCol_FrameBgHovered] = ToImVec4(ColorRole::WIDGET_BACKGROUND_HOVERED);
    colors[ImGuiCol_FrameBgActive] = ToImVec4(ColorRole::WIDGET_BACKGROUND_ACTIVE);
    colors[ImGuiCol_TitleBg] = ToImVec4(ColorRole::TITLE_BACKGROUND);
    colors[ImGuiCol_TitleBgActive] = ToImVec4(ColorRole::TITLE_BACKGROUND);
    colors[ImGuiCol_TitleBgCollapsed] = ToImVec4(ColorRole::TITLE_BACKGROUND);
    colors[ImGuiCol_MenuBarBg] = ToImVec4(ColorRole::TITLE_BACKGROUND);
    colors[ImGuiCol_ScrollbarBg] = ToImVec4(ColorRole::PANEL_BACKGROUND, 0.0f);
    colors[ImGuiCol_ScrollbarGrab] = ToImVec4(ColorRole::NODE_BORDER);
    colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.29f, 0.29f, 0.33f, 1.0f);
    colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.35f, 0.35f, 0.40f, 1.0f);
    colors[ImGuiCol_CheckMark] = ToImVec4(ColorRole::ACCENT);
    colors[ImGuiCol_SliderGrab] = ToImVec4(ColorRole::ACCENT);
    colors[ImGuiCol_SliderGrabActive] = ToImVec4(ColorRole::ACCENT_HOVERED);
    colors[ImGuiCol_Button] = ToImVec4(ColorRole::BUTTON);
    colors[ImGuiCol_ButtonHovered] = ToImVec4(ColorRole::BUTTON_HOVERED);
    colors[ImGuiCol_ButtonActive] = ToImVec4(ColorRole::ACCENT, 0.85f);
    colors[ImGuiCol_Header] = ToImVec4(ColorRole::BUTTON);
    colors[ImGuiCol_HeaderHovered] = ToImVec4(ColorRole::BUTTON_HOVERED);
    colors[ImGuiCol_HeaderActive] = ToImVec4(ColorRole::ACCENT, 0.55f);
    colors[ImGuiCol_Separator] = ToImVec4(ColorRole::BORDER);
    colors[ImGuiCol_SeparatorHovered] = ToImVec4(ColorRole::ACCENT, 0.7f);
    colors[ImGuiCol_SeparatorActive] = ToImVec4(ColorRole::ACCENT);
    colors[ImGuiCol_ResizeGrip] = ToImVec4(ColorRole::ACCENT, 0.0f);
    colors[ImGuiCol_ResizeGripHovered] = ToImVec4(ColorRole::ACCENT, 0.5f);
    colors[ImGuiCol_ResizeGripActive] = ToImVec4(ColorRole::ACCENT, 0.8f);
    colors[ImGuiCol_Tab] = ToImVec4(ColorRole::TITLE_BACKGROUND);
    colors[ImGuiCol_TabHovered] = ToImVec4(ColorRole::WIDGET_BACKGROUND_HOVERED);
    colors[ImGuiCol_TabSelected] = ToImVec4(ColorRole::PANEL_BACKGROUND);
    colors[ImGuiCol_TabSelectedOverline] = ToImVec4(ColorRole::ACCENT);
    colors[ImGuiCol_TabDimmed] = ToImVec4(ColorRole::TITLE_BACKGROUND);
    colors[ImGuiCol_TabDimmedSelected] = ToImVec4(ColorRole::PANEL_BACKGROUND);
    colors[ImGuiCol_TabDimmedSelectedOverline] = ToImVec4(ColorRole::TEXT_DIMMED, 0.5f);
    colors[ImGuiCol_DockingPreview] = ToImVec4(ColorRole::ACCENT, 0.45f);
    colors[ImGuiCol_DockingEmptyBg] = ToImVec4(ColorRole::CANVAS_BACKGROUND);
    colors[ImGuiCol_PlotLines] = ToImVec4(ColorRole::STATUS_OK);
    colors[ImGuiCol_PlotHistogram] = ToImVec4(ColorRole::ACCENT);
    colors[ImGuiCol_TableHeaderBg] = ToImVec4(ColorRole::TITLE_BACKGROUND);
    colors[ImGuiCol_TableBorderStrong] = ToImVec4(ColorRole::BORDER);
    colors[ImGuiCol_TableBorderLight] = ToImVec4(ColorRole::WIDGET_BACKGROUND);
    colors[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_TableRowBgAlt] = ImVec4(1.0f, 1.0f, 1.0f, 0.025f);
    colors[ImGuiCol_TextSelectedBg] = ToImVec4(ColorRole::ACCENT, 0.35f);
    colors[ImGuiCol_NavCursor] = ToImVec4(ColorRole::ACCENT);
    colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.5f);
}
}  // namespace ui
