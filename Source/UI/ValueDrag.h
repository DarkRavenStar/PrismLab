// Source/UI/ValueDrag.h
// What the modifier keys mean while a number is dragged, the same everywhere: Shift makes the steps ten times finer.
// Free functions without state of their own: BeginValueDragWidget returns the input it changed, EndValueDragWidget restores it.
//
// Usage, around any Dear ImGui drag or colour widget, followed by the tooltip that names the key:
//   const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
//   const bool isChanged = ImGui::DragFloat("Intensity", &intensity, 0.05f);
//   ui::EndValueDragWidget(dragInput);
//   ui::ValueDragTooltip("Brightness of the light.");

#pragma once

#include "Core/BasicTypes.h"

namespace ui
{
	inline constexpr f32 FINE_VALUE_DRAG_SCALE = 0.1f;
	// the line a draggable number's tooltip ends with
	inline constexpr const char* VALUE_DRAG_HINT = "Shift: finer";

	// What the movement of a number drag is multiplied by while these modifiers are held.
	f32 ValueDragSpeedFactor(bool isShiftDown);

	// The input as it was before BeginValueDragWidget.
	struct ValueDragInput
	{
		f32 m_MouseDeltaX = 0.0f;
		f32 m_MouseDeltaY = 0.0f;
		bool m_IsShiftDown = false;
	};

	// Dear ImGui's drags make Shift ten times faster. Between these two calls a widget dragged with Shift held does not
	// see the key and gets the mouse movement scaled by ValueDragSpeedFactor instead. Typed input keeps the key (it
	// selects text), and keyboard tweaking of a widget is left to the library.
	ValueDragInput BeginValueDragWidget();

	// Restores the mouse delta and Shift state saved by BeginValueDragWidget after the widget call.
	void EndValueDragWidget(const ValueDragInput& input);
} // namespace ui
