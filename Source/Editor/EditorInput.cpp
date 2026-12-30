// Source/Editor/EditorInput.cpp

#include <cfloat>

#include "SDL3/SDL.h"
#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/EditorHostSupport.h"
#include "UI/Canvas.h"
#include "UI/Theme.h"

namespace
{
	// Shorter than the time after which Android repeats a held key by default (ViewConfiguration.getKeyRepeatTimeout).
	constexpr u64 KEY_REPEAT_DELAY_MILLISECONDS = 380;

	// Takes back the left press of the first finger: cancels a canvas drag and releases the button away from every widget, so
	// that the one under the finger is not pressed. Both events are sent as mouse events so that they arrive in one frame:
	// for a touch screen Dear ImGui holds a button back for a frame after a move, and a slider would follow the pointer
	// there.
	void TakeBackLeftPress(ImGuiIO& io, editor::Workspace& workspace)
	{
		editor::RequestWorkspaceDragCancel(workspace);
		io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
		io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
	}

	// When a finger leaves, SDL queues the release of the mouse button it made from the finger, then the finger's own event.
	// The first finger event in the queue therefore tells whether the system took the touch away; later ones are of other
	// fingers.
	bool IsReleaseOfACancelledTouch(const SDL_Event& event)
	{
		if (event.type != SDL_EVENT_MOUSE_BUTTON_UP || event.button.which != SDL_TOUCH_MOUSEID)
		{
			return false;
		}

		SDL_Event next = {};
		const int count = SDL_PeepEvents(&next, 1, SDL_PEEKEVENT, SDL_EVENT_FINGER_FIRST, SDL_EVENT_FINGER_LAST);

		return count == 1 && next.type == SDL_EVENT_FINGER_CANCELED;
	}

	// The event of `type` that waits in Dear ImGui's queue behind the last press or release, or null.
	ImGuiInputEvent* FindWaitingEvent(ImGuiInputEventType type)
	{
		ImVector<ImGuiInputEvent>& queue = ImGui::GetCurrentContext()->InputEventsQueue;

		for (int index = queue.Size - 1; index >= 0; --index)
		{
			ImGuiInputEvent& event = queue[index];

			if (event.Type == type)
			{
				return &event;
			}

			if (event.Type != ImGuiInputEventType_MousePos && event.Type != ImGuiInputEventType_MouseWheel)
			{
				return nullptr;
			}
		}

		return nullptr;
	}

	// Two fingers move and pinch at once, and Dear ImGui takes no wheel event in the frame of a movement. A new gesture event
	// is therefore merged into the one that waits: a queue of both kinds would grow, and the view would lag behind the
	// fingers and go on after they left.
	void MoveGestureCenter(ImGuiIO& io, f32 x, f32 y)
	{
		if (ImGuiInputEvent* const waiting = FindWaitingEvent(ImGuiInputEventType_MousePos))
		{
			waiting->MousePos.PosX = ImFloor(x); // as AddMousePosEvent
			waiting->MousePos.PosY = ImFloor(y);

			return;
		}

		io.AddMousePosEvent(x, y);
	}

	void ZoomGesture(ImGuiIO& io, f32 notches)
	{
		if (ImGuiInputEvent* const waiting = FindWaitingEvent(ImGuiInputEventType_MouseWheel))
		{
			waiting->MouseWheel.WheelY += notches;

			return;
		}

		io.AddMouseWheelEvent(0.0f, notches);
	}
} // namespace

namespace editor_host
{
	static_assert(ui::TOUCH_DRAG_THRESHOLD_PIXELS >= editor::TOUCH_LONG_PRESS_MOVEMENT_THRESHOLD);

	void ApplyLongPress(const editor::TouchResult& result, ImGuiIO& io, editor::Workspace& workspace)
	{
		if (!result.m_HasLongPressStarted)
		{
			return;
		}

		TakeBackLeftPress(io, workspace);
		io.AddMousePosEvent(result.m_CenterX, result.m_CenterY);
		io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
		io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
	}

	void AddTypedPeriod(u32 key, u32 typed, ImGuiIO& io)
	{
		if (typed != SDLK_PERIOD || key == SDLK_PERIOD)
		{
			return;
		}

		// Press and release at once: the user may let go of Shift first, and the key that comes up then is not the one that
		// typed ".".
		io.AddKeyEvent(ImGuiKey_Period, true);
		io.AddKeyEvent(ImGuiKey_Period, false);
	}

	// Two-finger gestures: a pinch zooms (wheel notches) and the finger centre pans (middle button held), see Editor/TouchGestures.h.
	// One finger stays with SDL's touch-to-mouse mapping (left button). While a gesture runs, SDL's synthesized mouse
	// events are dropped so they do not fight the gesture. A gesture takes back what the first finger was dragging on the
	// canvas. Returns true when the event was consumed.
	bool HandleTouch(editor::TouchState& touch, const SDL_Event& event, ImGuiIO& io, editor::Workspace& workspace)
	{
		// When the event happened: after a slow frame a short tap comes late, but it stays short.
		const bool hasEventTime = event.common.timestamp != 0;
		const u64 milliseconds = hasEventTime ? SDL_NS_TO_MS(event.common.timestamp) : SDL_GetTicks();
		ApplyLongPress(editor::UpdateTouchTime(touch, milliseconds), io, workspace);
		editor::TouchPhase phase = editor::TouchPhase::MOVE;

		// a gesture or a long press has taken the left press back already
		const bool isLeftPressTaken = touch.m_IsGestureActive || touch.m_IsLongPressActive;
		const bool isCancelRelease = IsReleaseOfACancelledTouch(event);

		if (isCancelRelease && !isLeftPressTaken)
		{
			TakeBackLeftPress(io, workspace);

			return true;
		}

		switch (event.type)
		{
			case SDL_EVENT_FINGER_DOWN: phase = editor::TouchPhase::DOWN; break;
			case SDL_EVENT_FINGER_MOTION: phase = editor::TouchPhase::MOVE; break;
			case SDL_EVENT_FINGER_UP:
			case SDL_EVENT_FINGER_CANCELED: phase = editor::TouchPhase::UP; break;
			case SDL_EVENT_PINCH_UPDATE:
				if (touch.m_IsGestureActive && touch.m_HasSystemPinch)
				{
					ZoomGesture(io, editor::PinchNotches(event.pinch.scale));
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

		// SDL can make touch events of a mouse (its default on Android); the mouse events themselves are used.
		if (event.tfinger.touchID == SDL_MOUSE_TOUCHID)
		{
			return false;
		}

		// The system took the touch away. The release SDL made of it is queued already, and must not commit a drag.
		if (event.type == SDL_EVENT_FINGER_CANCELED)
		{
			editor::RequestWorkspaceDragCancel(workspace);
		}

		const editor::TouchResult result = editor::UpdateTouch
		(
			touch,
			static_cast<u64>(event.tfinger.fingerID),
			phase,
			event.tfinger.x * io.DisplaySize.x,
			event.tfinger.y * io.DisplaySize.y,
			milliseconds,
			ui::Scaled(editor::TOUCH_LONG_PRESS_MOVEMENT_THRESHOLD)
		);

		ApplyLongPress(result, io, workspace);

		if (result.m_HasGestureStarted)
		{
			TakeBackLeftPress(io, workspace); // a plain release would commit the first finger's drag
			io.AddMousePosEvent(result.m_CenterX, result.m_CenterY);
			io.AddMouseButtonEvent(ImGuiMouseButton_Middle, true);
		}
		else if (result.m_IsGestureActive)
		{
			MoveGestureCenter(io, result.m_CenterX, result.m_CenterY);
			ZoomGesture(io, editor::PinchNotches(result.m_PinchScale));
		}
		else if (result.m_HasGestureEnded)
		{
			io.AddMouseButtonEvent(ImGuiMouseButton_Middle, false);
		}

		return touch.m_IsLongPressActive || result.m_HasLongPressEnded;
	}

	bool IsBackKeyPress(BackKeyState& state, const SDL_Event& event)
	{
		if (event.type != SDL_EVENT_KEY_DOWN)
		{
			return false;
		}

		const bool isBackKey = event.key.key == SDLK_AC_BACK || event.key.scancode == SDL_SCANCODE_AC_BACK;

		if (!isBackKey)
		{
			return false;
		}

		const u64 milliseconds = SDL_NS_TO_MS(event.key.timestamp);
		const bool isSoonAfterPress =
			state.m_HasPress && milliseconds - state.m_PressMilliseconds < KEY_REPEAT_DELAY_MILLISECONDS;
		const bool isPress = !event.key.repeat || isSoonAfterPress;

		if (isPress)
		{
			state = { .m_PressMilliseconds = milliseconds, .m_HasPress = true };
		}

		return isPress;
	}

	bool ShouldShowKeyboardAgain(const ImGuiIO& io, bool isKeyboardShown)
	{
		// A tap beside the field has taken the caret away in the frame of its press.
		const bool isTapEnding = io.MouseReleased[ImGuiMouseButton_Left];

		return io.WantTextInput && isTapEnding && !isKeyboardShown;
	}

	bool AreRendererTexturesLost(const SDL_Event& event)
	{
		// SDL_EVENT_RENDER_TARGETS_RESET is only about textures that are drawn into; the editor has none. Direct3D 9 sends it at
		// every change of the window's size.
		return event.type == SDL_EVENT_RENDER_DEVICE_RESET;
	}

	void ReserveWindowEdges(const ImVec2& insetMin, const ImVec2& insetMax)
	{
		ImGuiViewportP* viewport = static_cast<ImGuiViewportP*>(ImGui::GetMainViewport());

		// The bars of this frame start at the edges and add their heights: the sum is the inset of the next frame.
		viewport->BuildWorkInsetMin = insetMin;
		viewport->BuildWorkInsetMax = insetMax;
		// NewFrame has set this frame's inset to the sum of the last frame, which includes the bars and must be kept. It
		// lacks the edges in the first frame and right after a rotation.
		viewport->WorkInsetMin = ImMax(viewport->WorkInsetMin, insetMin);
		viewport->WorkInsetMax = ImMax(viewport->WorkInsetMax, insetMax);
		viewport->UpdateWorkRect();
	}
} // namespace editor_host
