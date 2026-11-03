// source/editor/TouchGestures.cpp
// Finger bookkeeping (pan centre) and pinch maths.
#include <cmath>

#include <editor/TouchGestures.h>

namespace editor
{
namespace
{
TouchFinger* FindFinger(TouchState& state, u64 id)
{
    for (TouchFinger& finger : state.m_Fingers)
    {
        if (finger.m_IsActive && finger.m_Id == id)
        {
            return &finger;
        }
    }
    return nullptr;
}

void SetCenter(const TouchState& state, TouchResult& result)
{
    result.m_CenterX = (state.m_Fingers[0].m_X + state.m_Fingers[1].m_X) * 0.5f;
    result.m_CenterY = (state.m_Fingers[0].m_Y + state.m_Fingers[1].m_Y) * 0.5f;
}
}  // namespace

TouchResult UpdateTouch(TouchState& state, u64 fingerId, TouchPhase phase, f32 x, f32 y)
{
    TouchResult result;
    if (phase == TouchPhase::DOWN)
    {
        if (FindFinger(state, fingerId))
        {
            return result;
        }
        for (TouchFinger& finger : state.m_Fingers)
        {
            if (!finger.m_IsActive)
            {
                finger = TouchFinger{ .m_Id = fingerId, .m_X = x, .m_Y = y, .m_IsActive = true };
                break;
            }
        }
        if (state.m_Fingers[0].m_IsActive && state.m_Fingers[1].m_IsActive && !state.m_IsGestureActive)
        {
            state.m_IsGestureActive = true;
            result.m_HasGestureStarted = true;
            result.m_IsGestureActive = true;
            SetCenter(state, result);
        }
        return result;
    }
    TouchFinger* finger = FindFinger(state, fingerId);
    if (!finger)
    {
        return result;
    }
    finger->m_X = x;
    finger->m_Y = y;
    if (phase == TouchPhase::MOVE)
    {
        if (state.m_IsGestureActive)
        {
            result.m_IsGestureActive = true;
            SetCenter(state, result);
        }
        return result;
    }
    // UP: the gesture ends when either finger leaves
    if (state.m_IsGestureActive)
    {
        SetCenter(state, result);
        result.m_HasGestureEnded = true;
        state.m_IsGestureActive = false;
    }
    finger->m_IsActive = false;
    return result;
}

f32 PinchNotches(f32 scale)
{
    return scale > 0.0f ? std::log(scale) / std::log(PINCH_NOTCH_RATIO) : 0.0f;
}
}  // namespace editor
