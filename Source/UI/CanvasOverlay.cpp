// Source/UI/CanvasOverlay.cpp
// What lies over the graph in a corner of the canvas: the minimap with its drag, the zoom and fit buttons and the status pill.

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>

#include "imgui.h"

#include "Profile/Profile.h"
#include "UI/Canvas.h"
#include "UI/CanvasParts.h"
#include "UI/Theme.h"
#include "UI/WidgetTable.h"

namespace
{
	constexpr f32 MINIMAP_WIDTH = 210.0f;
	constexpr f32 MINIMAP_HEIGHT = 140.0f;
	constexpr f32 MINIMAP_ROUNDING = 8.0f;
	constexpr f32 MINIMAP_WORLD_PADDING = 30.0f; // world units around what the minimap shows
	constexpr f32 OVERLAY_MARGIN = 12.0f;
	constexpr f32 ZOOM_BUTTON_SIZE = 28.0f;
	constexpr f32 OVERLAY_BUTTON_ROUNDING = 7.0f; // pixels
	constexpr f32 OVERLAY_ICON_HALF_SIZE = 5.0f; // half the plus / minus sign, pixels
	constexpr f32 OVERLAY_ICON_THICKNESS = 1.6f;
	constexpr f32 FIT_BRACKET_HALF_SIZE = 6.0f; // the fit icon's corner brackets, pixels
	constexpr f32 FIT_BRACKET_LENGTH = 3.5f;
	// pixels between two zoom buttons; twice that to the minimap
	constexpr f32 ZOOM_BUTTON_GAP = 4.0f;
	constexpr f32 STATUS_FONT_SIZE = 12.0f; // pixels, at UI scale 1
	constexpr f32 STATUS_PADDING_X = 12.0f; // pixels around the status text
	constexpr f32 STATUS_PADDING_Y = 6.0f;
	constexpr f32 STATUS_ROUNDING = 10.0f;
	constexpr u32 MINIMAP_NODE_BUDGET = 1500;

	// Minimap mapping: world bounds (padded) to the minimap rectangle, aspect preserved.
	struct MinimapTransform
	{
		core::Vec2 m_Origin; // screen position of world bounds min
		f32 m_Scale = 1.0f;
		ui::Rect m_World;
	};

	MinimapTransform MakeMinimapTransform
	(
		const ui::CanvasState& canvasState,
		const ui::Rect& minimapRect,
		const ui::Rect& viewWorld
	)
	{
		MinimapTransform map;
		map.m_World = canvasState.m_DragType == ui::DragType::MINIMAP
			? canvasState.m_MinimapWorld
			: ui::MinimapShownWorld(canvasState, viewWorld);

		const core::Vec2 worldSize = ui::RectSize(map.m_World);
		const core::Vec2 minimapSize = ui::RectSize(minimapRect);
		map.m_Scale = std::min
		(
			(minimapSize.x - 12.0f) / std::max(worldSize.x, 1.0f),
			(minimapSize.y - 12.0f) / std::max(worldSize.y, 1.0f)
		);

		map.m_Origin =
		{
			.x = minimapRect.min.x + (minimapSize.x - worldSize.x * map.m_Scale) * 0.5f,
			.y = minimapRect.min.y + (minimapSize.y - worldSize.y * map.m_Scale) * 0.5f,
		};

		return map;
	}

	core::Vec2 MinimapToWorld(const MinimapTransform& map, core::Vec2 screen)
	{
		return map.m_World.min + (screen - map.m_Origin) * (1.0f / map.m_Scale);
	}

	core::Vec2 WorldToMinimap(const MinimapTransform& map, core::Vec2 world)
	{
		return map.m_Origin + (world - map.m_World.min) * map.m_Scale;
	}

	enum class OverlayButtonType : u8
	{
		ZOOM_IN,
		ZOOM_OUT,
		FIT,
	};

	// The four corner brackets of the fit button, around the centre `c`.
	void DrawFitBrackets(const ui::Painter& painter, ImVec2 c, u32 iconColor, f32 iconThickness)
	{
		const f32 bracketHalfSize = painter.Px(FIT_BRACKET_HALF_SIZE);
		const f32 bracketLength = painter.Px(FIT_BRACKET_LENGTH);
		const f32 signs[2] = { -1.0f, 1.0f };

		for (f32 signX : signs)
		{
			for (f32 signY : signs)
			{
				const ImVec2 corner(c.x + signX * bracketHalfSize, c.y + signY * bracketHalfSize);

				painter.m_DrawList
					->AddLine(corner, ImVec2(corner.x - signX * bracketLength, corner.y), iconColor, iconThickness);

				painter.m_DrawList
					->AddLine(corner, ImVec2(corner.x, corner.y - signY * bracketLength), iconColor, iconThickness);
			}
		}
	}

	void DrawOverlayButton(const ui::Painter& painter, const ui::Rect& rect, OverlayButtonType buttonType, bool isHovered)
	{
		const ImVec2 a = ui::ToImVec2(rect.min);
		const ImVec2 b = ui::ToImVec2(rect.max);
		painter.m_DrawList->AddRectFilled
		(
			a,
			b,
			isHovered
				? ui::ThemeColor(ui::ColorRole::BUTTON_HOVERED)
				: ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND),
			painter.Px(OVERLAY_BUTTON_ROUNDING)
		);

		painter.m_DrawList->AddRect(a, b, ui::ThemeColor(ui::ColorRole::BORDER), painter.Px(OVERLAY_BUTTON_ROUNDING));

		const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
		const u32 iconColor = ui::ThemeColor(ui::ColorRole::TEXT);
		const f32 iconHalfSize = painter.Px(OVERLAY_ICON_HALF_SIZE);
		const f32 iconThickness = painter.Px(OVERLAY_ICON_THICKNESS);

		if (buttonType == OverlayButtonType::ZOOM_IN ||
			buttonType == OverlayButtonType::ZOOM_OUT) // plus, minus
		{
			painter.m_DrawList
				->AddLine(ImVec2(c.x - iconHalfSize, c.y), ImVec2(c.x + iconHalfSize, c.y), iconColor, iconThickness);

			if (buttonType == OverlayButtonType::ZOOM_IN)
			{
				painter.m_DrawList
					->AddLine(ImVec2(c.x, c.y - iconHalfSize), ImVec2(c.x, c.y + iconHalfSize), iconColor, iconThickness);
			}
		}
		else // fit: four corner brackets
		{
			DrawFitBrackets(painter, c, iconColor, iconThickness);
		}
	}

	// The status pill ends before maxRightX (the zoom buttons): the hint goes first, then the text is clipped.
	void DrawStatusPill(const ui::Painter& painter, const ui::CanvasState& canvasState, f32 maxRightX)
	{
		const int zoomPercent = static_cast<int>(std::lround(canvasState.m_View.m_Zoom * 100.0f));
		const f32 fontPixelSize = painter.Px(STATUS_FONT_SIZE);
		const f32 paddingX = painter.Px(STATUS_PADDING_X);
		const f32 paddingY = painter.Px(STATUS_PADDING_Y);
		const f32 rounding = painter.Px(STATUS_ROUNDING);
		const f32 margin = painter.Px(OVERLAY_MARGIN);
		const f32 left = canvasState.m_ScreenOrigin.x + margin;
		const f32 availableTextWidth = maxRightX - margin - left - paddingX * 2.0f;

		if (availableTextWidth <= 0.0f)
		{
			return;
		}

		char counts[64];
		ui::FormatGraphCounts(counts, sizeof(counts), canvasState.m_Stats);
		char text[128];
		std::snprintf(text, sizeof(text), "%d%%   %s   |   right-drag pans", zoomPercent, counts);

		ImFont* const regularFont = painter.m_Fonts->m_Regular;
		ImVec2 textSize = regularFont->CalcTextSizeA(fontPixelSize, FLT_MAX, 0.0f, text);

		if (textSize.x > availableTextWidth)
		{
			std::snprintf(text, sizeof(text), "%d%%   %s", zoomPercent, counts);

			textSize = regularFont->CalcTextSizeA(fontPixelSize, FLT_MAX, 0.0f, text);
		}

		const f32 textWidth = std::min(textSize.x, availableTextWidth);
		const ImVec2 a(left, canvasState.m_ScreenOrigin.y + canvasState.m_ScreenSize.y - margin - textSize.y - paddingY * 2.0f);
		const ImVec2 b(a.x + textWidth + paddingX * 2.0f, a.y + textSize.y + paddingY * 2.0f);
		painter.m_DrawList->AddRectFilled(a, b, ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND), rounding);

		painter.m_DrawList->AddRect(a, b, ui::ThemeColor(ui::ColorRole::BORDER), rounding);

		// Clipped on the CPU: a pushed clip rect would add draw calls, also when the text fits.
		const ImVec4 textClip(a.x + paddingX, a.y, b.x - paddingX, b.y);
		painter.m_DrawList->AddText
		(
			painter.m_Fonts->m_Regular,
			fontPixelSize,
			ImVec2(a.x + paddingX, a.y + paddingY),
			ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
			text,
			nullptr,
			0.0f,
			&textClip
		);
	}
} // namespace

namespace ui
{
	OverlayRects ComputeOverlayRects(const ui::CanvasState& canvasState, const ui::CanvasOptions& options)
	{
		OverlayRects rects{};
		const core::Vec2 bottomRight = canvasState.m_ScreenOrigin + canvasState.m_ScreenSize;
		const ui::View& view = canvasState.m_View;
		const f32 margin = ScaledPixels(view, OVERLAY_MARGIN);
		const f32 minimapWidth = ScaledPixels(view, MINIMAP_WIDTH);
		const f32 minimapHeight = ScaledPixels(view, MINIMAP_HEIGHT);
		const f32 buttonSize = ScaledPixels(view, ZOOM_BUTTON_SIZE);
		const f32 buttonGap = ScaledPixels(view, ZOOM_BUTTON_GAP);

		if (options.m_ShowMinimap)
		{
			rects.m_Minimap = ui::MakeRect
			(
				{
					.x = bottomRight.x - margin - minimapWidth,
					.y = bottomRight.y - margin - minimapHeight,
				},
				{ .x = minimapWidth, .y = minimapHeight }
			);
		}
		else
		{
			rects.m_Minimap =
				ui::MakeRect({ .x = bottomRight.x - margin, .y = bottomRight.y - margin }, { .x = 0.0f, .y = 0.0f });
		}

		if (options.m_ShowOverlays)
		{
			const f32 x = rects.m_Minimap.min.x - buttonGap * 2.0f - buttonSize;
			const f32 bottom = bottomRight.y - margin;
			rects.m_FitButton = ui::MakeRect({ .x = x, .y = bottom - buttonSize }, { .x = buttonSize, .y = buttonSize });

			rects.m_ZoomOutButton =
				ui::MakeRect({ .x = x, .y = bottom - buttonSize * 2.0f - buttonGap }, { .x = buttonSize, .y = buttonSize });

			rects.m_ZoomInButton = ui::MakeRect
			(
				{ .x = x, .y = bottom - buttonSize * 3.0f - buttonGap * 2.0f },
				{ .x = buttonSize, .y = buttonSize }
			);
		}

		return rects;
	}

	ui::Rect MinimapShownWorld(const ui::CanvasState& canvasState, const ui::Rect& viewWorld)
	{
		return ui::ExpandRect(ui::RectUnion(canvasState.m_Bounds, viewWorld), MINIMAP_WORLD_PADDING);
	}

	void DrawMinimap
	(
		const Painter& painter,
		const ui::CanvasState& canvasState,
		const OverlayRects& overlays,
		core::Vec2 canvasSize
	)
	{
		PROFILE_ZONE("ui.minimap");
		const ui::GraphView& graphView = *painter.m_Graph;
		const ImVec2 a = ToImVec2(overlays.m_Minimap.min);
		const ImVec2 b = ToImVec2(overlays.m_Minimap.max);
		painter.m_DrawList
			->AddRectFilled(a, b, ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND), painter.Px(MINIMAP_ROUNDING));

		const ui::Rect viewWorld = ui::VisibleWorldRect(canvasState.m_View, canvasSize);
		const MinimapTransform map = MakeMinimapTransform(canvasState, overlays.m_Minimap, viewWorld);

		painter.m_DrawList->PushClipRect(a, b, true);

		for (u32 frameIndex = 0; frameIndex < graphView.m_Frames.size(); ++frameIndex)
		{
			const ui::FrameRow& frame = graphView.m_Frames[frameIndex];
			const ui::Rect worldRect = ShownFrameRect(canvasState, frame, frameIndex);
			const core::Vec2 frameMin = WorldToMinimap(map, worldRect.min);
			const core::Vec2 frameMax = WorldToMinimap(map, worldRect.max);
			painter.m_DrawList->AddRectFilled
			(
				ToImVec2(frameMin),
				ToImVec2(frameMax),
				ui::WithAlpha(ui::FrameColor(frame.m_NestingDepth), 45),
				2.0f
			);
		}

		const u32 nodeStride = graphView.m_Nodes.size() > MINIMAP_NODE_BUDGET
			? static_cast<u32>(graphView.m_Nodes.size() / MINIMAP_NODE_BUDGET) + 1
			: 1;

		for (u32 i = 0; i < graphView.m_Nodes.size(); i += nodeStride)
		{
			const ui::Rect& nodeRect = canvasState.m_NodeLayouts[i].m_Rect;
			const core::Vec2 nodeMin = WorldToMinimap(map, nodeRect.min);
			const core::Vec2 nodeMax = WorldToMinimap(map, nodeRect.max);
			painter.m_DrawList->AddRectFilled
			(
				ToImVec2(nodeMin),
				ImVec2(std::max(nodeMax.x, nodeMin.x + 2.0f), std::max(nodeMax.y, nodeMin.y + 2.0f)),
				ui::NodeCategoryColor(graphView.m_Nodes[i].m_Category),
				1.0f
			);
		}

		const core::Vec2 viewMin = WorldToMinimap(map, viewWorld.min);
		const core::Vec2 viewMax = WorldToMinimap(map, viewWorld.max);
		painter.m_DrawList->AddRectFilled
		(
			ToImVec2(viewMin),
			ToImVec2(viewMax),
			ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT), 26),
			2.0f
		);

		painter.m_DrawList->AddRect(ToImVec2(viewMin), ToImVec2(viewMax), ui::ThemeColor(ui::ColorRole::ACCENT), 2.0f, 0, 1.5f);

		painter.m_DrawList->PopClipRect();
		painter.m_DrawList->AddRect(a, b, ui::ThemeColor(ui::ColorRole::BORDER), painter.Px(MINIMAP_ROUNDING));
	}

	void UpdateMinimapDrag(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const OverlayRects& overlays = frame.m_Overlays;
		const core::Vec2 mouseScreen = frame.m_MouseScreen;
		const MinimapTransform map = MakeMinimapTransform
		(
			canvasState,
			overlays.m_Minimap,
			ui::VisibleWorldRect(canvasState.m_View, canvasState.m_ScreenSize)
		);

		if (ImGui::IsMousePosValid())
		{
			// A cursor outside the minimap stands for its nearest edge.
			const core::Vec2 cursor =
			{
				.x = std::clamp
				(
					mouseScreen.x,
					overlays.m_Minimap.min.x,
					overlays.m_Minimap.max.x
				),
				.y = std::clamp
				(
					mouseScreen.y,
					overlays.m_Minimap.min.y,
					overlays.m_Minimap.max.y
				),
			};

			canvasState.m_View = ui::CenterViewOn(canvasState.m_View, canvasState.m_ScreenSize, MinimapToWorld(map, cursor));
		}

		if (!frame.m_IsLeftButtonDown)
		{
			canvasState.m_DragType = ui::DragType::NONE;
		}
	}

	void DrawOverlayButtons(const CanvasFrame& frame, const Painter& painter)
	{
		const OverlayRects& overlays = frame.m_Overlays;
		DrawStatusPill(painter, frame.m_State, overlays.m_FitButton.min.x);
		DrawOverlayButton(painter, overlays.m_ZoomInButton, OverlayButtonType::ZOOM_IN, frame.m_IsOverZoomIn);

		DrawOverlayButton(painter, overlays.m_ZoomOutButton, OverlayButtonType::ZOOM_OUT, frame.m_IsOverZoomOut);

		DrawOverlayButton(painter, overlays.m_FitButton, OverlayButtonType::FIT, frame.m_IsOverFitButton);

		ui::WidgetTable* widgets = frame.m_State.m_Widgets;
		ui::RecordWidgetRect(widgets, overlays.m_ZoomInButton, true, "CanvasDraw/Overlay/Zoom in");
		ui::RecordWidgetRect(widgets, overlays.m_ZoomOutButton, true, "CanvasDraw/Overlay/Zoom out");
		ui::RecordWidgetRect(widgets, overlays.m_FitButton, true, "CanvasDraw/Overlay/Fit");
	}
} // namespace ui
