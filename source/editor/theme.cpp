// source/editor/theme.cpp
// Forwards to the engine's ui theme (engine/ui/src/theme.cpp), where the palette lives now.
#include <editor/theme.h>
#include <ui/theme.h>

namespace editor
{
void ApplyTheme(ImGuiStyle& style)
{
    ui::ApplyStyle(style);
}
}  // namespace editor
