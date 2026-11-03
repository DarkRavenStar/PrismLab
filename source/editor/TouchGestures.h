// source/editor/TouchGestures.h
// Two-finger touch gestures for the canvas: the finger centre becomes a middle-button pan; pinch is SDL's own
// SDL_EVENT_PINCH_UPDATE, turned into wheel notches by PinchNotches.
#pragma once

#include <core/BasicTypes.h>

namespace editor
{
// One wheel notch zooms the canvas by about 10 percent, so a pinch that changes the finger distance by 10 percent
// sends one notch.
constexpr f32 PINCH_NOTCH_RATIO = 1.1f;
constexpr u32 TOUCH_MAX_FINGERS = 2;  // a third finger is ignored

enum class TouchPhase : u8
{
    DOWN,
    MOVE,
    UP,
};

struct TouchFinger
{
    u64 m_Id = 0;
    f32 m_X = 0.0f;  // pixels
    f32 m_Y = 0.0f;
    bool m_IsActive = false;
};

struct TouchState
{
    TouchFinger m_Fingers[TOUCH_MAX_FINGERS];
    bool m_IsGestureActive = false;  // two fingers are down
};

struct TouchResult
{
    bool m_HasGestureStarted = false;
    bool m_IsGestureActive = false;
    bool m_HasGestureEnded = false;
    f32 m_CenterX = 0.0f;  // centre of the two fingers (valid while active, and on the frame it ends)
    f32 m_CenterY = 0.0f;
};

// Feeds one finger event (position in pixels) and returns what the canvas should do. One finger alone returns an
// all-false result: the host lets SDL's touch-to-mouse mapping drive it.
TouchResult UpdateTouch(TouchState& state, u64 fingerId, TouchPhase phase, f32 x, f32 y);

// Wheel notches for one SDL pinch update (scale = size change since the last update, above 1 zooms in); 0 for a
// non-positive scale.
f32 PinchNotches(f32 scale);
}  // namespace editor
