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
	// Takes back the left press of the first finger: a canvas drag is cancelled, and the release happens away from every
	// widget, so that the one under the finger is not pressed. As events of a mouse both arrive in one frame: Dear ImGui holds
	// a button of a touch screen back for a frame after a move, and a slider would follow the pointer there.
	void TakeBackLeftPress(ImGuiIO& io, editor::Workspace& workspace)
	{
		editor::RequestWorkspaceDragCancel(workspace);
		io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
		io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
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

	// Two fingers move and pinch at once, and Dear ImGui takes no wheel in the frame of a movement. So a waiting event of
	// the gesture takes in the next one: a queue of both kinds would grow, and the view would lag behind the fingers and
	// go on after they left.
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

	// When a finger leaves, SDL queues the release of the mouse button it made of the finger, and then the finger's own event:
	// the first finger event that waits tells whether the system took the touch away. Later ones are of other fingers.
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
} // namespace

namespace editor_host
{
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

	// Two-finger gestures: SDL's pinch event zooms (wheel notches) and the finger centre pans (middle button held), see Editor/TouchGestures.h.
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
				if (touch.m_IsGestureActive)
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
		}
		else if (result.m_HasGestureEnded)
		{
			io.AddMouseButtonEvent(ImGuiMouseButton_Middle, false);
		}

		return touch.m_IsLongPressActive || result.m_HasLongPressEnded;
	}

	void ReserveWindowEdges(const ImVec2& insetMin, const ImVec2& insetMax)
	{
		ImGuiViewportP* viewport = static_cast<ImGuiViewportP*>(ImGui::GetMainViewport());

		// The bars of this frame start at the edges and add their heights: the sum is the inset of the next frame.
		viewport->BuildWorkInsetMin = insetMin;
		viewport->BuildWorkInsetMax = insetMax;
		// NewFrame has set this frame's inset to the sum of the last one, which the bars must stay part of. It lacks the
		// edges in the first frame and right after a rotation.
		viewport->WorkInsetMin = ImMax(viewport->WorkInsetMin, insetMin);
		viewport->WorkInsetMax = ImMax(viewport->WorkInsetMax, insetMax);
		viewport->UpdateWorkRect();
	}
} // namespace editor_host
