// Engine/Ui/Tooltip.h
// The tooltip of a widget: a short wrapped text shown when the pointer rests on the item drawn just before the call, disabled
// items included. Paradigm: DOD (one free function, no state of its own).
//
// Usage:
//   if (ImGui::Button("Fit")) { ... }
//   ui::ItemTooltip("Show the whole graph (Home).");
#pragma once

namespace ui
{
	// One or two plain sentences. Nothing is shown for a null or empty text, or while something is being dragged (the text
	// would join the drag preview).
	void ItemTooltip(const char* text);
	// The tooltip of a draggable number: `text` (null or empty for none), then the line naming the drag's modifier key
	// (ValueDrag.h).
	void ValueDragTooltip(const char* text);
} // namespace ui
