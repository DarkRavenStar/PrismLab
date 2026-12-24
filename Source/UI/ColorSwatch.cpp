// Source/UI/ColorSwatch.cpp

#include "UI/ColorSwatch.h"

#include <algorithm>

#include "imgui.h"

namespace ui
{
	void DrawDisplaySwatch(const ColorRGBA& linear, ColorEditLayout layout)
	{
		constexpr f32 BORDER_PIXELS = 1.0f;
		const ImGuiStyle& style = ImGui::GetStyle();
		const f32 size = ImGui::GetFrameHeight();
		const ImVec2 itemStart = ImGui::GetItemRectMin();
		f32 buttonOffset = 0.0f;

		if (layout == ColorEditLayout::NUMBERS_THEN_BUTTON)
		{
			// the numbers keep at least one pixel, however narrow the panel is
			const f32 numbersWidth = std::max(ImGui::CalcItemWidth() - size - style.ItemInnerSpacing.x, 1.0f);
			buttonOffset = numbersWidth + style.ItemInnerSpacing.x;
		}

		const ImVec2 start(itemStart.x + buttonOffset + BORDER_PIXELS, itemStart.y + BORDER_PIXELS);
		const f32 innerSize = size - 2.0f * BORDER_PIXELS;
		const ImVec2 end(start.x + innerSize, start.y + innerSize);

		if (!ImGui::IsRectVisible(start, end))
		{
			return;
		}

		// the corners of Dear ImGui's own button are never rounder than a sixth of it
		const f32 rounding = std::min(style.FrameRounding, size / 6.0f);
		ImGui::GetWindowDrawList()->AddRectFilled(start, end, PackDisplayColor(linear), rounding);
	}
} // namespace ui
