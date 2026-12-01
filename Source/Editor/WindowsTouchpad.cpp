// Source/Editor/WindowsTouchpad.cpp
// The SDL message hook that classifies WM_MOUSEWHEEL and WM_MOUSEHWHEEL.
#include "Editor/WindowsTouchpad.h"

#include <windows.h>

#include "SDL3/SDL_system.h"
#include "SDL3/SDL_timer.h"

namespace
{
	// IMDT_TOUCHPAD of INPUT_MESSAGE_DEVICE_TYPE. The value is written here because some toolchains' headers lack the name.
	constexpr int TOUCHPAD_MESSAGE_DEVICE = 0x10;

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
		return source.deviceType == IMDT_MOUSE ? editor::WheelDevice::MOUSE : editor::WheelDevice::UNKNOWN;
	}

	bool SDLCALL ReadWheelMessage(void* userData, MSG* message)
	{
		if (message->message == WM_MOUSEWHEEL || message->message == WM_MOUSEHWHEEL)
		{
			const editor::WheelEvent event
			{
				.m_Message = message->message == WM_MOUSEHWHEEL ? editor::WheelMessage::HORIZONTAL
																: editor::WheelMessage::VERTICAL,
				.m_Device = CurrentMessageDevice(),
				.m_Delta = GET_WHEEL_DELTA_WPARAM(message->wParam),
				.m_HasControlFlag = (GET_KEYSTATE_WPARAM(message->wParam) & MK_CONTROL) != 0,
				.m_IsControlKeyDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0,
				.m_Milliseconds = SDL_GetTicks(),
			};
			editor::AddWheelEvent(*static_cast<editor::WheelGestureHold*>(userData), event);
		}
		return true; // SDL goes on to handle the message
	}
}  // namespace

namespace editor
{
	void InstallWindowsTouchpadHook(WheelGestureHold& hold)
	{
		SDL_SetWindowsMessageHook(ReadWheelMessage, &hold);
	}
}  // namespace editor
