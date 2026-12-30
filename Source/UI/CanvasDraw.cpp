// Source/UI/CanvasDraw.cpp
// DrawCanvas: one frame of the node canvas, and the drawing of its grid, frames, box select and tooltips.
//
// The other parts are in CanvasInput.cpp, CanvasCards.cpp, CanvasLinks.cpp, CanvasText.cpp and CanvasOverlay.cpp.
// They share CanvasParts.h.
//
// Draw order (layers, each one a section of DrawCanvasLayers):
//   - Background and grid; frame chrome; frame text; links; card chrome; card text; bypassed titles' strike-through lines.
//   - Then live link, selection box, hint, overlay buttons and minimap with their text.
//
// Text:
//   - MSDF text is queued (CanvasState::m_TextBatch) and drawn in one batch per layer (Painter::FlushText).
//   - So a layer's text is one begin callback, one draw and one end callback.
//   - That happens after the frames, after the cards, and after the overlays.
//   - A layer splits earlier only when a shape about to be drawn overlaps a shape whose text is still queued (RectOverlapGrid).
//   - So the order on screen stays exact.

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>

#include "imgui.h"

#include "Core/Assert.h"
#include "Profile/Profile.h"
#include "UI/Canvas.h"
#include "UI/CanvasGPUBuild.h"
#include "UI/CanvasParts.h"
#include "UI/RectOverlapGrid.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/WidgetTable.h"

namespace
{
	constexpr f32 GRID_MIN_SCREEN_SPACING = ui::CANVAS_GRID_MIN_SCREEN_SPACING;
	constexpr u32 GRID_MAJOR_INTERVAL = ui::CANVAS_GRID_MAJOR_INTERVAL;
	// More than a screen holds at GRID_MIN_SCREEN_SPACING; it ends the grid loops for any view.
	constexpr u32 MAX_GRID_DOTS_PER_AXIS = 1024;
	constexpr f32 PERCENT_PER_ZOOM = 100.0f;
	constexpr size_t MAX_TOOLTIP_BYTES = 128;
	constexpr f32 EMPTY_HINT_FONT_SIZE = 15.0f; // screen pixels at UI scale 1
	constexpr f32 FRAME_TITLE_FONT_SIZE = 16.0f;

	// How many of the positions start, start + spacing, ... lie up to `end`, at most MAX_GRID_DOTS_PER_AXIS.
	u32 GridDotCount(f32 start, f32 end, f32 spacing)
	{
		const f32 count = std::floor((end - start) / spacing) + 1.0f;

		return static_cast<u32>(std::clamp(count, 0.0f, static_cast<f32>(MAX_GRID_DOTS_PER_AXIS)));
	}

	// One column or row of grid dots: its screen position (snapped to a pixel centre) and whether it is a major line. A dot's position and
	// major test depend on its column and its row alone (the view is a scale and a shift), so they are made once per column and per row
	// instead of once per dot.
	struct GridLine
	{
		f32 m_Screen = 0.0f;
		bool m_IsMajor = false;
	};

	struct GridDotStyle
	{
		u32 m_MinorColor = 0;
		u32 m_MajorColor = 0;
		f32 m_MinorHalfSize = 0.9f;
		f32 m_MajorHalfSize = 1.3f;
	};

	bool IsGridMajor(f32 position, f32 spacing, i32 majorStep)
	{
		return static_cast<i32>(std::lround(position / spacing)) % majorStep == 0;
	}

	// One row of dots. The dots lie on pixel centres with a half size of 0.9 / 1.3 px, so AddRectFilled draws them anti-aliased
	// (a fringe around the rectangle: 8 vertices and 18 indices a dot), which PrimRect would not. Writing those triangles is
	// most of the cost of the grid (about 13 ns a dot); copying a recorded dot's triangles is slower.
	void WriteGridRow
	(
		ImDrawList& drawList,
		const GridLine& row,
		const GridLine* columns,
		u32 columnCount,
		const GridDotStyle& style
	)
	{
		for (u32 column = 0; column < columnCount; ++column)
		{
			const bool isMajor = row.m_IsMajor && columns[column].m_IsMajor;
			const f32 halfSize = isMajor ? style.m_MajorHalfSize : style.m_MinorHalfSize;
			const f32 x = columns[column].m_Screen;
			drawList.AddRectFilled
			(
				ImVec2(x - halfSize, row.m_Screen - halfSize),
				ImVec2(x + halfSize, row.m_Screen + halfSize),
				isMajor ? style.m_MajorColor : style.m_MinorColor
			);
		}
	}

	void DrawGrid(const ui::Painter& painter)
	{
		PROFILE_ZONE("ui.grid");

		if (painter.IsGPU())
		{
			if (painter.m_GpuScene->m_View.m_ShowsGrid != 0)
			{
				painter.AddGPUCommand(ui::CanvasGPUCommand{ .m_Type = ui::CanvasGPUCommandType::GRID });
			}

			return;
		}

		f32 spacing = ui::GRID_SPACING;
		u32 majorEvery = GRID_MAJOR_INTERVAL;

		while (spacing * painter.m_Zoom < painter.Px(GRID_MIN_SCREEN_SPACING))
		{
			spacing *= 2.0f;
			majorEvery = std::max(majorEvery / 2, 1u);
		}

		const ui::Rect& visible = painter.m_VisibleWorldRect;

		const bool isSpacingFinite = std::isfinite(spacing);
		const bool isMinXFinite = std::isfinite(visible.min.x);
		const bool isMinYFinite = std::isfinite(visible.min.y);
		const bool isMaxXFinite = std::isfinite(visible.max.x);
		const bool isMaxYFinite = std::isfinite(visible.max.y);

		if (!isSpacingFinite || !isMinXFinite || !isMinYFinite || !isMaxXFinite || !isMaxYFinite)
		{
			return;
		}

		const f32 startX = std::floor(visible.min.x / spacing) * spacing;
		const f32 startY = std::floor(visible.min.y / spacing) * spacing;
		// Counted loops: far from the origin a step can be too small to change an f32 position.
		const u32 columnCount = GridDotCount(startX, visible.max.x, spacing);
		const u32 rowCount = GridDotCount(startY, visible.max.y, spacing);
		GridDotStyle style;
		style.m_MinorColor = ui::ThemeColor(ui::ColorRole::CANVAS_DOT);
		style.m_MajorColor = ui::ThemeColor(ui::ColorRole::CANVAS_DOT_MAJOR);

		if ((style.m_MinorColor & IM_COL32_A_MASK) == 0 &&
			(style.m_MajorColor & IM_COL32_A_MASK) == 0)
		{
			return;
		}

		GridLine columns[MAX_GRID_DOTS_PER_AXIS];
		GridLine rows[MAX_GRID_DOTS_PER_AXIS];
		const i32 majorStep = static_cast<i32>(majorEvery);

		for (u32 column = 0; column < columnCount; ++column)
		{
			const f32 x = startX + static_cast<f32>(column) * spacing;
			columns[column].m_Screen = std::floor(painter.ToScreen({ .x = x, .y = startY }).x) + 0.5f;
			columns[column].m_IsMajor = IsGridMajor(x, spacing, majorStep);
		}

		for (u32 row = 0; row < rowCount; ++row)
		{
			const f32 y = startY + static_cast<f32>(row) * spacing;
			rows[row].m_Screen = std::floor(painter.ToScreen({ .x = startX, .y = y }).y) + 0.5f;
			rows[row].m_IsMajor = IsGridMajor(y, spacing, majorStep);
		}

		for (u32 row = 0; row < rowCount; ++row)
		{
			WriteGridRow(*painter.m_DrawList, rows[row], columns, columnCount, style);
		}
	}

	void DrawFrames(const ui::Painter& painter)
	{
		PROFILE_ZONE("ui.frames");
		const ui::CanvasState& canvasState = *painter.m_State;
		const ui::GraphView& graphView = *painter.m_Graph;

		for (u32 frameIndex = 0; frameIndex < graphView.m_Frames.size(); ++frameIndex)
		{
			const ui::FrameRow& frame = graphView.m_Frames[frameIndex];
			const ui::Rect worldRect = ui::ShownFrameRect(canvasState, frame, frameIndex);

			if (!ui::DoRectsOverlap(worldRect, painter.m_VisibleWorldRect))
			{
				continue;
			}

			const ImVec2 topLeft = painter.ToScreen(worldRect.min);
			const ImVec2 bottomRight = painter.ToScreen(worldRect.max);
			painter.BeginTextOccluder(topLeft, bottomRight);
			const u32 frameColor = ui::FrameColor(frame.m_NestingDepth);
			const f32 rounding = painter.ToScreenLength(10.0f);
			const bool isSelected = canvasState.m_IsFrameSelected[frameIndex];
			painter.m_DrawList->AddRectFilled(topLeft, bottomRight, ui::WithAlpha(frameColor, 30), rounding);

			const f32 headerHeight = painter.ToScreenLength(ui::FRAME_HEADER_HEIGHT);
			painter.m_DrawList->AddRectFilled
			(
				topLeft,
				ImVec2(bottomRight.x, topLeft.y + headerHeight),
				ui::WithAlpha(frameColor, 70),
				rounding,
				ImDrawFlags_RoundCornersTop
			);

			painter.m_DrawList->AddRect
			(
				topLeft,
				bottomRight,
				isSelected ? ui::ThemeColor(ui::ColorRole::SELECTION) : ui::WithAlpha(frameColor, 150),
				rounding,
				0,
				isSelected ? 2.0f : 1.0f
			);

			const ImVec4 clip(topLeft.x, topLeft.y, bottomRight.x - painter.ToScreenLength(8.0f), topLeft.y + headerHeight);

			painter.DrawClippedText
			(
				painter.m_Fonts->m_Bold,
				FRAME_TITLE_FONT_SIZE,
				ImVec2
				(
					topLeft.x + painter.ToScreenLength(12.0f),
					topLeft.y + headerHeight * 0.5f - ui::FontPixelSize(FRAME_TITLE_FONT_SIZE, painter.m_Zoom) * 0.5f
				),
				ui::MixColors(ui::ThemeColor(ui::ColorRole::TEXT), frameColor, 0.25f),
				frame.m_Title,
				clip,
				canvasState.m_HoveredFrame == frameIndex
			);

			painter.EndTextOwner(topLeft, ImVec2(bottomRight.x, topLeft.y + headerHeight));
		}

		painter.FlushText(); // frame titles stay under the links
	}

	const char* ValueFieldTooltip(ui::SocketType type)
	{
		switch (type)
		{
			case ui::SocketType::FLOAT:
			case ui::SocketType::INT:
			case ui::SocketType::VECTOR:
				return "Drag left or right to change (Shift: finer), double-click to type, right-click to reset.";
			case ui::SocketType::BOOL: return "Click to switch on or off; right-click to reset.";
			case ui::SocketType::COLOR: return "Click to pick a colour; right-click to reset.";
			default: return "Change this value in the Inspector; right-click to reset.";
		}
	}

	// Sizes the canvas, places its invisible button and reads whether it is hovered or focused.
	void BeginCanvasItem(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		frame.m_Origin = ImGui::GetCursorScreenPos();
		ImVec2 canvasSize = ImGui::GetContentRegionAvail();
		canvasSize.x = std::max(canvasSize.x, 64.0f);
		canvasSize.y = std::max(canvasSize.y, 64.0f);
		frame.m_Size = canvasSize;
		canvasState.m_ScreenOrigin = ui::FromImVec2(frame.m_Origin);
		canvasState.m_ScreenSize = ui::FromImVec2(canvasSize);

		ImGui::InvisibleButton
		(
			"##node_canvas",
			canvasSize,
			ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle
		);

		ui::RecordWidget(canvasState.m_Widgets, "CanvasDraw/InvisibleButton/##node_canvas");
		frame.m_Hovered = ImGui::IsItemHovered();
		// A right press closes an open popup; it must still reach the canvas.
		frame.m_IsHoveredBelowPopup = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup);

		frame.m_IsFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) || frame.m_Hovered;
	}

	// Drops stale drags, lays the cards out, refreshes the stats and applies a pending fit.
	void PrepareCanvasLayout(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;
		ui::CancelStaleDrag(canvasState, graphView);
		ui::ComputeLayout(canvasState, graphView);

		// A selection that no longer holds is forgotten, so that it cannot come back later.
		if (ui::SelectedLink(canvasState, graphView) == ui::INVALID_INDEX)
		{
			canvasState.m_LinkSelection = {};
		}

		canvasState.m_Stats.m_NodeCount = static_cast<u32>(graphView.m_Nodes.size());
		canvasState.m_Stats.m_LinkCount = static_cast<u32>(graphView.m_Links.size());

		if (canvasState.m_IsFitPending)
		{
			ui::FitView(canvasState, graphView, false);

			const bool hasNodes = !graphView.m_Nodes.empty();

			if (canvasState.m_View.m_Zoom < canvasState.m_InitialMinZoom && hasNodes)
			{
				canvasState.m_View.m_Zoom = canvasState.m_InitialMinZoom;
				canvasState.m_View =
					ui::CenterViewOn(canvasState.m_View, canvasState.m_ScreenSize, ui::RectCenter(canvasState.m_Bounds));
			}

			canvasState.m_IsFitPending = false;
		}
	}

	// What the painter keeps of the view. Again after the input of the frame, which can move or zoom it.
	void SetPainterView(ui::Painter& painter, const ui::CanvasFrame& frame)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		painter.m_Zoom = ui::PixelsPerWorldUnit(canvasState.m_View); // screen pixels per world unit
		painter.m_IsLowZoomLod = frame.m_Options.m_IsLowZoomLodEnabled && painter.m_Zoom < ui::CANVAS_LOD_LOW_ZOOM;
		painter.m_VisibleWorldRect = ui::VisibleWorldRect(canvasState.m_View, canvasState.m_ScreenSize);
	}

	// Fills the painter that every draw helper of this frame uses.
	void InitializePainter(ui::Painter& painter, const ui::CanvasFrame& frame, ImDrawList* drawList)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		painter.m_DrawList = drawList;
		painter.m_State = &frame.m_State;
		painter.m_Graph = &frame.m_Graph;
		painter.m_Fonts = frame.m_Options.m_Context
			? &ui::GetFonts(*frame.m_Options.m_Context)
			: &ui::GetFonts();

		painter.m_Origin = canvasState.m_ScreenOrigin;
		SetPainterView(painter, frame);
		painter.m_TimeSeconds = static_cast<f32>(ImGui::GetTime());
		painter.m_MousePosition = frame.m_Io.MousePos;

		if (frame.m_Options.m_Gpu.m_DrawCallback != nullptr)
		{
			painter.m_GpuScene = &frame.m_State.m_GpuScene;
			painter.m_GpuOptions = &frame.m_Options.m_Gpu;
		}
	}

	// Records the type and side of the dragged link so that cards can dim or glow their sockets.
	void BeginDraggedLinkHighlight(const ui::CanvasFrame& frame, ui::Painter& painter)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		if (canvasState.m_DragType == ui::DragType::LINK &&
			canvasState.m_LinkSourceSocket != ui::INVALID_INDEX)
		{
			CORE_ASSERT(canvasState.m_LinkSourceSocket < graphView.m_Sockets.size());
			painter.m_DraggedLinkType = ui::SocketTypeIDOf(graphView.m_Sockets[canvasState.m_LinkSourceSocket]);

			const ui::NodeRow& fromNode = graphView.m_Nodes[canvasState.m_SocketOwnerNodes[canvasState.m_LinkSourceSocket]];
			painter.m_IsLinkFromOutput = (canvasState.m_LinkSourceSocket - fromNode.m_FirstSocket) < fromNode.m_OutputCount;
		}
	}

	// The rubber-band rectangle of a box select.
	void DrawSelectionBox(const ui::CanvasFrame& frame, const ui::Painter& painter)
	{
		const ui::CanvasState& canvasState = frame.m_State;

		if (canvasState.m_DragType != ui::DragType::BOX_SELECT)
		{
			return;
		}

		const core::Vec2 start =
			ui::WorldToScreen(canvasState.m_View, canvasState.m_ScreenOrigin, canvasState.m_DragStartWorld);

		const ui::Rect box = ui::MakeRectFromCorners(start, frame.m_MouseScreen);
		painter.m_DrawList->AddRectFilled
		(
			ui::ToImVec2(box.min),
			ui::ToImVec2(box.max),
			ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT), 36),
			2.0f
		);

		painter.m_DrawList->AddRect
		(
			ui::ToImVec2(box.min),
			ui::ToImVec2(box.max),
			ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT), 200),
			2.0f,
			0,
			1.0f
		);
	}

	// The hint text centred on an empty canvas.
	void DrawEmptyHint(const ui::CanvasFrame& frame, const ui::Painter& painter)
	{
		const ui::CanvasOptions& options = frame.m_Options;

		const bool areNodesEmpty = frame.m_Graph.m_Nodes.empty();
		const bool areFramesEmpty = frame.m_Graph.m_Frames.empty();

		if (areNodesEmpty && areFramesEmpty && options.m_EmptyHint)
		{
			const f32 fontSize = painter.Px(EMPTY_HINT_FONT_SIZE);
			const ImVec2 ts = painter.m_Fonts->m_Regular->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, options.m_EmptyHint);

			painter.m_DrawList->AddText
			(
				painter.m_Fonts->m_Regular,
				fontSize,
				ImVec2(frame.m_Origin.x + (frame.m_Size.x - ts.x) * 0.5f, frame.m_Origin.y + (frame.m_Size.y - ts.y) * 0.5f),
				ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
				options.m_EmptyHint
			);
		}
	}

	// Draws the canvas inside its clip rectangle: grid, frames, links, cards, live link, overlays.
	void DrawCanvasLayers(const ui::CanvasFrame& frame, ui::Painter& painter)
	{
		ImDrawList* drawList = painter.m_DrawList;
		const ImVec2 origin = frame.m_Origin;
		const ImVec2 canvasSize = frame.m_Size;
		// --- draw -------------------------------------------------------------------------------------------------
		drawList->PushClipRect(origin, ImVec2(origin.x + canvasSize.x, origin.y + canvasSize.y), true);

		drawList->AddRectFilled
		(
			origin,
			ImVec2(origin.x + canvasSize.x, origin.y + canvasSize.y),
			ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND)
		);

		ui::RectOverlapGrid gpuOwners;
		// once for both paths: the GPU build input and the cards below read it
		BeginDraggedLinkHighlight(frame, painter);

		if (painter.IsGPU())
		{
			ui::CanvasGPUBuildInput input;
			input.m_Origin = frame.m_State.m_ScreenOrigin;
			input.m_ScreenSize = frame.m_State.m_ScreenSize;
			input.m_IsLowZoom = painter.m_IsLowZoomLod;
			input.m_ShowsGrid = frame.m_Options.m_ShowGrid;
			input.m_DraggedLinkType = painter.m_DraggedLinkType;
			ui::BuildCanvasGPUScene(frame.m_State, frame.m_Graph, input);
			ui::InitializeRectOverlapGrid
			(
				gpuOwners,
				ui::Rect
				{
					.min = ui::FromImVec2(origin),
					.max = core::Vec2{ .x = origin.x + canvasSize.x, .y = origin.y + canvasSize.y },
				}
			);

			painter.m_GpuOwners = &gpuOwners;
		}

		if (frame.m_Options.m_ShowGrid)
		{
			DrawGrid(painter);
		}

		// Batched MSDF text: the queue lives in the canvas state (its memory is kept), the overlap grid on the stack.
		ui::RectOverlapGrid queuedTextOwners;
		const ui::Fonts& fonts = *painter.m_Fonts;

		if (fonts.m_MSDFRegular != nullptr || fonts.m_MSDFBold != nullptr || fonts.m_MSDFMonospace != nullptr)
		{
			ui::InitializeRectOverlapGrid
			(
				queuedTextOwners,
				ui::Rect
				{
					.min = ui::FromImVec2(origin),
					.max = core::Vec2{ .x = origin.x + canvasSize.x, .y = origin.y + canvasSize.y },
				}
			);

			painter.m_TextBatch = &frame.m_State.m_TextBatch;
			painter.m_QueuedTextOwners = &queuedTextOwners;
			painter.m_PendingStrikes = &frame.m_State.m_StrikeLines;
			frame.m_State.m_StrikeLines.clear();
		}

		DrawFrames(painter);
		ui::DrawLinks(painter, frame.m_State);
		ui::DrawNodeCards(frame, painter);
		ui::DrawLiveLink(frame, painter);
		DrawSelectionBox(frame, painter);
		DrawEmptyHint(frame, painter);

		if (frame.m_Options.m_ShowOverlays)
		{
			ui::DrawOverlayButtons(frame, painter);
		}

		if (frame.m_Options.m_ShowMinimap)
		{
			ui::DrawMinimap(painter, frame.m_State, frame.m_Overlays, frame.m_State.m_ScreenSize);
			ui::RecordWidgetRect(frame.m_State.m_Widgets, frame.m_Overlays.m_Minimap, true, "CanvasDraw/Overlay/Minimap");
		}

		painter.FlushText(); // anything queued by the overlays
		painter.m_TextBatch = nullptr;
		painter.m_QueuedTextOwners = nullptr;
		painter.m_PendingStrikes = nullptr;
		drawList->PopClipRect();
	}

	// What a socket's shape stands for in a material graph.
	const char* ValueShapeName(ui::SocketShape shape)
	{
		switch (shape)
		{
			case ui::SocketShape::CIRCLE: return "uniform value";
			case ui::SocketShape::SQUARE: return "resource handle";
			default: return "varying per pixel";
		}
	}

	// What it stands for in a frame graph (CanvasOptions::m_AreSocketsResources).
	const char* ResourceShapeName(ui::SocketShape shape)
	{
		switch (shape)
		{
			case ui::SocketShape::CIRCLE: return "buffer";
			case ui::SocketShape::SQUARE: return "color texture";
			default: return "depth texture";
		}
	}

	// The tooltip of a hovered socket in a frame graph: the texture or buffer behind it.
	void ShowResourceTooltip(const ui::SocketRow& socket)
	{
		ImGui::BeginTooltip();
		ImGui::PushStyleColor(ImGuiCol_Text, ui::SocketColor(socket.m_Type));
		ImGui::TextUnformatted(socket.m_Name);
		ImGui::PopStyleColor();
		ImGui::TextDisabled("%s", ResourceShapeName(socket.m_Shape));
		ImGui::EndTooltip();
	}

	// The tooltip of a hovered socket: its type, name, shape (uniform, resource or varying) and how to unlink it.
	void ShowSocketTooltip(const ui::CanvasState& canvasState, const ui::GraphView& graphView, bool isReadOnly)
	{
		CORE_ASSERT(canvasState.m_HoveredSocket < graphView.m_Sockets.size());
		const ui::SocketRow& socket = graphView.m_Sockets[canvasState.m_HoveredSocket];
		ImGui::BeginTooltip();
		ImGui::PushStyleColor(ImGuiCol_Text, ui::SocketColor(socket.m_Type));
		ImGui::TextUnformatted(ui::SocketTypeName(socket.m_Type));
		ImGui::PopStyleColor();
		ImGui::SameLine();
		ImGui::TextDisabled("%s", socket.m_Name);
		ImGui::TextDisabled("%s", ValueShapeName(socket.m_Shape));

		if (!isReadOnly && canvasState.m_IsSocketLinked[canvasState.m_HoveredSocket])
		{
			ImGui::TextDisabled("Alt click removes its links.");
		}

		ImGui::EndTooltip();
	}

	// The tooltip of a hovered link: its socket types (its resource in a frame graph), the node titles and how to remove it.
	void ShowLinkTooltip(const ui::CanvasState& canvasState, const ui::GraphView& graphView, const ui::CanvasOptions& options)
	{
		CORE_ASSERT(canvasState.m_HoveredLink < graphView.m_Links.size());
		const ui::LinkRow& link = graphView.m_Links[canvasState.m_HoveredLink];
		const ui::SocketRow& from = graphView.m_Sockets[link.m_FromSocket];
		const ui::SocketRow& to = graphView.m_Sockets[link.m_ToSocket];
		ImGui::BeginTooltip();

		if (options.m_AreSocketsResources)
		{
			ImGui::Text("%s (%s)", from.m_Name, ResourceShapeName(from.m_Shape));
		}
		else
		{
			ImGui::Text("%s -> %s", ui::SocketTypeName(from.m_Type), ui::SocketTypeName(to.m_Type));
		}

		ImGui::TextDisabled
		(
			"%s -> %s",
			graphView.m_Nodes[canvasState.m_SocketOwnerNodes[link.m_FromSocket]].m_Title,
			graphView.m_Nodes[canvasState.m_SocketOwnerNodes[link.m_ToSocket]].m_Title
		);

		if (!options.m_IsReadOnly)
		{
			ImGui::TextDisabled("Click selects it; Delete or X then removes it. Alt click removes it at once.");
		}

		ImGui::EndTooltip();
	}

	// The tooltip of whatever the idle cursor is over, in priority order.
	void ShowCanvasTooltip(const ui::CanvasFrame& frame, const ui::Painter& painter)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		if (painter.m_ClippedTextTooltip != nullptr && !frame.m_IsOverOverlay)
		{
			ImGui::SetTooltip("%s", painter.m_ClippedTextTooltip);
		}
		else if (frame.m_Options.m_AreSocketsResources && canvasState.m_HoveredSocket != ui::INVALID_INDEX)
		{
			ShowResourceTooltip(graphView.m_Sockets[canvasState.m_HoveredSocket]);
		}
		else if (canvasState.m_HoveredSocket != ui::INVALID_INDEX)
		{
			ShowSocketTooltip(canvasState, graphView, frame.m_Options.m_IsReadOnly);
		}
		else if (canvasState.m_HoveredValueSocket != ui::INVALID_INDEX)
		{
			const ui::SocketType type = graphView.m_Sockets[canvasState.m_HoveredValueSocket].m_Type;
			ImGui::SetTooltip("%s", ValueFieldTooltip(type));
		}
		else if (canvasState.m_HoveredLink != ui::INVALID_INDEX)
		{
			ShowLinkTooltip(canvasState, graphView, frame.m_Options);
		}
		else if (frame.m_IsOverZoomIn || frame.m_IsOverZoomOut)
		{
			// The step count and the range come from the constants the zoom uses, so the text cannot drift from them.
			char text[MAX_TOOLTIP_BYTES];
			std::snprintf
			(
				text,
				sizeof(text),
				"Zoom %s the centre by %d wheel steps (zoom range %d to %d percent).",
				frame.m_IsOverZoomIn ? "in on" : "out from",
				static_cast<int>(ui::ZOOM_BUTTON_STEPS),
				static_cast<int>(ui::MIN_ZOOM * PERCENT_PER_ZOOM + 0.5f),
				static_cast<int>(ui::MAX_ZOOM * PERCENT_PER_ZOOM + 0.5f)
			);

			ImGui::SetTooltip("%s", text);
		}
		else if (frame.m_IsOverFitButton)
		{
			ImGui::SetTooltip("Fit all: show every node and frame, at 100 percent zoom at most (Home).");
		}
		else if (frame.m_IsOverMinimap)
		{
			ImGui::SetTooltip("Map of the graph; the box is the visible part. Click or drag to move the view there.");
		}
	}

	// Tooltips (drawn through ImGui windows, so after the clip rectangle is popped) and the edit cursor.
	void ShowCanvasHints(const ui::CanvasFrame& frame, const ui::Painter& painter)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		const bool isIdleOverCanvas = frame.m_Hovered && canvasState.m_DragType == ui::DragType::NONE;

		// The cursor over a value field says it can be edited, with or without tooltips.
		if (isIdleOverCanvas &&
			canvasState.m_HoveredSocket == ui::INVALID_INDEX &&
			canvasState.m_HoveredValueSocket != ui::INVALID_INDEX)
		{
			const ui::SocketType type = frame.m_Graph.m_Sockets[canvasState.m_HoveredValueSocket].m_Type;

			if (ui::IsValueFieldEditable(type))
			{
				ImGui::SetMouseCursor(ui::IsNumberType(type) ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_Hand);
			}
		}

		const bool areTooltipsShown = ui::AreTooltipsShown();

		if (isIdleOverCanvas && areTooltipsShown)
		{
			ShowCanvasTooltip(frame, painter);
		}
	}
} // namespace

namespace ui
{
	void DrawCanvas(CanvasState& canvasState, const GraphView& graphView, const CanvasOptions& options, CanvasEvents& events)
	{
		PROFILE_ZONE("ui.canvas");
		const u64 startMicroseconds = profile::CurrentTimeMicroseconds();
		ClearCanvasEvents(events);
		// The UI scale of this frame (UI/Theme.h): every screen size, the text and the hit tests follow it.
		canvasState.m_View.m_PixelScale = options.m_Context ? UIScale(*options.m_Context) : UIScale();

		CanvasFrame frame(canvasState, graphView, options, events, ImGui::GetIO());
		ImDrawList* drawList = ImGui::GetWindowDrawList();

		BeginCanvasItem(frame);
		PrepareCanvasLayout(frame);
		ComputeOverlayHits(frame);
		ApplyWheelNavigation(frame);
		ComputePointerWorld(frame);

		Painter painter;
		InitializePainter(painter, frame, drawList);
		UpdateHover(frame, painter);
		UpdateDragCancel(frame);
		HandleMousePress(frame);
		HandlePressUnderPopup(frame);
		UpdateDrag(frame);
		HandleKeys(frame);

		// a drag, a button or a key may have moved it
		canvasState.m_View = ClampViewPan(canvasState.m_View);
		SetPainterView(painter, frame);

		const int firstDrawCommand = drawList->CmdBuffer.Size;
		DrawCanvasLayers(frame, painter);
		canvasState.m_Stats.m_DrawCommandCount = static_cast<u32>(std::max(drawList->CmdBuffer.Size - firstDrawCommand, 0));

		ShowCanvasHints(frame, painter);
		DrawValuePopup(canvasState, graphView, events);
		canvasState.m_Stats.m_CpuMilliseconds =
			static_cast<f32>(profile::CurrentTimeMicroseconds() - startMicroseconds) * 0.001f;
	}
} // namespace ui
