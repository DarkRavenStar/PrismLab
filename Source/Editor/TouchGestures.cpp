// Source/Editor/TouchGestures.cpp
// Finger bookkeeping (pan centre) and pinch maths.

#include "Editor/TouchGestures.h"

#include <cmath>

namespace
{

	editor::TouchFinger* FindFinger(editor::TouchState& state, u64 id)
	{
		for (editor::TouchFinger& finger : state.m_Fingers)
		{
			if (finger.m_IsActive && finger.m_Id == id)
			{
				return &finger;
			}
		}

		return nullptr;
	}

	void SetCenter(const editor::TouchState& state, editor::TouchResult& result)
	{
		result.m_CenterX = (state.m_Fingers[0].x + state.m_Fingers[1].x) * 0.5f;
		result.m_CenterY = (state.m_Fingers[0].y + state.m_Fingers[1].y) * 0.5f;
	}

	// A finger goes down: it takes a free slot; the second finger starts the gesture.
	editor::TouchResult PutFingerDown(editor::TouchState& state, u64 fingerId, f32 x, f32 y, u64 milliseconds)
	{
		editor::TouchResult result;

		if (FindFinger(state, fingerId))
		{
			return result;
		}

		for (editor::TouchFinger& finger : state.m_Fingers)
		{
			if (!finger.m_IsActive)
			{
				finger = editor::TouchFinger
				{
					.m_Id = fingerId,
					.x = x,
					.y = y,
					.m_DownMilliseconds = milliseconds,
					.m_DownX = x,
					.m_DownY = y,
					.m_IsActive = true,
					.m_CanLongPress = true,
				};

				break;
			}
		}

		if (state.m_Fingers[0].m_IsActive && state.m_Fingers[1].m_IsActive && !state.m_IsGestureActive)
		{
			state.m_IsGestureActive = true;
			state.m_Fingers[0].m_CanLongPress = false;
			state.m_Fingers[1].m_CanLongPress = false;

			if (state.m_IsLongPressActive)
			{
				state.m_IsLongPressActive = false;
				result.m_HasLongPressEnded = true;
			}

			result.m_HasGestureStarted = true;
			result.m_IsGestureActive = true;
			SetCenter(state, result);
		}

		return result;
	}
}  // namespace

namespace editor
{
	editor::TouchResult UpdateTouch(
		editor::TouchState& state,
		u64 fingerId,
		TouchPhase phase,
		f32 x,
		f32 y,
		u64 milliseconds,
		f32 movementLimit
	)
	{
		editor::TouchResult result;

		if (phase == TouchPhase::DOWN)
		{
			return PutFingerDown(state, fingerId, x, y, milliseconds);
		}

		editor::TouchFinger* finger = FindFinger(state, fingerId);

		if (!finger)
		{
			return result;
		}

		finger->x = x;
		finger->y = y;
		const f32 offsetX = x - finger->m_DownX;
		const f32 offsetY = y - finger->m_DownY;

		if (offsetX * offsetX + offsetY * offsetY > movementLimit * movementLimit)
		{
			finger->m_CanLongPress = false;
		}

		if (phase == TouchPhase::MOVE)
		{
			if (state.m_IsGestureActive)
			{
				result.m_IsGestureActive = true;
				SetCenter(state, result);
			}

			return result;
		}

		// UP: the gesture ends when either finger leaves.
		if (state.m_IsGestureActive)
		{
			SetCenter(state, result);
			result.m_HasGestureEnded = true;
			state.m_IsGestureActive = false;
		}

		if (state.m_IsLongPressActive)
		{
			state.m_IsLongPressActive = false;
			result.m_HasLongPressEnded = true;
		}

		finger->m_IsActive = false;

		return result;
	}

	editor::TouchResult UpdateTouchTime(editor::TouchState& state, u64 milliseconds)
	{
		editor::TouchResult result;

		if (state.m_IsGestureActive || state.m_IsLongPressActive)
		{
			return result;
		}

		for (editor::TouchFinger& finger : state.m_Fingers)
		{
			if (!finger.m_IsActive || !finger.m_CanLongPress || milliseconds < finger.m_DownMilliseconds ||
				milliseconds - finger.m_DownMilliseconds < TOUCH_LONG_PRESS_MILLISECONDS)
			{
				continue;
			}

			state.m_IsLongPressActive = true;
			result.m_HasLongPressStarted = true;
			result.m_CenterX = finger.x;
			result.m_CenterY = finger.y;

			return result;
		}

		return result;
	}

	f32 PinchNotches(f32 scale)
	{
		if (!(scale > 0.0f))
		{
			return 0.0f;
		}

		const f32 logScale = std::log(scale);
		const f32 logNotchRatio = std::log(PINCH_NOTCH_RATIO);

		return logScale / logNotchRatio;
	}
}  // namespace editor
