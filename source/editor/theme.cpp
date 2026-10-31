// src/ui/theme.cpp
// Dark theme: rounded panels, one blue accent.
#include "ui/theme.h"

#include "imgui.h"

namespace prismlab::ui
{
namespace
{
        // 0xRRGGBB plus alpha -> the ImVec4 that ImGuiStyle::Colors wants.
ImVec4 Hex(u32 rgb, f32 alpha = 1.0f)
{
    return ImVec4(
        static_cast<f32>((rgb >> 16) & 0xff) / 255.0f,
        static_cast<f32>((rgb >> 8) & 0xff) / 255.0f,
        static_cast<f32>(rgb & 0xff) / 255.0f,
        alpha
    );
}
}  // namespace

void ApplyTheme(ImGuiStyle& style)
{
    style.WindowRounding = 8.0f;
    style.ChildRounding = 8.0f;
    style.FrameRounding = 6.0f;
    style.PopupRounding = 8.0f;
    style.ScrollbarRounding = 8.0f;
    style.GrabRounding = 6.0f;
    style.TabRounding = 6.0f;
    style.WindowPadding = ImVec2(10.0f, 10.0f);
    style.FramePadding = ImVec2(8.0f, 5.0f);
    style.ItemSpacing = ImVec2(8.0f, 6.0f);
    style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
    style.IndentSpacing = 14.0f;
    style.ScrollbarSize = 12.0f;
    style.GrabMinSize = 10.0f;
    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;
    style.TabBorderSize = 0.0f;
    style.WindowTitleAlign = ImVec2(0.0f, 0.5f);
    style.SeparatorTextBorderSize = 1.0f;

    ImVec4* c = style.Colors;
    c[ImGuiCol_Text] = Hex(COLOR_TEXT);
    c[ImGuiCol_TextDisabled] = Hex(COLOR_TEXT_DISABLED);
    c[ImGuiCol_WindowBg] = Hex(COLOR_PANEL);
    c[ImGuiCol_ChildBg] = Hex(COLOR_PANEL, 0.0f);
    c[ImGuiCol_PopupBg] = Hex(0x232328, 0.98f);
    c[ImGuiCol_Border] = Hex(COLOR_BORDER);
    c[ImGuiCol_BorderShadow] = Hex(0x000000, 0.0f);
    c[ImGuiCol_FrameBg] = Hex(COLOR_FRAME);
    c[ImGuiCol_FrameBgHovered] = Hex(0x33333a);
    c[ImGuiCol_FrameBgActive] = Hex(0x3b3b44);
    c[ImGuiCol_TitleBg] = Hex(0x18181b);
    c[ImGuiCol_TitleBgActive] = Hex(0x18181b);
    c[ImGuiCol_TitleBgCollapsed] = Hex(0x18181b);
    c[ImGuiCol_MenuBarBg] = Hex(0x18181b);
    c[ImGuiCol_ScrollbarBg] = Hex(COLOR_PANEL, 0.0f);
    c[ImGuiCol_ScrollbarGrab] = Hex(0x3a3a42);
    c[ImGuiCol_ScrollbarGrabHovered] = Hex(0x4a4a54);
    c[ImGuiCol_ScrollbarGrabActive] = Hex(0x5a5a66);
    c[ImGuiCol_CheckMark] = Hex(COLOR_ACCENT);
    c[ImGuiCol_SliderGrab] = Hex(COLOR_ACCENT);
    c[ImGuiCol_SliderGrabActive] = Hex(COLOR_ACCENT_HOVER);
    c[ImGuiCol_Button] = Hex(0x2c2c33);
    c[ImGuiCol_ButtonHovered] = Hex(0x37373f);
    c[ImGuiCol_ButtonActive] = Hex(COLOR_ACCENT, 0.85f);
    c[ImGuiCol_Header] = Hex(0x2c2c33);
    c[ImGuiCol_HeaderHovered] = Hex(0x37373f);
    c[ImGuiCol_HeaderActive] = Hex(COLOR_ACCENT, 0.55f);
    c[ImGuiCol_Separator] = Hex(COLOR_BORDER);
    c[ImGuiCol_SeparatorHovered] = Hex(COLOR_ACCENT, 0.7f);
    c[ImGuiCol_SeparatorActive] = Hex(COLOR_ACCENT);
    c[ImGuiCol_ResizeGrip] = Hex(COLOR_ACCENT, 0.0f);
    c[ImGuiCol_ResizeGripHovered] = Hex(COLOR_ACCENT, 0.5f);
    c[ImGuiCol_ResizeGripActive] = Hex(COLOR_ACCENT, 0.8f);
    c[ImGuiCol_Tab] = Hex(COLOR_PANEL);
    c[ImGuiCol_TabHovered] = Hex(0x33333a);
    c[ImGuiCol_TabSelected] = Hex(COLOR_FRAME);
    c[ImGuiCol_TabDimmed] = Hex(COLOR_PANEL);
    c[ImGuiCol_TabDimmedSelected] = Hex(0x24242a);
    c[ImGuiCol_DockingPreview] = Hex(COLOR_ACCENT, 0.45f);
    c[ImGuiCol_DockingEmptyBg] = Hex(COLOR_CANVAS);
    c[ImGuiCol_PlotLines] = Hex(COLOR_DATA_TEAL);
    c[ImGuiCol_PlotHistogram] = Hex(COLOR_ACCENT);
    c[ImGuiCol_TableHeaderBg] = Hex(0x24242a);
    c[ImGuiCol_TableBorderStrong] = Hex(COLOR_BORDER);
    c[ImGuiCol_TableBorderLight] = Hex(COLOR_FRAME);
    c[ImGuiCol_TableRowBg] = Hex(0x000000, 0.0f);
    c[ImGuiCol_TableRowBgAlt] = Hex(0xffffff, 0.025f);
    c[ImGuiCol_TextSelectedBg] = Hex(COLOR_ACCENT, 0.35f);
    c[ImGuiCol_NavCursor] = Hex(COLOR_ACCENT);
    c[ImGuiCol_ModalWindowDimBg] = Hex(0x000000, 0.5f);
}
}  // namespace prismlab::ui
