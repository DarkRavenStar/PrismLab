// Source/UI/Tooltip.h
// The tooltip of a widget: a short wrapped text shown when the pointer rests on the item drawn just before the call, disabled
// items included. Free functions and one switch for all tooltips; UI thread only.
//
// Usage:
//   if (ImGui::Button("Fit")) { ... }
//   ui::ItemTooltip("Show the whole graph (Home).");

#pragma once

namespace ui
{
	// The off switch for every explanation of a control in the process (all but RestOfTextTooltip), on by default. The
	// editor sets it each frame from its "Tooltips" setting; it stays as last set until the next call.
	void SetTooltipsShown(bool areShown);

	[[nodiscard]] bool AreTooltipsShown();

	// One or two plain sentences. Nothing is shown for a null or empty text, or while something is being dragged (the text
	// would join the drag preview).
	void ItemTooltip(const char* text);

	// The tooltip of a draggable number: `text` (null or empty for none), then the line naming the drag's modifier key
	// (ValueDrag.h).
	void ValueDragTooltip(const char* text);

	// The whole of a text of which the item shows only a part. It is content and no explanation, so it is shown with the
	// tooltips switched off too.
	void RestOfTextTooltip(const char* text);
} // namespace ui
