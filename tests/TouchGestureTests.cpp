// tests/TouchGestureTests.cpp
// Touch gesture bookkeeping: pan centre, start, end, ignored third finger, and the pinch-to-wheel conversion.
#include <cmath>

#include <editor/TouchGestures.h>
#include <test/TestFramework.h>

using namespace editor;

TEST_CASE(OneFingerIsLeftToSdl)
{
    TouchState state;
    TouchResult down = UpdateTouch(state, 1, TouchPhase::DOWN, 100.0f, 100.0f);
    TouchResult move = UpdateTouch(state, 1, TouchPhase::MOVE, 120.0f, 100.0f);
    TouchResult up = UpdateTouch(state, 1, TouchPhase::UP, 120.0f, 100.0f);
    TEST_CHECK(!down.m_IsGestureActive && !move.m_IsGestureActive && !up.m_HasGestureEnded);
}

TEST_CASE(TwoFingersStartAGestureAtTheirCentre)
{
    TouchState state;
    UpdateTouch(state, 1, TouchPhase::DOWN, 100.0f, 200.0f);
    TouchResult start = UpdateTouch(state, 2, TouchPhase::DOWN, 200.0f, 200.0f);
    TEST_REQUIRE(start.m_HasGestureStarted);
    TEST_CHECK(std::fabs(start.m_CenterX - 150.0f) < 0.01f && std::fabs(start.m_CenterY - 200.0f) < 0.01f);
}

TEST_CASE(PinchScaleBecomesWheelNotches)
{
    // One notch is a size change by PINCH_NOTCH_RATIO; zooming back by the inverse is minus one notch.
    TEST_CHECK(std::fabs(PinchNotches(PINCH_NOTCH_RATIO) - 1.0f) < 0.001f);
    TEST_CHECK(std::fabs(PinchNotches(1.0f / PINCH_NOTCH_RATIO) + 1.0f) < 0.001f);
    TEST_CHECK(PinchNotches(1.0f) == 0.0f);
    TEST_CHECK(PinchNotches(0.0f) == 0.0f);
    TEST_CHECK(PinchNotches(-1.0f) == 0.0f);
    // Two updates add up like one combined update.
    TEST_CHECK(std::fabs(PinchNotches(1.2f) + PinchNotches(1.1f) - PinchNotches(1.2f * 1.1f)) < 0.001f);
}

TEST_CASE(PanMovesCentre)
{
    TouchState state;
    UpdateTouch(state, 1, TouchPhase::DOWN, 100.0f, 100.0f);
    UpdateTouch(state, 2, TouchPhase::DOWN, 200.0f, 100.0f);
    UpdateTouch(state, 1, TouchPhase::MOVE, 130.0f, 140.0f);
    TouchResult move = UpdateTouch(state, 2, TouchPhase::MOVE, 230.0f, 140.0f);
    TEST_CHECK(move.m_IsGestureActive);
    TEST_CHECK(std::fabs(move.m_CenterX - 180.0f) < 0.01f && std::fabs(move.m_CenterY - 140.0f) < 0.01f);
}

TEST_CASE(GestureEndsWhenAFingerLeavesAndThirdFingerIsIgnored)
{
    TouchState state;
    UpdateTouch(state, 1, TouchPhase::DOWN, 0.0f, 0.0f);
    UpdateTouch(state, 2, TouchPhase::DOWN, 100.0f, 0.0f);
    TouchResult third = UpdateTouch(state, 3, TouchPhase::DOWN, 50.0f, 50.0f);
    TEST_CHECK(!third.m_HasGestureStarted);
    TouchResult ignored = UpdateTouch(state, 3, TouchPhase::MOVE, 60.0f, 60.0f);
    TEST_CHECK(!ignored.m_IsGestureActive);
    TouchResult up = UpdateTouch(state, 1, TouchPhase::UP, 0.0f, 0.0f);
    TEST_CHECK(up.m_HasGestureEnded && !state.m_IsGestureActive);
    TouchResult after = UpdateTouch(state, 2, TouchPhase::MOVE, 120.0f, 0.0f);
    TEST_CHECK(!after.m_IsGestureActive);  // one finger left: back to SDL's mouse mapping
}
