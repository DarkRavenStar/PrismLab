// source/editor/theme.cpp
// Forwards to the engine's ui theme (engine/ui/src/Theme.cpp), where the palette lives now.
#include <editor/theme.h>
#include <ui/Theme.h>

namespace editor
{
void ApplyTheme(ImGuiStyle& style)
{
    ui::ApplyStyle(style);
}
}  // namespace editor
