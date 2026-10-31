// tests/touch_tests.cpp
// Pinch gesture maths: start, zoom notches, pan centre, end, ignored third finger.
#include <cmath>

#include <editor/touch.h>
#include <test/test.h>

using namespace editor;

TEST_CASE(OneFingerIsLeftToSdl)
{
    TouchState state;
    TouchResult down = TouchUpdate(state, 1, TouchPhase::DOWN, 100.0f, 100.0f);
    TouchResult move = TouchUpdate(state, 1, TouchPhase::MOVE, 120.0f, 100.0f);
    TouchResult up = TouchUpdate(state, 1, TouchPhase::UP, 120.0f, 100.0f);
    TEST_CHECK(!down.m_GestureActive && !move.m_GestureActive && !up.m_GestureEnded);
    TEST_CHECK(move.m_Wheel == 0.0f);
}

TEST_CASE(PinchOutZoomsInByNotches)
{
    TouchState state;
    TouchUpdate(state, 1, TouchPhase::DOWN, 100.0f, 200.0f);
    TouchResult start = TouchUpdate(state, 2, TouchPhase::DOWN, 200.0f, 200.0f);
    TEST_REQUIRE(start.m_GestureStarted);
    TEST_CHECK(std::fabs(start.m_CenterX - 150.0f) < 0.01f && std::fabs(start.m_CenterY - 200.0f) < 0.01f);
    // distance 100 -> 110 is one notch (ratio 1.1)
    TouchResult move = TouchUpdate(state, 2, TouchPhase::MOVE, 210.0f, 200.0f);
    TEST_CHECK(move.m_GestureActive);
    TEST_CHECK(std::fabs(move.m_Wheel - 1.0f) < 0.01f);
    // and back: one notch out
    TouchResult back = TouchUpdate(state, 2, TouchPhase::MOVE, 200.0f, 200.0f);
    TEST_CHECK(back.m_Wheel < 0.0f && std::fabs(back.m_Wheel + 1.0f) < 0.01f);
}

TEST_CASE(PanKeepsZoomAndMovesCentre)
{
    TouchState state;
    TouchUpdate(state, 1, TouchPhase::DOWN, 100.0f, 100.0f);
    TouchUpdate(state, 2, TouchPhase::DOWN, 200.0f, 100.0f);
    TouchResult first = TouchUpdate(state, 1, TouchPhase::MOVE, 130.0f, 140.0f);
    TouchResult move = TouchUpdate(state, 2, TouchPhase::MOVE, 230.0f, 140.0f);
    TEST_CHECK(std::fabs(first.m_Wheel + move.m_Wheel) < 0.01f);  // same distance after both fingers moved: no net zoom
    TEST_CHECK(std::fabs(move.m_CenterX - 180.0f) < 0.01f && std::fabs(move.m_CenterY - 140.0f) < 0.01f);
}

TEST_CASE(GestureEndsWhenAFingerLeavesAndThirdFingerIsIgnored)
{
    TouchState state;
    TouchUpdate(state, 1, TouchPhase::DOWN, 0.0f, 0.0f);
    TouchUpdate(state, 2, TouchPhase::DOWN, 100.0f, 0.0f);
    TouchResult third = TouchUpdate(state, 3, TouchPhase::DOWN, 50.0f, 50.0f);
    TEST_CHECK(!third.m_GestureStarted);
    TouchResult ignored = TouchUpdate(state, 3, TouchPhase::MOVE, 60.0f, 60.0f);
    TEST_CHECK(!ignored.m_GestureActive);
    TouchResult up = TouchUpdate(state, 1, TouchPhase::UP, 0.0f, 0.0f);
    TEST_CHECK(up.m_GestureEnded && !state.m_Gesture);
    TouchResult after = TouchUpdate(state, 2, TouchPhase::MOVE, 120.0f, 0.0f);
    TEST_CHECK(!after.m_GestureActive);  // one finger left: back to SDL's mouse mapping
}
