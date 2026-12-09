// Tests/TouchGestureTests.cpp
// Touch gesture bookkeeping: pan centre, start, end, ignored third finger, and the pinch-to-wheel conversion.
#include <cmath>

#include "doctest/doctest.h"
#include "imgui.h"

#include "Editor/TouchGestures.h"
#include "Editor/Workspace.h"

using namespace editor;

TEST_CASE("OneFingerIsLeftToSdl")
{
	TouchState state;
	TouchResult down = UpdateTouch(state, 1, TouchPhase::DOWN, 100.0f, 100.0f, 0);
	TouchResult move = UpdateTouch(state, 1, TouchPhase::MOVE, 120.0f, 100.0f, 0);
	TouchResult up = UpdateTouch(state, 1, TouchPhase::UP, 120.0f, 100.0f, 0);
	CHECK((!down.m_IsGestureActive && !move.m_IsGestureActive && !up.m_HasGestureEnded));
}

TEST_CASE("TwoFingersStartAGestureAtTheirCentre")
{
	TouchState state;
	UpdateTouch(state, 1, TouchPhase::DOWN, 100.0f, 200.0f, 0);
	TouchResult start = UpdateTouch(state, 2, TouchPhase::DOWN, 200.0f, 200.0f, 0);
	REQUIRE(start.m_HasGestureStarted);
	CHECK
	(
		(std::fabs(start.m_CenterX - 150.0f) < 0.01f && std::fabs(start.m_CenterY - 200.0f) < 0.01f)
	);
}

TEST_CASE("PinchScaleBecomesWheelNotches")
{
	// One notch is a size change by PINCH_NOTCH_RATIO; zooming back by the inverse is minus one notch.
	CHECK(std::fabs(PinchNotches(PINCH_NOTCH_RATIO) - 1.0f) < 0.001f);
	CHECK(std::fabs(PinchNotches(1.0f / PINCH_NOTCH_RATIO) + 1.0f) < 0.001f);
	CHECK(PinchNotches(1.0f) == 0.0f);
	CHECK(PinchNotches(0.0f) == 0.0f);
	CHECK(PinchNotches(-1.0f) == 0.0f);
	// Two updates add up like one combined update.
	CHECK(std::fabs(PinchNotches(1.2f) + PinchNotches(1.1f) - PinchNotches(1.2f * 1.1f)) < 0.001f);
}

TEST_CASE("PanMovesCentre")
{
	TouchState state;
	UpdateTouch(state, 1, TouchPhase::DOWN, 100.0f, 100.0f, 0);
	UpdateTouch(state, 2, TouchPhase::DOWN, 200.0f, 100.0f, 0);
	UpdateTouch(state, 1, TouchPhase::MOVE, 130.0f, 140.0f, 0);
	TouchResult move = UpdateTouch(state, 2, TouchPhase::MOVE, 230.0f, 140.0f, 0);
	CHECK(move.m_IsGestureActive);
	CHECK((std::fabs(move.m_CenterX - 180.0f) < 0.01f && std::fabs(move.m_CenterY - 140.0f) < 0.01f)
	);
}

TEST_CASE("GestureEndsWhenAFingerLeavesAndThirdFingerIsIgnored")
{
	TouchState state;
	UpdateTouch(state, 1, TouchPhase::DOWN, 0.0f, 0.0f, 0);
	UpdateTouch(state, 2, TouchPhase::DOWN, 100.0f, 0.0f, 0);
	TouchResult third = UpdateTouch(state, 3, TouchPhase::DOWN, 50.0f, 50.0f, 0);
	CHECK(!third.m_HasGestureStarted);
	TouchResult ignored = UpdateTouch(state, 3, TouchPhase::MOVE, 60.0f, 60.0f, 0);
	CHECK(!ignored.m_IsGestureActive);
	TouchResult up = UpdateTouch(state, 1, TouchPhase::UP, 0.0f, 0.0f, 0);
	CHECK((up.m_HasGestureEnded && !state.m_IsGestureActive));
	TouchResult after = UpdateTouch(state, 2, TouchPhase::MOVE, 120.0f, 0.0f, 0);
	CHECK(!after.m_IsGestureActive); // one finger left: back to SDL's mouse mapping
}

TEST_CASE("TouchLongPressRequiresAStillSingleFingerForTheHold")
{
	TouchState state;
	UpdateTouch(state, 1, TouchPhase::DOWN, 20.0f, 30.0f, 100);
	CHECK_FALSE
	(
		UpdateTouchTime(state, 100 + TOUCH_LONG_PRESS_MILLISECONDS - 1).m_HasLongPressStarted
	);

	CHECK(UpdateTouchTime(state, 100 + TOUCH_LONG_PRESS_MILLISECONDS).m_HasLongPressStarted);
	CHECK(state.m_IsLongPressActive);
	CHECK(UpdateTouch(state, 1, TouchPhase::UP, 20.0f, 30.0f, 700).m_HasLongPressEnded);
	CHECK_FALSE(state.m_IsLongPressActive);
}

TEST_CASE("TouchMovementAndSecondFingerCancelLongPress")
{
	TouchState movedState;
	UpdateTouch(movedState, 1, TouchPhase::DOWN, 0.0f, 0.0f, 100);
	UpdateTouch
	(
		movedState,
		1,
		TouchPhase::MOVE,
		TOUCH_LONG_PRESS_MOVEMENT_THRESHOLD + 1.0f,
		0.0f,
		200
	);

	CHECK_FALSE
	(
		UpdateTouchTime(movedState, 100 + TOUCH_LONG_PRESS_MILLISECONDS).m_HasLongPressStarted
	);

	TouchState gestureState;
	UpdateTouch(gestureState, 1, TouchPhase::DOWN, 0.0f, 0.0f, 100);
	const TouchResult gesture = UpdateTouch(gestureState, 2, TouchPhase::DOWN, 50.0f, 0.0f, 200);
	CHECK(gesture.m_HasGestureStarted);
	CHECK_FALSE
	(
		UpdateTouchTime(gestureState, 100 + TOUCH_LONG_PRESS_MILLISECONDS).m_HasLongPressStarted
	);
}

TEST_CASE("LongPressRequestsCancelOnBothWorkspaceCanvases")
{
	ImGuiContext* context = ImGui::CreateContext();
	Workspace workspace;
	TouchState state;
	UpdateTouch(state, 1, TouchPhase::DOWN, 20.0f, 30.0f, 100);
	const TouchResult result = UpdateTouchTime(state, 100 + TOUCH_LONG_PRESS_MILLISECONDS);
	REQUIRE(result.m_HasLongPressStarted);
	RequestWorkspaceDragCancel(workspace);
	CHECK(workspace.m_Canvas.m_DragCancelFrame == ImGui::GetFrameCount());
	CHECK(workspace.m_FrameGraphPanel.m_Canvas.m_DragCancelFrame == ImGui::GetFrameCount());
	ImGui::DestroyContext(context);
}
