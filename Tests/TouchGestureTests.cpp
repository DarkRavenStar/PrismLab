// Tests/TouchGestureTests.cpp
// Touch gesture bookkeeping: pan centre, start, end, ignored third finger, and the pinch-to-wheel conversion.
#include <cmath>

#include "doctest/doctest.h"
#include "imgui.h"

#include "Editor/TouchGestures.h"
#include "Editor/Workspace.h"

TEST_CASE("OneFingerIsLeftToSDL")
{
	editor::TouchState state;
	editor::TouchResult down = editor::UpdateTouch(state, 1, editor::TouchPhase::DOWN, 100.0f, 100.0f, 0);
	editor::TouchResult move = editor::UpdateTouch(state, 1, editor::TouchPhase::MOVE, 120.0f, 100.0f, 0);
	editor::TouchResult up = editor::UpdateTouch(state, 1, editor::TouchPhase::UP, 120.0f, 100.0f, 0);
	CHECK((!down.m_IsGestureActive && !move.m_IsGestureActive && !up.m_HasGestureEnded));
}

TEST_CASE("TwoFingersStartAGestureAtTheirCentre")
{
	editor::TouchState state;
	editor::UpdateTouch(state, 1, editor::TouchPhase::DOWN, 100.0f, 200.0f, 0);
	editor::TouchResult start = editor::UpdateTouch(state, 2, editor::TouchPhase::DOWN, 200.0f, 200.0f, 0);
	REQUIRE(start.m_HasGestureStarted);
	CHECK((std::fabs(start.m_CenterX - 150.0f) < 0.01f && std::fabs(start.m_CenterY - 200.0f) < 0.01f));
}

TEST_CASE("PinchScaleBecomesWheelNotches")
{
	// One notch is a size change by editor::PINCH_NOTCH_RATIO; zooming back by the inverse is minus one notch.
	CHECK(std::fabs(editor::PinchNotches(editor::PINCH_NOTCH_RATIO) - 1.0f) < 0.001f);
	CHECK(std::fabs(editor::PinchNotches(1.0f / editor::PINCH_NOTCH_RATIO) + 1.0f) < 0.001f);
	CHECK(editor::PinchNotches(1.0f) == 0.0f);
	CHECK(editor::PinchNotches(0.0f) == 0.0f);
	CHECK(editor::PinchNotches(-1.0f) == 0.0f);
	// Two updates add up like one combined update.
	CHECK(std::fabs(editor::PinchNotches(1.2f) + editor::PinchNotches(1.1f) - editor::PinchNotches(1.2f * 1.1f)) < 0.001f);
}

TEST_CASE("PanMovesCentre")
{
	editor::TouchState state;
	editor::UpdateTouch(state, 1, editor::TouchPhase::DOWN, 100.0f, 100.0f, 0);
	editor::UpdateTouch(state, 2, editor::TouchPhase::DOWN, 200.0f, 100.0f, 0);
	editor::UpdateTouch(state, 1, editor::TouchPhase::MOVE, 130.0f, 140.0f, 0);
	editor::TouchResult move = editor::UpdateTouch(state, 2, editor::TouchPhase::MOVE, 230.0f, 140.0f, 0);
	CHECK(move.m_IsGestureActive);
	CHECK((std::fabs(move.m_CenterX - 180.0f) < 0.01f && std::fabs(move.m_CenterY - 140.0f) < 0.01f));
}

TEST_CASE("GestureEndsWhenAFingerLeavesAndThirdFingerIsIgnored")
{
	editor::TouchState state;
	editor::UpdateTouch(state, 1, editor::TouchPhase::DOWN, 0.0f, 0.0f, 0);
	editor::UpdateTouch(state, 2, editor::TouchPhase::DOWN, 100.0f, 0.0f, 0);
	editor::TouchResult third = editor::UpdateTouch(state, 3, editor::TouchPhase::DOWN, 50.0f, 50.0f, 0);
	CHECK(!third.m_HasGestureStarted);
	editor::TouchResult ignored = editor::UpdateTouch(state, 3, editor::TouchPhase::MOVE, 60.0f, 60.0f, 0);
	CHECK(!ignored.m_IsGestureActive);
	editor::TouchResult up = editor::UpdateTouch(state, 1, editor::TouchPhase::UP, 0.0f, 0.0f, 0);
	CHECK((up.m_HasGestureEnded && !state.m_IsGestureActive));
	editor::TouchResult after = editor::UpdateTouch(state, 2, editor::TouchPhase::MOVE, 120.0f, 0.0f, 0);
	CHECK(!after.m_IsGestureActive); // one finger left: back to SDL's mouse mapping
}

TEST_CASE("TouchLongPressRequiresAStillSingleFingerForTheHold")
{
	editor::TouchState state;
	editor::UpdateTouch(state, 1, editor::TouchPhase::DOWN, 20.0f, 30.0f, 100);
	CHECK_FALSE(editor::UpdateTouchTime(state, 100 + editor::TOUCH_LONG_PRESS_MILLISECONDS - 1).m_HasLongPressStarted);

	CHECK(editor::UpdateTouchTime(state, 100 + editor::TOUCH_LONG_PRESS_MILLISECONDS).m_HasLongPressStarted);
	CHECK(state.m_IsLongPressActive);
	CHECK(editor::UpdateTouch(state, 1, editor::TouchPhase::UP, 20.0f, 30.0f, 700).m_HasLongPressEnded);
	CHECK_FALSE(state.m_IsLongPressActive);
}

TEST_CASE("TouchMovementAndSecondFingerCancelLongPress")
{
	editor::TouchState movedState;
	editor::UpdateTouch(movedState, 1, editor::TouchPhase::DOWN, 0.0f, 0.0f, 100);
	editor::UpdateTouch(movedState, 1, editor::TouchPhase::MOVE, editor::TOUCH_LONG_PRESS_MOVEMENT_THRESHOLD + 1.0f, 0.0f, 200);

	CHECK_FALSE(editor::UpdateTouchTime(movedState, 100 + editor::TOUCH_LONG_PRESS_MILLISECONDS).m_HasLongPressStarted);

	editor::TouchState gestureState;
	editor::UpdateTouch(gestureState, 1, editor::TouchPhase::DOWN, 0.0f, 0.0f, 100);
	const editor::TouchResult gesture = editor::UpdateTouch(gestureState, 2, editor::TouchPhase::DOWN, 50.0f, 0.0f, 200);
	CHECK(gesture.m_HasGestureStarted);
	CHECK_FALSE(editor::UpdateTouchTime(gestureState, 100 + editor::TOUCH_LONG_PRESS_MILLISECONDS).m_HasLongPressStarted);
}

TEST_CASE("LongPressRequestsCancelOnBothWorkspaceCanvases")
{
	ImGuiContext* context = ImGui::CreateContext();
	editor::Workspace workspace;
	editor::TouchState state;
	editor::UpdateTouch(state, 1, editor::TouchPhase::DOWN, 20.0f, 30.0f, 100);
	const editor::TouchResult result = editor::UpdateTouchTime(state, 100 + editor::TOUCH_LONG_PRESS_MILLISECONDS);
	REQUIRE(result.m_HasLongPressStarted);
	editor::RequestWorkspaceDragCancel(workspace);
	CHECK(workspace.m_Canvas.m_DragCancelFrame == ImGui::GetFrameCount());
	CHECK(workspace.m_FrameGraphPanel.m_Canvas.m_DragCancelFrame == ImGui::GetFrameCount());
	ImGui::DestroyContext(context);
}
