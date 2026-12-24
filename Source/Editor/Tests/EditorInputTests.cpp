// Source/Editor/Tests/EditorInputTests.cpp
// What fingers do to the widgets under them (EditorInput.cpp), without a window: the events SDL sends for a touch go through
// HandleTouch as in the editor, and those it leaves go to Dear ImGui.

#include <cmath>
#include <memory>

#include "SDL3/SDL.h"
#include "doctest/doctest.h"
#include "imgui.h"

#include "imgui_internal.h"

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
	constexpr u32 PINCH_SAMPLES = 60; // a second of two moving fingers
	constexpr f32 PINCH_SCALE = 1.02f; // of the finger distance, per sample

	struct TouchedButton
	{
		ImGuiContext* m_Context = ImGui::CreateContext();
		ui::Context m_Ui;
		std::unique_ptr<editor::Workspace> m_Workspace = std::make_unique<editor::Workspace>();
		editor::TouchState m_Touch;
		u32 m_PressCount = 0;
		u32 m_RightClickCount = 0;
		u32 m_DoubleClickCount = 0;
		f32 m_SliderValue = 0.0f; // of the slider below the button
		f32 m_WheelNotches = 0.0f; // sum over the frames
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
				m_DoubleClickCount += ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) ? 1u : 0u;
				m_WheelNotches += ImGui::GetIO().MouseWheel;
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

		void SendPinch(f32 scale)
		{
			SDL_Event event = {};
			event.type = SDL_EVENT_PINCH_UPDATE;
			event.pinch.timestamp = m_EventNanoseconds;
			event.pinch.scale = scale;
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

		void MoveFirstFinger(ImVec2 position)
		{
			ImGui::GetIO().AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
			ImGui::GetIO().AddMousePosEvent(position.x, position.y);
			SendFinger(SDL_EVENT_FINGER_MOTION, 1, position);
		}

		void LiftFirstFinger(ImVec2 position)
		{
			SendLeftButton(false, position, SDL_TOUCH_MOUSEID);
			SendFinger(SDL_EVENT_FINGER_UP, 1, position);
		}
	};

	// Draws a text field at `BUTTON_CENTER` for some frames; true when one of them asks for the hidden keyboard again.
	bool DrawFieldFrames(char* text, size_t textSize, bool isKeyboardShown)
	{
		bool isAsked = false;

		for (u32 frame = 0; frame < FRAMES_TO_SETTLE; ++frame)
		{
			ImGui::NewFrame();
			isAsked |= editor_host::ShouldShowKeyboardAgain(ImGui::GetIO(), isKeyboardShown);
			ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
			ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
			ImGui::Begin("field", nullptr, ImGuiWindowFlags_NoDecoration);
			ImGui::SetCursorScreenPos(ImVec2(BUTTON_CENTER.x - 50.0f, BUTTON_CENTER.y - 5.0f));
			ImGui::SetNextItemWidth(100.0f);
			ImGui::InputText("##field", text, textSize);
			ImGui::End();
			ImGui::Render();
		}

		return isAsked;
	}

	const ImVec2 EDGE_INSET_MIN = ImVec2(30.0f, 40.0f); // a camera on the left, the system's status bar on top
	const ImVec2 EDGE_INSET_MAX = ImVec2(50.0f, 20.0f); // the navigation bar on the right, a gesture bar at the bottom
	constexpr f32 STATUS_BAR_ROWS = 24.0f;

	// Where a frame puts the menu bar, the status bar and what is left for the dock space.
	struct FrameBars
	{
		ImRect m_WorkArea;
		ImRect m_MenuBar;
		ImRect m_StatusBar;
	};

	FrameBars DrawFrameWithBars(const ImVec2& insetMin, const ImVec2& insetMax)
	{
		FrameBars bars;
		ImGui::NewFrame();
		editor_host::ReserveWindowEdges(insetMin, insetMax);
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		bars.m_WorkArea.Min = viewport->WorkPos;
		bars.m_WorkArea.Max = ImVec2(viewport->WorkPos.x + viewport->WorkSize.x, viewport->WorkPos.y + viewport->WorkSize.y);
		const bool isMenuOpen = ImGui::BeginMainMenuBar();
		CHECK(isMenuOpen);

		if (isMenuOpen)
		{
			bars.m_MenuBar = ImGui::GetCurrentWindow()->Rect();
			ImGui::EndMainMenuBar();
		}

		ImGui::BeginViewportSideBar
		(
			"##statusbar",
			ImGui::GetMainViewport(),
			ImGuiDir_Down,
			STATUS_BAR_ROWS,
			ImGuiWindowFlags_None
		);

		bars.m_StatusBar = ImGui::GetCurrentWindow()->Rect();
		ImGui::End();
		ImGui::Render();

		return bars;
	}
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

// SDL on Android sends the movement of both fingers and then the pinch, once per frame. Dear ImGui takes no wheel in the
// frame of a movement: a queue of both would grow, and the view would go on zooming long after the fingers left.
TEST_CASE("APinchEndsWithTheFingers")
{
	TouchedButton touched;
	touched.m_Touch.m_HasSystemPinch = true;
	touched.PutFirstFingerDown(BUTTON_CENTER);
	touched.DrawFrames(1);
	ImVec2 left = BUTTON_CENTER;
	ImVec2 right = ImVec2(BUTTON_CENTER.x + 40.0f, BUTTON_CENTER.y);
	touched.SendFinger(SDL_EVENT_FINGER_DOWN, 2, right);
	touched.DrawFrames(FRAMES_TO_SETTLE);

	for (u32 sample = 0; sample < PINCH_SAMPLES; ++sample)
	{
		left.x -= 2.0f;
		right.x += 4.0f;
		touched.SendFinger(SDL_EVENT_FINGER_MOTION, 1, left);
		touched.SendFinger(SDL_EVENT_FINGER_MOTION, 2, right);
		touched.SendPinch(PINCH_SCALE);
		touched.DrawFrames(1);
	}

	touched.LiftFirstFinger(left);
	touched.SendFinger(SDL_EVENT_FINGER_UP, 2, right);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	const f32 allNotches = static_cast<f32>(PINCH_SAMPLES) * editor::PinchNotches(PINCH_SCALE);
	CHECK(touched.m_WheelNotches == doctest::Approx(allNotches).epsilon(0.001));
	CHECK(ImGui::GetCurrentContext()->InputEventsQueue.Size == 0);
	CHECK(!ImGui::GetIO().MouseDown[ImGuiMouseButton_Middle]);
	CHECK(ImGui::GetIO().MousePos.x == (left.x + right.x) * 0.5f);
}

// SDL on Windows and Linux reports the two fingers of a touch screen but no pinch. Moving both the same way is no pinch.
TEST_CASE("TwoFingersThatMoveApartZoomWithoutAPinchOfTheSystem")
{
	struct Movement
	{
		f32 m_Step = 0.0f; // of both fingers, pixels
		f32 m_Spread = 0.0f; // of the right finger alone
	};

	const Movement movements[] =
	{
		{ .m_Step = 1.0f, .m_Spread = 0.0f },
		{ .m_Step = 1.0f, .m_Spread = 4.0f },
		{ .m_Step = 1.0f, .m_Spread = -1.0f },
		// fast: their distance changes by more than the threshold between the events of the one and the other finger
		{ .m_Step = 20.0f, .m_Spread = 0.0f },
		{ .m_Step = -20.0f, .m_Spread = 0.0f },
		{ .m_Step = 20.0f, .m_Spread = 4.0f },
	};

	for (const Movement& movement : movements)
	{
		TouchedButton touched;
		touched.m_Touch.m_HasSystemPinch = false;
		touched.PutFirstFingerDown(BUTTON_CENTER);
		touched.DrawFrames(1);
		ImVec2 left = BUTTON_CENTER;
		ImVec2 right = ImVec2(BUTTON_CENTER.x + 200.0f, BUTTON_CENTER.y);
		touched.SendFinger(SDL_EVENT_FINGER_DOWN, 2, right);
		touched.DrawFrames(FRAMES_TO_SETTLE);

		for (u32 sample = 0; sample < PINCH_SAMPLES; ++sample)
		{
			left.x += movement.m_Step;
			right.x += movement.m_Step + movement.m_Spread;
			touched.SendFinger(SDL_EVENT_FINGER_MOTION, 1, left);
			touched.SendFinger(SDL_EVENT_FINGER_MOTION, 2, right);
			touched.DrawFrames(1);
		}

		touched.LiftFirstFinger(left);
		touched.SendFinger(SDL_EVENT_FINGER_UP, 2, right);
		touched.DrawFrames(FRAMES_TO_SETTLE);
		const f32 allNotches = editor::PinchNotches((right.x - left.x) / 200.0f);
		CAPTURE(movement.m_Step);
		CAPTURE(movement.m_Spread);
		CAPTURE(allNotches);
		// what the threshold holds back is less than a notch at this distance
		CHECK(std::abs(touched.m_WheelNotches - allNotches) < 1.0f);
		const bool isStill = std::abs(touched.m_WheelNotches) < 0.001f;
		CHECK(isStill == (movement.m_Spread == 0.0f));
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

TEST_CASE("ACancelledTouchDoesNotPressTheButtonUnderIt")
{
	REQUIRE(SDL_InitSubSystem(SDL_INIT_EVENTS));
	TouchedButton touched;
	touched.PutFirstFingerDown(BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);

	// SDL queues the release of its mouse button and then the cancel; the editor reads them one by one.
	SDL_Event cancel = {};
	cancel.type = SDL_EVENT_FINGER_CANCELED;
	cancel.tfinger.touchID = TOUCH_SCREEN;
	cancel.tfinger.fingerID = 1;
	REQUIRE(SDL_PushEvent(&cancel));
	touched.SendLeftButton(false, BUTTON_CENTER, SDL_TOUCH_MOUSEID);
	SDL_FlushEvent(SDL_EVENT_FINGER_CANCELED);
	touched.SendFinger(SDL_EVENT_FINGER_CANCELED, 1, BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	CHECK(touched.m_PressCount == 0);

	// the next tap is a tap again
	touched.PutFirstFingerDown(BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	touched.LiftFirstFinger(BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	CHECK(touched.m_PressCount == 1);
	SDL_QuitSubSystem(SDL_INIT_EVENTS);
}

// SDL holds the key of the Back gesture of Android 13 and later down for half a second: a second gesture in that time comes
// as a repeat. A key that is really held repeats later, and then many times.
TEST_CASE("ASecondBackGestureRightAfterTheFirstCounts")
{
	struct BackEvent
	{
		u64 m_Milliseconds = 0;
		bool m_IsRepeat = false;
		bool m_IsPress = false;
	};

	const BackEvent events[] =
	{
		{
			.m_Milliseconds = 1000,
			.m_IsRepeat = false,
			.m_IsPress = true,
		},
		{
			.m_Milliseconds = 1250,
			.m_IsRepeat = true,
			.m_IsPress = true,
		},
		{
			.m_Milliseconds = 1500,
			.m_IsRepeat = true,
			.m_IsPress = true,
		},
		{
			.m_Milliseconds = 5000,
			.m_IsRepeat = false,
			.m_IsPress = true,
		}, // held from here on
		{
			.m_Milliseconds = 5400,
			.m_IsRepeat = true,
			.m_IsPress = false,
		},
		{
			.m_Milliseconds = 5450,
			.m_IsRepeat = true,
			.m_IsPress = false,
		},
		{
			.m_Milliseconds = 5500,
			.m_IsRepeat = true,
			.m_IsPress = false,
		},
	};

	editor_host::BackKeyState state;

	for (const BackEvent& back : events)
	{
		SDL_Event event = {};
		event.type = SDL_EVENT_KEY_DOWN;
		event.key.timestamp = SDL_MS_TO_NS(back.m_Milliseconds);
		event.key.key = SDLK_AC_BACK;
		event.key.scancode = SDL_SCANCODE_AC_BACK;
		event.key.repeat = back.m_IsRepeat;
		CAPTURE(back.m_Milliseconds);
		CHECK(editor_host::IsBackKeyPress(state, event) == back.m_IsPress);
	}

	SDL_Event other = {};
	other.type = SDL_EVENT_KEY_DOWN;
	other.key.key = SDLK_A;
	CHECK(!editor_host::IsBackKeyPress(state, other));
}

// A finger lands less exactly than a mouse stays still.
TEST_CASE("ATapAFewPixelsFromTheFirstStillMakesADoubleClick")
{
	constexpr f32 FINGER_MISS = 15.0f;
	TouchedButton touched;
	const ImVec2 second(BUTTON_CENTER.x + FINGER_MISS, BUTTON_CENTER.y);

	for (const ImVec2 position : { BUTTON_CENTER, second })
	{
		ui::ApplyScaledPointerDistances(ImGui::GetIO()); // as the workspace does in each frame
		touched.PutFirstFingerDown(position);
		touched.DrawFrames(3);
		touched.LiftFirstFinger(position);
		touched.DrawFrames(3);
	}

	CHECK(touched.m_DoubleClickCount == 1);
}

// Flicking the same spot again and again turns a model; it must not reset the camera.
TEST_CASE("TwoSwipesFromTheSameSpotMakeNoDoubleClick")
{
	constexpr f32 SWIPE_LENGTH = 80.0f;
	constexpr f32 FINGER_MISS = 10.0f;
	TouchedButton touched;

	for (const f32 x : { BUTTON_CENTER.x, BUTTON_CENTER.x + FINGER_MISS })
	{
		ui::ApplyScaledPointerDistances(ImGui::GetIO()); // as the workspace does in each frame
		touched.PutFirstFingerDown(ImVec2(x, BUTTON_CENTER.y));
		touched.DrawFrames(2);
		touched.MoveFirstFinger(ImVec2(x + SWIPE_LENGTH, BUTTON_CENTER.y));
		touched.DrawFrames(2);
		touched.LiftFirstFinger(ImVec2(x + SWIPE_LENGTH, BUTTON_CENTER.y));
		touched.DrawFrames(3);
	}

	CHECK(touched.m_DoubleClickCount == 0);
}

TEST_CASE("ATapOnATextFieldBringsAHiddenKeyboardBack")
{
	TouchedButton touched; // for its Dear ImGui context
	char text[16] = "name";
	DrawFieldFrames(text, sizeof(text), false);

	const auto tap = [&](ImVec2 position, bool isKeyboardShown)
	{
		touched.PutFirstFingerDown(position);
		const bool isAskedAtPress = DrawFieldFrames(text, sizeof(text), isKeyboardShown);
		touched.LiftFirstFinger(position);
		const bool isAskedAtRelease = DrawFieldFrames(text, sizeof(text), isKeyboardShown);

		return isAskedAtPress || isAskedAtRelease;
	};

	tap(BUTTON_CENTER, true);
	REQUIRE(ImGui::GetIO().WantTextInput);
	CHECK(!tap(BUTTON_CENTER, true));
	CHECK(!DrawFieldFrames(text, sizeof(text), false)); // hidden with the Back key: it stays hidden
	CHECK(tap(BUTTON_CENTER, false));
	REQUIRE(ImGui::GetIO().WantTextInput);
	CHECK(!tap(ImVec2(BUTTON_CENTER.x, BUTTON_CENTER.y + 200.0f), false)); // beside the field: it is left
	CHECK(!ImGui::GetIO().WantTextInput);
}

// One finger is lifted and the system takes another one away, all before the editor reads the events: the tap still counts.
TEST_CASE("ATapCountsWhenAnotherFingerIsCancelledRightAfterIt")
{
	REQUIRE(SDL_InitSubSystem(SDL_INIT_EVENTS));
	TouchedButton touched;
	touched.PutFirstFingerDown(BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);

	// what waits behind the release of the mouse button
	const SDL_EventType types[] = { SDL_EVENT_FINGER_UP, SDL_EVENT_FINGER_DOWN, SDL_EVENT_FINGER_CANCELED };
	const SDL_FingerID fingers[] = { 1, 2, 2 };

	for (u32 index = 0; index < std::size(types); ++index)
	{
		SDL_Event waiting = {};
		waiting.type = types[index];
		waiting.tfinger.touchID = TOUCH_SCREEN;
		waiting.tfinger.fingerID = fingers[index];
		REQUIRE(SDL_PushEvent(&waiting));
	}

	touched.SendLeftButton(false, BUTTON_CENTER, SDL_TOUCH_MOUSEID);
	SDL_FlushEvents(SDL_EVENT_FINGER_FIRST, SDL_EVENT_FINGER_LAST);
	touched.SendFinger(SDL_EVENT_FINGER_UP, 1, BUTTON_CENTER);
	touched.DrawFrames(FRAMES_TO_SETTLE);
	CHECK(touched.m_PressCount == 1);
	SDL_QuitSubSystem(SDL_INIT_EVENTS);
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

// A French keyboard types "." with Shift and the ";" key.
TEST_CASE("APeriodTypedWithAnotherKeyIsAPeriodKeyPress")
{
	TouchedButton touched; // for its Dear ImGui context
	ImGuiIO& io = ImGui::GetIO();
	u32 pressCount = 0;

	const auto countPresses = [&]()
	{
		for (u32 count = 0; count < FRAMES_TO_SETTLE; ++count)
		{
			ImGui::NewFrame();
			pressCount += ImGui::IsKeyPressed(ImGuiKey_Period, false) ? 1u : 0u;
			ImGui::EndFrame();
		}
	};

	editor_host::AddTypedPeriod(SDLK_SEMICOLON, SDLK_PERIOD, io);
	countPresses();
	CHECK(pressCount == 1);
	CHECK(!ImGui::IsKeyDown(ImGuiKey_Period));

	editor_host::AddTypedPeriod(SDLK_SEMICOLON, SDLK_PERIOD, io);
	countPresses();
	CHECK(pressCount == 2);

	// a key that is the period key already reaches Dear ImGui as one, and the ";" itself is no period
	editor_host::AddTypedPeriod(SDLK_PERIOD, SDLK_PERIOD, io);
	editor_host::AddTypedPeriod(SDLK_SEMICOLON, SDLK_SEMICOLON, io);
	countPresses();
	CHECK(pressCount == 2);
}

// Android: its status bar, navigation bar and camera take edges of the window. The panels get what the editor's own two
// bars leave; else the tabs of the upper panels are under the menu bar.
TEST_CASE("TheDockSpaceStaysClearOfTheBarsWhenTheSystemTakesEdges")
{
	TouchedButton touched; // for its Dear ImGui context
	DrawFrameWithBars(EDGE_INSET_MIN, EDGE_INSET_MAX);
	const FrameBars bars = DrawFrameWithBars(EDGE_INSET_MIN, EDGE_INSET_MAX);
	CHECK(bars.m_MenuBar.Min.x == EDGE_INSET_MIN.x);
	CHECK(bars.m_MenuBar.Min.y == EDGE_INSET_MIN.y);
	CHECK(bars.m_MenuBar.GetHeight() > 0.0f);
	CHECK(bars.m_StatusBar.Max.x == DISPLAY_WIDTH - EDGE_INSET_MAX.x);
	CHECK(bars.m_StatusBar.Max.y == DISPLAY_HEIGHT - EDGE_INSET_MAX.y);
	CHECK(bars.m_WorkArea.Min.x == EDGE_INSET_MIN.x);
	CHECK(bars.m_WorkArea.Max.x == DISPLAY_WIDTH - EDGE_INSET_MAX.x);
	CHECK(bars.m_WorkArea.Min.y == bars.m_MenuBar.Max.y);
	CHECK(bars.m_WorkArea.Max.y == bars.m_StatusBar.Min.y);
}

TEST_CASE("TheDockSpaceFollowsTheSystemEdgesAfterARotation")
{
	TouchedButton touched;
	DrawFrameWithBars(EDGE_INSET_MIN, EDGE_INSET_MAX);
	DrawFrameWithBars(EDGE_INSET_MIN, EDGE_INSET_MAX);
	// the other landscape side: left and right change places
	const ImVec2 turnedMin(EDGE_INSET_MAX.x, EDGE_INSET_MIN.y);
	const ImVec2 turnedMax(EDGE_INSET_MIN.x, EDGE_INSET_MAX.y);
	const FrameBars first = DrawFrameWithBars(turnedMin, turnedMax);
	CHECK(first.m_WorkArea.Min.x == turnedMin.x);
	const FrameBars second = DrawFrameWithBars(turnedMin, turnedMax);
	CHECK(second.m_WorkArea.Min.x == turnedMin.x);
	CHECK(second.m_WorkArea.Max.x == DISPLAY_WIDTH - turnedMax.x);
	CHECK(second.m_WorkArea.Min.y == second.m_MenuBar.Max.y);
	CHECK(second.m_WorkArea.Max.y == second.m_StatusBar.Min.y);
}

// SDL's Direct3D 9 renderer sends SDL_EVENT_RENDER_TARGETS_RESET at every change of the window's size. It is about textures
// that are drawn into, which the editor has none of; SDL keeps the others.
TEST_CASE("OnlyAResetOfTheDeviceLosesTheTexturesOfTheRenderer")
{
	SDL_Event event = {};
	event.type = SDL_EVENT_RENDER_DEVICE_RESET;
	CHECK(editor_host::AreRendererTexturesLost(event));
	event.type = SDL_EVENT_RENDER_TARGETS_RESET;
	CHECK_FALSE(editor_host::AreRendererTexturesLost(event));
	event.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
	CHECK_FALSE(editor_host::AreRendererTexturesLost(event));
}
