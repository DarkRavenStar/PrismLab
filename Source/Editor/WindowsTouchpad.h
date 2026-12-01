// Source/Editor/WindowsTouchpad.h
// Reads the Windows wheel messages before SDL does and records what sent them (Windows only).
#pragma once

#include "Editor/TouchpadWheel.h"

namespace editor
{
	// `hold` is written on the thread that pumps events and must outlive the event loop.
	void InstallWindowsTouchpadHook(WheelGestureHold& hold);
}  // namespace editor
