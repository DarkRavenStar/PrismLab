// Engine/Ui/Tooltip.cpp
#include "Ui/Tooltip.h"

#include "imgui.h"

#include "Core/BasicTypes.h"

namespace
{
	constexpr f32 WRAP_WIDTH_IN_FONT_HEIGHTS = 28.0f; // line width of a tooltip, in heights of the current font
}  // namespace

namespace ui
{
	void ItemTooltip(const char* text)
	{
		if (text == nullptr || text[0] == '\0' || ImGui::GetDragDropPayload() != nullptr)
		{
			return;
		}

		// The pointer only: a search field that takes the keyboard focus would otherwise cover its own results.
		const bool isPointedAt = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_NoNavOverride);
		if (!isPointedAt || !ImGui::BeginTooltip())
		{
			return;
		}
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * WRAP_WIDTH_IN_FONT_HEIGHTS);
		ImGui::TextUnformatted(text);
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
} // namespace ui
