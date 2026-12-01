// Source/Editor/TouchpadWheel.cpp
// Classification of wheel messages.
#include "Editor/TouchpadWheel.h"

namespace
{
	bool IsHeld(const editor::WheelGestureHold& hold, u64 milliseconds)
	{
		return milliseconds - hold.m_Milliseconds <= editor::TOUCHPAD_GESTURE_HOLD_MILLISECONDS;
	}
}  // namespace

namespace editor
{
	WheelGesture ClassifyWheel(const WheelEvent& event)
	{
		if (event.m_IsControlKeyDown)
		{
			return WheelGesture::MOUSE_WHEEL;
		}
		if (event.m_HasControlFlag)
		{
			return WheelGesture::TOUCHPAD_PINCH;
		}
		if (event.m_Device == WheelDevice::TOUCHPAD)
		{
			return WheelGesture::TOUCHPAD_PAN;
		}
		if (event.m_Device == WheelDevice::MOUSE)
		{
			return WheelGesture::MOUSE_WHEEL;
		}
		const bool isPartNotch = event.m_Delta % WHEEL_NOTCH_DELTA != 0;
		return event.m_Message == WheelMessage::HORIZONTAL || isPartNotch ? WheelGesture::TOUCHPAD_PAN
																		  : WheelGesture::MOUSE_WHEEL;
	}

	void AddWheelEvent(WheelGestureHold& hold, const WheelEvent& event)
	{
		const WheelGesture gesture = ClassifyWheel(event);
		const bool isContinuedPan = gesture == WheelGesture::MOUSE_WHEEL && event.m_Device == WheelDevice::UNKNOWN &&
			!event.m_IsControlKeyDown && hold.m_Gesture == WheelGesture::TOUCHPAD_PAN &&
			IsHeld(hold, event.m_Milliseconds);
		if (!isContinuedPan)
		{
			hold.m_Gesture = gesture;
		}
		if (hold.m_Gesture != WheelGesture::MOUSE_WHEEL)
		{
			hold.m_Milliseconds = event.m_Milliseconds;
		}
	}

	bool DoesWheelPan(const WheelGestureHold& hold, u64 milliseconds)
	{
		return hold.m_Gesture == WheelGesture::TOUCHPAD_PAN && IsHeld(hold, milliseconds);
	}
}  // namespace editor
