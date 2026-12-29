// Source/UI/FingerScroll.h
// Finger-drag scrolling for Dear ImGui windows: Dear ImGui scrolls by wheel and scrollbar only, and a touch screen
// sends neither over a panel or a list. A mouse drag does nothing here.

#pragma once

#include "Core/BasicTypes.h"

namespace ui
{
	// The finger's press, from the press to the release.
	struct FingerScroll
	{
		u32 m_WindowId = 0; // the window a vertical swipe of this press scrolls; 0: none
		u32 m_SidewaysWindowId = 0; // the window a sideways swipe of this press scrolls; 0: none
		f32 m_HeldTravelSquared = 0.0f; // the press's travel, kept from the widgets while the direction is open
		f32 m_WindowX = 0.0f; // where that window was at the press
		f32 m_WindowY = 0.0f;
		bool m_IsScrolling = false;
		bool m_IsSideways = false; // the swipe that scrolls goes left or right
	};

	// Call once per frame, after NewFrame and before the first window.
	//
	// What scrolls:
	//   - A press inside a window, menu or popup with more rows than room, or inside a child of one, scrolls it.
	//   - It does so once the finger has moved TOUCH_DRAG_THRESHOLD_PIXELS mostly up or down.
	//   - The widget under the finger then lets go and keeps its value.
	//   - A sideways press on no widget scrolls a window with more columns than room, such as a wide table.
	//
	// What does not scroll:
	//   - A mostly sideways press stays the widget's own drag.
	//   - So does a press that already changed a value (a slider, a colour square).
	//   - Canvas children are left alone.
	//
	// The release of a swipe that scrolled is taken back, so that no item under the finger runs.
	//
	// isViewHeld: the press holds a picture that a drag turns in every direction (the Model Viewer's); it then scrolls nothing.
	void UpdateFingerScroll(FingerScroll& scroll, bool isViewHeld);

	// True while the press held, or just released, is a finger swipe that started in the current window: its release is
	// not a click.
	[[nodiscard]] bool IsFingerSwipeOverWindow();
} // namespace ui
