// Source/Editor/Theme.h
// Dark editor theme: ApplyTheme fills an ImGuiStyle; it forwards to ui::ApplyStyle (Source/UI/Theme.cpp), where the palette lives.

#pragma once

#include "Core/BasicTypes.h"

struct ImGuiStyle;

namespace editor
{
	void ApplyTheme(ImGuiStyle& style);
} // namespace editor
