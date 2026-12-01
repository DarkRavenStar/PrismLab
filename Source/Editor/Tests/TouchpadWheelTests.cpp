// Source/Editor/Tests/TouchpadWheelTests.cpp
// Wheel message classification.
#include "doctest/doctest.h"

#include "Editor/TouchpadWheel.h"

namespace
{
	editor::WheelEvent MakeWheelEvent(editor::WheelDevice device, i32 delta, u64 milliseconds = 1000)
	{
		return
		{
		    .m_Device = device,
		    .m_Delta = delta,
		    .m_Milliseconds = milliseconds,
		};
	}
}  // namespace

TEST_CASE("EditorWheelMessagesAreClassifiedBySource")
{
	using namespace editor;
	CHECK(ClassifyWheel(MakeWheelEvent(WheelDevice::MOUSE, 120)) == WheelGesture::MOUSE_WHEEL);
	CHECK(ClassifyWheel(MakeWheelEvent(WheelDevice::TOUCHPAD, 120)) == WheelGesture::TOUCHPAD_PAN);
	CHECK(ClassifyWheel(MakeWheelEvent(WheelDevice::UNKNOWN, 120)) == WheelGesture::MOUSE_WHEEL);
	CHECK(ClassifyWheel(MakeWheelEvent(WheelDevice::UNKNOWN, 37)) == WheelGesture::TOUCHPAD_PAN);

	WheelEvent horizontal = MakeWheelEvent(WheelDevice::UNKNOWN, 120);
	horizontal.m_Message = WheelMessage::HORIZONTAL;
	CHECK(ClassifyWheel(horizontal) == WheelGesture::TOUCHPAD_PAN);

	WheelEvent pinch = MakeWheelEvent(WheelDevice::UNKNOWN, 37);
	pinch.m_HasControlFlag = true;
	CHECK(ClassifyWheel(pinch) == WheelGesture::TOUCHPAD_PINCH);
	pinch.m_IsControlKeyDown = true;
	CHECK(ClassifyWheel(pinch) == WheelGesture::MOUSE_WHEEL);
}

TEST_CASE("EditorATouchpadPanHoldsForAShortTime")
{
	using namespace editor;
	WheelGestureHold hold;
	AddWheelEvent(hold, MakeWheelEvent(WheelDevice::UNKNOWN, 37, 1000));
	CHECK(DoesWheelPan(hold, 1000));
	AddWheelEvent(hold, MakeWheelEvent(WheelDevice::UNKNOWN, 120, 1100));
	CHECK(DoesWheelPan(hold, 1100));
	CHECK_FALSE(DoesWheelPan(hold, 1101 + TOUCHPAD_GESTURE_HOLD_MILLISECONDS));
	AddWheelEvent(hold, MakeWheelEvent(WheelDevice::MOUSE, 120, 1150));
	CHECK_FALSE(DoesWheelPan(hold, 1150));
}
