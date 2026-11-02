// engine/ui/src/canvas_math.cpp
// Canvas geometry: see canvas_math.h.
#include <algorithm>
#include <cmath>

#include <ui/canvas_math.h>

namespace
{
using namespace ui;

f32 Clamp(f32 v, f32 lo, f32 hi)
{
    return std::min(std::max(v, lo), hi);
}
}  // namespace

namespace ui
{
bool RectContains(const Rect& r, Vec2 p)
{
    return p.x >= r.min.x && p.x <= r.max.x && p.y >= r.min.y && p.y <= r.max.y;
}

bool RectContainsRect(const Rect& outer, const Rect& inner)
{
    return inner.min.x >= outer.min.x && inner.min.y >= outer.min.y && inner.max.x <= outer.max.x &&
           inner.max.y <= outer.max.y;
}

bool RectsOverlap(const Rect& a, const Rect& b)
{
    return a.min.x <= b.max.x && a.max.x >= b.min.x && a.min.y <= b.max.y && a.max.y >= b.min.y;
}

Rect RectExpand(const Rect& r, f32 amount)
{
    return { { r.min.x - amount, r.min.y - amount }, { r.max.x + amount, r.max.y + amount } };
}

Rect RectUnion(const Rect& a, const Rect& b)
{
    return { { std::min(a.min.x, b.min.x), std::min(a.min.y, b.min.y) },
             { std::max(a.max.x, b.max.x), std::max(a.max.y, b.max.y) } };
}

Rect RectFromCorners(Vec2 a, Vec2 b)
{
    return { { std::min(a.x, b.x), std::min(a.y, b.y) }, { std::max(a.x, b.x), std::max(a.y, b.y) } };
}

Vec2 WorldToScreen(const View& view, Vec2 origin, Vec2 world)
{
    return origin + (world - view.m_Pan) * view.m_Zoom;
}

Vec2 ScreenToWorld(const View& view, Vec2 origin, Vec2 screen)
{
    return (screen - origin) * (1.0f / view.m_Zoom) + view.m_Pan;
}

Rect VisibleWorldRect(const View& view, Vec2 screenSize)
{
    return { view.m_Pan, view.m_Pan + screenSize * (1.0f / view.m_Zoom) };
}

View ZoomAtCursor(const View& view, Vec2 origin, Vec2 cursor, f32 steps)
{
    const f32 newZoom = Clamp(view.m_Zoom * std::pow(ZOOM_STEP_FACTOR, steps), ZOOM_MIN, ZOOM_MAX);
    const Vec2 anchor = ScreenToWorld(view, origin, cursor);
    View out;
    out.m_Zoom = newZoom;
    out.m_Pan = anchor - (cursor - origin) * (1.0f / newZoom);
    return out;
}

View CenterOn(const View& view, Vec2 screenSize, Vec2 world)
{
    View out = view;
    out.m_Pan = world - screenSize * (0.5f / view.m_Zoom);
    return out;
}

View FitRect(const Rect& world, Vec2 screenSize, f32 margin, f32 maxZoom)
{
    const Vec2 size = RectSize(world);
    const f32 availX = std::max(screenSize.x - 2.0f * margin, 1.0f);
    const f32 availY = std::max(screenSize.y - 2.0f * margin, 1.0f);
    const f32 zx = size.x > 0.0f ? availX / size.x : maxZoom;
    const f32 zy = size.y > 0.0f ? availY / size.y : maxZoom;
    View out;
    out.m_Zoom = Clamp(std::min(zx, zy), ZOOM_MIN, maxZoom);
    return CenterOn(out, screenSize, RectCenter(world));
}

Bezier LinkCurve(Vec2 from, Vec2 to)
{
    const f32 handle = Clamp(std::fabs(to.x - from.x) * 0.5f, LINK_HANDLE_MIN, LINK_HANDLE_MAX);
    return { from, { from.x + handle, from.y }, { to.x - handle, to.y }, to };
}

Vec2 BezierAt(const Bezier& c, f32 t)
{
    const f32 u = 1.0f - t;
    const f32 w0 = u * u * u;
    const f32 w1 = 3.0f * u * u * t;
    const f32 w2 = 3.0f * u * t * t;
    const f32 w3 = t * t * t;
    return { w0 * c.p0.x + w1 * c.p1.x + w2 * c.p2.x + w3 * c.p3.x,
             w0 * c.p0.y + w1 * c.p1.y + w2 * c.p2.y + w3 * c.p3.y };
}

Rect BezierBounds(const Bezier& c)
{
    return { { std::min(std::min(c.p0.x, c.p1.x), std::min(c.p2.x, c.p3.x)),
               std::min(std::min(c.p0.y, c.p1.y), std::min(c.p2.y, c.p3.y)) },
             { std::max(std::max(c.p0.x, c.p1.x), std::max(c.p2.x, c.p3.x)),
               std::max(std::max(c.p0.y, c.p1.y), std::max(c.p2.y, c.p3.y)) } };
}

f32 DistanceToSegment(Vec2 p, Vec2 a, Vec2 b)
{
    const Vec2 ab = b - a;
    const f32 len2 = ab.x * ab.x + ab.y * ab.y;
    const f32 t = len2 > 0.0f ? Clamp(((p.x - a.x) * ab.x + (p.y - a.y) * ab.y) / len2, 0.0f, 1.0f) : 0.0f;
    const Vec2 d = p - (a + ab * t);
    return std::sqrt(d.x * d.x + d.y * d.y);
}

f32 DistanceToBezier(const Bezier& curve, Vec2 p, u32 segments)
{
    const u32 count = std::max(segments, 1u);
    f32 best = 1.0e30f;
    Vec2 prev = curve.p0;
    for (u32 i = 1; i <= count; ++i)
    {
        const Vec2 next = BezierAt(curve, static_cast<f32>(i) / static_cast<f32>(count));
        best = std::min(best, DistanceToSegment(p, prev, next));
        prev = next;
    }
    return best;
}
}  // namespace ui
