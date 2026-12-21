// Source/UI/ValueDrag.cpp

#include "UI/ValueDrag.h"

#include "imgui.h"

namespace ui
{
	f32 ValueDragSpeedFactor(bool isShiftDown)
	{
		return isShiftDown ? FINE_VALUE_DRAG_SCALE : 1.0f;
	}

	ValueDragInput BeginValueDragWidget()
	{
		ImGuiIO& io = ImGui::GetIO();
		const ValueDragInput input =
		{
			.m_MouseDeltaX = io.MouseDelta.x,
			.m_MouseDeltaY = io.MouseDelta.y,
			.m_IsShiftDown = io.KeyShift,
		};

		const bool isLeftMouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);

		if (io.KeyShift && isLeftMouseDown && !io.WantTextInput)
		{
			const f32 factor = ValueDragSpeedFactor(io.KeyShift);
			io.KeyShift = false;
			io.MouseDelta.x *= factor;
			io.MouseDelta.y *= factor;
		}

		return input;
	}

	void EndValueDragWidget(const ValueDragInput& input)
	{
		ImGuiIO& io = ImGui::GetIO();
		io.MouseDelta = ImVec2(input.m_MouseDeltaX, input.m_MouseDeltaY);
		io.KeyShift = input.m_IsShiftDown;
	}
} // namespace ui
