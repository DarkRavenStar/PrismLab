// Source/UI/FingerScroll.cpp

#include "FingerScroll.h"

#include "imgui.h"

#include "imgui_internal.h"

namespace ui
{
	bool ScrollWindowByFingerDrag()
	{
		const ImGuiIO& io = ImGui::GetIO();

		if (io.MouseSource != ImGuiMouseSource_TouchScreen)
		{
			return false;
		}

		const bool isFromWindow = ImGui::GetCurrentWindowRead()->InnerRect.Contains(io.MouseClickedPos[0]);
		const bool isSwipe = io.MouseDragMaxDistanceSqr[0] >= io.MouseDragThreshold * io.MouseDragThreshold;

		if (!isFromWindow || !isSwipe)
		{
			return false;
		}

		if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			ImGui::SetScrollY(ImGui::GetScrollY() - io.MouseDelta.y);
		}

		return true;
	}
} // namespace ui
