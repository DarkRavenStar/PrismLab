// Source/UI/FingerScroll.h
// Finger-drag scrolling for a Dear ImGui window: Dear ImGui scrolls by wheel and scrollbar only, and a touch screen
// sends neither over a list.

#pragma once

namespace ui
{
	// Scrolls the current window as a finger drags over it; call it after the window's items. True while the press held,
	// or just released, is such a drag: its release is a swipe, not a click. A mouse drag does nothing.
	[[nodiscard]] bool ScrollWindowByFingerDrag();
} // namespace ui
