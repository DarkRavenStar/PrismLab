// source/editor/Theme.h
// Dark editor theme: ApplyTheme fills an ImGuiStyle; it forwards to ui::ApplyStyle (engine/ui/Theme.cpp), where the palette lives.
#pragma once

#include <core/BasicTypes.h>

struct ImGuiStyle;

namespace editor
{
void ApplyTheme(ImGuiStyle& style);
}  // namespace editor
