// Source/UI/CanvasMath.h
// Canvas geometry without any ImGui or window: view transform (pan, zoom at cursor), rectangles, link curves, hit tests.

#pragma once

#include "Core/BasicTypes.h"
#include "Core/Math.h"

namespace ui
{
	using Vec2 = core::Vec2;

	struct Rect
	{
		Vec2 min;
		Vec2 max;
	};

	inline Rect MakeRect(Vec2 position, Vec2 size)
	{
		return { position, position + size };
	}

	inline Vec2 RectSize(const Rect& rect)
	{
		return rect.max - rect.min;
	}

	inline Vec2 RectCenter(const Rect& r)
	{
		return (r.min + r.max) * 0.5f;
	}

	// Points on the boundary count as contained.
	bool ContainsPoint(const Rect& r, Vec2 point);

	// Shared edges count as contained.
	bool ContainsRect(const Rect& outer, const Rect& inner);

	// Rectangles touching at an edge or corner count as overlapping.
	bool DoRectsOverlap(const Rect& a, const Rect& b);

	// A negative amount shrinks the rectangle; its corners are not reordered.
	Rect ExpandRect(const Rect& r, f32 amount);

	Rect RectUnion(const Rect& a, const Rect& b);

	// World units a card or a frame may stick out of a frame that holds it. A frame is stored as position and size, so its far
	// edge is rounded: two frames made with the same right or bottom edge can differ there by the last bit.
	inline constexpr f32 FRAME_EDGE_TOLERANCE = 0.5f;

	// Whether a frame holds `content` (a card or another frame) and takes it along when it is moved.
	bool DoesFrameHold(const Rect& frame, const Rect& content);

	// Rectangle spanned by two corners given in any order (box select).
	Rect MakeRectFromCorners(Vec2 a, Vec2 b);

	inline constexpr f32 MIN_ZOOM = 0.1f;
	inline constexpr f32 MAX_ZOOM = 2.5f;
	inline constexpr f32 ZOOM_STEP_FACTOR = 1.1f; // per wheel notch
	// World units on each axis: far beyond any graph, small enough that grid positions stay exact in f32.
	inline constexpr f32 MAX_PAN_DISTANCE = 1.0e6f;

	// Screen position = origin + (world - pan) * zoom * pixelScale. `origin` is the top-left corner of the canvas on screen.
	// m_Zoom is the user's zoom (1 = 100 %, limited to [MIN_ZOOM, MAX_ZOOM]); m_PixelScale is the UI scale (UI/Theme.h
	// UIScale), the screen pixels of one unscaled pixel, so a scale-2 canvas on a 4K screen looks like a scale-1 canvas
	// on 1080p at the same zoom. Text, geometry and hit tests all go through PixelsPerWorldUnit.
	struct View
	{
		Vec2 m_Pan;
		f32 m_Zoom = 1.0f;
		f32 m_PixelScale = 1.0f;
	};

	inline f32 PixelsPerWorldUnit(const View& view)
	{
		return view.m_Zoom * view.m_PixelScale;
	}

	Vec2 WorldToScreen(const View& view, Vec2 origin, Vec2 world);

	// Requires a nonzero product of zoom and pixel scale.
	Vec2 ScreenToWorld(const View& view, Vec2 origin, Vec2 screen);

	// Requires a nonzero product of zoom and pixel scale.
	Rect VisibleWorldRect(const View& view, Vec2 screenSize);

	// The world point under `cursor` stays under `cursor`. `steps` are wheel notches (positive zooms in).
	View ZoomAtCursor(const View& view, Vec2 origin, Vec2 cursor, f32 steps);

	// Pan so that world point `world` is at the centre of a canvas of `screenSize`.
	View CenterViewOn(const View& view, Vec2 screenSize, Vec2 world);

	// The view with its pan within MAX_PAN_DISTANCE of the origin; a component that is not finite becomes 0.
	View ClampViewPan(const View& view);

	// View that shows `world` fully inside `screenSize` minus `margin` pixels; zoom clamped to [MIN_ZOOM, maxZoom]. The view
	// draws at `pixelScale` (View::m_PixelScale).
	View FitViewToRect(const Rect& world, Vec2 screenSize, f32 margin, f32 maxZoom, f32 pixelScale = 1.0f);

	inline constexpr f32 MIN_LINK_HANDLE_LENGTH = 40.0f;
	inline constexpr f32 MAX_LINK_HANDLE_LENGTH = 220.0f;

	struct Bezier
	{
		Vec2 p0;
		Vec2 p1;
		Vec2 p2;
		Vec2 p3;
	};

	// Cubic with horizontal tangents; handle length follows the horizontal distance, clamped (world units).
	Bezier MakeLinkCurve(Vec2 from, Vec2 to);

	// t = 0 and t = 1 give the endpoints; values outside that range extrapolate.
	Vec2 EvaluateBezier(const Bezier& curve, f32 t);

	// Bounding box of the control points (contains the curve).
	Rect BezierBounds(const Bezier& curve);

	f32 DistanceToSegment(Vec2 p, Vec2 a, Vec2 b);

	// Distance from `p` to the curve, sampled with `segmentCount` straight pieces.
	f32 DistanceToBezier(const Bezier& curve, Vec2 p, u32 segmentCount);

	// Whether the curve, sampled with `segmentCount` straight pieces, runs through `rect`.
	bool DoesBezierCrossRect(const Bezier& curve, const Rect& rect, u32 segmentCount);

	// Bytes of the prefix of the NUL-terminated UTF-8 `text` that is at most `maxBytes` long and never ends inside a multibyte
	// character (a cut in front of a continuation byte backs up to the character's first byte).
	size_t UTF8PrefixLength(const char* text, size_t maxBytes);

	// A socket value (stored as f32) as a whole number: rounded toward zero, cut to the i32 range (a float outside it makes a
	// plain conversion undefined), 0 for NaN.
	i32 SocketValueToInteger(f32 value);

	// False for a number that three decimals would show as another one: 0.0004 is not 0.000. The last bits of an f32, which a
	// drag leaves (0.02500001), do not count.
	bool IsShownByThreeDecimals(f64 value);

	// The text of a number in a value field of a card: three decimals, or four digits (with an exponent where needed) for a
	// small number that three decimals do not show and for a large one that would run out of the field. At most 12 characters.
	void FormatFieldNumber(char* text, size_t capacity, f32 value);

	// One line of wrapped text: bytes [m_Begin, m_End) of the text.
	struct TextLine
	{
		u32 m_Begin = 0;
		u32 m_End = 0;
	};

	// The width of `bytes` bytes of `text` (not NUL-terminated there), as the caller's font draws them.
	using MeasureTextFunction = f32 (*)(const void* context, const char* text, size_t bytes);

	// Greedy word wrap of the NUL-terminated `text` into at most `maxLines` (>= 1) lines of whole words no wider than
	// `maxWidth`, split at spaces. The last line takes all the text that is left, so the caller shortens it with an
	// ellipsis when it is too wide; so does a line whose first word is wider than `maxWidth`, which ends the wrap. `lines`
	// has room for `maxLines`; returns the number of lines (0 for an empty or all-space text).
	u32 WrapTextLines
	(
		const char* text,
		f32 maxWidth,
		u32 maxLines,
		MeasureTextFunction measure,
		const void* context,
		TextLine* lines
	);
} // namespace ui
