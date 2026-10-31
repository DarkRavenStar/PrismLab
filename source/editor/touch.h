// source/editor/touch.h
// Two-finger touch gestures for the canvas: pinch becomes wheel notches, the finger centre becomes a middle-button pan.
#pragma once

#include <core/types.h>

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
    bool m_Active = false;
};

struct TouchState
{
    TouchFinger m_Fingers[TOUCH_MAX_FINGERS];
    bool m_Gesture = false;  // two fingers are down
    f32 m_LastDistance = 0.0f;
};

struct TouchResult
{
    bool m_GestureStarted = false;
    bool m_GestureActive = false;
    bool m_GestureEnded = false;
    f32 m_CenterX = 0.0f;  // centre of the two fingers (valid while active, and on the frame it ends)
    f32 m_CenterY = 0.0f;
    f32 m_Wheel = 0.0f;  // notches to send this event (positive = zoom in)
};

// Feeds one finger event (position in pixels) and returns what the canvas should do. One finger alone returns an
// all-false result: the host lets SDL's touch-to-mouse mapping drive it.
TouchResult TouchUpdate(TouchState& state, u64 fingerId, TouchPhase phase, f32 x, f32 y);
}  // namespace editor
