// engine/ui/tests/CanvasMathTests.cpp
// Canvas geometry without a window: zoom at the cursor keeps the world point fixed, round trips, fit, curves, hit tests.
#include <cmath>
#include <initializer_list>

#include <test/TestFramework.h>
#include <ui/CanvasMath.h>

namespace
{
bool IsNear(f32 a, f32 b, f32 tolerance = 1.0e-3f)
{
    return std::fabs(a - b) <= tolerance;
}
}  // namespace

TEST_CASE(UiWorldScreenRoundTrip)
{
    ui::View view;
    view.m_Pan = { 120.0f, -40.0f };
    view.m_Zoom = 1.7f;
    const ui::Vec2 origin = { 300.0f, 80.0f };
    const ui::Vec2 world = { 55.5f, 210.25f };
    const ui::Vec2 roundTrip = ui::ScreenToWorld(view, origin, ui::WorldToScreen(view, origin, world));
    TEST_CHECK(IsNear(roundTrip.x, world.x));
    TEST_CHECK(IsNear(roundTrip.y, world.y));
}

TEST_CASE(UiZoomAtCursorKeepsWorldPointFixed)
{
    ui::View view;
    view.m_Pan = { 10.0f, 20.0f };
    view.m_Zoom = 0.8f;
    const ui::Vec2 origin = { 200.0f, 50.0f };
    const ui::Vec2 cursor = { 640.0f, 410.0f };
    const ui::Vec2 before = ui::ScreenToWorld(view, origin, cursor);
    for (f32 steps : { 1.0f, 3.0f, -2.0f, -7.0f })
    {
        const ui::View zoomed = ui::ZoomAtCursor(view, origin, cursor, steps);
        const ui::Vec2 after = ui::ScreenToWorld(zoomed, origin, cursor);
        TEST_CHECK(IsNear(before.x, after.x, 0.01f));
        TEST_CHECK(IsNear(before.y, after.y, 0.01f));
    }
}

TEST_CASE(UiZoomIsClamped)
{
    ui::View view;
    const ui::Vec2 origin = {};
    ui::View zoomedIn = ui::ZoomAtCursor(view, origin, { 10.0f, 10.0f }, 500.0f);
    TEST_CHECK(IsNear(zoomedIn.m_Zoom, ui::MAX_ZOOM));
    ui::View zoomedOut = ui::ZoomAtCursor(view, origin, { 10.0f, 10.0f }, -500.0f);
    TEST_CHECK(IsNear(zoomedOut.m_Zoom, ui::MIN_ZOOM));
}

TEST_CASE(UiZoomOneStepFactor)
{
    ui::View view;
    const ui::View zoomed = ui::ZoomAtCursor(view, {}, {}, 1.0f);
    TEST_CHECK(IsNear(zoomed.m_Zoom, ui::ZOOM_STEP_FACTOR));
}

TEST_CASE(UiFitRectShowsEverything)
{
    const ui::Rect world = ui::MakeRect({ -300.0f, -100.0f }, { 1200.0f, 600.0f });
    const ui::Vec2 screen = { 800.0f, 500.0f };
    const ui::View view = ui::FitViewToRect(world, screen, 40.0f, 1.0f);
    const ui::Rect visible = ui::VisibleWorldRect(view, screen);
    TEST_CHECK(ui::ContainsRect(visible, world));
    TEST_CHECK(view.m_Zoom <= 1.0f);
    // The centre of the content is the centre of the canvas.
    const ui::Vec2 center = ui::WorldToScreen(view, {}, ui::RectCenter(world));
    TEST_CHECK(IsNear(center.x, screen.x * 0.5f, 0.1f));
    TEST_CHECK(IsNear(center.y, screen.y * 0.5f, 0.1f));
}

TEST_CASE(UiFitSmallContentDoesNotZoomPastMax)
{
    const ui::View view =
        ui::FitViewToRect(ui::MakeRect({ 0.0f, 0.0f }, { 10.0f, 10.0f }), { 800.0f, 600.0f }, 20.0f, 1.0f);
    TEST_CHECK(IsNear(view.m_Zoom, 1.0f));
}

TEST_CASE(UiRectHelpers)
{
    const ui::Rect a = ui::MakeRect({ 0.0f, 0.0f }, { 10.0f, 10.0f });
    const ui::Rect b = ui::MakeRect({ 5.0f, 5.0f }, { 10.0f, 10.0f });
    const ui::Rect c = ui::MakeRect({ 20.0f, 20.0f }, { 1.0f, 1.0f });
    TEST_CHECK(ui::DoRectsOverlap(a, b));
    TEST_CHECK(!ui::DoRectsOverlap(a, c));
    TEST_CHECK(ui::ContainsPoint(a, { 10.0f, 10.0f }));
    TEST_CHECK(!ui::ContainsPoint(a, { 10.1f, 5.0f }));
    TEST_CHECK(ui::ContainsRect(ui::RectUnion(a, c), b));
    const ui::Rect box = ui::MakeRectFromCorners({ 9.0f, 1.0f }, { 2.0f, 8.0f });
    TEST_CHECK(box.min.x == 2.0f && box.min.y == 1.0f && box.max.x == 9.0f && box.max.y == 8.0f);
}

TEST_CASE(UiLinkCurveEndpointsAndHandles)
{
    const ui::Bezier curve = ui::MakeLinkCurve({ 0.0f, 0.0f }, { 1000.0f, 100.0f });
    TEST_CHECK(curve.p0 == ui::Vec2(0.0f, 0.0f));
    TEST_CHECK(curve.p3 == ui::Vec2(1000.0f, 100.0f));
    TEST_CHECK(IsNear(curve.p1.x, ui::MAX_LINK_HANDLE_LENGTH));  // long link: handle clamped
    TEST_CHECK(IsNear(curve.p2.x, 1000.0f - ui::MAX_LINK_HANDLE_LENGTH));
    const ui::Bezier shortCurve = ui::MakeLinkCurve({ 0.0f, 0.0f }, { 20.0f, 0.0f });
    TEST_CHECK(IsNear(shortCurve.p1.x, ui::MIN_LINK_HANDLE_LENGTH));
    const ui::Vec2 midpoint = ui::EvaluateBezier(curve, 0.5f);
    TEST_CHECK(IsNear(midpoint.x, 500.0f, 0.5f));
    TEST_CHECK(IsNear(midpoint.y, 50.0f, 0.5f));
}

TEST_CASE(UiBezierHitTesting)
{
    const ui::Bezier curve = ui::MakeLinkCurve({ 0.0f, 0.0f }, { 400.0f, 200.0f });
    const ui::Vec2 pointOnCurve = ui::EvaluateBezier(curve, 0.3f);
    TEST_CHECK(ui::DistanceToBezier(curve, pointOnCurve, 32) < 1.5f);
    TEST_CHECK(ui::DistanceToBezier(curve, { pointOnCurve.x, pointOnCurve.y + 60.0f }, 32) > 20.0f);
    const ui::Rect bounds = ui::BezierBounds(curve);
    TEST_CHECK(ui::ContainsPoint(bounds, pointOnCurve));
    TEST_CHECK(IsNear(ui::DistanceToSegment({ 5.0f, 5.0f }, { 0.0f, 0.0f }, { 10.0f, 0.0f }), 5.0f));
    TEST_CHECK(IsNear(ui::DistanceToSegment({ 15.0f, 0.0f }, { 0.0f, 0.0f }, { 10.0f, 0.0f }), 5.0f));
}

TEST_CASE(UiCenterOn)
{
    ui::View view;
    view.m_Zoom = 2.0f;
    const ui::Vec2 screen = { 400.0f, 300.0f };
    const ui::View centered = ui::CenterViewOn(view, screen, { 1000.0f, 500.0f });
    const ui::Vec2 screenPosition = ui::WorldToScreen(centered, {}, { 1000.0f, 500.0f });
    TEST_CHECK(IsNear(screenPosition.x, 200.0f) && IsNear(screenPosition.y, 150.0f));
}
