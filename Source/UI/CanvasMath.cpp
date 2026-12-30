// Source/UI/CanvasMath.cpp
// Canvas geometry: see CanvasMath.h.

#include "UI/CanvasMath.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace
{
	f32 Clamp(f32 value, f32 low, f32 high)
	{
		return std::min(std::max(value, low), high);
	}

	f32 ClampPanComponent(f32 value)
	{
		return std::isfinite(value) ? Clamp(value, -ui::MAX_PAN_DISTANCE, ui::MAX_PAN_DISTANCE) : 0.0f;
	}

	// Liang-Barsky: the part of the segment from `a` to `b` that lies between all four sides is not empty.
	bool DoesSegmentCrossRect(core::Vec2 a, core::Vec2 b, const ui::Rect& rect)
	{
		constexpr u32 SIDE_COUNT = 4;
		const core::Vec2 step = b - a;
		// Per side: how fast the segment leaves through it, and how far inside of it `a` is.
		const f32 outwardSteps[SIDE_COUNT] = { -step.x, step.x, -step.y, step.y };
		const f32 insideDistances[SIDE_COUNT] =
		{
			a.x - rect.min.x,
			rect.max.x - a.x,
			a.y - rect.min.y,
			rect.max.y - a.y,
		};

		f32 enter = 0.0f;
		f32 leave = 1.0f;

		for (u32 side = 0; side < SIDE_COUNT; ++side)
		{
			const bool isParallel = outwardSteps[side] == 0.0f;

			if (isParallel && insideDistances[side] < 0.0f)
			{
				return false; // parallel to the side and outside of it
			}

			if (isParallel)
			{
				continue;
			}

			const f32 crossing = insideDistances[side] / outwardSteps[side];

			if (outwardSteps[side] < 0.0f)
			{
				enter = std::max(enter, crossing);
			}
			else
			{
				leave = std::min(leave, crossing);
			}
		}

		return enter <= leave;
	}

	// The end of the whole words of `text` from `begin` that fit within `maxWidth`; `begin` when not even the first does.
	size_t EndOfFittingWords
	(
		const char* text,
		size_t length,
		size_t begin,
		f32 maxWidth,
		ui::MeasureTextFunction measure,
		const void* context
	)
	{
		size_t fitEnd = begin;

		while (fitEnd < length)
		{
			size_t wordEnd = fitEnd;

			while (wordEnd < length && text[wordEnd] == ' ')
			{
				++wordEnd;
			}

			while (wordEnd < length && text[wordEnd] != ' ')
			{
				++wordEnd;
			}

			if (measure(context, text + begin, wordEnd - begin) > maxWidth)
			{
				break;
			}

			fitEnd = wordEnd;
		}

		return fitEnd;
	}

	f32 DistanceSquaredToSegment(core::Vec2 p, core::Vec2 a, core::Vec2 b)
	{
		const core::Vec2 segment = b - a;
		const f32 lengthSquared = segment.x * segment.x + segment.y * segment.y;
		const f32 t = lengthSquared > 0.0f
			? Clamp(((p.x - a.x) * segment.x + (p.y - a.y) * segment.y) / lengthSquared, 0.0f, 1.0f)
			: 0.0f;
		const core::Vec2 offset = p - (a + segment * t);

		return offset.x * offset.x + offset.y * offset.y;
	}
} // namespace

namespace ui
{
	bool ContainsPoint(const Rect& rect, Vec2 point)
	{
		return point.x >= rect.min.x && point.x <= rect.max.x && point.y >= rect.min.y && point.y <= rect.max.y;
	}

	bool ContainsRect(const Rect& outer, const Rect& inner)
	{
		return inner.min.x >= outer.min.x &&
			inner.min.y >= outer.min.y &&
			inner.max.x <= outer.max.x &&
			inner.max.y <= outer.max.y;
	}

	bool DoRectsOverlap(const Rect& a, const Rect& b)
	{
		return a.min.x <= b.max.x && a.max.x >= b.min.x && a.min.y <= b.max.y && a.max.y >= b.min.y;
	}

	Rect ExpandRect(const Rect& r, f32 amount)
	{
		return
		{
			.min = { .x = r.min.x - amount, .y = r.min.y - amount },
			.max = { .x = r.max.x + amount, .y = r.max.y + amount },
		};
	}

	bool DoesFrameHold(const Rect& frame, const Rect& content)
	{
		return ContainsRect(ExpandRect(frame, FRAME_EDGE_TOLERANCE), content);
	}

	Rect RectUnion(const Rect& a, const Rect& b)
	{
		return
		{
			.min = { .x = std::min(a.min.x, b.min.x), .y = std::min(a.min.y, b.min.y) },
			.max = { .x = std::max(a.max.x, b.max.x), .y = std::max(a.max.y, b.max.y) },
		};
	}

	Rect MakeRectFromCorners(Vec2 a, Vec2 b)
	{
		return
		{
			.min = { .x = std::min(a.x, b.x), .y = std::min(a.y, b.y) },
			.max = { .x = std::max(a.x, b.x), .y = std::max(a.y, b.y) },
		};
	}

	Vec2 WorldToScreen(const View& view, Vec2 origin, Vec2 world)
	{
		return origin + (world - view.m_Pan) * PixelsPerWorldUnit(view);
	}

	Vec2 ScreenToWorld(const View& view, Vec2 origin, Vec2 screen)
	{
		return (screen - origin) * (1.0f / PixelsPerWorldUnit(view)) + view.m_Pan;
	}

	Rect VisibleWorldRect(const View& view, Vec2 screenSize)
	{
		return
		{
			.min = view.m_Pan,
			.max = view.m_Pan + screenSize * (1.0f / PixelsPerWorldUnit(view)),
		};
	}

	View ZoomAtCursor(const View& view, Vec2 origin, Vec2 cursor, f32 steps)
	{
		// A NaN or infinite wheel amount leaves the view as it is: std::min and std::max pass a NaN through.
		if (!std::isfinite(steps))
		{
			return view;
		}

		const f32 newZoom = Clamp(view.m_Zoom * std::pow(ZOOM_STEP_FACTOR, steps), MIN_ZOOM, MAX_ZOOM);

		const Vec2 anchor = ScreenToWorld(view, origin, cursor);
		View result;
		result.m_Zoom = newZoom;
		result.m_PixelScale = view.m_PixelScale;
		result.m_Pan = anchor - (cursor - origin) * (1.0f / PixelsPerWorldUnit(result));

		return result;
	}

	View CenterViewOn(const View& view, Vec2 screenSize, Vec2 world)
	{
		View out = view;
		out.m_Pan = world - screenSize * (0.5f / PixelsPerWorldUnit(view));

		return out;
	}

	View ClampViewPan(const View& view)
	{
		View out = view;
		out.m_Pan = { .x = ClampPanComponent(view.m_Pan.x), .y = ClampPanComponent(view.m_Pan.y) };

		return out;
	}

	View FitViewToRect(const Rect& world, Vec2 screenSize, f32 margin, f32 maxZoom, f32 pixelScale)
	{
		const Vec2 size = RectSize(world);
		const f32 availableWidth = std::max(screenSize.x - 2.0f * margin, 1.0f);
		const f32 availableHeight = std::max(screenSize.y - 2.0f * margin, 1.0f);
		const f32 widthZoom = size.x > 0.0f ? availableWidth / size.x : maxZoom;
		const f32 heightZoom = size.y > 0.0f ? availableHeight / size.y : maxZoom;
		View out;
		out.m_PixelScale = pixelScale;
		out.m_Zoom = Clamp(std::min(widthZoom, heightZoom) / pixelScale, MIN_ZOOM, maxZoom);

		return CenterViewOn(out, screenSize, RectCenter(world));
	}

	Bezier MakeLinkCurve(Vec2 from, Vec2 to)
	{
		const f32 handleLength = Clamp(std::fabs(to.x - from.x) * 0.5f, MIN_LINK_HANDLE_LENGTH, MAX_LINK_HANDLE_LENGTH);

		return
		{
			.p0 = from,
			.p1 = { .x = from.x + handleLength, .y = from.y },
			.p2 = { .x = to.x - handleLength, .y = to.y },
			.p3 = to,
		};
	}

	Vec2 EvaluateBezier(const Bezier& curve, f32 t)
	{
		const f32 u = 1.0f - t;
		const f32 w0 = u * u * u;
		const f32 w1 = 3.0f * u * u * t;
		const f32 w2 = 3.0f * u * t * t;
		const f32 w3 = t * t * t;

		return
		{
			.x = w0 * curve.p0.x + w1 * curve.p1.x + w2 * curve.p2.x + w3 * curve.p3.x,
			.y = w0 * curve.p0.y + w1 * curve.p1.y + w2 * curve.p2.y + w3 * curve.p3.y,
		};
	}

	Rect BezierBounds(const Bezier& c)
	{
		return
		{
			.min =
			{
				.x = std::min(std::min(c.p0.x, c.p1.x), std::min(c.p2.x, c.p3.x)),
				.y = std::min(std::min(c.p0.y, c.p1.y), std::min(c.p2.y, c.p3.y)),
			},
			.max =
			{
				.x = std::max(std::max(c.p0.x, c.p1.x), std::max(c.p2.x, c.p3.x)),
				.y = std::max(std::max(c.p0.y, c.p1.y), std::max(c.p2.y, c.p3.y)),
			},
		};
	}

	f32 DistanceToSegment(Vec2 p, Vec2 a, Vec2 b)
	{
		return std::sqrt(DistanceSquaredToSegment(p, a, b));
	}

	f32 DistanceToBezier(const Bezier& curve, Vec2 p, u32 segments)
	{
		const u32 sampleCount = std::max(segments, 1u);
		f32 bestDistanceSq = std::numeric_limits<f32>::infinity();
		Vec2 previous = curve.p0;

		for (u32 i = 1; i <= sampleCount; ++i)
		{
			const Vec2 next = EvaluateBezier(curve, static_cast<f32>(i) / static_cast<f32>(sampleCount));

			bestDistanceSq = std::min(bestDistanceSq, DistanceSquaredToSegment(p, previous, next));
			previous = next;
		}

		return std::sqrt(bestDistanceSq);
	}

	bool DoesBezierCrossRect(const Bezier& curve, const Rect& rect, u32 segmentCount)
	{
		const u32 sampleCount = std::max(segmentCount, 1u);
		Vec2 previous = curve.p0;

		for (u32 i = 1; i <= sampleCount; ++i)
		{
			const Vec2 next = EvaluateBezier(curve, static_cast<f32>(i) / static_cast<f32>(sampleCount));

			if (DoesSegmentCrossRect(previous, next, rect))
			{
				return true;
			}

			previous = next;
		}

		return false;
	}

	size_t UTF8PrefixLength(const char* text, size_t maxBytes)
	{
		size_t length = 0;

		while (length < maxBytes && text[length] != '\0')
		{
			++length;
		}

		// text[length] is the byte after the prefix: a continuation byte there means the cut splits a character
		while (length > 0 && text[length] != '\0' && (static_cast<u8>(text[length]) & 0xc0) == 0x80)
		{
			--length;
		}

		return length;
	}

	u32 WrapTextLines
	(
		const char* text,
		f32 maxWidth,
		u32 maxLines,
		MeasureTextFunction measure,
		const void* context,
		TextLine* lines
	)
	{
		const size_t length = std::strlen(text);
		size_t begin = 0;
		u32 count = 0;

		while (count < maxLines)
		{
			while (begin < length && text[begin] == ' ')
			{
				++begin;
			}

			if (begin >= length)
			{
				break;
			}

			const bool isLastLine = count + 1 == maxLines;
			size_t fitEnd = begin;

			// whole words while they fit; the last line skips this and takes the rest
			if (!isLastLine)
			{
				fitEnd = EndOfFittingWords(text, length, begin, maxWidth, measure, context);
			}

			// the last line, or a first word too wide for a line: the rest of the text, shortened by the caller
			const bool takesTheRest = isLastLine || fitEnd == begin;
			const size_t end = takesTheRest ? length : fitEnd;
			lines[count++] = TextLine{ .m_Begin = static_cast<u32>(begin), .m_End = static_cast<u32>(end) };

			if (takesTheRest)
			{
				break;
			}

			begin = end;
		}

		return count;
	}

	i32 SocketValueToInteger(f32 value)
	{
		// 2^31 is exactly representable as f32; INT_MAX itself is not
		constexpr f32 INTEGER_RANGE_LIMIT = 2147483648.0f;

		if (std::isnan(value))
		{
			return 0;
		}

		if (value >= INTEGER_RANGE_LIMIT)
		{
			return std::numeric_limits<i32>::max();
		}

		if (value <= -INTEGER_RANGE_LIMIT)
		{
			return std::numeric_limits<i32>::min();
		}

		return static_cast<i32>(value);
	}

	bool IsShownByThreeDecimals(f64 value)
	{
		constexpr f64 THOUSANDTHS = 1000.0;
		constexpr f64 LAST_BITS = 1.0e-5; // of the value; an f32 has about seven digits
		const f64 shown = std::round(value * THOUSANDTHS) / THOUSANDTHS;
		const f64 difference = std::fabs(shown - value);

		return !(difference > std::fabs(value) * LAST_BITS); // true for infinity and NaN, which have no digits
	}

	void FormatFieldNumber(char* text, size_t capacity, f32 value)
	{
		constexpr f32 FIRST_NUMBER_WITH_EXPONENT = 1.0e7f;
		constexpr f32 FIRST_NUMBER_WITH_THREE_DECIMALS = 0.1f; // from this size on, three decimals show three digits or more
		const f32 size = std::fabs(value);
		const bool isShown = IsShownByThreeDecimals(static_cast<f64>(value));
		const bool isSmall = size < FIRST_NUMBER_WITH_THREE_DECIMALS && !isShown;
		const char* const format = isSmall || size >= FIRST_NUMBER_WITH_EXPONENT ? "%.4g" : "%.3f";
		std::snprintf(text, capacity, format, static_cast<double>(value));
	}
} // namespace ui
