// Source/Editor/TouchpadWheel.cpp
// Classification of wheel messages.

#include "Editor/TouchpadWheel.h"

#include <algorithm>

#include "imgui.h"

#include "imgui_internal.h"

// ImGui offers no public way to read the event ids of queued wheel events; pinned to the vendored version (deps.tsv).
static_assert(
	IMGUI_VERSION_NUM == 19300,
	"re-check InputEventsTrail / InputEventsQueue / ImGuiInputEvent after an ImGui upgrade"
);

namespace
{
	bool IsHeld(const editor::WheelGestureHold& hold, u64 milliseconds)
	{
		return milliseconds - hold.m_Milliseconds <= editor::TOUCHPAD_GESTURE_HOLD_MILLISECONDS;
	}
}  // namespace

namespace editor
{
	void RecordWheelPan(WheelInput& input, u32 eventId)
	{
		input.m_PanEventIds.push_back(eventId);
	}

	int QueuedInputEventCount()
	{
		return ImGui::GetCurrentContext()->InputEventsQueue.Size;
	}

	bool RecordQueuedWheelPan(WheelInput& input, int previousCount)
	{
		const ImVector<ImGuiInputEvent>& queue = ImGui::GetCurrentContext()->InputEventsQueue;

		if (queue.Size <= previousCount)
		{
			return false;
		}

		const ImGuiInputEvent& newest = queue.back();

		if (newest.Type != ImGuiInputEventType_MouseWheel)
		{
			return false;
		}

		RecordWheelPan(input, newest.EventId);

		return true;
	}

	WheelFrameTotals ReadWheelFrame(WheelInput& input)
	{
		WheelFrameTotals totals;
		const ImGuiContext& context = *ImGui::GetCurrentContext();

		for (const ImGuiInputEvent& event : context.InputEventsTrail)
		{
			if (event.Type != ImGuiInputEventType_MouseWheel)
			{
				continue;
			}

			const bool isPan =
				std::find(input.m_PanEventIds.begin(), input.m_PanEventIds.end(), event.EventId) != input.m_PanEventIds.end();

			if (isPan)
			{
				totals.m_PanX += event.MouseWheel.WheelX;
				totals.m_PanY += event.MouseWheel.WheelY;
			}
			else
			{
				totals.m_Zoom += event.MouseWheel.WheelY;
			}
		}

		std::erase_if
		(
			input.m_PanEventIds,
			[&](u32 eventId)
			{
				for (const ImGuiInputEvent& event : context.InputEventsQueue)
				{
					if (event.Type == ImGuiInputEventType_MouseWheel && event.EventId == eventId)
					{
						return false;
					}
				}

				return true;
			}
		);

		// ImGui clears wheel values on focus loss after recording the trail.
		return context.IO.AppFocusLost ? WheelFrameTotals{} : totals;
	}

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

		return event.m_Message == WheelMessage::HORIZONTAL || isPartNotch
			? WheelGesture::TOUCHPAD_PAN
																		  : WheelGesture::MOUSE_WHEEL;
	}

	void AddWheelEvent(WheelGestureHold& hold, const WheelEvent& event)
	{
		const WheelGesture gesture = ClassifyWheel(event);
		const bool isHeld = IsHeld(hold, event.m_Milliseconds);
		const bool isContinuedPan = gesture == WheelGesture::MOUSE_WHEEL && event.m_Device == WheelDevice::UNKNOWN &&
			!event.m_IsControlKeyDown && hold.m_Gesture == WheelGesture::TOUCHPAD_PAN && isHeld;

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
		const bool isHeld = IsHeld(hold, milliseconds);

		return hold.m_Gesture == WheelGesture::TOUCHPAD_PAN && isHeld;
	}
}  // namespace editor
