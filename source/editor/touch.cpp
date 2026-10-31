// source/editor/touch.cpp
// Finger bookkeeping and pinch maths.
#include <cmath>

#include <editor/touch.h>

namespace editor
{
namespace
{
TouchFinger* FindFinger(TouchState& state, u64 id)
{
    for (TouchFinger& finger : state.m_Fingers)
    {
        if (finger.m_Active && finger.m_Id == id)
        {
            return &finger;
        }
    }
    return nullptr;
}

f32 Distance(const TouchState& state)
{
    const f32 dx = state.m_Fingers[0].m_X - state.m_Fingers[1].m_X;
    const f32 dy = state.m_Fingers[0].m_Y - state.m_Fingers[1].m_Y;
    return std::sqrt(dx * dx + dy * dy);
}

void SetCenter(const TouchState& state, TouchResult& result)
{
    result.m_CenterX = (state.m_Fingers[0].m_X + state.m_Fingers[1].m_X) * 0.5f;
    result.m_CenterY = (state.m_Fingers[0].m_Y + state.m_Fingers[1].m_Y) * 0.5f;
}
}  // namespace

TouchResult TouchUpdate(TouchState& state, u64 fingerId, TouchPhase phase, f32 x, f32 y)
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
            if (!finger.m_Active)
            {
                finger = TouchFinger{ .m_Id = fingerId, .m_X = x, .m_Y = y, .m_Active = true };
                break;
            }
        }
        if (state.m_Fingers[0].m_Active && state.m_Fingers[1].m_Active && !state.m_Gesture)
        {
            state.m_Gesture = true;
            state.m_LastDistance = Distance(state);
            result.m_GestureStarted = true;
            result.m_GestureActive = true;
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
        if (state.m_Gesture)
        {
            const f32 distance = Distance(state);
            if (state.m_LastDistance > 1.0f && distance > 1.0f)
            {
                result.m_Wheel = std::log(distance / state.m_LastDistance) / std::log(PINCH_NOTCH_RATIO);
            }
            state.m_LastDistance = distance;
            result.m_GestureActive = true;
            SetCenter(state, result);
        }
        return result;
    }
    // UP: the gesture ends when either finger leaves
    if (state.m_Gesture)
    {
        SetCenter(state, result);
        result.m_GestureEnded = true;
        state.m_Gesture = false;
    }
    finger->m_Active = false;
    return result;
}
}  // namespace editor
