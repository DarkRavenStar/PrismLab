// Source/UI/Tests/CanvasMathTests.cpp
// Canvas geometry without a window: zoom at the cursor keeps the world point fixed, round trips, fit, curves, hit tests.

#include <cmath>
#include <cstring>
#include <initializer_list>
#include <limits>

#include "doctest/doctest.h"

#include "UI/CanvasMath.h"

namespace
{
	bool IsNear(f32 a, f32 b, f32 tolerance = 1.0e-3f)
	{
		return std::fabs(a - b) <= tolerance;
	}

	// every byte one unit wide, so the expected lines can be counted by hand
	f32 MeasureOneUnitPerByte(const void*, const char*, size_t bytes)
	{
		return static_cast<f32>(bytes);
	}

	bool IsLine(const ui::TextLine& line, u32 begin, u32 end)
	{
		return line.m_Begin == begin && line.m_End == end;
	}

	// a number and the text a value field shows for it
	struct FieldNumber
	{
		f32 m_Value = 0.0f;
		const char* m_Text = "";
	};
} // namespace

TEST_CASE("UiWorldScreenRoundTrip")
{
	ui::View view;
	view.m_Pan = { .x = 120.0f, .y = -40.0f };
	view.m_Zoom = 1.7f;
	const ui::Vec2 origin = { .x = 300.0f, .y = 80.0f };
	const ui::Vec2 world = { .x = 55.5f, .y = 210.25f };
	const ui::Vec2 roundTrip = ui::ScreenToWorld(view, origin, ui::WorldToScreen(view, origin, world));

	CHECK(IsNear(roundTrip.x, world.x));
	CHECK(IsNear(roundTrip.y, world.y));
}

TEST_CASE("UiZoomAtCursorKeepsWorldPointFixed")
{
	ui::View view;
	view.m_Pan = { .x = 10.0f, .y = 20.0f };
	view.m_Zoom = 0.8f;
	const ui::Vec2 origin = { .x = 200.0f, .y = 50.0f };
	const ui::Vec2 cursor = { .x = 640.0f, .y = 410.0f };
	const ui::Vec2 before = ui::ScreenToWorld(view, origin, cursor);

	for (f32 steps : { 1.0f, 3.0f, -2.0f, -7.0f })
	{
		const ui::View zoomed = ui::ZoomAtCursor(view, origin, cursor, steps);
		const ui::Vec2 after = ui::ScreenToWorld(zoomed, origin, cursor);
		CHECK(IsNear(before.x, after.x, 0.01f));
		CHECK(IsNear(before.y, after.y, 0.01f));
	}
}

TEST_CASE("UiZoomIsClamped")
{
	ui::View view;
	const ui::Vec2 origin = {};
	ui::View zoomedIn = ui::ZoomAtCursor(view, origin, { .x = 10.0f, .y = 10.0f }, 500.0f);
	CHECK(IsNear(zoomedIn.m_Zoom, ui::MAX_ZOOM));
	ui::View zoomedOut = ui::ZoomAtCursor(view, origin, { .x = 10.0f, .y = 10.0f }, -500.0f);
	CHECK(IsNear(zoomedOut.m_Zoom, ui::MIN_ZOOM));
}

TEST_CASE("UiZoomOneStepFactor")
{
	ui::View view;
	const ui::View zoomed = ui::ZoomAtCursor(view, {}, {}, 1.0f);
	CHECK(IsNear(zoomed.m_Zoom, ui::ZOOM_STEP_FACTOR));
}

TEST_CASE("UiFitRectShowsEverything")
{
	const ui::Rect world = ui::MakeRect({ .x = -300.0f, .y = -100.0f }, { .x = 1200.0f, .y = 600.0f });

	const ui::Vec2 screen = { .x = 800.0f, .y = 500.0f };
	const ui::View view = ui::FitViewToRect(world, screen, 40.0f, 1.0f);
	const ui::Rect visible = ui::VisibleWorldRect(view, screen);
	CHECK(ui::ContainsRect(visible, world));
	CHECK(view.m_Zoom <= 1.0f);
	// The centre of the content is the centre of the canvas.
	const ui::Vec2 center = ui::WorldToScreen(view, {}, ui::RectCenter(world));
	CHECK(IsNear(center.x, screen.x * 0.5f, 0.1f));
	CHECK(IsNear(center.y, screen.y * 0.5f, 0.1f));
}

TEST_CASE("UiFitSmallContentDoesNotZoomPastMax")
{
	const ui::View view = ui::FitViewToRect
	(
		ui::MakeRect({ .x = 0.0f, .y = 0.0f }, { .x = 10.0f, .y = 10.0f }),
		{ .x = 800.0f, .y = 600.0f },
		20.0f,
		1.0f
	);

	CHECK(IsNear(view.m_Zoom, 1.0f));
}

TEST_CASE("UiRectHelpers")
{
	const ui::Rect a = ui::MakeRect({ .x = 0.0f, .y = 0.0f }, { .x = 10.0f, .y = 10.0f });
	const ui::Rect b = ui::MakeRect({ .x = 5.0f, .y = 5.0f }, { .x = 10.0f, .y = 10.0f });
	const ui::Rect c = ui::MakeRect({ .x = 20.0f, .y = 20.0f }, { .x = 1.0f, .y = 1.0f });
	CHECK(ui::DoRectsOverlap(a, b));
	CHECK(!ui::DoRectsOverlap(a, c));
	CHECK(ui::ContainsPoint(a, { 10.0f, 10.0f }));
	CHECK(!ui::ContainsPoint(a, { 10.1f, 5.0f }));
	CHECK(ui::ContainsRect(ui::RectUnion(a, c), b));
	const ui::Rect box = ui::MakeRectFromCorners({ .x = 9.0f, .y = 1.0f }, { .x = 2.0f, .y = 8.0f });

	CHECK((box.min.x == 2.0f && box.min.y == 1.0f && box.max.x == 9.0f && box.max.y == 8.0f));
}

TEST_CASE("UiLinkCurveEndpointsAndHandles")
{
	const ui::Bezier curve = ui::MakeLinkCurve({ .x = 0.0f, .y = 0.0f }, { .x = 1000.0f, .y = 100.0f });

	CHECK(curve.p0 == ui::Vec2{ 0.0f, 0.0f });
	CHECK(curve.p3 == ui::Vec2{ 1000.0f, 100.0f });
	CHECK(IsNear(curve.p1.x, ui::MAX_LINK_HANDLE_LENGTH)); // long link: handle clamped
	CHECK(IsNear(curve.p2.x, 1000.0f - ui::MAX_LINK_HANDLE_LENGTH));
	const ui::Bezier shortCurve = ui::MakeLinkCurve({ .x = 0.0f, .y = 0.0f }, { .x = 20.0f, .y = 0.0f });

	CHECK(IsNear(shortCurve.p1.x, ui::MIN_LINK_HANDLE_LENGTH));
	const ui::Vec2 midpoint = ui::EvaluateBezier(curve, 0.5f);
	CHECK(IsNear(midpoint.x, 500.0f, 0.5f));
	CHECK(IsNear(midpoint.y, 50.0f, 0.5f));
}

TEST_CASE("UiBezierHitTesting")
{
	const ui::Bezier curve = ui::MakeLinkCurve({ .x = 0.0f, .y = 0.0f }, { .x = 400.0f, .y = 200.0f });

	const ui::Vec2 pointOnCurve = ui::EvaluateBezier(curve, 0.3f);
	CHECK(ui::DistanceToBezier(curve, pointOnCurve, 32) < 1.5f);
	CHECK(ui::DistanceToBezier(curve, { pointOnCurve.x, pointOnCurve.y + 60.0f }, 32) > 20.0f);
	const ui::Rect bounds = ui::BezierBounds(curve);
	CHECK(ui::ContainsPoint(bounds, pointOnCurve));
	CHECK(IsNear(ui::DistanceToSegment({ 5.0f, 5.0f }, { 0.0f, 0.0f }, { 10.0f, 0.0f }), 5.0f));
	CHECK(IsNear(ui::DistanceToSegment({ 15.0f, 0.0f }, { 0.0f, 0.0f }, { 10.0f, 0.0f }), 5.0f));
}

TEST_CASE("UiCenterOn")
{
	ui::View view;
	view.m_Zoom = 2.0f;
	const ui::Vec2 screen = { .x = 400.0f, .y = 300.0f };
	const ui::View centered = ui::CenterViewOn(view, screen, { .x = 1000.0f, .y = 500.0f });
	const ui::Vec2 screenPosition = ui::WorldToScreen(centered, {}, { .x = 1000.0f, .y = 500.0f });
	CHECK((IsNear(screenPosition.x, 200.0f) && IsNear(screenPosition.y, 150.0f)));
}

TEST_CASE("WrapTextLines splits at spaces and leaves the rest of the text to the last line")
{
	constexpr u32 MAX_LINES = 4;
	ui::TextLine lines[MAX_LINES];

	// "Texture Coordinate": 7 + 1 + 10 bytes
	CHECK(ui::WrapTextLines("Texture Coordinate", 20.0f, MAX_LINES, MeasureOneUnitPerByte, nullptr, lines) == 1);
	CHECK(IsLine(lines[0], 0, 18));

	// "Texture" fits 8; "Coordinate" (10) is wider than a line: it takes the rest, for the caller to shorten
	REQUIRE(ui::WrapTextLines("Texture Coordinate", 8.0f, MAX_LINES, MeasureOneUnitPerByte, nullptr, lines) == 2);
	CHECK(IsLine(lines[0], 0, 7));
	CHECK(IsLine(lines[1], 8, 18));

	// one line allowed: the whole text, shortened by the caller
	REQUIRE(ui::WrapTextLines("Texture Coordinate", 8.0f, 1, MeasureOneUnitPerByte, nullptr, lines) == 1);
	CHECK(IsLine(lines[0], 0, 18));

	// several words per line, and the last line takes what is left even when it is too wide
	REQUIRE(ui::WrapTextLines("A B C D E", 3.0f, 2, MeasureOneUnitPerByte, nullptr, lines) == 2);
	CHECK(IsLine(lines[0], 0, 3));
	CHECK(IsLine(lines[1], 4, 9));

	// spaces at the start of a line are skipped
	REQUIRE(ui::WrapTextLines("  Mix  Color", 5.0f, MAX_LINES, MeasureOneUnitPerByte, nullptr, lines) == 2);
	CHECK(IsLine(lines[0], 2, 5));
	CHECK(IsLine(lines[1], 7, 12));

	// nothing to draw
	CHECK(ui::WrapTextLines("", 8.0f, MAX_LINES, MeasureOneUnitPerByte, nullptr, lines) == 0);
	CHECK(ui::WrapTextLines("   ", 8.0f, MAX_LINES, MeasureOneUnitPerByte, nullptr, lines) == 0);
}

TEST_CASE("SocketValueToInteger cuts to the i32 range and maps NaN to zero")
{
	CHECK(ui::SocketValueToInteger(0.0f) == 0);
	CHECK(ui::SocketValueToInteger(41.9f) == 41);
	CHECK(ui::SocketValueToInteger(-41.9f) == -41);
	CHECK(ui::SocketValueToInteger(3.0e9f) == 2147483647);
	CHECK(ui::SocketValueToInteger(-3.0e9f) == -2147483647 - 1);
	CHECK(ui::SocketValueToInteger(1.0e20f) == 2147483647);
	CHECK(ui::SocketValueToInteger(std::numeric_limits<f32>::infinity()) == 2147483647);
	CHECK(ui::SocketValueToInteger(-std::numeric_limits<f32>::infinity()) == -2147483647 - 1);
	CHECK(ui::SocketValueToInteger(std::numeric_limits<f32>::quiet_NaN()) == 0);
}

TEST_CASE("A number in a value field keeps its size and stays short")
{
	const FieldNumber examples[] =
	{
		{ .m_Value = 0.5f, .m_Text = "0.500" },
		{ .m_Value = 0.0f, .m_Text = "0.000" },
		{ .m_Value = 1.23456f, .m_Text = "1.235" },
		{ .m_Value = 0.0004f, .m_Text = "0.0004" }, // not 0.000
		{ .m_Value = -0.0004f, .m_Text = "-0.0004" },
		{ .m_Value = 0.01234f, .m_Text = "0.01234" },
		{ .m_Value = -0.00001236f, .m_Text = "-1.236e-05" },
		{ .m_Value = 0.02500001f, .m_Text = "0.025" }, // what a drag leaves of 0.025
		{ .m_Value = -1234.5f, .m_Text = "-1234.500" },
		{ .m_Value = -9999999.0f, .m_Text = "-9999999.000" },
		{ .m_Value = 1.0e7f, .m_Text = "1e+07" },
		{ .m_Value = 1.0e32f, .m_Text = "1e+32" },
		{ .m_Value = -std::numeric_limits<f32>::max(), .m_Text = "-3.403e+38" },
	};

	for (const FieldNumber& example : examples)
	{
		char text[64];
		ui::FormatFieldNumber(text, sizeof(text), example.m_Value);
		CAPTURE(text);
		CHECK(std::strcmp(text, example.m_Text) == 0);
	}
}

TEST_CASE("UiZoomAtCursorIgnoresNonFiniteSteps")
{
	ui::View view;
	view.m_Zoom = 2.0f;
	view.m_Pan = { .x = 30.0f, .y = -10.0f };

	constexpr f32 INFINITE_STEPS = std::numeric_limits<f32>::infinity();
	constexpr f32 NOT_A_NUMBER = std::numeric_limits<f32>::quiet_NaN();
	const f32 nonFiniteSteps[] = { NOT_A_NUMBER, INFINITE_STEPS, -INFINITE_STEPS };

	for (const f32 steps : nonFiniteSteps)
	{
		const ui::View zoomed = ui::ZoomAtCursor(view, {}, { .x = 10.0f, .y = 10.0f }, steps);
		CHECK(IsNear(zoomed.m_Zoom, 2.0f));
		CHECK(IsNear(zoomed.m_Pan.x, 30.0f));
		CHECK(IsNear(zoomed.m_Pan.y, -10.0f));
	}
}

// Two frames with the same right edge, stored as position and size as documents do: adding them up again rounds one edge past
// the other.
TEST_CASE("UiAFrameHoldsTheFrameThatSharesItsEdge")
{
	constexpr f32 PADDING = 28.0f;
	const ui::Vec2 cardSize = { .x = 240.0f, .y = 100.0f };
	const ui::Rect card = ui::MakeRect({ .x = 95.4f, .y = 0.0f }, cardSize);
	const ui::Rect otherCard = ui::MakeRect({ .x = -243.3f, .y = 0.0f }, cardSize);
	const ui::Rect innerBounds = ui::ExpandRect(card, PADDING);
	const ui::Rect outerBounds = ui::ExpandRect(ui::RectUnion(card, otherCard), PADDING);
	const ui::Rect inner = ui::MakeRect(innerBounds.min, ui::RectSize(innerBounds));
	const ui::Rect outer = ui::MakeRect(outerBounds.min, ui::RectSize(outerBounds));
	CHECK(inner.max.x > outer.max.x); // the rounding this test is about
	CHECK(ui::DoesFrameHold(outer, inner));
	CHECK(!ui::DoesFrameHold(inner, outer));

	const ui::Rect sticksOut = ui::MakeRect({ .x = outer.max.x - 10.0f, .y = 0.0f }, { .x = 11.0f, .y = 10.0f });
	CHECK(!ui::DoesFrameHold(outer, sticksOut));
}
