// engine/ui/src/canvas_draw.cpp
// DrawCanvas: input handling and ImDrawList drawing of the node canvas (grid, frames, links, cards, overlays).
// Draw order: grid, frames, links, cards, live link, overlays.
#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>

#include <profile/profile.h>
#include <ui/canvas.h>
#include <ui/theme.h>

#include "imgui.h"

namespace
{
using namespace ui;

constexpr f32 PI = 3.14159265f;
constexpr f32 GRID_MIN_SCREEN_SPACING = 14.0f;
constexpr u32 GRID_MAJOR_EVERY = 4;
constexpr f32 CLICK_THRESHOLD_PIXELS = 4.0f;
constexpr f32 LINK_WIDTH = 2.2f;
constexpr f32 LINK_HOVER_PIXELS = 7.0f;
constexpr u32 LINK_HOVER_SEGMENTS = 20;
constexpr u32 LINK_ALPHA = 205;
constexpr f32 MINIMAP_WIDTH = 210.0f;
constexpr f32 MINIMAP_HEIGHT = 140.0f;
constexpr f32 OVERLAY_MARGIN = 12.0f;
constexpr f32 ZOOM_BUTTON_SIZE = 28.0f;
constexpr u32 MINIMAP_NODE_BUDGET = 1500;
constexpr f32 FONT_TITLE = 15.0f;
constexpr f32 FONT_LABEL = 14.0f;
constexpr f32 FONT_FRAME_TITLE = 16.0f;
constexpr f32 FONT_VALUE = 12.5f;
constexpr f32 FONT_BADGE = 10.0f;
constexpr f32 SNAP_STEP = GRID_SPACING * 0.5f;

ImVec2 Im(Vec2 v)
{
    return ImVec2(v.x, v.y);
}
Vec2 FromIm(ImVec2 v)
{
    return Vec2{ v.x, v.y };
}

// Pixel font size for a world size at the current zoom, rounded to half pixels so glyph bakes stay bounded.
f32 FontPx(f32 worldSize, f32 zoom)
{
    return std::max(std::round(worldSize * zoom * 2.0f) * 0.5f, 1.0f);
}

struct Painter
{
    ImDrawList* m_DrawList = nullptr;
    CanvasState* m_State = nullptr;
    const GraphView* m_Graph = nullptr;
    const Fonts* m_Fonts = nullptr;
    Vec2 m_Origin;
    f32 m_Zoom = 1.0f;
    Rect m_Visible;  // world rectangle on screen
    bool m_Text = true;  // zoom above TEXT_ZOOM
    bool m_Detail = true;  // zoom above CURVE_ZOOM
    f32 m_Time = 0.0f;
    ImVec2 m_Mouse;
    u32 m_LinkType = NONE;  // type of the dragged link, NONE when no link is being dragged
    bool m_LinkFromOutput = true;

    ImVec2 ToScreen(Vec2 world) const
    {
        return Im(WorldToScreen(m_State->m_View, m_Origin, world));
    }
    f32 Scaled(f32 world) const
    {
        return world * m_Zoom;
    }

    void Text(ImFont* font, f32 worldSize, ImVec2 pos, u32 color, const char* text, const ImVec4* clip = nullptr) const
    {
        m_DrawList->AddText(font, FontPx(worldSize, m_Zoom), pos, color, text, nullptr, 0.0f, clip);
    }

    f32 TextWidth(ImFont* font, f32 worldSize, const char* text) const
    {
        return font->CalcTextSizeA(FontPx(worldSize, m_Zoom), FLT_MAX, 0.0f, text).x;
    }
};

// Splits a cubic at t = 0.5 (de Casteljau) for the two-colour link gradient.
void SplitBezier(const Bezier& c, Bezier& left, Bezier& right)
{
    const auto mid = [](Vec2 a, Vec2 b)
    {
        return (a + b) * 0.5f;
    };
    const Vec2 p01 = mid(c.p0, c.p1);
    const Vec2 p12 = mid(c.p1, c.p2);
    const Vec2 p23 = mid(c.p2, c.p3);
    const Vec2 p012 = mid(p01, p12);
    const Vec2 p123 = mid(p12, p23);
    const Vec2 center = mid(p012, p123);
    left = { c.p0, p01, p012, center };
    right = { center, p123, p23, c.p3 };
}

void StrokeBezier(const Painter& painter, const Bezier& c, u32 color, f32 width)
{
    painter.m_DrawList->AddBezierCubic(Im(c.p0), Im(c.p1), Im(c.p2), Im(c.p3), color, width);
}

void DrawGrid(const Painter& painter)
{
    PROFILE_ZONE("ui.grid");
    f32 spacing = GRID_SPACING;
    u32 majorEvery = GRID_MAJOR_EVERY;
    while (spacing * painter.m_Zoom < GRID_MIN_SCREEN_SPACING)
    {
        spacing *= 2.0f;
        majorEvery = std::max(majorEvery / 2, 1u);
    }
    const f32 x0 = std::floor(painter.m_Visible.min.x / spacing) * spacing;
    const f32 y0 = std::floor(painter.m_Visible.min.y / spacing) * spacing;
    const u32 dot = Color(UiColor::CANVAS_DOT);
    const u32 major = Color(UiColor::CANVAS_DOT_MAJOR);
    const f32 halfSmall = 0.9f;
    const f32 halfMajor = 1.3f;
    for (f32 y = y0; y <= painter.m_Visible.max.y; y += spacing)
    {
        const i32 gy = static_cast<i32>(std::lround(y / spacing));
        for (f32 x = x0; x <= painter.m_Visible.max.x; x += spacing)
        {
            const i32 gx = static_cast<i32>(std::lround(x / spacing));
            const bool isMajor = gx % static_cast<i32>(majorEvery) == 0 && gy % static_cast<i32>(majorEvery) == 0;
            ImVec2 s = painter.ToScreen({ x, y });
            s.x = std::floor(s.x) + 0.5f;
            s.y = std::floor(s.y) + 0.5f;
            const f32 h = isMajor ? halfMajor : halfSmall;
            painter.m_DrawList
                ->AddRectFilled(ImVec2(s.x - h, s.y - h), ImVec2(s.x + h, s.y + h), isMajor ? major : dot);
        }
    }
}

void DrawFrames(const Painter& painter)
{
    PROFILE_ZONE("ui.frames");
    const CanvasState& canvasState = *painter.m_State;
    const GraphView& graphView = *painter.m_Graph;
    for (u32 f = 0; f < graphView.m_Frames.size(); ++f)
    {
        const FrameRow& frame = graphView.m_Frames[f];
        Rect wr = MakeRect(frame.m_Pos, frame.m_Size);
        if (canvasState.m_Mode == DragMode::MOVE && canvasState.m_FrameSelected[f])
        {
            wr.min = wr.min + canvasState.m_DragDelta;
            wr.max = wr.max + canvasState.m_DragDelta;
        }
        if (!RectsOverlap(wr, painter.m_Visible))
        {
            continue;
        }
        const ImVec2 a = painter.ToScreen(wr.min);
        const ImVec2 b = painter.ToScreen(wr.max);
        const u32 hue = FrameHue(frame.m_Level);
        const f32 rounding = painter.Scaled(10.0f);
        const bool selected = canvasState.m_FrameSelected[f] != 0;
        painter.m_DrawList->AddRectFilled(a, b, WithAlpha(hue, 30), rounding);
        const f32 headerH = painter.Scaled(FRAME_HEADER_HEIGHT);
        painter.m_DrawList
            ->AddRectFilled(a, ImVec2(b.x, a.y + headerH), WithAlpha(hue, 70), rounding, ImDrawFlags_RoundCornersTop);
        painter.m_DrawList->AddRect
        (
            a,
            b,
            selected ? Color(UiColor::SELECTION) : WithAlpha(hue, 150),
            rounding,
            0,
            selected ? 2.0f : 1.0f
        );
        if (painter.m_Text)
        {
            const ImVec4 clip(a.x, a.y, b.x - painter.Scaled(8.0f), a.y + headerH);
            painter.Text
            (
                painter.m_Fonts->m_UiBold,
                FONT_FRAME_TITLE,
                ImVec2
                (
                    a.x + painter.Scaled(12.0f),
                    a.y + headerH * 0.5f - FontPx(FONT_FRAME_TITLE, painter.m_Zoom) * 0.5f
                ),
                Mix(Color(UiColor::TEXT), hue, 0.25f),
                frame.m_Title,
                &clip
            );
        }
    }
}

void DrawSocketShape(const Painter& painter, ImVec2 c, f32 radius, const SocketRow& socket, bool hot, bool dimmed)
{
    u32 fill = SocketColor(socket.m_Type);
    if (dimmed)
    {
        fill = WithAlpha(fill, 70);
    }
    const f32 r = hot ? radius * 1.35f : radius;
    const u32 ring = WithAlpha(Color(UiColor::CANVAS_BG), dimmed ? 90 : 255);
    switch (socket.m_Shape)
    {
        case SocketShape::DIAMOND:
        case SocketShape::DIAMOND_DOT:
        {
            const f32 d = r * 1.3f;
            const f32 dr = d + painter.Scaled(1.5f);
            painter.m_DrawList->AddQuadFilled
            (
                ImVec2(c.x, c.y - dr),
                ImVec2(c.x + dr, c.y),
                ImVec2(c.x, c.y + dr),
                ImVec2(c.x - dr, c.y),
                ring
            );
            painter.m_DrawList->AddQuadFilled
            (
                ImVec2(c.x, c.y - d),
                ImVec2(c.x + d, c.y),
                ImVec2(c.x, c.y + d),
                ImVec2(c.x - d, c.y),
                fill
            );
            if (socket.m_Shape == SocketShape::DIAMOND_DOT)
            {
                painter.m_DrawList->AddCircleFilled(c, r * 0.38f, ring, 8);
            }
            break;
        }
        case SocketShape::SQUARE:
        {
            const f32 h = r * 0.95f;
            const f32 hr = h + painter.Scaled(1.5f);
            painter.m_DrawList
                ->AddRectFilled(ImVec2(c.x - hr, c.y - hr), ImVec2(c.x + hr, c.y + hr), ring, painter.Scaled(3.0f));
            painter.m_DrawList
                ->AddRectFilled(ImVec2(c.x - h, c.y - h), ImVec2(c.x + h, c.y + h), fill, painter.Scaled(2.0f));
            break;
        }
        case SocketShape::CIRCLE:
        default:
            painter.m_DrawList->AddCircleFilled(c, r + painter.Scaled(1.5f), ring, 16);
            painter.m_DrawList->AddCircleFilled(c, r, fill, 16);
            break;
    }
}

// The inline value field of an unlinked input.
void DrawValueField(const Painter& painter, ImVec2 a, ImVec2 b, const SocketRow& socket)
{
    const f32 rounding = painter.Scaled(5.0f);
    painter.m_DrawList->AddRectFilled(a, b, Color(UiColor::NODE_FIELD), rounding);
    char text[32];
    switch (socket.m_Type)
    {
        case SocketType::COLOR:
        {
            const ImVec2 ia(a.x + painter.Scaled(2.0f), a.y + painter.Scaled(2.0f));
            const ImVec2 ib(b.x - painter.Scaled(2.0f), b.y - painter.Scaled(2.0f));
            painter.m_DrawList->AddRectFilled(ia, ib, PackColor(socket.m_Color), painter.Scaled(4.0f));
            painter.m_DrawList->AddRectFilled
            (
                ImVec2(ia.x, ia.y + (ib.y - ia.y) * 0.55f),
                ib,
                WithAlpha(PACKED_BLACK, 36),
                painter.Scaled(4.0f),
                ImDrawFlags_RoundCornersBottom
            );
            break;
        }
        case SocketType::BOOL:
        {
            const f32 cy = (a.y + b.y) * 0.5f;
            const f32 box = (b.y - a.y) * 0.62f;
            const ImVec2 ba(a.x + painter.Scaled(8.0f), cy - box * 0.5f);
            const ImVec2 bb(ba.x + box, cy + box * 0.5f);
            const bool on = socket.m_Value > 0.5f;
            painter.m_DrawList
                ->AddRectFilled(ba, bb, on ? Color(UiColor::ACCENT) : Color(UiColor::FRAME_BG), painter.Scaled(3.0f));
            if (on && painter.m_Text)
            {
                const std::array<ImVec2, 3> tick = { ImVec2(ba.x + box * 0.2f, cy),
                                                     ImVec2(ba.x + box * 0.43f, bb.y - box * 0.25f),
                                                     ImVec2(bb.x - box * 0.18f, ba.y + box * 0.25f) };
                painter.m_DrawList->AddPolyline(tick.data(), 3, Color(UiColor::SELECTION), 0, painter.Scaled(1.6f));
            }
            if (painter.m_Text)
            {
                painter.Text
                (
                    painter.m_Fonts->m_Ui,
                    FONT_VALUE,
                    ImVec2(bb.x + painter.Scaled(6.0f), cy - FontPx(FONT_VALUE, painter.m_Zoom) * 0.5f),
                    Color(UiColor::TEXT_DIM),
                    on ? "On" : "Off"
                );
            }
            break;
        }
        case SocketType::VECTOR:
        {
            const f32 w = (b.x - a.x) / 3.0f;
            for (u32 k = 0; k < 3; ++k)
            {
                const f32 x0 = a.x + w * static_cast<f32>(k);
                if (k > 0)
                {
                    painter.m_DrawList->AddLine
                    (
                        ImVec2(x0, a.y + painter.Scaled(3.0f)),
                        ImVec2(x0, b.y - painter.Scaled(3.0f)),
                        Color(UiColor::NODE_BODY),
                        1.0f
                    );
                }
                if (painter.m_Text)
                {
                    std::snprintf
                    (
                        text,
                        sizeof(text),
                        "%.1f",
                        static_cast<double>(socket.m_Value) * (k == 2 ? 0.5 : 1.0)
                    );
                    const f32 tw = painter.TextWidth(painter.m_Fonts->m_Mono, FONT_VALUE - 1.0f, text);
                    painter.Text
                    (
                        painter.m_Fonts->m_Mono,
                        FONT_VALUE - 1.0f,
                        ImVec2
                        (
                            x0 + (w - tw) * 0.5f,
                            (a.y + b.y) * 0.5f - FontPx(FONT_VALUE - 1.0f, painter.m_Zoom) * 0.5f
                        ),
                        Color(UiColor::TEXT_DIM),
                        text
                    );
                }
            }
            break;
        }
        case SocketType::STRING:
        case SocketType::SHADER:
        case SocketType::TEXTURE:
        case SocketType::UNKNOWN:
            break;
        default:
        {
            const f32 fill = std::clamp(socket.m_Value, 0.0f, 1.0f);
            if (socket.m_Type != SocketType::INT && socket.m_Value >= 0.0f && socket.m_Value <= 1.0f)
            {
                painter.m_DrawList->AddRectFilled
                (
                    a,
                    ImVec2(a.x + (b.x - a.x) * fill, b.y),
                    WithAlpha(Color(UiColor::ACCENT), 120),
                    rounding
                );
            }
            if (painter.m_Text)
            {
                if (socket.m_Type == SocketType::INT)
                {
                    std::snprintf(text, sizeof(text), "%d", static_cast<int>(socket.m_Value));
                }
                else
                {
                    std::snprintf(text, sizeof(text), "%.3f", static_cast<double>(socket.m_Value));
                }
                const f32 tw = painter.TextWidth(painter.m_Fonts->m_Mono, FONT_VALUE, text);
                painter.Text
                (
                    painter.m_Fonts->m_Mono,
                    FONT_VALUE,
                    ImVec2
                    (
                        (a.x + b.x) * 0.5f - tw * 0.5f,
                        (a.y + b.y) * 0.5f - FontPx(FONT_VALUE, painter.m_Zoom) * 0.5f
                    ),
                    Color(UiColor::TEXT),
                    text
                );
            }
            break;
        }
    }
}

// Thumbnail of a node's own result: a gradient tile, a noise tile for textures, a lit sphere for shaders.
void DrawPreview(const Painter& painter, ImVec2 a, ImVec2 b, const NodeRow& node, u32 seed)
{
    const u32 base = PackColor(node.m_PreviewColor);
    const f32 rounding = painter.Scaled(5.0f);
    painter.m_DrawList->AddRectFilled(a, b, Color(UiColor::NODE_FIELD), rounding);
    const ImVec2 ia(a.x + painter.Scaled(1.0f), a.y + painter.Scaled(1.0f));
    const ImVec2 ib(b.x - painter.Scaled(1.0f), b.y - painter.Scaled(1.0f));
    if (node.m_PreviewPixels && node.m_PreviewSize > 0 && !(node.m_Flags & NODE_SPHERE))
    {
        // a square thumbnail centred in the tile, one rectangle per sample
        const f32 side = std::min(ib.x - ia.x, ib.y - ia.y);
        const f32 x0 = (ia.x + ib.x) * 0.5f - side * 0.5f;
        const f32 y0 = ia.y;
        const f32 cell = side / static_cast<f32>(node.m_PreviewSize);
        for (u32 y = 0; y < node.m_PreviewSize; ++y)
        {
            for (u32 x = 0; x < node.m_PreviewSize; ++x)
            {
                const ImVec2 ca(x0 + cell * static_cast<f32>(x), y0 + cell * static_cast<f32>(y));
                painter.m_DrawList->AddRectFilled
                (
                    ca,
                    ImVec2(ca.x + cell + 0.5f, ca.y + cell + 0.5f),
                    node.m_PreviewPixels[y * node.m_PreviewSize + x]
                );
            }
        }
        painter.m_DrawList
            ->AddRect(ImVec2(x0, y0), ImVec2(x0 + side, y0 + side), WithAlpha(PACKED_BLACK, 90), 0.0f, 0, 1.0f);
        return;
    }
    if (node.m_Category == Category::SHADER || (node.m_Flags & NODE_SPHERE))
    {
        const ImVec2 c((ia.x + ib.x) * 0.5f, (ia.y + ib.y) * 0.5f);
        const f32 r = (ib.y - ia.y) * 0.44f;
        painter.m_DrawList->AddCircleFilled(c, r, Scale(base, 0.55f), 40);
        painter.m_DrawList->AddCircleFilled(ImVec2(c.x - r * 0.12f, c.y - r * 0.14f), r * 0.86f, base, 36);
        painter.m_DrawList
            ->AddCircleFilled(ImVec2(c.x - r * 0.30f, c.y - r * 0.34f), r * 0.42f, Mix(base, PACKED_WHITE, 0.38f), 24);
        painter.m_DrawList
            ->AddCircleFilled(ImVec2(c.x - r * 0.38f, c.y - r * 0.44f), r * 0.14f, WithAlpha(PACKED_WHITE, 190), 12);
        return;
    }
    if (node.m_Category == Category::TEXTURE && painter.m_Text)
    {
        constexpr u32 COLS = 16;
        constexpr u32 ROWS = 6;
        const f32 cw = (ib.x - ia.x) / static_cast<f32>(COLS);
        const f32 ch = (ib.y - ia.y) / static_cast<f32>(ROWS);
        for (u32 r = 0; r < ROWS; ++r)
        {
            for (u32 c = 0; c < COLS; ++c)
            {
                u32 h = (c * 73856093u) ^ (r * 19349663u) ^ (seed * 83492791u);
                h ^= h >> 13;
                h *= 0x5bd1e995u;
                const f32 v = 0.45f + 0.8f * static_cast<f32>(h & 0xffu) / 255.0f;
                const ImVec2 ca(ia.x + cw * static_cast<f32>(c), ia.y + ch * static_cast<f32>(r));
                painter.m_DrawList->AddRectFilled(ca, ImVec2(ca.x + cw + 0.5f, ca.y + ch + 0.5f), Scale(base, v));
            }
        }
        return;
    }
    painter.m_DrawList->AddRectFilledMultiColor
    (
        ia,
        ib,
        Scale(base, 1.3f),
        Scale(base, 1.0f),
        Scale(base, 0.55f),
        Mix(base, PACKED_BLACK, 0.35f)
    );
}

void DrawCard(const Painter& painter, u32 index)
{
    const CanvasState& canvasState = *painter.m_State;
    const NodeRow& node = painter.m_Graph->m_Nodes[index];
    const Rect& wr = canvasState.m_NodeLayout[index].m_Rect;
    const ImVec2 a = painter.ToScreen(wr.min);
    const ImVec2 b = painter.ToScreen(wr.max);
    const bool selected = canvasState.m_NodeSelected[index] != 0;
    const bool hovered = canvasState.m_HoverNode == index;
    const bool bypassed = (node.m_Flags & NODE_BYPASSED) != 0;
    const bool collapsed = (node.m_Flags & NODE_COLLAPSED) != 0;
    const f32 rounding = painter.Scaled(NODE_ROUNDING);
    const f32 headerH = painter.Scaled(NODE_HEADER_HEIGHT);
    const u32 category = CategoryColor(node.m_Category);

    // Outline colour by priority: selected, error, active, search match, hover, normal.
    u32 outline = Color(UiColor::NODE_BORDER);
    f32 outlineWidth = 1.0f;
    if (selected)
    {
        outline = Color(UiColor::SELECTION);
        outlineWidth = 2.0f;
    }
    else if (node.m_Flags & NODE_ERROR)
    {
        outline = Color(UiColor::STATUS_ERROR);
        outlineWidth = 2.0f;
    }
    else if (node.m_Flags & NODE_ACTIVE)
    {
        outline = Color(UiColor::ACTIVE_NODE);
        outlineWidth = 2.0f;
    }
    else if (node.m_Flags & NODE_MATCH)
    {
        outline = Color(UiColor::ACCENT);
        outlineWidth = 2.0f;
    }
    else if (hovered)
    {
        outline = Color(UiColor::ACCENT_HOVER);
    }

    if (!painter.m_Detail)  // far zoom: a flat block with a coloured top strip
    {
        painter.m_DrawList->AddRectFilled(a, b, Color(UiColor::NODE_BODY), rounding);
        painter.m_DrawList->AddRectFilled
        (
            a,
            ImVec2(b.x, a.y + std::min(headerH, (b.y - a.y))),
            category,
            rounding,
            ImDrawFlags_RoundCornersTop
        );
        if (selected || outlineWidth > 1.0f)
        {
            painter.m_DrawList->AddRect(a, b, outline, rounding, 0, 2.0f);
        }
        return;
    }

    if (painter.m_Zoom >= 0.45f)
    {
        const f32 sh = painter.Scaled(1.0f);
        painter.m_DrawList->AddRectFilled
        (
            ImVec2(a.x - sh * 3.0f, a.y - sh),
            ImVec2(b.x + sh * 3.0f, b.y + sh * 8.0f),
            WithAlpha(PACKED_BLACK, 26),
            rounding + sh * 4.0f
        );
        painter.m_DrawList->AddRectFilled
        (
            ImVec2(a.x + sh, a.y + sh * 3.0f),
            ImVec2(b.x + sh, b.y + sh * 5.0f),
            Color(UiColor::NODE_SHADOW),
            rounding
        );
    }
    if (selected)  // glow: two growing translucent outlines
    {
        const u32 glow = Color(UiColor::ACCENT);
        painter.m_DrawList->AddRect
        (
            ImVec2(a.x - painter.Scaled(3.0f), a.y - painter.Scaled(3.0f)),
            ImVec2(b.x + painter.Scaled(3.0f), b.y + painter.Scaled(3.0f)),
            WithAlpha(glow, 70),
            rounding + painter.Scaled(3.0f),
            0,
            2.0f
        );
        painter.m_DrawList->AddRect
        (
            ImVec2(a.x - painter.Scaled(6.0f), a.y - painter.Scaled(6.0f)),
            ImVec2(b.x + painter.Scaled(6.0f), b.y + painter.Scaled(6.0f)),
            WithAlpha(glow, 30),
            rounding + painter.Scaled(6.0f),
            0,
            2.0f
        );
    }

    painter.m_DrawList
        ->AddRectFilled(a, b, bypassed ? Color(UiColor::NODE_BODY_DISABLED) : Color(UiColor::NODE_BODY), rounding);
    const u32 headerColor = WithAlpha(Scale(category, 0.9f), bypassed ? 110 : 255);
    painter.m_DrawList->AddRectFilled
    (
        a,
        ImVec2(b.x, a.y + headerH),
        headerColor,
        rounding,
        collapsed ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersTop
    );
    if (painter.m_Text && !bypassed)  // soft depth on the lower half of the header
    {
        painter.m_DrawList->AddRectFilledMultiColor
        (
            ImVec2(a.x, a.y + headerH * 0.45f),
            ImVec2(b.x, a.y + headerH - (collapsed ? rounding : 0.0f)),
            0,
            0,
            WithAlpha(PACKED_BLACK, 46),
            WithAlpha(PACKED_BLACK, 46)
        );
        painter.m_DrawList->AddLine
        (
            ImVec2(a.x + rounding, a.y + 0.5f),
            ImVec2(b.x - rounding, a.y + 0.5f),
            WithAlpha(PACKED_WHITE, 38),
            1.0f
        );
    }
    if (!collapsed)
    {
        painter.m_DrawList
            ->AddLine(ImVec2(a.x, a.y + headerH), ImVec2(b.x, a.y + headerH), WithAlpha(PACKED_BLACK, 70), 1.0f);
    }
    painter.m_DrawList->AddRect(a, b, outline, rounding, 0, outlineWidth);

    if (painter.m_Text)
    {
        // chevron
        const f32 cy = a.y + headerH * 0.5f;
        const f32 cx = a.x + painter.Scaled(14.0f);
        const f32 cs = painter.Scaled(4.0f);
        const u32 chev = WithAlpha(Color(UiColor::SELECTION), 190);
        if (collapsed)
        {
            painter.m_DrawList->AddTriangleFilled
            (
                ImVec2(cx - cs * 0.6f, cy - cs),
                ImVec2(cx - cs * 0.6f, cy + cs),
                ImVec2(cx + cs * 0.9f, cy),
                chev
            );
        }
        else
        {
            painter.m_DrawList->AddTriangleFilled
            (
                ImVec2(cx - cs, cy - cs * 0.6f),
                ImVec2(cx + cs, cy - cs * 0.6f),
                ImVec2(cx, cy + cs * 0.9f),
                chev
            );
        }
        // badge chip
        f32 titleRight = b.x - painter.Scaled(10.0f);
        if (node.m_Badge && node.m_Badge[0])
        {
            const f32 bw =
                painter.TextWidth(painter.m_Fonts->m_UiBold, FONT_BADGE, node.m_Badge) + painter.Scaled(12.0f);
            const ImVec2 ba(b.x - painter.Scaled(10.0f) - bw, cy - painter.Scaled(8.0f));
            const ImVec2 bb(b.x - painter.Scaled(10.0f), cy + painter.Scaled(8.0f));
            painter.m_DrawList->AddRectFilled(ba, bb, WithAlpha(PACKED_BLACK, 90), painter.Scaled(8.0f));
            painter.Text
            (
                painter.m_Fonts->m_UiBold,
                FONT_BADGE,
                ImVec2(ba.x + painter.Scaled(6.0f), cy - FontPx(FONT_BADGE, painter.m_Zoom) * 0.5f - 0.5f),
                WithAlpha(Color(UiColor::TEXT), 220),
                node.m_Badge
            );
            titleRight = ba.x - painter.Scaled(6.0f);
        }
        if (node.m_Flags & NODE_ERROR)
        {
            const ImVec2 c(titleRight - painter.Scaled(8.0f), cy);
            painter.m_DrawList->AddCircleFilled(c, painter.Scaled(8.0f), Color(UiColor::STATUS_ERROR), 16);
            const f32 tw = painter.TextWidth(painter.m_Fonts->m_UiBold, 12.0f, "!");
            painter.Text
            (
                painter.m_Fonts->m_UiBold,
                12.0f,
                ImVec2(c.x - tw * 0.5f, c.y - FontPx(12.0f, painter.m_Zoom) * 0.5f - 0.5f),
                Color(UiColor::TITLE_BG),
                "!"
            );
            titleRight = c.x - painter.Scaled(12.0f);
        }
        else if (node.m_Flags & NODE_COMPILING)
        {
            const ImVec2 c(titleRight - painter.Scaled(8.0f), cy);
            const f32 start = painter.m_Time * 6.0f;
            painter.m_DrawList->PathArcTo(c, painter.Scaled(6.0f), start, start + PI * 1.4f, 14);
            painter.m_DrawList->PathStroke(Color(UiColor::SELECTION), 0, 2.0f);
            titleRight = c.x - painter.Scaled(12.0f);
        }
        const ImVec4 clip(a.x, a.y, titleRight, a.y + headerH);
        const f32 titleY = cy - FontPx(FONT_TITLE, painter.m_Zoom) * 0.5f - 0.5f;
        const u32 titleColor = bypassed ? WithAlpha(Color(UiColor::TEXT), 150) : Color(UiColor::TEXT);
        painter.Text
        (
            painter.m_Fonts->m_UiBold,
            FONT_TITLE,
            ImVec2(a.x + painter.Scaled(26.0f), titleY),
            titleColor,
            node.m_Title,
            &clip
        );
        if (bypassed)
        {
            const f32 tw = std::min
            (
                painter.TextWidth(painter.m_Fonts->m_UiBold, FONT_TITLE, node.m_Title),
                titleRight - a.x - painter.Scaled(26.0f)
            );
            painter.m_DrawList->AddLine
            (
                ImVec2(a.x + painter.Scaled(26.0f), cy),
                ImVec2(a.x + painter.Scaled(26.0f) + tw, cy),
                titleColor,
                1.0f
            );
        }
    }

    if (collapsed)
    {
        return;
    }

    // Rows: outputs first, then inputs.
    const u32 total = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
    const f32 rowH = painter.Scaled(NODE_ROW_HEIGHT);
    const f32 width = b.x - a.x;
    for (u32 s = 0; s < total; ++s)
    {
        const u32 socketIndex = node.m_FirstSocket + s;
        const SocketRow& socket = painter.m_Graph->m_Sockets[socketIndex];
        const bool isOutput = s < node.m_OutputCount;
        const ImVec2 sp = painter.ToScreen(canvasState.m_SocketPos[socketIndex]);
        const bool linked = canvasState.m_SocketLinked[socketIndex] != 0;
        const bool hot = canvasState.m_HoverSocket == socketIndex;
        bool dimmed = false;
        bool glow = false;
        if (painter.m_LinkType != NONE && canvasState.m_LinkFromSocket != socketIndex)
        {
            const bool oppositeSide =
                (painter.m_LinkFromOutput && !isOutput) || (!painter.m_LinkFromOutput && isOutput);
            const SocketType other = static_cast<SocketType>(painter.m_LinkType);
            const bool ok = oppositeSide && (painter.m_LinkFromOutput ? SocketsCompatible(other, socket.m_Type)
                                                                      : SocketsCompatible(socket.m_Type, other));
            dimmed = !ok;
            glow = ok;
        }
        if (glow)
        {
            painter.m_DrawList->AddCircle
            (
                sp,
                painter.Scaled(SOCKET_RADIUS + 4.0f),
                WithAlpha(Color(UiColor::ACCENT_HOVER), 220),
                20,
                2.0f
            );
        }
        if (painter.m_Detail)
        {
            DrawSocketShape(painter, sp, painter.Scaled(SOCKET_RADIUS), socket, hot, dimmed);
        }
        if (!painter.m_Text)
        {
            continue;
        }
        const f32 labelY = sp.y - FontPx(FONT_LABEL, painter.m_Zoom) * 0.5f - 0.5f;
        const u32 labelColor = dimmed ? WithAlpha(Color(UiColor::TEXT_DIM), 100) : Color(UiColor::TEXT);
        if (isOutput)
        {
            const f32 tw = painter.TextWidth(painter.m_Fonts->m_Ui, FONT_LABEL, socket.m_Name);
            painter.Text
            (
                painter.m_Fonts->m_Ui,
                FONT_LABEL,
                ImVec2(b.x - painter.Scaled(16.0f) - tw, labelY),
                labelColor,
                socket.m_Name
            );
        }
        else
        {
            const bool field = !linked && socket.m_HasValue && socket.m_Type != SocketType::SHADER &&
                               socket.m_Type != SocketType::TEXTURE && socket.m_Type != SocketType::STRING &&
                               socket.m_Type != SocketType::UNKNOWN;
            const f32 fieldLeft = a.x + width * 0.47f;
            const ImVec4 clip(a.x, sp.y - rowH, field ? fieldLeft - painter.Scaled(4.0f) : b.x, sp.y + rowH);
            painter.Text
            (
                painter.m_Fonts->m_Ui,
                FONT_LABEL,
                ImVec2(a.x + painter.Scaled(16.0f), labelY),
                field && !dimmed ? Color(UiColor::TEXT_DIM) : labelColor,
                socket.m_Name,
                &clip
            );
            if (field)
            {
                DrawValueField
                (
                    painter,
                    ImVec2(fieldLeft, sp.y - rowH * 0.36f),
                    ImVec2(b.x - painter.Scaled(12.0f), sp.y + rowH * 0.36f),
                    socket
                );
            }
        }
    }

    if (node.m_Flags & NODE_PREVIEW)
    {
        const f32 py = a.y + headerH + painter.Scaled(NODE_PADDING) + rowH * static_cast<f32>(total) +
                       painter.Scaled(NODE_PADDING * 0.5f);
        DrawPreview
        (
            painter,
            ImVec2(a.x + painter.Scaled(NODE_PADDING + 2.0f), py),
            ImVec2(b.x - painter.Scaled(NODE_PADDING + 2.0f), py + painter.Scaled(NODE_PREVIEW_HEIGHT)),
            node,
            index
        );
    }
}

void DrawReroute(const Painter& painter, u32 index)
{
    const CanvasState& canvasState = *painter.m_State;
    const NodeRow& node = painter.m_Graph->m_Nodes[index];
    const ImVec2 c = painter.ToScreen(RectCenter(canvasState.m_NodeLayout[index].m_Rect));
    const SocketType type =
        node.m_OutputCount > 0 ? painter.m_Graph->m_Sockets[node.m_FirstSocket].m_Type : SocketType::FLOAT;
    const f32 r = painter.Scaled(REROUTE_SIZE * 0.5f);
    const bool selected = canvasState.m_NodeSelected[index] != 0;
    painter.m_DrawList->AddCircleFilled
    (
        c,
        r + painter.Scaled(2.0f),
        selected ? Color(UiColor::SELECTION) : Color(UiColor::CANVAS_BG),
        14
    );
    painter.m_DrawList->AddCircleFilled(c, r, SocketColor(type), 14);
    if (canvasState.m_HoverNode == index)
    {
        painter.m_DrawList
            ->AddCircle(c, r + painter.Scaled(4.0f), WithAlpha(Color(UiColor::ACCENT_HOVER), 200), 16, 1.5f);
    }
}

void DrawLinks(const Painter& painter, CanvasState& canvasState)
{
    PROFILE_ZONE("ui.links");
    const GraphView& graphView = *painter.m_Graph;
    const Rect screen = RectExpand({ FromIm(Im(painter.m_Origin)), painter.m_Origin + canvasState.m_Size }, 40.0f);
    u32 visible = 0;
    for (u32 l = 0; l < graphView.m_Links.size(); ++l)
    {
        const LinkRow& link = graphView.m_Links[l];
        if (link.m_FromSocket >= graphView.m_Sockets.size() || link.m_ToSocket >= graphView.m_Sockets.size())
        {
            continue;
        }
        const Vec2 from =
            WorldToScreen(canvasState.m_View, painter.m_Origin, canvasState.m_SocketPos[link.m_FromSocket]);
        const Vec2 to = WorldToScreen(canvasState.m_View, painter.m_Origin, canvasState.m_SocketPos[link.m_ToSocket]);
        // Handles scale with the zoom, so the curve is built in screen space from screen endpoints.
        Bezier curve = LinkCurve(from, to);
        const f32 handle = std::clamp
        (
            std::fabs(to.x - from.x) * 0.5f,
            LINK_HANDLE_MIN * painter.m_Zoom,
            LINK_HANDLE_MAX * painter.m_Zoom
        );
        curve.p1 = { from.x + handle, from.y };
        curve.p2 = { to.x - handle, to.y };
        if (!RectsOverlap(BezierBounds(curve), screen))
        {
            continue;
        }
        ++visible;
        const SocketType fromType = graphView.m_Sockets[link.m_FromSocket].m_Type;
        const SocketType toType = graphView.m_Sockets[link.m_ToSocket].m_Type;
        const bool hot = canvasState.m_HoverLink == l;
        const u32 fromNode = canvasState.m_SocketNode[link.m_FromSocket];
        const u32 toNode = canvasState.m_SocketNode[link.m_ToSocket];
        const bool lit = (fromNode != NONE && canvasState.m_NodeSelected[fromNode]) ||
                         (toNode != NONE && canvasState.m_NodeSelected[toNode]);
        const u32 alpha = hot || lit ? 255 : LINK_ALPHA;
        const f32 width = std::max(LINK_WIDTH * painter.m_Zoom, 1.0f) * (hot ? 1.6f : (lit ? 1.3f : 1.0f));
        const u32 colorA =
            WithAlpha(hot ? Mix(SocketColor(fromType), PACKED_WHITE, 0.35f) : SocketColor(fromType), alpha);
        if (!painter.m_Detail)
        {
            painter.m_DrawList->AddLine(Im(from), Im(to), colorA, 1.0f);
            continue;
        }
        if (lit || hot)
        {
            StrokeBezier(painter, curve, WithAlpha(PACKED_BLACK, 80), width + 3.0f);
        }
        if (fromType != toType)
        {
            Bezier left;
            Bezier right;
            SplitBezier(curve, left, right);
            StrokeBezier(painter, left, colorA, width);
            StrokeBezier(painter, right, WithAlpha(SocketColor(toType), alpha), width);
        }
        else
        {
            StrokeBezier(painter, curve, colorA, width);
        }
    }
    canvasState.m_Stats.m_VisibleLinks = visible;
}

u32 FindHoverLink(const Painter& painter, const CanvasState& canvasState)
{
    const GraphView& graphView = *painter.m_Graph;
    u32 best = NONE;
    f32 bestDist = LINK_HOVER_PIXELS;
    const Vec2 mouse = FromIm(painter.m_Mouse);
    for (u32 l = 0; l < graphView.m_Links.size(); ++l)
    {
        const LinkRow& link = graphView.m_Links[l];
        if (link.m_FromSocket >= graphView.m_Sockets.size() || link.m_ToSocket >= graphView.m_Sockets.size())
        {
            continue;
        }
        const Vec2 from =
            WorldToScreen(canvasState.m_View, painter.m_Origin, canvasState.m_SocketPos[link.m_FromSocket]);
        const Vec2 to = WorldToScreen(canvasState.m_View, painter.m_Origin, canvasState.m_SocketPos[link.m_ToSocket]);
        Bezier curve = LinkCurve(from, to);
        const f32 handle = std::clamp
        (
            std::fabs(to.x - from.x) * 0.5f,
            LINK_HANDLE_MIN * painter.m_Zoom,
            LINK_HANDLE_MAX * painter.m_Zoom
        );
        curve.p1 = { from.x + handle, from.y };
        curve.p2 = { to.x - handle, to.y };
        if (!RectContains(RectExpand(BezierBounds(curve), LINK_HOVER_PIXELS), mouse))
        {
            continue;
        }
        const f32 d = DistanceToBezier(curve, mouse, LINK_HOVER_SEGMENTS);
        if (d < bestDist)
        {
            bestDist = d;
            best = l;
        }
    }
    return best;
}

struct OverlayRects
{
    Rect m_Minimap;
    Rect m_ZoomIn;
    Rect m_ZoomOut;
    Rect m_Fit;
};

OverlayRects ComputeOverlays(const CanvasState& canvasState, const CanvasOptions& options)
{
    OverlayRects out{};
    const Vec2 br = canvasState.m_Origin + canvasState.m_Size;
    if (options.m_ShowMinimap)
    {
        out.m_Minimap = MakeRect
        (
            { br.x - OVERLAY_MARGIN - MINIMAP_WIDTH, br.y - OVERLAY_MARGIN - MINIMAP_HEIGHT },
            { MINIMAP_WIDTH, MINIMAP_HEIGHT }
        );
    }
    else
    {
        out.m_Minimap = MakeRect({ br.x - OVERLAY_MARGIN, br.y - OVERLAY_MARGIN }, { 0.0f, 0.0f });
    }
    if (options.m_ShowOverlays)
    {
        const f32 x = out.m_Minimap.min.x - 8.0f - ZOOM_BUTTON_SIZE;
        const f32 bottom = br.y - OVERLAY_MARGIN;
        out.m_Fit = MakeRect({ x, bottom - ZOOM_BUTTON_SIZE }, { ZOOM_BUTTON_SIZE, ZOOM_BUTTON_SIZE });
        out.m_ZoomOut =
            MakeRect({ x, bottom - ZOOM_BUTTON_SIZE * 2.0f - 4.0f }, { ZOOM_BUTTON_SIZE, ZOOM_BUTTON_SIZE });
        out.m_ZoomIn = MakeRect({ x, bottom - ZOOM_BUTTON_SIZE * 3.0f - 8.0f }, { ZOOM_BUTTON_SIZE, ZOOM_BUTTON_SIZE });
    }
    return out;
}

// Minimap mapping: world bounds (padded) to the minimap rectangle, aspect preserved.
struct MinimapMap
{
    Vec2 m_Origin;  // screen position of world bounds min
    f32 m_Scale = 1.0f;
    Rect m_World;
};

MinimapMap MakeMinimapMap(const CanvasState& canvasState, const Rect& mini, const Rect& viewWorld)
{
    MinimapMap map;
    map.m_World = RectExpand(RectUnion(canvasState.m_Bounds, viewWorld), 30.0f);
    const Vec2 ws = RectSize(map.m_World);
    const Vec2 ms = RectSize(mini);
    map.m_Scale = std::min((ms.x - 12.0f) / std::max(ws.x, 1.0f), (ms.y - 12.0f) / std::max(ws.y, 1.0f));
    map.m_Origin = { mini.min.x + (ms.x - ws.x * map.m_Scale) * 0.5f, mini.min.y + (ms.y - ws.y * map.m_Scale) * 0.5f };
    return map;
}

Vec2 MinimapToWorld(const MinimapMap& map, Vec2 screen)
{
    return map.m_World.min + (screen - map.m_Origin) * (1.0f / map.m_Scale);
}
Vec2 WorldToMinimap(const MinimapMap& map, Vec2 world)
{
    return map.m_Origin + (world - map.m_World.min) * map.m_Scale;
}

void DrawOverlayButton(const Painter& painter, const Rect& r, int kind, bool hover)
{
    const ImVec2 a = Im(r.min);
    const ImVec2 b = Im(r.max);
    painter.m_DrawList->AddRectFilled(a, b, hover ? Color(UiColor::BUTTON_HOVER) : Color(UiColor::OVERLAY_BG), 7.0f);
    painter.m_DrawList->AddRect(a, b, Color(UiColor::BORDER), 7.0f);
    const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
    const u32 ink = Color(UiColor::TEXT);
    if (kind == 0 || kind == 1)  // plus, minus
    {
        painter.m_DrawList->AddLine(ImVec2(c.x - 5.0f, c.y), ImVec2(c.x + 5.0f, c.y), ink, 1.6f);
        if (kind == 0)
        {
            painter.m_DrawList->AddLine(ImVec2(c.x, c.y - 5.0f), ImVec2(c.x, c.y + 5.0f), ink, 1.6f);
        }
    }
    else  // fit: four corner brackets
    {
        const f32 h = 6.0f;
        const f32 t = 3.5f;
        const f32 sx[2] = { -1.0f, 1.0f };
        for (f32 dx : sx)
        {
            for (f32 dy : sx)
            {
                const ImVec2 corner(c.x + dx * h, c.y + dy * h);
                painter.m_DrawList->AddLine(corner, ImVec2(corner.x - dx * t, corner.y), ink, 1.6f);
                painter.m_DrawList->AddLine(corner, ImVec2(corner.x, corner.y - dy * t), ink, 1.6f);
            }
        }
    }
}

void DrawMinimap(const Painter& painter, const CanvasState& canvasState, const OverlayRects& ov, Vec2 canvasSize)
{
    PROFILE_ZONE("ui.minimap");
    const GraphView& graphView = *painter.m_Graph;
    const ImVec2 a = Im(ov.m_Minimap.min);
    const ImVec2 b = Im(ov.m_Minimap.max);
    painter.m_DrawList->AddRectFilled(a, b, Color(UiColor::OVERLAY_BG), 8.0f);
    const Rect viewWorld = VisibleWorldRect(canvasState.m_View, canvasSize);
    const MinimapMap map = MakeMinimapMap(canvasState, ov.m_Minimap, viewWorld);
    painter.m_DrawList->PushClipRect(a, b, true);
    for (const FrameRow& frame : graphView.m_Frames)
    {
        const Vec2 f0 = WorldToMinimap(map, frame.m_Pos);
        const Vec2 f1 = WorldToMinimap(map, frame.m_Pos + frame.m_Size);
        painter.m_DrawList->AddRectFilled(Im(f0), Im(f1), WithAlpha(FrameHue(frame.m_Level), 45), 2.0f);
    }
    const u32 step = graphView.m_Nodes.size() > MINIMAP_NODE_BUDGET
                         ? static_cast<u32>(graphView.m_Nodes.size() / MINIMAP_NODE_BUDGET) + 1
                         : 1;
    for (u32 i = 0; i < graphView.m_Nodes.size(); i += step)
    {
        const Rect& r = canvasState.m_NodeLayout[i].m_Rect;
        const Vec2 n0 = WorldToMinimap(map, r.min);
        const Vec2 n1 = WorldToMinimap(map, r.max);
        painter.m_DrawList->AddRectFilled
        (
            Im(n0),
            ImVec2(std::max(n1.x, n0.x + 2.0f), std::max(n1.y, n0.y + 2.0f)),
            CategoryColor(graphView.m_Nodes[i].m_Category),
            1.0f
        );
    }
    const Vec2 v0 = WorldToMinimap(map, viewWorld.min);
    const Vec2 v1 = WorldToMinimap(map, viewWorld.max);
    painter.m_DrawList->AddRectFilled(Im(v0), Im(v1), WithAlpha(Color(UiColor::ACCENT), 26), 2.0f);
    painter.m_DrawList->AddRect(Im(v0), Im(v1), Color(UiColor::ACCENT), 2.0f, 0, 1.5f);
    painter.m_DrawList->PopClipRect();
    painter.m_DrawList->AddRect(a, b, Color(UiColor::BORDER), 8.0f);
}

void DrawStatusPill(const Painter& painter, const CanvasState& canvasState)
{
    char text[96];
    std::snprintf
    (
        text,
        sizeof(text),
        "%d%%   %u nodes   %u links",
        static_cast<int>(std::lround(canvasState.m_View.m_Zoom * 100.0f)),
        canvasState.m_Stats.m_Nodes,
        canvasState.m_Stats.m_Links
    );
    const f32 size = 12.0f;
    const f32 px = size;
    const ImVec2 ts = painter.m_Fonts->m_Ui->CalcTextSizeA(px, FLT_MAX, 0.0f, text);
    const ImVec2 a
    (
        canvasState.m_Origin.x + OVERLAY_MARGIN,
        canvasState.m_Origin.y + canvasState.m_Size.y - OVERLAY_MARGIN - ts.y - 12.0f
    );
    const ImVec2 b(a.x + ts.x + 24.0f, a.y + ts.y + 12.0f);
    painter.m_DrawList->AddRectFilled(a, b, Color(UiColor::OVERLAY_BG), 10.0f);
    painter.m_DrawList->AddRect(a, b, Color(UiColor::BORDER), 10.0f);
    painter.m_DrawList
        ->AddText(painter.m_Fonts->m_Ui, px, ImVec2(a.x + 12.0f, a.y + 6.0f), Color(UiColor::TEXT_DIM), text);
}

void SetSelection(CanvasState& canvasState, u32 node)
{
    ClearSelection(canvasState);
    if (node != NONE)
    {
        canvasState.m_NodeSelected[node] = 1;
    }
}

// Select the frame and every node whose rectangle lies inside it, so dragging the frame moves its children.
void SelectFrameWithChildren(CanvasState& canvasState, const GraphView& graphView, u32 frame)
{
    const FrameRow& fr = graphView.m_Frames[frame];
    const Rect fr_rect = MakeRect(fr.m_Pos, fr.m_Size);
    canvasState.m_FrameSelected[frame] = 1;
    for (u32 i = 0; i < graphView.m_Nodes.size(); ++i)
    {
        if (RectContainsRect(fr_rect, canvasState.m_NodeLayout[i].m_Rect))
        {
            canvasState.m_NodeSelected[i] = 1;
        }
    }
    for (u32 f = 0; f < graphView.m_Frames.size(); ++f)
    {
        if (f != frame &&
            RectContainsRect(fr_rect, MakeRect(graphView.m_Frames[f].m_Pos, graphView.m_Frames[f].m_Size)))
        {
            canvasState.m_FrameSelected[f] = 1;
        }
    }
}

// Decides the (output, input) order of a finished link drag and reports it.
void FinishLink(CanvasState& canvasState, const GraphView& graphView, u32 target, CanvasEvents& events)
{
    const u32 from = canvasState.m_LinkFromSocket;
    if (target == NONE)
    {
        // Released on empty canvas (not over another node): offer to create a node there.
        if (canvasState.m_DetachedLink != NONE)
        {
            events.m_Disconnects.push_back(canvasState.m_DetachedLink);
        }
        events.m_DropOnEmpty = true;
        events.m_DropSocket = from;
        return;
    }
    const NodeRow& fromNode = graphView.m_Nodes[canvasState.m_SocketNode[from]];
    const bool fromIsOutput = (from - fromNode.m_FirstSocket) < fromNode.m_OutputCount;
    const NodeRow& toNode = graphView.m_Nodes[canvasState.m_SocketNode[target]];
    const bool toIsOutput = (target - toNode.m_FirstSocket) < toNode.m_OutputCount;
    if (fromIsOutput == toIsOutput || canvasState.m_SocketNode[from] == canvasState.m_SocketNode[target])
    {
        return;  // same side or same node: the drag is cancelled and a picked-up link stays
    }
    const u32 out = fromIsOutput ? from : target;
    const u32 in = fromIsOutput ? target : from;
    if (SocketsCompatible(graphView.m_Sockets[out].m_Type, graphView.m_Sockets[in].m_Type))
    {
        if (canvasState.m_DetachedLink != NONE)
        {
            events.m_Disconnects.push_back(canvasState.m_DetachedLink);
        }
        events.m_Connects.push_back({ out, in });
    }
}
}  // namespace

namespace ui
{
void DrawCanvas(
    CanvasState& canvasState,
    const GraphView& graphView,
    const CanvasOptions& options,
    CanvasEvents& events
)
{
    PROFILE_ZONE("ui.canvas");
    const u64 startMicros = profile::NowMicros();
    ClearEvents(events);
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* drawList = ImGui::GetWindowDrawList();

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImVec2 size = ImGui::GetContentRegionAvail();
    size.x = std::max(size.x, 64.0f);
    size.y = std::max(size.y, 64.0f);
    canvasState.m_Origin = FromIm(origin);
    canvasState.m_Size = FromIm(size);

    ImGui::InvisibleButton
    (
        "##node_canvas",
        size,
        ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle
    );
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) || hovered;

    ComputeLayout(canvasState, graphView);
    canvasState.m_Stats.m_Nodes = static_cast<u32>(graphView.m_Nodes.size());
    canvasState.m_Stats.m_Links = static_cast<u32>(graphView.m_Links.size());
    if (canvasState.m_FitPending)
    {
        FitView(canvasState, graphView, false);
        if (canvasState.m_View.m_Zoom < canvasState.m_InitialMinZoom && !graphView.m_Nodes.empty())
        {
            canvasState.m_View.m_Zoom = canvasState.m_InitialMinZoom;
            canvasState.m_View = CenterOn(canvasState.m_View, canvasState.m_Size, RectCenter(canvasState.m_Bounds));
        }
        canvasState.m_FitPending = false;
    }

    const Vec2 mouseScreen = FromIm(io.MousePos);
    const OverlayRects overlays = ComputeOverlays(canvasState, options);
    const bool overMinimap = options.m_ShowMinimap && RectContains(overlays.m_Minimap, mouseScreen);
    const bool overZoomIn = options.m_ShowOverlays && RectContains(overlays.m_ZoomIn, mouseScreen);
    const bool overZoomOut = options.m_ShowOverlays && RectContains(overlays.m_ZoomOut, mouseScreen);
    const bool overFit = options.m_ShowOverlays && RectContains(overlays.m_Fit, mouseScreen);
    const bool overOverlay = overMinimap || overZoomIn || overZoomOut || overFit;

    // --- zoom -------------------------------------------------------------------------------------------------
    if (hovered && io.MouseWheel != 0.0f && !overMinimap)
    {
        canvasState.m_View = ZoomAtCursor(canvasState.m_View, canvasState.m_Origin, mouseScreen, io.MouseWheel);
        ComputeLayout(canvasState, graphView);
    }

    const Vec2 mouseWorld = ScreenToWorld(canvasState.m_View, canvasState.m_Origin, mouseScreen);
    const bool idle = canvasState.m_Mode == DragMode::NONE || canvasState.m_Mode == DragMode::LINK;

    Painter painter;
    painter.m_DrawList = drawList;
    painter.m_State = &canvasState;
    painter.m_Graph = &graphView;
    painter.m_Fonts = &GetFonts();
    painter.m_Origin = canvasState.m_Origin;
    painter.m_Zoom = canvasState.m_View.m_Zoom;
    painter.m_Visible = VisibleWorldRect(canvasState.m_View, canvasState.m_Size);
    painter.m_Text = painter.m_Zoom >= TEXT_ZOOM;
    painter.m_Detail = painter.m_Zoom >= CURVE_ZOOM;
    painter.m_Time = static_cast<f32>(ImGui::GetTime());
    painter.m_Mouse = io.MousePos;

    // --- hover ------------------------------------------------------------------------------------------------
    canvasState.m_HoverNode = NONE;
    canvasState.m_HoverSocket = NONE;
    canvasState.m_HoverLink = NONE;
    canvasState.m_HoverFrame = NONE;
    if (hovered && idle && !overOverlay)
    {
        const f32 socketRadius = std::max(SOCKET_HIT_RADIUS * 0.8f, 9.0f / painter.m_Zoom);
        canvasState.m_HoverSocket =
            painter.m_Detail ? HitTestSocket(canvasState, graphView, mouseWorld, socketRadius) : NONE;
        canvasState.m_HoverNode = HitTestNode(canvasState, graphView, mouseWorld);
        if (canvasState.m_HoverSocket != NONE)
        {
            canvasState.m_HoverNode = canvasState.m_SocketNode[canvasState.m_HoverSocket];
        }
        if (canvasState.m_HoverNode == NONE)
        {
            canvasState.m_HoverFrame = HitTestFrameHeader(graphView, mouseWorld);
            if (canvasState.m_HoverFrame == NONE && painter.m_Detail && canvasState.m_Mode == DragMode::NONE)
            {
                canvasState.m_HoverLink = FindHoverLink(painter, canvasState);
            }
        }
    }

    // --- mouse press ------------------------------------------------------------------------------------------
    const bool spaceHeld = ImGui::IsKeyDown(ImGuiKey_Space);
    if (hovered && canvasState.m_Mode == DragMode::NONE)
    {
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle) ||
            (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && spaceHeld))
        {
            canvasState.m_Mode = DragMode::PAN;
        }
        else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {
            canvasState.m_DragStart = mouseScreen;
            canvasState.m_Dragged = false;
            canvasState.m_DragDelta = {};
            if (overZoomIn || overZoomOut)
            {
                canvasState.m_View = ZoomAtCursor
                (
                    canvasState.m_View,
                    canvasState.m_Origin,
                    canvasState.m_Origin + canvasState.m_Size * 0.5f,
                    overZoomIn ? 3.0f : -3.0f
                );
            }
            else if (overFit)
            {
                FitView(canvasState, graphView, false);
            }
            else if (overMinimap)
            {
                canvasState.m_Mode = DragMode::MINIMAP;
            }
            else if (canvasState.m_HoverSocket != NONE)
            {
                canvasState.m_Mode = DragMode::LINK;
                canvasState.m_LinkFromSocket = canvasState.m_HoverSocket;
                canvasState.m_DetachedLink = NONE;
                const u32 feeding = canvasState.m_SocketLink[canvasState.m_HoverSocket];
                if (feeding != NONE)  // picking up the end of an existing link: drag its source instead
                {
                    canvasState.m_DetachedLink = feeding;
                    canvasState.m_LinkFromSocket = graphView.m_Links[feeding].m_FromSocket;
                }
            }
            else if (canvasState.m_HoverNode != NONE)
            {
                if (io.KeyCtrl && io.KeyShift)
                {
                    events.m_SetActiveNode = canvasState.m_HoverNode;
                    canvasState.m_ActiveNode = canvasState.m_HoverNode;
                }
                else if (io.KeyShift)
                {
                    canvasState.m_NodeSelected[canvasState.m_HoverNode] ^= 1;
                    events.m_SelectionChanged = true;
                }
                else if (!canvasState.m_NodeSelected[canvasState.m_HoverNode])
                {
                    SetSelection(canvasState, canvasState.m_HoverNode);
                    events.m_SelectionChanged = true;
                }
                canvasState.m_PressNode = canvasState.m_HoverNode;
                if (canvasState.m_NodeSelected[canvasState.m_HoverNode])
                {
                    canvasState.m_Mode = DragMode::MOVE;
                }
            }
            else if (canvasState.m_HoverFrame != NONE)
            {
                if (!io.KeyShift)
                {
                    ClearSelection(canvasState);
                }
                SelectFrameWithChildren(canvasState, graphView, canvasState.m_HoverFrame);
                canvasState.m_PressNode = NONE;
                canvasState.m_Mode = DragMode::MOVE;
                events.m_SelectionChanged = true;
            }
            else
            {
                canvasState.m_BoxBaseNodes = canvasState.m_NodeSelected;
                canvasState.m_BoxBaseFrames = canvasState.m_FrameSelected;
                if (!io.KeyShift)
                {
                    ClearSelection(canvasState);
                    std::fill(canvasState.m_BoxBaseNodes.begin(), canvasState.m_BoxBaseNodes.end(), u8(0));
                    std::fill(canvasState.m_BoxBaseFrames.begin(), canvasState.m_BoxBaseFrames.end(), u8(0));
                    events.m_SelectionChanged = true;
                }
                canvasState.m_Mode = DragMode::BOX;
            }
        }
        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && canvasState.m_HoverNode == NONE &&
            canvasState.m_HoverSocket == NONE && !overOverlay)
        {
            events.m_DoubleClickEmpty = true;
            events.m_ClickWorld = mouseWorld;
        }
        if (ImGui::IsMouseReleased(ImGuiMouseButton_Right) && !overOverlay)
        {
            events.m_ContextMenu = true;
            events.m_ClickWorld = mouseWorld;
            events.m_ContextNode = canvasState.m_HoverNode;
            if (canvasState.m_HoverNode != NONE && !canvasState.m_NodeSelected[canvasState.m_HoverNode])
            {
                SetSelection(canvasState, canvasState.m_HoverNode);
                events.m_SelectionChanged = true;
            }
        }
    }

    // --- drag update and release ------------------------------------------------------------------------------
    const bool leftDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    switch (canvasState.m_Mode)
    {
        case DragMode::PAN:
            canvasState.m_View.m_Pan =
                canvasState.m_View.m_Pan - FromIm(io.MouseDelta) * (1.0f / canvasState.m_View.m_Zoom);
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Middle) && !leftDown)
            {
                canvasState.m_Mode = DragMode::NONE;
            }
            break;
        case DragMode::MOVE:
        {
            Vec2 delta = (mouseScreen - canvasState.m_DragStart) * (1.0f / canvasState.m_View.m_Zoom);
            if (std::fabs(delta.x) * canvasState.m_View.m_Zoom > CLICK_THRESHOLD_PIXELS ||
                std::fabs(delta.y) * canvasState.m_View.m_Zoom > CLICK_THRESHOLD_PIXELS)
            {
                canvasState.m_Dragged = true;
            }
            if (canvasState.m_Dragged)
            {
                if (io.KeyCtrl)
                {
                    delta = { std::round(delta.x / SNAP_STEP) * SNAP_STEP,
                              std::round(delta.y / SNAP_STEP) * SNAP_STEP };
                }
                canvasState.m_DragDelta = delta;
            }
            if (!leftDown)
            {
                if (canvasState.m_Dragged)
                {
                    for (u32 i = 0; i < canvasState.m_NodeSelected.size(); ++i)
                    {
                        if (canvasState.m_NodeSelected[i])
                        {
                            events.m_MovedNodes.push_back(i);
                        }
                    }
                    for (u32 f = 0; f < canvasState.m_FrameSelected.size(); ++f)
                    {
                        if (canvasState.m_FrameSelected[f])
                        {
                            events.m_MovedFrames.push_back(f);
                        }
                    }
                    events.m_MoveDelta = canvasState.m_DragDelta;
                }
                else if (canvasState.m_PressNode != NONE && !io.KeyShift && !io.KeyCtrl)
                {
                    SetSelection
                    (
                        canvasState,
                        canvasState.m_PressNode
                    );  // a click on one of several selected nodes keeps just that node
                    events.m_SelectionChanged = true;
                }
                canvasState.m_Mode = DragMode::NONE;
                canvasState.m_DragDelta = {};
                canvasState.m_PressNode = NONE;
            }
            break;
        }
        case DragMode::BOX:
        {
            const Rect box = RectFromCorners
            (
                ScreenToWorld(canvasState.m_View, canvasState.m_Origin, canvasState.m_DragStart),
                mouseWorld
            );
            for (u32 i = 0; i < canvasState.m_NodeSelected.size(); ++i)
            {
                const u8 base = i < canvasState.m_BoxBaseNodes.size() ? canvasState.m_BoxBaseNodes[i] : u8(0);
                canvasState.m_NodeSelected[i] = (base || RectsOverlap(box, canvasState.m_NodeLayout[i].m_Rect)) ? 1 : 0;
            }
            for (u32 f = 0; f < canvasState.m_FrameSelected.size(); ++f)
            {
                const u8 base = f < canvasState.m_BoxBaseFrames.size() ? canvasState.m_BoxBaseFrames[f] : u8(0);
                const Rect fr = MakeRect(graphView.m_Frames[f].m_Pos, graphView.m_Frames[f].m_Size);
                canvasState.m_FrameSelected[f] = (base || RectContainsRect(box, fr)) ? 1 : 0;
            }
            if (!leftDown)
            {
                events.m_SelectionChanged = true;
                canvasState.m_Mode = DragMode::NONE;
            }
            break;
        }
        case DragMode::LINK:
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (!leftDown)
            {
                u32 target = canvasState.m_HoverSocket;
                if (target == NONE && canvasState.m_HoverNode == NONE)
                {
                    FinishLink(canvasState, graphView, NONE, events);
                }
                else if (target != NONE)
                {
                    FinishLink(canvasState, graphView, target, events);
                }
                canvasState.m_Mode = DragMode::NONE;
                canvasState.m_LinkFromSocket = NONE;
                canvasState.m_DetachedLink = NONE;
            }
            break;
        case DragMode::MINIMAP:
        {
            const MinimapMap map = MakeMinimapMap
            (
                canvasState,
                overlays.m_Minimap,
                VisibleWorldRect(canvasState.m_View, canvasState.m_Size)
            );
            canvasState.m_View = CenterOn(canvasState.m_View, canvasState.m_Size, MinimapToWorld(map, mouseScreen));
            if (!leftDown)
            {
                canvasState.m_Mode = DragMode::NONE;
            }
            break;
        }
        case DragMode::NONE:
        default:
            break;
    }

    // --- keys ---------------------------------------------------------------------------------------------------
    if (focused && !io.WantTextInput)
    {
        if (ImGui::IsKeyPressed(ImGuiKey_Home, false))
        {
            FitView(canvasState, graphView, false);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Period, false))
        {
            FitView(canvasState, graphView, true);
        }
        if (!io.KeyCtrl && !io.KeyAlt && !io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_A, false))
        {
            SelectAll(canvasState, graphView);
            events.m_SelectionChanged = true;
        }
        if (io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_A, false))
        {
            ClearSelection(canvasState);
            events.m_SelectionChanged = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_X, false))
        {
            events.m_DeleteRequested = true;
        }
        if (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_A, false))
        {
            events.m_AddRequested = true;
            events.m_ClickWorld = mouseWorld;
        }
        if (!io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_M, false))
        {
            events.m_BypassRequested = true;
        }
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_J, false))
        {
            events.m_FrameSelectionRequested = true;
        }
    }

    // --- draw -------------------------------------------------------------------------------------------------
    drawList->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);
    drawList->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y), Color(UiColor::CANVAS_BG));
    if (options.m_ShowGrid)
    {
        DrawGrid(painter);
    }
    DrawFrames(painter);
    DrawLinks(painter, canvasState);

    if (canvasState.m_Mode == DragMode::LINK && canvasState.m_LinkFromSocket != NONE)
    {
        painter.m_LinkType = static_cast<u32>(graphView.m_Sockets[canvasState.m_LinkFromSocket].m_Type);
        const NodeRow& fromNode = graphView.m_Nodes[canvasState.m_SocketNode[canvasState.m_LinkFromSocket]];
        painter.m_LinkFromOutput = (canvasState.m_LinkFromSocket - fromNode.m_FirstSocket) < fromNode.m_OutputCount;
    }
    {
        PROFILE_ZONE("ui.cards");
        u32 visibleNodes = 0;
        for (u32 i = 0; i < graphView.m_Nodes.size(); ++i)
        {
            if (!RectsOverlap(RectExpand(canvasState.m_NodeLayout[i].m_Rect, 12.0f), painter.m_Visible))
            {
                continue;
            }
            ++visibleNodes;
            if (graphView.m_Nodes[i].m_Flags & NODE_REROUTE)
            {
                DrawReroute(painter, i);
            }
            else
            {
                DrawCard(painter, i);
            }
        }
        canvasState.m_Stats.m_VisibleNodes = visibleNodes;
    }

    if (canvasState.m_Mode == DragMode::LINK && canvasState.m_LinkFromSocket != NONE)  // the live link
    {
        const Vec2 from = WorldToScreen
        (
            canvasState.m_View,
            canvasState.m_Origin,
            canvasState.m_SocketPos[canvasState.m_LinkFromSocket]
        );
        Vec2 to = mouseScreen;
        if (canvasState.m_HoverSocket != NONE && canvasState.m_HoverSocket != canvasState.m_LinkFromSocket)
        {
            to = WorldToScreen
            (
                canvasState.m_View,
                canvasState.m_Origin,
                canvasState.m_SocketPos[canvasState.m_HoverSocket]
            );
        }
        const Vec2 a = painter.m_LinkFromOutput ? from : to;
        const Vec2 b = painter.m_LinkFromOutput ? to : from;
        Bezier curve = LinkCurve(a, b);
        const f32 handle =
            std::clamp(std::fabs(b.x - a.x) * 0.5f, LINK_HANDLE_MIN * painter.m_Zoom, LINK_HANDLE_MAX * painter.m_Zoom);
        curve.p1 = { a.x + handle, a.y };
        curve.p2 = { b.x - handle, b.y };
        const u32 color = SocketColor(graphView.m_Sockets[canvasState.m_LinkFromSocket].m_Type);
        StrokeBezier(painter, curve, WithAlpha(PACKED_BLACK, 90), LINK_WIDTH * painter.m_Zoom + 3.0f);
        StrokeBezier(painter, curve, color, std::max(LINK_WIDTH * painter.m_Zoom, 1.5f) + 0.5f);
    }

    if (canvasState.m_Mode == DragMode::BOX)
    {
        const Rect box = RectFromCorners(canvasState.m_DragStart, mouseScreen);
        drawList->AddRectFilled(Im(box.min), Im(box.max), WithAlpha(Color(UiColor::ACCENT), 36), 2.0f);
        drawList->AddRect(Im(box.min), Im(box.max), WithAlpha(Color(UiColor::ACCENT), 200), 2.0f, 0, 1.0f);
    }

    if (graphView.m_Nodes.empty() && graphView.m_Frames.empty() && options.m_EmptyHint)
    {
        const ImVec2 ts = painter.m_Fonts->m_Ui->CalcTextSizeA(15.0f, FLT_MAX, 0.0f, options.m_EmptyHint);
        drawList->AddText
        (
            painter.m_Fonts->m_Ui,
            15.0f,
            ImVec2(origin.x + (size.x - ts.x) * 0.5f, origin.y + (size.y - ts.y) * 0.5f),
            Color(UiColor::TEXT_DIM),
            options.m_EmptyHint
        );
    }

    if (options.m_ShowOverlays)
    {
        DrawStatusPill(painter, canvasState);
        DrawOverlayButton(painter, overlays.m_ZoomIn, 0, overZoomIn);
        DrawOverlayButton(painter, overlays.m_ZoomOut, 1, overZoomOut);
        DrawOverlayButton(painter, overlays.m_Fit, 2, overFit);
    }
    if (options.m_ShowMinimap)
    {
        DrawMinimap(painter, canvasState, overlays, canvasState.m_Size);
    }
    drawList->PopClipRect();

    // Tooltips (drawn through ImGui windows, so after the clip rectangle is popped).
    if (hovered && canvasState.m_Mode == DragMode::NONE)
    {
        if (canvasState.m_HoverSocket != NONE)
        {
            const SocketRow& socket = graphView.m_Sockets[canvasState.m_HoverSocket];
            ImGui::BeginTooltip();
            ImGui::PushStyleColor(ImGuiCol_Text, SocketColor(socket.m_Type));
            ImGui::TextUnformatted(SocketTypeName(socket.m_Type));
            ImGui::PopStyleColor();
            ImGui::SameLine();
            ImGui::TextDisabled("%s", socket.m_Name);
            ImGui::TextDisabled
            (
                "%s",
                socket.m_Shape == SocketShape::CIRCLE   ? "uniform value"
                : socket.m_Shape == SocketShape::SQUARE ? "resource handle"
                                                        : "varying per pixel"
            );
            ImGui::EndTooltip();
        }
        else if (canvasState.m_HoverLink != NONE)
        {
            const LinkRow& link = graphView.m_Links[canvasState.m_HoverLink];
            ImGui::BeginTooltip();
            ImGui::Text
            (
                "%s -> %s",
                SocketTypeName(graphView.m_Sockets[link.m_FromSocket].m_Type),
                SocketTypeName(graphView.m_Sockets[link.m_ToSocket].m_Type)
            );
            ImGui::TextDisabled
            (
                "%s -> %s",
                graphView.m_Nodes[canvasState.m_SocketNode[link.m_FromSocket]].m_Title,
                graphView.m_Nodes[canvasState.m_SocketNode[link.m_ToSocket]].m_Title
            );
            ImGui::EndTooltip();
        }
    }
    canvasState.m_Stats.m_CpuMillis = static_cast<f32>(profile::NowMicros() - startMicros) * 0.001f;
}
}  // namespace ui
