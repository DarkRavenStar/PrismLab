// source/editor/theme.cpp
// Forwards to the engine's ui theme (engine/ui/src/theme.cpp), where the palette lives now.
//> What this file is for
//> ---------------------
//> The editor's palette constants live in theme.h (COLOR_*), the colours and geometry that ImGui needs live in the engine's ui
//> library (engine/ui/src/theme.cpp). This file is the thin seam between the two: the editor calls editor::ApplyTheme(style)
//> once at start-up and again after any DPI or font-scale change.
//>
//> Own header first; it declares ApplyTheme and the COLOR_* palette (0xRRGGBB, three neutral steps plus one accent).
#include <editor/theme.h>
//> ui:: is the engine's reusable UI module (engine/ui). The palette moved there so other tools built on the engine share one look;
//> the editor-specific names stay here so existing call sites do not change.
#include <ui/theme.h>

namespace editor
{
//> Takes the ImGuiStyle by reference and fills it (T& r). Only forward-declared in theme.h (struct ImGuiStyle;), so including the
//> header does not pull in imgui.h; the full definition arrives through <ui/theme.h> here.
void ApplyTheme(ImGuiStyle& style)
{
    //> All of the work. If the look has to change, change engine/ui/src/theme.cpp, not this file.
    ui::ApplyStyle(style);
}
}  // namespace editor
