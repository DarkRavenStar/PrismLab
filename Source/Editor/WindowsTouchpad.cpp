// Source/Editor/WindowsTouchpad.cpp
// The SDL message hook that classifies WM_MOUSEWHEEL and WM_MOUSEHWHEEL.
#include "Editor/WindowsTouchpad.h"

#include <windows.h>

#include "SDL3/SDL_events.h"
#include "SDL3/SDL_system.h"
#include "SDL3/SDL_timer.h"

namespace
{
	// IMDT_TOUCHPAD of INPUT_MESSAGE_DEVICE_TYPE. The value is written here because some toolchains' headers lack the name.
	constexpr int TOUCHPAD_MESSAGE_DEVICE = 0x10;
	u32 wheelMarkerEvent = 0;

	editor::WheelDevice CurrentMessageDevice()
	{
		INPUT_MESSAGE_SOURCE source = {};

		if (GetCurrentInputMessageSource(&source) == FALSE)
		{
			return editor::WheelDevice::UNKNOWN;
		}

		if (static_cast<int>(source.deviceType) == TOUCHPAD_MESSAGE_DEVICE)
		{
			return editor::WheelDevice::TOUCHPAD;
		}

		return source.deviceType == IMDT_MOUSE ? editor::WheelDevice::MOUSE
											   : editor::WheelDevice::UNKNOWN;
	}

	bool SDLCALL ReadWheelMessage(void* userData, MSG* message)
	{
		if (message->message == WM_MOUSEWHEEL || message->message == WM_MOUSEHWHEEL)
		{
			const editor::WheelEvent event{
				.m_Message = message->message == WM_MOUSEHWHEEL ? editor::WheelMessage::HORIZONTAL
																: editor::WheelMessage::VERTICAL,
				.m_Device = CurrentMessageDevice(),
				.m_Delta = GET_WHEEL_DELTA_WPARAM(message->wParam),
				.m_HasControlFlag = (GET_KEYSTATE_WPARAM(message->wParam) & MK_CONTROL) != 0,
				.m_IsControlKeyDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0,
				.m_Milliseconds = SDL_GetTicks(),
			};

			editor::WheelGestureHold& hold = *static_cast<editor::WheelGestureHold*>(userData);
			editor::AddWheelEvent(hold, event);

			// SDL pumps several messages at once; a marker preserves this classification in its event queue.
			if (wheelMarkerEvent != 0 && event.m_Delta != 0)
			{
				SDL_Event marker = {};
				marker.type = wheelMarkerEvent +
					(hold.m_Gesture == editor::WheelGesture::TOUCHPAD_PAN ? 1u : 0u) +
					(event.m_Message == editor::WheelMessage::HORIZONTAL ? 2u : 0u);

				marker.user.code = event.m_Delta;
				SDL_PushEvent(&marker);
			}
		}

		return true; // SDL goes on to handle the message
	}
} // namespace

namespace editor
{
	u32 InstallWindowsTouchpadHook(WheelGestureHold& hold)
	{
		wheelMarkerEvent = SDL_RegisterEvents(4);
		SDL_SetWindowsMessageHook(ReadWheelMessage, &hold);

		return wheelMarkerEvent;
	}
} // namespace editor
