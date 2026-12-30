// Source/UI/CanvasLinks.cpp
// Drawing of the links and of the link that follows the cursor, and the test for the link under the cursor.

#include <algorithm>
#include <cmath>

#include "imgui.h"

#include "Core/Assert.h"
#include "Profile/Profile.h"
#include "UI/Canvas.h"
#include "UI/CanvasGPUBuild.h"
#include "UI/CanvasParts.h"
#include "UI/Theme.h"

namespace
{
	constexpr f32 LINK_WIDTH = ui::CANVAS_LINK_WIDTH;
	constexpr u32 LINK_HOVER_SEGMENTS = 20;
	constexpr u32 LINK_ALPHA = ui::CANVAS_LINK_ALPHA;
	// pixels an outline adds to the width of a marked link
	constexpr f32 SELECTED_LINK_OUTLINE_WIDTH = ui::CANVAS_SELECTED_LINK_OUTLINE_WIDTH;

	// Splits a cubic at t = 0.5 (de Casteljau) for the two-colour link gradient.
	void SplitBezier(const ui::Bezier& curve, ui::Bezier& left, ui::Bezier& right)
	{
		const auto midpoint = [](core::Vec2 a, core::Vec2 b)
		{
			return (a + b) * 0.5f;
		};

		const core::Vec2 p01 = midpoint(curve.p0, curve.p1);
		const core::Vec2 p12 = midpoint(curve.p1, curve.p2);
		const core::Vec2 p23 = midpoint(curve.p2, curve.p3);
		const core::Vec2 p012 = midpoint(p01, p12);
		const core::Vec2 p123 = midpoint(p12, p23);
		const core::Vec2 center = midpoint(p012, p123);
		left =
		{
			.p0 = curve.p0,
			.p1 = p01,
			.p2 = p012,
			.p3 = center,
		};

		right =
		{
			.p0 = center,
			.p1 = p123,
			.p2 = p23,
			.p3 = curve.p3,
		};
	}

	// segmentCount 0: Dear ImGui picks the tessellation from the curve's size.
	void StrokeBezier(const ui::Painter& painter, const ui::Bezier& c, u32 color, f32 width, u32 segmentCount = 0)
	{
		painter.m_DrawList->AddBezierCubic
		(
			ui::ToImVec2(c.p0),
			ui::ToImVec2(c.p1),
			ui::ToImVec2(c.p2),
			ui::ToImVec2(c.p3),
			color,
			width,
			static_cast<int>(segmentCount)
		);
	}

	// Bezier segments of a link: 0 lets Dear ImGui pick, a few at low zoom.
	u32 LinkSegmentCount(const ui::Painter& painter)
	{
		return painter.m_IsLowZoomLod ? ui::CANVAS_LOD_LINK_SEGMENTS : 0;
	}

	// The coloured line of a link: one colour, or two halves where the socket types differ (one colour at low zoom).
	void StrokeLinkBody(const ui::Painter& painter, const ui::Bezier& curve, u32 fromColor, u32 toColor, f32 width)
	{
		if (fromColor == toColor || painter.m_IsLowZoomLod)
		{
			StrokeBezier(painter, curve, fromColor, width, LinkSegmentCount(painter));

			return;
		}

		ui::Bezier left;
		ui::Bezier right;
		SplitBezier(curve, left, right);
		StrokeBezier(painter, left, fromColor, width);
		StrokeBezier(painter, right, toColor, width);
	}

	// The curve of a link from the screen position `from` of an output to `to` of an input. The handles scale with the zoom,
	// so the curve is built in screen space from screen endpoints, with MakeLinkCurve's shape and zoom-scaled handles.
	ui::Bezier MakeScreenLinkCurve(const ui::Painter& painter, core::Vec2 from, core::Vec2 to)
	{
		const f32 handleLength = std::clamp
		(
			std::fabs(to.x - from.x) * 0.5f,
			ui::MIN_LINK_HANDLE_LENGTH * painter.m_Zoom,
			ui::MAX_LINK_HANDLE_LENGTH * painter.m_Zoom
		);

		return ui::Bezier
		{
			.p0 = from,
			.p1 = { .x = from.x + handleLength, .y = from.y },
			.p2 = { .x = to.x - handleLength, .y = to.y },
			.p3 = to,
		};
	}

	ui::Bezier BuildScreenLinkCurve(const ui::Painter& painter, const ui::CanvasState& canvasState, const ui::LinkRow& link)
	{
		const core::Vec2 from =
			ui::WorldToScreen(canvasState.m_View, painter.m_Origin, canvasState.m_SocketPositions[link.m_FromSocket]);

		const core::Vec2 to =
			ui::WorldToScreen(canvasState.m_View, painter.m_Origin, canvasState.m_SocketPositions[link.m_ToSocket]);

		return MakeScreenLinkCurve(painter, from, to);
	}

	// Strokes one visible link: the outline or shadow first, then the body.
	void StrokeLink
	(
		const ui::Painter& painter,
		const ui::CanvasState& canvasState,
		const ui::Bezier& curve,
		u32 linkIndex,
		u32 selectedLink
	)
	{
		const ui::GraphView& graphView = *painter.m_Graph;
		const ui::LinkRow& link = graphView.m_Links[linkIndex];
		const ui::SocketType fromType = graphView.m_Sockets[link.m_FromSocket].m_Type;
		const ui::SocketType toType = graphView.m_Sockets[link.m_ToSocket].m_Type;
		// The selected link and the one a moved node is about to go into are outlined.
		const bool isOutlined = selectedLink == linkIndex || canvasState.m_InsertTarget.m_Link == linkIndex;
		const bool hot = isOutlined || canvasState.m_HoveredLink == linkIndex;
		const u32 fromNode = canvasState.m_SocketOwnerNodes[link.m_FromSocket];
		const u32 toNode = canvasState.m_SocketOwnerNodes[link.m_ToSocket];
		const bool isHighlighted = canvasState.m_IsNodeSelected[fromNode] || canvasState.m_IsNodeSelected[toNode];
		const u32 alpha = hot || isHighlighted ? 255 : LINK_ALPHA;
		const f32 linkWidthScale = ui::LinkWidthScale(hot, isHighlighted);
		const f32 baseWidth =
			painter.m_IsLowZoomLod
				? painter.Px(ui::CANVAS_LOD_LINK_WIDTH)
				: std::max(LINK_WIDTH * painter.m_Zoom, 1.0f);

		const f32 width = baseWidth * linkWidthScale;
		const u32 segmentCount = LinkSegmentCount(painter);
		const u32 fromColor = ui::WithAlpha
		(
			hot ? ui::MixColors(ui::SocketColor(fromType), ui::PACKED_WHITE, 0.35f) : ui::SocketColor(fromType),
			alpha
		);

		if (isOutlined)
		{
			StrokeBezier
			(
				painter,
				curve,
				ui::ThemeColor(ui::ColorRole::SELECTION),
				width + painter.Px(SELECTED_LINK_OUTLINE_WIDTH),
				segmentCount
			);
		}
		else if ((isHighlighted || hot) && !painter.m_IsLowZoomLod)
		{
			StrokeBezier(painter, curve, ui::WithAlpha(ui::PACKED_BLACK, 80), width + 3.0f);
		}

		const u32 toColor = ui::WithAlpha(ui::SocketColor(toType), alpha);
		StrokeLinkBody(painter, curve, fromColor, fromType != toType ? toColor : fromColor, width);
	}

	// The world rectangle that holds the drawn curve of `link` and `margin` around it. A Bezier curve lies inside the hull of its
	// control points, and the handles are the ones the drawing uses (their length does not depend on the zoom in world units).
	ui::Rect LinkHoverBounds(const ui::CanvasState& canvasState, const ui::LinkRow& link, f32 margin)
	{
		const core::Vec2 from = canvasState.m_SocketPositions[link.m_FromSocket];
		const core::Vec2 to = canvasState.m_SocketPositions[link.m_ToSocket];
		const f32 handle = std::clamp(std::fabs(to.x - from.x) * 0.5f, ui::MIN_LINK_HANDLE_LENGTH, ui::MAX_LINK_HANDLE_LENGTH);

		const f32 left = std::min({ from.x, from.x + handle, to.x - handle, to.x });
		const f32 right = std::max({ from.x, from.x + handle, to.x - handle, to.x });

		return ui::ExpandRect
		(
			{
				.min = { .x = left, .y = std::min(from.y, to.y) },
				.max = { .x = right, .y = std::max(from.y, to.y) },
			},
			margin
		);
	}

	// Files the links that have both ends on cards in the link layer of the hit grid, once per BuildHitGrid. A graph the layer
	// cannot hold keeps the brute-force test.
	void BuildLinkHitLayer(ui::CanvasState& canvasState, const ui::GraphView& graphView)
	{
		ui::HitGrid& grid = canvasState.m_HitGrid;

		if (grid.m_WasLinkLayerTried)
		{
			return;
		}

		grid.m_WasLinkLayerTried = true;
		const u32 linkCount = static_cast<u32>(graphView.m_Links.size());

		if (!grid.m_Cards.m_IsReady || linkCount > ui::HIT_ID_INDEX_MASK)
		{
			return; // no grid was built for this frame
		}

		ui::HitLayerBuilder builder(grid, grid.m_Links);

		for (u32 l = 0; l < linkCount; ++l)
		{
			if (ui::HasOwnedEnds(canvasState, graphView.m_Links[l]))
			{
				builder.Count(LinkHoverBounds(canvasState, graphView.m_Links[l], grid.m_LinkMargin));
			}
		}

		if (!builder.Seal())
		{
			return;
		}

		for (u32 l = linkCount; l-- > 0;)
		{
			if (ui::HasOwnedEnds(canvasState, graphView.m_Links[l]))
			{
				builder.Place(l, LinkHoverBounds(canvasState, graphView.m_Links[l], grid.m_LinkMargin));
			}
		}

		builder.Finish();
	}

	// Distance from the cursor to link `l` when it is nearer than `bestDistance`: updates the best link. Links are offered in
	// ascending index, so an equal distance keeps the earlier link.
	void TestLinkHover(const ui::Painter& painter, const ui::CanvasState& canvasState, u32 l, u32& bestLink, f32& bestDistance)
	{
		const ui::LinkRow& link = painter.m_Graph->m_Links[l];

		if (!ui::HasOwnedEnds(canvasState, link))
		{
			return;
		}

		const core::Vec2 mousePosition = ui::FromImVec2(painter.m_MousePosition);
		const ui::Bezier curve = BuildScreenLinkCurve(painter, canvasState, link);

		if (!ui::ContainsPoint(ui::ExpandRect(ui::BezierBounds(curve), bestDistance), mousePosition))
		{
			return;
		}

		// At low zoom the link is drawn as a few straight segments, so it is hit-tested as the same polyline.
		const u32 hitSegments = painter.m_IsLowZoomLod ? LinkSegmentCount(painter) : LINK_HOVER_SEGMENTS;
		const f32 distance = ui::DistanceToBezier(curve, mousePosition, hitSegments);

		if (distance < bestDistance)
		{
			bestDistance = distance;
			bestLink = l;
		}
	}
} // namespace

namespace ui
{
	void DrawLinks(const Painter& painter, ui::CanvasState& canvasState)
	{
		PROFILE_ZONE("ui.links");
		const ui::GraphView& graphView = *painter.m_Graph;
		const ui::Rect screenRect = ui::ExpandRect
		(
			{
				.min = FromImVec2(ToImVec2(painter.m_Origin)),
				.max = painter.m_Origin + canvasState.m_ScreenSize,
			},
			40.0f
		);

		u32 visibleLinkCount = 0;
		const u32 selectedLink = ui::SelectedLink(canvasState, graphView);

		for (u32 linkIndex = 0; linkIndex < graphView.m_Links.size(); ++linkIndex)
		{
			const ui::LinkRow& link = graphView.m_Links[linkIndex];

			if (!ui::HasOwnedEnds(canvasState, link))
			{
				continue;
			}

			const ui::Bezier curve = BuildScreenLinkCurve(painter, canvasState, link);

			if (!ui::DoRectsOverlap(ui::BezierBounds(curve), screenRect))
			{
				continue;
			}

			++visibleLinkCount;

			if (!painter.IsGPU())
			{
				StrokeLink(painter, canvasState, curve, linkIndex, selectedLink);
			}
		}

		const bool isGpu = painter.IsGPU();
		const bool hasLinks = !graphView.m_Links.empty();

		if (isGpu && hasLinks)
		{
			painter.AddGPUCommand(ui::CanvasGPUCommand
			{
				.m_Type = ui::CanvasGPUCommandType::WIRES,
				.m_Count = static_cast<u32>(graphView.m_Links.size()),
			});
		}

		canvasState.m_Stats.m_VisibleLinkCount = visibleLinkCount;
	}

	u32 FindHoveredLink(const Painter& painter, ui::CanvasState& canvasState, core::Vec2 mouseWorld)
	{
		const ui::GraphView& graphView = *painter.m_Graph;
		u32 bestLink = ui::INVALID_INDEX;
		f32 bestDistance = painter.Px(LINK_HOVER_DISTANCE);
		BuildLinkHitLayer(canvasState, graphView);
		ui::HitCell cell;

		if (!ui::FindHitCell(canvasState.m_HitGrid, canvasState.m_HitGrid.m_Links, mouseWorld, cell))
		{
			for (u32 l = 0; l < graphView.m_Links.size(); ++l)
			{
				TestLinkHover(painter, canvasState, l, bestLink, bestDistance);
			}

			return bestLink;
		}

		// the cell holds every link whose curve can come within the hover distance of the cursor
		for (const u32* id = cell.m_Begin; id != cell.m_End; ++id)
		{
			TestLinkHover(painter, canvasState, *id, bestLink, bestDistance);
		}

		return bestLink;
	}

	void DrawLiveLink(const CanvasFrame& frame, const Painter& painter)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		if (!(canvasState.m_DragType == ui::DragType::LINK &&
			canvasState.m_LinkSourceSocket != ui::INVALID_INDEX
			)) // the live link
		{
			return;
		}

		CORE_ASSERT(canvasState.m_LinkSourceSocket < canvasState.m_SocketPositions.size());
		const core::Vec2 from = ui::WorldToScreen
		(
			canvasState.m_View,
			canvasState.m_ScreenOrigin,
			canvasState.m_SocketPositions[canvasState.m_LinkSourceSocket]
		);

		core::Vec2 to = frame.m_MouseScreen;

		if (canvasState.m_HoveredSocket != ui::INVALID_INDEX &&
			canvasState.m_HoveredSocket != canvasState.m_LinkSourceSocket)
		{
			to = ui::WorldToScreen
			(
				canvasState.m_View,
				canvasState.m_ScreenOrigin,
				canvasState.m_SocketPositions[canvasState.m_HoveredSocket]
			);
		}

		const core::Vec2 outputEnd = painter.m_IsLinkFromOutput ? from : to;
		const core::Vec2 inputEnd = painter.m_IsLinkFromOutput ? to : from;
		const ui::Bezier curve = MakeScreenLinkCurve(painter, outputEnd, inputEnd);
		const u32 color = ui::SocketColor(graphView.m_Sockets[canvasState.m_LinkSourceSocket].m_Type);

		StrokeBezier(painter, curve, ui::WithAlpha(ui::PACKED_BLACK, 90), LINK_WIDTH * painter.m_Zoom + 3.0f);

		StrokeBezier(painter, curve, color, std::max(LINK_WIDTH * painter.m_Zoom, 1.5f) + 0.5f);
	}

	u32 HitTestLink(CanvasState& state, const GraphView& graph, const CanvasOptions& options, core::Vec2 mouseScreen)
	{
		// only what the link test reads: the zoom and origin of the view, the mouse and the level of detail
		Painter painter;
		painter.m_State = &state;
		painter.m_Graph = &graph;
		painter.m_Origin = state.m_ScreenOrigin;
		painter.m_Zoom = PixelsPerWorldUnit(state.m_View);
		painter.m_IsLowZoomLod = options.m_IsLowZoomLodEnabled && painter.m_Zoom < CANVAS_LOD_LOW_ZOOM;
		painter.m_MousePosition = ToImVec2(mouseScreen);

		return FindHoveredLink(painter, state, ScreenToWorld(state.m_View, state.m_ScreenOrigin, mouseScreen));
	}
} // namespace ui
