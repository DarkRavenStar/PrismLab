// Source/Editor/TouchpadWheel.h
// Tells a touchpad's two-finger scroll and pinch from a mouse wheel. Windows sends all three as wheel messages: the
// canvas pans for the first and zooms for the other two.

#pragma once

#include <vector>

#include "Core/BasicTypes.h"

namespace editor
{
	enum class WheelMessage : u8
	{
		VERTICAL,
		HORIZONTAL,
	};

	enum class WheelDevice : u8
	{
		UNKNOWN,
		MOUSE,
		TOUCHPAD,
	};

	enum class WheelGesture : u8
	{
		MOUSE_WHEEL,
		TOUCHPAD_PAN,
		TOUCHPAD_PINCH,
	};

	inline constexpr i32 WHEEL_NOTCH_DELTA = 120; // the delta of one notch of a mouse wheel
	// A gesture stays what it was for this long, so whole-notch messages in the middle of a pan do not zoom.
	inline constexpr u64 TOUCHPAD_GESTURE_HOLD_MILLISECONDS = 180;

	struct WheelEvent
	{
		WheelMessage m_Message = WheelMessage::VERTICAL;
		WheelDevice m_Device = WheelDevice::UNKNOWN;
		i32 m_Delta = 0;
		bool m_HasControlFlag = false; // the message says Ctrl is down
		bool m_IsControlKeyDown = false; // the key itself is down
		u64 m_Milliseconds = 0;
	};

	struct WheelGestureHold
	{
		WheelGesture m_Gesture = WheelGesture::MOUSE_WHEEL;
		u64 m_Milliseconds = 0; // of the last touchpad message
	};

	struct WheelFrameTotals
	{
		f32 m_PanX = 0.0f;
		f32 m_PanY = 0.0f;
		f32 m_Zoom = 0.0f;
	};

	struct WheelInput
	{
		std::vector<u32> m_PanEventIds;
	};

	// Record the ID only when ImGui accepted the corresponding pan event.
	void RecordWheelPan(WheelInput& input, u32 eventId);

	// How many events ImGui holds queued; call before ImGui_ImplSDL3_ProcessEvent.
	int QueuedInputEventCount();

	// True when ImGui queued a mouse-wheel event after the first `previousCount` entries; records its EventId with
	// RecordWheelPan.
	bool RecordQueuedWheelPan(WheelInput& input, int previousCount);

	// Read the events consumed by the current ImGui frame, retaining IDs of deferred events.
	WheelFrameTotals ReadWheelFrame(WheelInput& input);

	// One message on its own. A Ctrl flag without the key is how a pinch arrives; with the key down the wheel does
	// what Ctrl and the wheel always do. Without a device type, a horizontal or part-notch message is a touchpad.
	WheelGesture ClassifyWheel(const WheelEvent& event);

	// Classifies the message and keeps a running touchpad pan through messages that look like a mouse wheel.
	void AddWheelEvent(WheelGestureHold& hold, const WheelEvent& event);

	// Whether the wheel input of this moment pans the canvas.
	bool DoesWheelPan(const WheelGestureHold& hold, u64 milliseconds);
} // namespace editor
