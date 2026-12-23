// Source/Editor/Tests/EditorInputTests.cpp
// What fingers do to the widgets under them (EditorInput.cpp), without a window: the events SDL sends for a touch go through
// HandleTouch as in the editor, and those it leaves go to Dear ImGui.

#include <memory>

#include "SDL3/SDL.h"
#include "doctest/doctest.h"
#include "imgui.h"

#include "Editor/EditorHostSupport.h"
#include "UI/Theme.h"

namespace
{
	constexpr f32 DISPLAY_WIDTH = 800.0f;
	constexpr f32 DISPLAY_HEIGHT = 600.0f;
	constexpr u32 LONG_PRESS_WAIT_MILLISECONDS = static_cast<u32>(editor::TOUCH_LONG_PRESS_MILLISECONDS) + 50;
	constexpr u32 FRAMES_TO_SETTLE = 6; // Dear ImGui spreads queued presses and releases over frames
	constexpr SDL_TouchID TOUCH_SCREEN = 7;
	const ImVec2 BUTTON_CENTER = ImVec2(200.0f, 200.0f);
	const ImVec2 BUTTON_SIZE = ImVec2(200.0f, 200.0f);
	const ImVec2 SLIDER_POSITION = ImVec2(100.0f, 400.0f);
	constexpr f32 SLIDER_WIDTH = 400.0f;
	constexpr f32 SLIDER_MINIMUM = 0.0f;
	constexpr f32 SLIDER_MAXIMUM = 1.0f;

	struct TouchedButton
	{
		ImGuiContext* m_Context = ImGui::CreateContext();
		ui::Context m_Ui;
		std::unique_ptr<editor::Workspace> m_Workspace = std::make_unique<editor::Workspace>();
		editor::TouchState m_Touch;
		u32 m_PressCount = 0;
		u32 m_RightClickCount = 0;
		f32 m_SliderValue = 0.0f; // of the slider below the button
		u64 m_EventNanoseconds = 0; // when SDL got the next finger event; 0: now

		TouchedButton()
		{
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.DisplaySize = ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT);
			io.DeltaTime = 1.0f / 60.0f;
			u8* pixels = nullptr;
			int width = 0;
			int height = 0;
			io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
			ui::SetCurrentContext(&m_Ui);
			DrawFrames(2);
		}

		~TouchedButton()
		{
			ui::SetCurrentContext(nullptr);
			ImGui::DestroyContext(m_Context);
		}

		TouchedButton(const TouchedButton&) = delete;
		TouchedButton& operator=(const TouchedButton&) = delete;

		void DrawFrames(u32 count)
		{
			for (u32 frame = 0; frame < count; ++frame)
			{
				ImGui::NewFrame();
				ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
				ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
				ImGui::Begin("touched", nullptr, ImGuiWindowFlags_NoDecoration);
				ImGui::SetCursorScreenPos(ImVec2(BUTTON_CENTER.x - BUTTON_SIZE.x * 0.5f, BUTTON_CENTER.y - BUTTON_SIZE.y * 0.5f)
				);

				const bool isPressed = ImGui::Button("button", BUTTON_SIZE);
				const bool isRightClicked = ImGui::IsItemClicked(ImGuiMouseButton_Right);
				m_PressCount += isPressed ? 1u : 0u;
				m_RightClickCount += isRightClicked ? 1u : 0u;
				ImGui::SetCursorScreenPos(SLIDER_POSITION);
				ImGui::SetNextItemWidth(SLIDER_WIDTH);
				ImGui::SliderScalar("##slider", ImGuiDataType_Float, &m_SliderValue, &SLIDER_MINIMUM, &SLIDER_MAXIMUM);
				ImGui::End();
				ImGui::Render();
			}
		}

		void SendFinger(u32 type, u64 finger, ImVec2 position, SDL_TouchID touch = TOUCH_SCREEN)
		{
			SDL_Event event = {};
			event.type = type;
			event.tfinger.timestamp = m_EventNanoseconds;
			event.tfinger.touchID = touch;
			event.tfinger.fingerID = finger;
			event.tfinger.x = position.x / DISPLAY_WIDTH;
			event.tfinger.y = position.y / DISPLAY_HEIGHT;
			editor_host::HandleTouch(m_Touch, event, ImGui::GetIO(), *m_Workspace);
		}

		// The mouse button SDL makes of the first finger, or a real one.
		void SendLeftButton(bool isDown, ImVec2 position, SDL_MouseID mouse)
		{
			SDL_Event event = {};
			event.type = isDown ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
			event.button.timestamp = m_EventNanoseconds;
			event.button.which = mouse;
			event.button.button = SDL_BUTTON_LEFT;
			ImGuiIO& io = ImGui::GetIO();
			const bool isConsumed = editor_host::HandleTouch(m_Touch, event, io, *m_Workspace);

			if (!isConsumed)
			{
				// as Dear ImGui's SDL backend: it spreads the events of a touch screen over more frames than those of a mouse
				io.AddMouseSourceEvent(mouse == SDL_TOUCH_MOUSEID ? ImGuiMouseSource_TouchScreen : ImGuiMouseSource_Mouse);
				io.AddMousePosEvent(position.x, position.y);
				io.AddMouseButtonEvent(ImGuiMouseButton_Left, isDown);
			}
		}

		// SDL sends the mouse event it makes of a finger before the finger's own event.
		void PutFirstFingerDown(ImVec2 position)
		{
			SendLeftButton(true, position, SDL_TOUCH_MOUSEID);
			SendFinger(SDL_EVENT_FINGER_DOWN, 1, position);
		}

		void LiftFirstFinger(ImVec2 position)
		{
			SendLeftButton(false, position, SDL_TOUCH_MOUSEID);
			SendFinger(SDL_EVENT_FINGER_UP, 1, position);
		}
	};
} // namespace

TEST_CASE("ATapOnAButtonPressesIt")
{
	TouchedButton touched;
	touched.PutFirstFingerDown(BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	touched.LiftFirstFinger(BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	CHECK(touched.m_PressCount == 1);
	CHECK(touched.m_RightClickCount == 0);
}

TEST_CASE("AShortTapThatIsHandledLateIsNoLongPress")
{
	TouchedButton touched;
	const u64 start = SDL_GetTicksNS();
	touched.m_EventNanoseconds = start;
	touched.PutFirstFingerDown(BUTTON_CENTER);
	touched.DrawFrames(1);
	SDL_Delay(LONG_PRESS_WAIT_MILLISECONDS); // a slow frame; the finger was lifted long before its end
	touched.m_EventNanoseconds = start + SDL_MS_TO_NS(100);
	touched.LiftFirstFinger(BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	CHECK(touched.m_PressCount == 1);
	CHECK(touched.m_RightClickCount == 0);
}

TEST_CASE("ALongPressForgivesMoreMovementAtALargerUIScale")
{
	TouchedButton touched;
	constexpr f32 PHONE_SCALE = 3.0f;
	ui::ApplyScaledStyle(touched.m_Ui, ImGui::GetStyle(), PHONE_SCALE);
	touched.PutFirstFingerDown(BUTTON_CENTER);
	touched.DrawFrames(1);
	touched.SendFinger(SDL_EVENT_FINGER_MOTION, 1, ImVec2(BUTTON_CENTER.x + 15.0f, BUTTON_CENTER.y)); // 5 at scale 1
	SDL_Delay(LONG_PRESS_WAIT_MILLISECONDS);
	touched.SendFinger(SDL_EVENT_FINGER_MOTION, 1, ImVec2(BUTTON_CENTER.x + 15.0f, BUTTON_CENTER.y));
	touched.DrawFrames(FRAMES_TO_SETTLE);
	CHECK(touched.m_RightClickCount == 1);
}

TEST_CASE("ALongPressOnAButtonIsARightClickAndDoesNotPressIt")
{
	TouchedButton touched;
	touched.PutFirstFingerDown(BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	SDL_Delay(LONG_PRESS_WAIT_MILLISECONDS);
	touched.SendFinger(SDL_EVENT_FINGER_MOTION, 1, BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	touched.LiftFirstFinger(BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	CHECK(touched.m_PressCount == 0);
	CHECK(touched.m_RightClickCount == 1);
}

TEST_CASE("ATwoFingerGestureThatStartsOnAButtonDoesNotPressIt")
{
	for (const u32 framesBetween : { 0u, FRAMES_TO_SETTLE })
	{
		TouchedButton touched;
		touched.PutFirstFingerDown(BUTTON_CENTER);
		touched.DrawFrames(framesBetween);
		touched.SendFinger(SDL_EVENT_FINGER_DOWN, 2, ImVec2(BUTTON_CENTER.x + 40.0f, BUTTON_CENTER.y));
		touched.DrawFrames(FRAMES_TO_SETTLE);
		touched.LiftFirstFinger(BUTTON_CENTER);
		touched.SendFinger(SDL_EVENT_FINGER_UP, 2, ImVec2(BUTTON_CENTER.x + 40.0f, BUTTON_CENTER.y));
		touched.DrawFrames(FRAMES_TO_SETTLE);
		CAPTURE(framesBetween);
		CHECK(touched.m_PressCount == 0);
	}
}

// The press is taken back away from the finger, and a slider must not follow it there.
TEST_CASE("ALongPressOrASecondFingerOnASliderKeepsItsValue")
{
	const ImVec2 middle = ImVec2(SLIDER_POSITION.x + SLIDER_WIDTH * 0.5f, SLIDER_POSITION.y + 5.0f);

	for (const bool isLongPress : { true, false })
	{
		TouchedButton touched;
		touched.PutFirstFingerDown(middle);
		touched.DrawFrames(FRAMES_TO_SETTLE);
		const f32 valueAtTheFinger = touched.m_SliderValue;
		REQUIRE(valueAtTheFinger > 0.4f);

		if (isLongPress)
		{
			SDL_Delay(LONG_PRESS_WAIT_MILLISECONDS);
			touched.SendFinger(SDL_EVENT_FINGER_MOTION, 1, middle);
		}
		else
		{
			touched.SendFinger(SDL_EVENT_FINGER_DOWN, 2, ImVec2(middle.x + 40.0f, middle.y));
		}

		touched.DrawFrames(FRAMES_TO_SETTLE);
		CAPTURE(isLongPress);
		CHECK(touched.m_SliderValue == valueAtTheFinger);
	}
}

// Android's SDL makes touch events of a mouse, too.
TEST_CASE("AHeldMouseButtonIsNotALongPress")
{
	TouchedButton touched;
	touched.SendLeftButton(true, BUTTON_CENTER, 1);
	touched.SendFinger(SDL_EVENT_FINGER_DOWN, 1, BUTTON_CENTER, SDL_MOUSE_TOUCHID);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	SDL_Delay(LONG_PRESS_WAIT_MILLISECONDS);
	touched.SendFinger(SDL_EVENT_FINGER_MOTION, 1, BUTTON_CENTER, SDL_MOUSE_TOUCHID);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	CHECK(touched.m_RightClickCount == 0);
}

// The system takes a touch away (a swipe from the edge of the screen, a call): what it dragged goes back.
TEST_CASE("ACancelledTouchCancelsTheCanvasDrag")
{
	TouchedButton touched;
	touched.PutFirstFingerDown(BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	touched.SendLeftButton(false, BUTTON_CENTER, SDL_TOUCH_MOUSEID);
	touched.SendFinger(SDL_EVENT_FINGER_CANCELED, 1, BUTTON_CENTER);
	CHECK(touched.m_Workspace->m_Canvas.m_DragCancelFrame != ui::NO_DRAG_CANCEL);
	CHECK(touched.m_Workspace->m_FrameGraphPanel.m_Canvas.m_DragCancelFrame != ui::NO_DRAG_CANCEL);
}
