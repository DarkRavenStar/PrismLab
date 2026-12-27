// Source/UI/ColorSwatch.h
// The colour button of a Dear ImGui colour widget in the colour the screen shows. The colours of materials and lights are
// linear and Dear ImGui draws a colour button without display gamma, darker than the previews; the widget itself, its numbers
// and its picker stay as they are. UI thread only.
//
// USAGE, right after the widget:
//   ImGui::ColorEdit3("##c", channels, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel);
//   ui::DrawDisplaySwatch({ .r = channels[0], .g = channels[1], .b = channels[2] }, ui::ColorEditLayout::BUTTON_ONLY);
// Who calls it: the Inspector (InspectorPanel.cpp) and the lights of the Model Viewer (ModelViewerPanel.cpp).

#pragma once

#include "UI/Color.h"

namespace ui
{
	// Where the last ColorEdit3 or ColorEdit4 has its button.
	enum class ColorEditLayout : u8
	{
		BUTTON_ONLY, // ImGuiColorEditFlags_NoInputs: the button starts the item
		NUMBERS_THEN_BUTTON, // the default: the button ends the item's width, before the label
	};

	// Draws `linear` in display gamma over the button of the colour widget that was the last item; its border stays visible.
	void DrawDisplaySwatch(const ColorRGBA& linear, ColorEditLayout layout);
} // namespace ui
