// Source/Editor/TouchGestures.h
// Two-finger touch gestures for the canvas: the finger centre becomes a middle-button pan; pinch is SDL's own
// SDL_EVENT_PINCH_UPDATE, turned into wheel notches by PinchNotches.

#pragma once

#include "Core/BasicTypes.h"

namespace editor
{
	// One wheel notch zooms the canvas by about 10 percent, so a pinch that changes the finger distance by 10 percent
	// sends one notch.
	inline constexpr f32 PINCH_NOTCH_RATIO = 1.1f;
	inline constexpr u32 TOUCH_MAX_FINGERS = 2; // a third finger is ignored
	inline constexpr u64 TOUCH_LONG_PRESS_MILLISECONDS = 500;
	inline constexpr f32 TOUCH_LONG_PRESS_MOVEMENT_THRESHOLD = 12.0f; // pixels at UI scale 1

	enum class TouchPhase : u8
	{
		DOWN,
		MOVE,
		UP,
	};

	struct TouchFinger
	{
		u64 m_Id = 0;
		f32 x = 0.0f; // pixels
		f32 y = 0.0f;
		u64 m_DownMilliseconds = 0;
		f32 m_DownX = 0.0f;
		f32 m_DownY = 0.0f;
		bool m_IsActive = false;
		bool m_CanLongPress = false;
	};

	struct TouchState
	{
		TouchFinger m_Fingers[TOUCH_MAX_FINGERS];
		bool m_IsGestureActive = false; // two fingers are down
		bool m_IsLongPressActive = false;
	};

	struct TouchResult
	{
		bool m_HasGestureStarted = false;
		bool m_IsGestureActive = false;
		bool m_HasGestureEnded = false;
		bool m_HasLongPressStarted = false;
		bool m_HasLongPressEnded = false;
		// centre of the two fingers (valid while active, and on the frame it ends), or the finger whose long press started
		f32 m_CenterX = 0.0f;
		f32 m_CenterY = 0.0f;
	};

	// Positions are in pixels and timestamps in milliseconds. A single finger can end an active long press on release. A
	// finger that moves more than `movementLimit` pixels starts none.
	TouchResult UpdateTouch
	(
		TouchState& state,
		u64 fingerId,
		TouchPhase phase,
		f32 x,
		f32 y,
		u64 milliseconds,
		f32 movementLimit = TOUCH_LONG_PRESS_MOVEMENT_THRESHOLD
	);

	// Call with the current time in milliseconds to start an eligible stationary finger's long press.
	TouchResult UpdateTouchTime(TouchState& state, u64 milliseconds);

	// Wheel notches for one SDL pinch update (scale = size change since the last update, above 1 zooms in); 0 for a
	// non-positive scale.
	f32 PinchNotches(f32 scale);
} // namespace editor
