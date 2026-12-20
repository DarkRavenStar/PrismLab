// Source/Editor/EditorInput.cpp

#include "SDL3/SDL.h"
#include "imgui.h"

#include "Editor/EditorHostSupport.h"
#include "UI/Canvas.h"

namespace editor_host
{
	// Two-finger gestures: SDL's pinch event zooms (wheel notches) and the finger centre pans (middle button held), see Editor/TouchGestures.h.
	// One finger stays with SDL's touch-to-mouse mapping (left button). While a gesture runs, SDL's synthesized mouse
	// events are dropped so they do not fight the gesture. A gesture takes back what the first finger was dragging on the
	// canvas. Returns true when the event was consumed.
	bool HandleTouch(editor::TouchState& touch, const SDL_Event& event, ImGuiIO& io, editor::Workspace& workspace)
	{
		const auto applyLongPress = [&](const editor::TouchResult& result)
		{
			if (result.m_HasLongPressStarted)
			{
				editor::RequestWorkspaceDragCancel(workspace);
				io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
				io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
				io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
			}
		};

		applyLongPress(editor::UpdateTouchTime(touch, SDL_GetTicks()));
		editor::TouchPhase phase = editor::TouchPhase::MOVE;

		switch (event.type)
		{
			case SDL_EVENT_FINGER_DOWN: phase = editor::TouchPhase::DOWN; break;
			case SDL_EVENT_FINGER_MOTION: phase = editor::TouchPhase::MOVE; break;
			case SDL_EVENT_FINGER_UP:
			case SDL_EVENT_FINGER_CANCELED: phase = editor::TouchPhase::UP; break;
			case SDL_EVENT_PINCH_UPDATE:
				if (touch.m_IsGestureActive)
				{
					io.AddMouseWheelEvent(0.0f, editor::PinchNotches(event.pinch.scale));
				}

				return false;
			case SDL_EVENT_MOUSE_MOTION:
				return event.motion.which == SDL_TOUCH_MOUSEID &&
				(touch.m_IsGestureActive || touch.m_IsLongPressActive);
			case SDL_EVENT_MOUSE_BUTTON_DOWN:
			case SDL_EVENT_MOUSE_BUTTON_UP:
				return event.button.which == SDL_TOUCH_MOUSEID &&
				(touch.m_IsGestureActive || touch.m_IsLongPressActive);
			default: return false;
		}

		const editor::TouchResult result = editor::UpdateTouch
		(
			touch,
			static_cast<u64>(event.tfinger.fingerID),
			phase,
			event.tfinger.x * io.DisplaySize.x,
			event.tfinger.y * io.DisplaySize.y,
			SDL_GetTicks()
		);

		applyLongPress(result);

		if (result.m_HasGestureStarted)
		{
			// a plain release would commit the first finger's drag
			ui::RequestDragCancel(workspace.m_Canvas);

			io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
			io.AddMousePosEvent(result.m_CenterX, result.m_CenterY);
			io.AddMouseButtonEvent(ImGuiMouseButton_Middle, true);
		}
		else if (result.m_IsGestureActive)
		{
			io.AddMousePosEvent(result.m_CenterX, result.m_CenterY);
		}
		else if (result.m_HasGestureEnded)
		{
			io.AddMouseButtonEvent(ImGuiMouseButton_Middle, false);
		}

		return touch.m_IsLongPressActive || result.m_HasLongPressEnded;
	}
} // namespace editor_host
