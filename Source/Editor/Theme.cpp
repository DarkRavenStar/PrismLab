// Source/Editor/Theme.cpp
// Forwards to the engine's ui theme (Source/UI/Theme.cpp), where the palette lives now.
#include "Editor/Theme.h"

#include "UI/Theme.h"

namespace editor
{
	void ApplyTheme(ImGuiStyle& style)
	{
		ui::ApplyStyle(style);
	}
}  // namespace editor
