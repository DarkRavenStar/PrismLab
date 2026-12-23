// Source/UI/Tooltip.cpp

#include "UI/Tooltip.h"

#include "imgui.h"

#include "Core/BasicTypes.h"
#include "UI/ValueDrag.h"

namespace
{
	// line width of a tooltip, in heights of the current font
	constexpr f32 WRAP_WIDTH_IN_FONT_HEIGHTS = 28.0f;

	bool g_AreTooltipsShown = true; // ui::SetTooltipsShown

	// Each of `text` and `lastLine` may be null or empty; with neither there is no tooltip.
	void ShowTooltipOfItem(const char* text, const char* lastLine)
	{
		const bool hasText = text != nullptr && text[0] != '\0';
		const bool hasLastLine = lastLine != nullptr && lastLine[0] != '\0';

		if (!hasText && !hasLastLine)
		{
			return;
		}

		const bool hasDragDropPayload = ImGui::GetDragDropPayload() != nullptr;

		if (hasDragDropPayload)
		{
			return;
		}

		// The pointer only: a search field that takes the keyboard focus would otherwise cover its own results.
		const bool isPointedAt = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_NoNavOverride);

		if (!isPointedAt)
		{
			return;
		}

		const bool isTooltipOpen = ImGui::BeginTooltip();

		if (!isTooltipOpen)
		{
			return;
		}

		ImGui::PushTextWrapPos(ImGui::GetFontSize() * WRAP_WIDTH_IN_FONT_HEIGHTS);

		if (hasText)
		{
			ImGui::TextUnformatted(text);
		}

		if (hasLastLine)
		{
			ImGui::TextUnformatted(lastLine);
		}

		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
} // namespace

namespace ui
{
	void SetTooltipsShown(bool areShown)
	{
		g_AreTooltipsShown = areShown;
	}

	bool AreTooltipsShown()
	{
		return g_AreTooltipsShown;
	}

	void ItemTooltip(const char* text)
	{
		if (g_AreTooltipsShown)
		{
			ShowTooltipOfItem(text, nullptr);
		}
	}

	void ValueDragTooltip(const char* text)
	{
		if (g_AreTooltipsShown)
		{
			ShowTooltipOfItem(text, VALUE_DRAG_HINT);
		}
	}

	void RestOfTextTooltip(const char* text)
	{
		ShowTooltipOfItem(text, nullptr);
	}
} // namespace ui
