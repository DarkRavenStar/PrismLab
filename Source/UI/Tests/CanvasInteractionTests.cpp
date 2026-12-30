// Source/UI/Tests/CanvasInteractionTests.cpp
// The node canvas driven by mouse and key events, headless: one ImGui context, no window and no renderer backend. The
// cases check what DrawCanvas reports to the document while a drag is cancelled or the graph changes under it.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "doctest/doctest.h"
#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/Workspace.h"
#include "UI/Canvas.h"
#include "UI/Color.h"
#include "UI/MSDFCanvasText.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/ValueDrag.h"

namespace
{
	constexpr f32 DISPLAY_WIDTH = 1280.0f;
	constexpr f32 DISPLAY_HEIGHT = 720.0f;
	constexpr u32 WARM_UP_FRAMES = 3; // a new window sizes itself on its first frames
	constexpr f32 VIEW_MARGIN = 100.0f; // world units left of and above the graph
	constexpr f32 DRAG_PIXELS = 60.0f;
	constexpr f32 WHEEL_NOTCHES = 5.0f;
	constexpr f32 WORLD_TOLERANCE = 0.5f; // world units
	// from a card's corner to a point in its header
	constexpr ui::Vec2 HEADER_OFFSET = { .x = 40.0f, .y = 12.0f };
	constexpr int LEFT_BUTTON = 0;
	constexpr int RIGHT_BUTTON = 1;

	// The minimap sits in the bottom right corner of the canvas (CanvasOverlay.cpp).
	constexpr ui::Vec2 MINIMAP_SIZE = { .x = 210.0f, .y = 140.0f };
	constexpr f32 MINIMAP_MARGIN = 12.0f;
	constexpr f32 MINIMAP_CORNER_INSET = 10.0f;
	constexpr u32 HELD_FRAMES = 60;
	// Dear ImGui's frame time while a test sets none
	constexpr f32 TEST_FRAME_SECONDS = 1.0f / 60.0f;
	// Frames that end well before, and well after, the stay in an edge zone after which the view pans.
	constexpr u32 FRAMES_BEFORE_EDGE_PAN = static_cast<u32>(ui::EDGE_PAN_DELAY_SECONDS * 0.5f / TEST_FRAME_SECONDS);
	constexpr u32 FRAMES_PAST_EDGE_PAN_DELAY = static_cast<u32>(ui::EDGE_PAN_DELAY_SECONDS * 2.0f / TEST_FRAME_SECONDS);
	// an inset from a canvas edge that lies outside the canvas
	constexpr f32 BEYOND_EDGE = -DRAG_PIXELS;
	// the popup opens, appears and gives its text input the keyboard
	constexpr u32 POPUP_FRAMES = 3;
	constexpr f32 TYPED_VALUE = 9.0f;
	constexpr f32 NEAR_GRAPH_PAN = 5000.0f; // a few times the size of the graph and the view
	constexpr f32 LARGEST_PAN = 1.0e6f;

	constexpr u32 SOURCE_NODE = 0;
	constexpr u32 TARGET_NODE = 1;
	constexpr u32 LINKED_SOCKET = 1; // the input of TARGET_NODE fed by the one link
	constexpr u32 FREE_FLOAT_SOCKET = 2; // the input of TARGET_NODE without a link
	constexpr f32 FREE_FLOAT_START = 0.5f;
	constexpr f32 VALUE_TOLERANCE = 0.001f;
	// Distances from a canvas edge, both within ui::EDGE_PAN_ZONE.
	constexpr f32 DEEP_EDGE_INSET = 2.0f;
	constexpr f32 SHALLOW_EDGE_INSET = 24.0f;
	constexpr u32 FREE_NODE = 2; // added by AddFreeNode
	constexpr u32 FREE_NODE_OUTPUT = 3;
	constexpr u32 FREE_NODE_INPUT = 4;
	constexpr ui::Vec2 FREE_NODE_POSITION = { .x = 200.0f, .y = 300.0f };

	// Two cards and one link, drawn by a canvas in a full-display window. Like a document it applies reported values to
	// its rows and moves its revision.
	struct HeadlessCanvas
	{
		HeadlessCanvas()
		{
			m_ImGui = ImGui::CreateContext();
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.DisplaySize = ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT);
			u8* pixels = nullptr;
			int width = 0;
			int height = 0;
			// no renderer backend: the atlas is built here
			io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

			// the font pointers end with this ImGui context, not in the built-in one
			ui::SetCurrentContext(&m_Ui);

			m_Nodes.resize(2);
			m_Sockets.resize(3);
			m_Sockets[0] = { .m_Name = "Out", .m_Type = ui::SocketType::FLOAT };
			m_Sockets[1] = { .m_Name = "A", .m_Type = ui::SocketType::FLOAT };
			m_Sockets[FREE_FLOAT_SOCKET] =
			{
				.m_Name = "B",
				.m_Type = ui::SocketType::FLOAT,
				.m_Value = FREE_FLOAT_START,
			};

			m_Nodes[SOURCE_NODE] =
			{
				.m_Title = "Source",
				.m_Position = { .x = 0.0f, .y = 0.0f },
				.m_FirstSocket = 0,
				.m_OutputCount = 1,
			};

			m_Nodes[TARGET_NODE] =
			{
				.m_Title = "Target",
				.m_Position = { .x = 400.0f, .y = 0.0f },
				.m_FirstSocket = 1,
				.m_InputCount = 2,
			};

			m_Links.push_back({ .m_FromSocket = 0, .m_ToSocket = LINKED_SOCKET });

			m_Options.m_Context = &m_Ui;
			m_Options.m_ShowMinimap = false;
			m_Options.m_ShowOverlays = false;
			m_State.m_IsFitPending = false;
			m_State.m_View =
			{
				.m_Pan = { .x = -VIEW_MARGIN, .y = -VIEW_MARGIN },
				.m_Zoom = 1.0f,
			};

			for (u32 frame = 0; frame < WARM_UP_FRAMES; ++frame)
			{
				DrawFrame();
			}
		}

		~HeadlessCanvas()
		{
			ui::SetCurrentContext(nullptr);
			ImGui::DestroyContext(m_ImGui);
		}

		ui::GraphView View() const
		{
			ui::GraphView view;
			view.m_Nodes = m_Nodes;
			view.m_Sockets = m_Sockets;
			view.m_Links = m_Links;
			view.m_Frames = m_Frames;
			view.m_Revision = m_Revision;

			return view;
		}

		void DrawFrame()
		{
			ImGui::NewFrame();
			ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
			ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
			ImGui::Begin("Canvas", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);

			ui::DrawCanvas(m_State, View(), m_Options, m_Events);
			ImGui::End();
			ImGui::Render();

			m_MovedNodeCount += static_cast<u32>(m_Events.m_MovedNodes.size());

			if (!m_Events.m_MovedNodes.empty())
			{
				m_MoveDelta = m_Events.m_MoveDelta;
			}

			m_ContextMenuCount += m_Events.m_IsContextMenuRequested ? 1 : 0;

			if (m_Events.m_IsContextMenuRequested)
			{
				m_ContextMenuNode = m_Events.m_ContextMenuNode;
				m_ContextMenuSocket = m_Events.m_ContextMenuSocket;
				m_ContextMenuComponent = m_Events.m_ContextMenuComponent;
			}

			m_ChangedLinkCount +=
				static_cast<u32>(m_Events.m_AddedLinks.size() + m_Events.m_RemovedLinks.size() + m_Events.m_MovedLinks.size());

			m_EmptyDropCount += m_Events.m_WasLinkDroppedOnEmpty ? 1 : 0;
			m_DeleteRequestCount += m_Events.m_IsDeleteRequested ? 1 : 0;
			m_DeleteAndReconnectRequestCount += m_Events.m_IsDeleteAndReconnectRequested ? 1 : 0;
			m_AddNodeRequestCount += m_Events.m_IsAddNodeRequested ? 1 : 0;
			m_BypassRequestCount += m_Events.m_IsBypassRequested ? 1 : 0;
			m_FrameRequestCount += m_Events.m_IsFrameSelectionRequested ? 1 : 0;
			m_CopyRequestCount += m_Events.m_IsCopyRequested ? 1 : 0;
			m_CutRequestCount += m_Events.m_IsCutRequested ? 1 : 0;
			m_DuplicateRequestCount += m_Events.m_IsDuplicateRequested ? 1 : 0;

			if (m_Events.m_IsPasteRequested)
			{
				++m_PasteRequestCount;
				m_WasPasteOnCanvas = m_Events.m_IsPointerOnCanvas;
				m_PastePosition = m_Events.m_ClickWorldPosition;
			}

			m_RemovedLinks.insert(m_RemovedLinks.end(), m_Events.m_RemovedLinks.begin(), m_Events.m_RemovedLinks.end());

			if (m_Events.m_EditedValueSocket != ui::INVALID_INDEX)
			{
				ui::SetRowComponent
				(
					m_Sockets[m_Events.m_EditedValueSocket],
					m_Events.m_EditedValueComponent,
					m_Events.m_EditedValue
				);

				++m_Revision;
			}
		}

		void MoveMouse(ui::Vec2 screen)
		{
			ImGui::GetIO().AddMousePosEvent(screen.x, screen.y);
			DrawFrame();
		}

		void SetButton(int button, bool isDown)
		{
			ImGui::GetIO().AddMouseButtonEvent(button, isDown);
			DrawFrame();
		}

		void SetKey(ImGuiKey key, bool isDown)
		{
			ImGui::GetIO().AddKeyEvent(key, isDown);
			DrawFrame();
		}

		void TapKey(ImGuiKey key)
		{
			SetKey(key, true);
			SetKey(key, false);
		}

		// `key` tapped while the modifier `modifier` (ImGuiMod_*) is held.
		void TapChord(ImGuiKey modifier, ImGuiKey key)
		{
			SetKey(modifier, true);
			TapKey(key);
			SetKey(modifier, false);
		}

		ui::Vec2 ScreenPoint(ui::Vec2 world) const
		{
			return ui::WorldToScreen(m_State.m_View, m_State.m_ScreenOrigin, world);
		}

		ui::Vec2 HeaderPoint(u32 node) const
		{
			return ScreenPoint(m_Nodes[node].m_Position + HEADER_OFFSET);
		}

		ImGuiContext* m_ImGui = nullptr;
		ui::Context m_Ui;
		std::vector<ui::NodeRow> m_Nodes;
		std::vector<ui::SocketRow> m_Sockets;
		std::vector<ui::LinkRow> m_Links;
		std::vector<ui::FrameRow> m_Frames;
		u32 m_Revision = 0;
		ui::CanvasState m_State;
		ui::CanvasOptions m_Options;
		ui::CanvasEvents m_Events;
		u32 m_MovedNodeCount = 0; // over all frames
		ui::Vec2 m_MoveDelta; // of the last reported move
		u32 m_ContextMenuCount = 0;
		u32 m_ContextMenuNode = ui::INVALID_INDEX;
		u32 m_ContextMenuSocket = ui::INVALID_INDEX; // of the last request
		u32 m_ContextMenuComponent = 0;
		u32 m_ChangedLinkCount = 0; // links added, removed and moved
		u32 m_EmptyDropCount = 0;
		u32 m_DeleteRequestCount = 0; // Delete or X without a selected link
		u32 m_DeleteAndReconnectRequestCount = 0;
		u32 m_AddNodeRequestCount = 0;
		u32 m_BypassRequestCount = 0;
		u32 m_FrameRequestCount = 0; // frames asked for around the selection
		u32 m_CopyRequestCount = 0;
		u32 m_CutRequestCount = 0;
		u32 m_PasteRequestCount = 0;
		u32 m_DuplicateRequestCount = 0;
		bool m_WasPasteOnCanvas = false; // of the last paste request
		ui::Vec2 m_PastePosition; // of the last paste request
		std::vector<u32> m_RemovedLinks; // over all frames
	};

	// How far a DragFloat of one unit per pixel, wrapped as the editor wraps its widgets, moves for a drag of
	// DRAG_PIXELS to the right.
	f32 DragWidgetChange(bool isShiftDown)
	{
		HeadlessCanvas canvas; // for its ImGui context
		ImGuiIO& io = ImGui::GetIO();
		f32 value = 0.0f;
		ImVec2 center;
		const auto drawFrame = [&]()
		{
			ImGui::NewFrame();
			ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
			ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
			ImGui::Begin("Widget", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);

			const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
			ImGui::DragFloat("##value", &value, 1.0f);
			ui::EndValueDragWidget(dragInput);
			const ImVec2 minimum = ImGui::GetItemRectMin();
			const ImVec2 maximum = ImGui::GetItemRectMax();
			center = ImVec2((minimum.x + maximum.x) * 0.5f, (minimum.y + maximum.y) * 0.5f);
			ImGui::End();
			ImGui::Render();
		};

		for (u32 frame = 0; frame < WARM_UP_FRAMES; ++frame)
		{
			drawFrame();
		}

		io.AddKeyEvent(ImGuiMod_Shift, isShiftDown);
		drawFrame();
		io.AddMousePosEvent(center.x, center.y);
		drawFrame();
		io.AddMouseButtonEvent(LEFT_BUTTON, true);
		drawFrame();
		io.AddMousePosEvent(center.x + DRAG_PIXELS, center.y);
		drawFrame();
		io.AddMouseButtonEvent(LEFT_BUTTON, false);
		io.AddKeyEvent(ImGuiMod_Shift, false);
		drawFrame();

		return value;
	}

	// Presses the linked input of TARGET_NODE, which picks its link up, and leaves the button down.
	ui::Vec2 StartLinkPickUp(HeadlessCanvas& canvas)
	{
		const ui::Vec2 input = canvas.ScreenPoint(canvas.m_State.m_SocketPositions[LINKED_SOCKET]);
		canvas.MoveMouse(input);
		canvas.SetButton(LEFT_BUTTON, true);

		return input;
	}

	// Presses the header of SOURCE_NODE and drags it, leaving the button down.
	ui::Vec2 StartNodeDrag(HeadlessCanvas& canvas)
	{
		const ui::Vec2 start = canvas.HeaderPoint(SOURCE_NODE);
		const ui::Vec2 end = start + ui::Vec2{ .x = 0.0f, .y = DRAG_PIXELS };
		canvas.MoveMouse(start);
		canvas.SetButton(LEFT_BUTTON, true);
		canvas.MoveMouse(end);

		return end;
	}

	// Presses a point of the minimap near its bottom right corner, with the grid off: a runaway view must fail a
	// check, not hang the grid.
	ui::Vec2 StartMinimapDrag(HeadlessCanvas& canvas)
	{
		canvas.m_Options.m_ShowMinimap = true;
		canvas.m_Options.m_ShowGrid = false;
		canvas.DrawFrame();
		const ui::Vec2 corner = canvas.m_State.m_ScreenOrigin + canvas.m_State.m_ScreenSize -
			ui::Vec2
			{
				.x = MINIMAP_MARGIN + MINIMAP_CORNER_INSET,
				.y = MINIMAP_MARGIN + MINIMAP_CORNER_INSET,
			};

		canvas.MoveMouse(corner);
		canvas.SetButton(LEFT_BUTTON, true);

		return corner;
	}

	// The box of what the last frame drew in `color`; empty (minimum above maximum) when it drew nothing in it.
	ui::Rect DrawnBounds(u32 color)
	{
		constexpr f32 FAR_AWAY = std::numeric_limits<f32>::max();
		ui::Rect bounds =
		{
			.min = { .x = FAR_AWAY, .y = FAR_AWAY },
			.max = { .x = -FAR_AWAY, .y = -FAR_AWAY },
		};

		for (const ImDrawList* drawList : ImGui::GetDrawData()->CmdLists)
		{
			for (const ImDrawVert& vertex : drawList->VtxBuffer)
			{
				if (vertex.col != color)
				{
					continue;
				}

				bounds.min = { .x = std::min(bounds.min.x, vertex.pos.x), .y = std::min(bounds.min.y, vertex.pos.y) };
				bounds.max = { .x = std::max(bounds.max.x, vertex.pos.x), .y = std::max(bounds.max.y, vertex.pos.y) };
			}
		}

		return bounds;
	}

	// The screen point half way along the one link: its curve passes through the middle of its ends.
	ui::Vec2 LinkMiddle(const HeadlessCanvas& canvas)
	{
		const ui::Vec2 from = canvas.m_State.m_SocketPositions[canvas.m_Links[0].m_FromSocket];
		const ui::Vec2 to = canvas.m_State.m_SocketPositions[canvas.m_Links[0].m_ToSocket];

		return canvas.ScreenPoint((from + to) * 0.5f);
	}

	void ClickAt(HeadlessCanvas& canvas, ui::Vec2 screen)
	{
		canvas.MoveMouse(screen);
		canvas.SetButton(LEFT_BUTTON, true);
		canvas.SetButton(LEFT_BUTTON, false);
	}

	// Adds FREE_NODE: a third card below the two, with a float output, a float input and no link.
	void AddFreeNode(HeadlessCanvas& canvas)
	{
		canvas.m_Sockets.push_back({ .m_Name = "Out", .m_Type = ui::SocketType::FLOAT });
		canvas.m_Sockets.push_back({ .m_Name = "In", .m_Type = ui::SocketType::FLOAT });
		canvas.m_Nodes.push_back
		(
			{
				.m_Title = "Free",
				.m_Position = FREE_NODE_POSITION,
				.m_FirstSocket = FREE_NODE_OUTPUT,
				.m_OutputCount = 1,
				.m_InputCount = 1,
			}
		);

		canvas.DrawFrame();
	}

	// Drags FREE_NODE up until it covers the gap the link crosses, leaving the button down.
	void DragFreeNodeOntoTheLink(HeadlessCanvas& canvas)
	{
		const ui::Vec2 start = canvas.HeaderPoint(FREE_NODE);
		canvas.MoveMouse(start);
		canvas.SetButton(LEFT_BUTTON, true);
		canvas.MoveMouse(start - ui::Vec2{ .x = 0.0f, .y = FREE_NODE_POSITION.y });
	}

	// A screen point `inset` pixels inside the right edge of the canvas, half way down.
	ui::Vec2 RightEdgePoint(const HeadlessCanvas& canvas, f32 inset)
	{
		const ui::Vec2 origin = canvas.m_State.m_ScreenOrigin;
		const ui::Vec2 size = canvas.m_State.m_ScreenSize;

		return { .x = origin.x + size.x - inset, .y = origin.y + size.y * 0.5f };
	}

	// How far the view moves to the right during `frames` frames.
	f32 PanDuringFrames(HeadlessCanvas& canvas, u32 frames)
	{
		const f32 start = canvas.m_State.m_View.m_Pan.x;

		for (u32 frame = 0; frame < frames; ++frame)
		{
			canvas.DrawFrame();
		}

		return canvas.m_State.m_View.m_Pan.x - start;
	}

	// How far the view moves to the right while the cursor of a running drag rests at `screen`.
	f32 HeldPanDistance(HeadlessCanvas& canvas, ui::Vec2 screen)
	{
		canvas.MoveMouse(screen);

		return PanDuringFrames(canvas, HELD_FRAMES);
	}

	bool IsPanWithin(const HeadlessCanvas& canvas, f32 limit)
	{
		const ui::Vec2 pan = canvas.m_State.m_View.m_Pan;

		return std::isfinite(pan.x) && std::isfinite(pan.y) && std::fabs(pan.x) <= limit && std::fabs(pan.y) <= limit;
	}

	// Turns the free input of TARGET_NODE into a vector whose components all start at FREE_FLOAT_START.
	void MakeFreeSocketVector(HeadlessCanvas& canvas)
	{
		ui::SocketRow& socket = canvas.m_Sockets[FREE_FLOAT_SOCKET];
		socket.m_Type = ui::SocketType::VECTOR;
		socket.m_Vector = { FREE_FLOAT_START, FREE_FLOAT_START, FREE_FLOAT_START };
		++canvas.m_Revision;
		canvas.DrawFrame(); // the card grows by the rows of the new components
	}
} // namespace

TEST_CASE("UiEscapeCancelsANodeDrag")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);
	REQUIRE(canvas.m_State.m_DragType == ui::DragType::MOVE);

	canvas.TapKey(ImGuiKey_Escape);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_MovedNodeCount == 0);
	CHECK(canvas.m_State.m_NodeLayouts[SOURCE_NODE].m_Rect.min == canvas.m_Nodes[SOURCE_NODE].m_Position);
}

TEST_CASE("UiCtrlPutsTheDraggedFrameOnTheGridWithAnotherFrameSelected")
{
	constexpr f32 SNAP_STEP = ui::GRID_SPACING * 0.5f;
	HeadlessCanvas canvas;
	// each frame is the outermost one on one axis, so the corner of both together belongs to neither
	canvas.m_Frames.push_back
	(
		{
			.m_Title = "Low",
			.m_Position = { .x = 5.0f, .y = 403.0f },
			.m_Size = { .x = 150.0f, .y = 80.0f },
		}
	);

	canvas.m_Frames.push_back
	(
		{
			.m_Title = "Right",
			.m_Position = { .x = 304.0f, .y = 227.0f },
			.m_Size = { .x = 150.0f, .y = 80.0f },
		}
	);

	++canvas.m_Revision;
	canvas.DrawFrame();
	const ui::Vec2 dragged = canvas.m_Frames[1].m_Position;
	const ui::Vec2 start = canvas.ScreenPoint(dragged + HEADER_OFFSET);
	ClickAt(canvas, canvas.ScreenPoint(canvas.m_Frames[0].m_Position + HEADER_OFFSET));
	canvas.MoveMouse(start);
	canvas.SetKey(ImGuiMod_Ctrl, true);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(start + ui::Vec2{ .x = DRAG_PIXELS, .y = DRAG_PIXELS });
	canvas.SetButton(LEFT_BUTTON, false);
	REQUIRE(canvas.m_Events.m_MovedFrames.size() == 2);

	const ui::Vec2 target = dragged + canvas.m_Events.m_MoveDelta;
	CHECK(std::fabs(std::remainder(target.x, SNAP_STEP)) < VALUE_TOLERANCE);
	CHECK(std::fabs(std::remainder(target.y, SNAP_STEP)) < VALUE_TOLERANCE);
}

TEST_CASE("UiCtrlDuringADragPutsTheDraggedCardOnTheGrid")
{
	constexpr f32 SNAP_STEP = ui::GRID_SPACING * 0.5f;
	constexpr ui::Vec2 OFF_THE_GRID = { .x = 5.0f, .y = -3.0f };

	const auto isOnTheGrid = [](ui::Vec2 position)
	{
		const f32 restX = std::remainder(position.x, SNAP_STEP);
		const f32 restY = std::remainder(position.y, SNAP_STEP);

		return std::fabs(restX) < VALUE_TOLERANCE && std::fabs(restY) < VALUE_TOLERANCE;
	};

	{
		HeadlessCanvas canvas;
		ui::Vec2& position = canvas.m_Nodes[SOURCE_NODE].m_Position;
		position = position + OFF_THE_GRID;
		++canvas.m_Revision;
		canvas.DrawFrame();
		REQUIRE(!isOnTheGrid(position));
		StartNodeDrag(canvas);
		canvas.SetKey(ImGuiMod_Ctrl, true);
		canvas.SetButton(LEFT_BUTTON, false);
		REQUIRE(canvas.m_MovedNodeCount == 1);
		CHECK(isOnTheGrid(position + canvas.m_Events.m_MoveDelta));
		canvas.SetKey(ImGuiMod_Ctrl, false);
	}

	// a frame around nothing, dragged by its title
	HeadlessCanvas canvas;
	canvas.m_Frames.push_back
	(
		{
			.m_Title = "frame",
			.m_Position = ui::Vec2{ .x = 0.0f, .y = 400.0f } + OFF_THE_GRID,
			.m_Size = { .x = 200.0f, .y = 100.0f },
		}
	);

	++canvas.m_Revision;
	canvas.DrawFrame();
	const ui::Vec2 framePosition = canvas.m_Frames[0].m_Position;
	const ui::Vec2 start = canvas.ScreenPoint(framePosition + HEADER_OFFSET);
	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse({ .x = start.x + DRAG_PIXELS, .y = start.y });
	REQUIRE(canvas.m_State.m_DragType == ui::DragType::MOVE);
	canvas.SetKey(ImGuiMod_Ctrl, true);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(isOnTheGrid(framePosition + canvas.m_Events.m_MoveDelta));
}

TEST_CASE("UiSelectAllDuringANodeDragMovesOnlyTheDraggedNode")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);
	REQUIRE(canvas.m_State.m_DragType == ui::DragType::MOVE);

	canvas.TapKey(ImGuiKey_A);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_MovedNodeCount == 1);
}

TEST_CASE("UiARequestedCancelDropsANodeDrag")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);

	// as when a second finger lands: the release that follows must not drop the node
	ui::RequestDragCancel(canvas.m_State);

	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_MovedNodeCount == 0);
	CHECK(canvas.m_State.m_DragType == ui::DragType::NONE);

	for (i32 frame = 0; frame <= ui::DRAG_CANCEL_SETTLE_FRAMES; ++frame)
	{
		canvas.DrawFrame();
	}

	StartNodeDrag(canvas); // the request has ended: the next drag moves
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_MovedNodeCount == 1);
}

TEST_CASE("UiARequestedCancelKeepsAPickedUpLink")
{
	HeadlessCanvas canvas;
	StartLinkPickUp(canvas);
	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f }));

	ui::RequestDragCancel(canvas.m_State);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_ChangedLinkCount == 0);
	CHECK(canvas.m_EmptyDropCount == 0);
}

TEST_CASE("UiAPressStillQueuedAtARequestedCancelStartsNothing")
{
	HeadlessCanvas canvas;
	canvas.m_State.m_IsNodeSelected = { 0, 1 };
	// A touch press and its release queued together with the request, as when two fingers land at once.
	ImGuiIO& io = ImGui::GetIO();
	const ui::Vec2 press = canvas.HeaderPoint(SOURCE_NODE);
	io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
	io.AddMousePosEvent(press.x, press.y);
	io.AddMouseButtonEvent(LEFT_BUTTON, true);
	io.AddMouseButtonEvent(LEFT_BUTTON, false);
	ui::RequestDragCancel(canvas.m_State);

	for (i32 frame = 0; frame <= ui::DRAG_CANCEL_SETTLE_FRAMES; ++frame)
	{
		canvas.DrawFrame();
		CHECK(canvas.m_State.m_DragType == ui::DragType::NONE);
	}

	CHECK(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 0);
	CHECK(canvas.m_State.m_IsNodeSelected[TARGET_NODE] == 1);
}

TEST_CASE("UiRightClickCancelsANodeDragAndOpensNoMenu")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);

	canvas.SetButton(RIGHT_BUTTON, true);
	canvas.SetButton(LEFT_BUTTON, false);
	canvas.SetButton(RIGHT_BUTTON, false);
	CHECK(canvas.m_MovedNodeCount == 0);
	CHECK(canvas.m_ContextMenuCount == 0);
}

TEST_CASE("UiLongPressCancelsTheLeftDragAndOpensTheContextMenu")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.HeaderPoint(SOURCE_NODE));
	canvas.SetButton(LEFT_BUTTON, true);
	REQUIRE(canvas.m_State.m_DragType == ui::DragType::MOVE);

	ui::RequestDragCancel(canvas.m_State);
	ImGuiIO& io = ImGui::GetIO();
	io.AddMouseButtonEvent(LEFT_BUTTON, false);
	io.AddMouseButtonEvent(RIGHT_BUTTON, true);
	io.AddMouseButtonEvent(RIGHT_BUTTON, false);

	for (i32 frame = 0; frame <= ui::DRAG_CANCEL_SETTLE_FRAMES + 2; ++frame)
	{
		canvas.DrawFrame();
	}

	CHECK(canvas.m_MovedNodeCount == 0);
	CHECK(canvas.m_ContextMenuCount == 1);
	CHECK(canvas.m_ContextMenuNode == SOURCE_NODE);
}

// A long press forgives 12 pixels of a held finger (Editor/TouchGestures.h): within them nothing may be dragged, or the
// long press that follows takes the drag back.
TEST_CASE("UiAFingerWithinTheLongPressSlopDragsNothing")
{
	for (const f32 distance : { 8.0f, 24.0f })
	{
		HeadlessCanvas canvas;
		ImGuiIO& io = ImGui::GetIO();
		const ui::Vec2 press = canvas.HeaderPoint(SOURCE_NODE);
		io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
		canvas.MoveMouse(press);
		canvas.SetButton(LEFT_BUTTON, true);
		canvas.MoveMouse({ .x = press.x + distance, .y = press.y });
		canvas.DrawFrame();
		REQUIRE(io.MouseSource == ImGuiMouseSource_TouchScreen);
		canvas.SetButton(LEFT_BUTTON, false);
		canvas.DrawFrame();

		CAPTURE(distance);
		CHECK(canvas.m_MovedNodeCount == (distance > 12.0f ? 1u : 0u));
	}
}

TEST_CASE("UiEscapeDuringABoxSelectRestoresTheSelection")
{
	HeadlessCanvas canvas;
	canvas.m_State.m_IsNodeSelected = { 0, 1 };
	// From empty canvas above and left of SOURCE_NODE to inside it.
	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f }));
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(canvas.HeaderPoint(SOURCE_NODE));
	REQUIRE(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 1);

	canvas.TapKey(ImGuiKey_Escape);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 0);
	CHECK(canvas.m_State.m_IsNodeSelected[TARGET_NODE] == 1);
}

TEST_CASE("UiAGraphChangeEndsANodeDrag")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);

	++canvas.m_Revision; // such as an undo by key
	canvas.DrawFrame();
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_MovedNodeCount == 0);
}

TEST_CASE("UiTheFrameOfTheHomeKeyDrawsEveryCardOfTheNewView")
{
	HeadlessCanvas canvas;
	canvas.m_State.m_View.m_Zoom = ui::MAX_ZOOM;
	canvas.m_State.m_View.m_Pan.x -= VIEW_MARGIN; // the target card is outside on the right
	canvas.MoveMouse({ .x = DISPLAY_WIDTH * 0.5f, .y = DISPLAY_HEIGHT * 0.5f });
	REQUIRE(canvas.m_State.m_Stats.m_VisibleNodeCount == 1);
	canvas.SetKey(ImGuiKey_Home, true);
	CHECK(canvas.m_State.m_Stats.m_VisibleNodeCount == 2);
}

TEST_CASE("UiZoomingDuringANodeDragKeepsTheNodeUnderTheCursor")
{
	HeadlessCanvas canvas;
	const ui::Vec2 startWorld = canvas.m_Nodes[SOURCE_NODE].m_Position + HEADER_OFFSET;
	const ui::Vec2 end = StartNodeDrag(canvas);

	ImGui::GetIO().AddMouseWheelEvent(0.0f, -WHEEL_NOTCHES);
	canvas.DrawFrame();
	canvas.DrawFrame();
	REQUIRE(canvas.m_State.m_View.m_Zoom < 1.0f);
	const ui::Vec2 endWorld = ui::ScreenToWorld(canvas.m_State.m_View, canvas.m_State.m_ScreenOrigin, end);

	canvas.SetButton(LEFT_BUTTON, false);

	CHECK(std::fabs(canvas.m_MoveDelta.x - (endWorld.x - startWorld.x)) < WORLD_TOLERANCE);
	CHECK(std::fabs(canvas.m_MoveDelta.y - (endWorld.y - startWorld.y)) < WORLD_TOLERANCE);
}

TEST_CASE("UiATouchpadScrollPansBothAxesAndKeepsTheZoom")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f }));
	const ui::View before = canvas.m_State.m_View;

	canvas.m_State.m_DoesWheelPan = true;
	ImGui::GetIO().AddMouseWheelEvent(1.0f, 2.0f);
	canvas.DrawFrame();
	canvas.DrawFrame();

	CHECK(canvas.m_State.m_View.m_Zoom == before.m_Zoom);
	CHECK(canvas.m_State.m_View.m_Pan.x < before.m_Pan.x);
	CHECK(canvas.m_State.m_View.m_Pan.y < before.m_Pan.y);
}

TEST_CASE("UiMouseAndSpaceDragsPanWithoutOpeningTheContextMenu")
{
	HeadlessCanvas canvas;
	int button = ImGuiMouseButton_Middle;
	bool isSpaceHeld = false;
	SUBCASE("middle button")
	{
		button = ImGuiMouseButton_Middle;
	}
	SUBCASE("space and left button")
	{
		button = ImGuiMouseButton_Left;
		isSpaceHeld = true;
	}
	SUBCASE("right button")
	{
		button = ImGuiMouseButton_Right;
	}

	const ui::Vec2 start = canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f });
	canvas.MoveMouse(start);

	if (isSpaceHeld)
	{
		canvas.SetKey(ImGuiKey_Space, true);
	}

	const ui::View before = canvas.m_State.m_View;
	canvas.SetButton(button, true);
	canvas.MoveMouse(start + ui::Vec2{ .x = DRAG_PIXELS, .y = DRAG_PIXELS });
	canvas.SetButton(button, false);

	if (isSpaceHeld)
	{
		canvas.SetKey(ImGuiKey_Space, false);
	}

	CHECK(canvas.m_State.m_View.m_Zoom == before.m_Zoom);
	CHECK(std::fabs(canvas.m_State.m_View.m_Pan.x - (before.m_Pan.x - DRAG_PIXELS)) < WORLD_TOLERANCE);

	CHECK(std::fabs(canvas.m_State.m_View.m_Pan.y - (before.m_Pan.y - DRAG_PIXELS)) < WORLD_TOLERANCE);

	CHECK(canvas.m_State.m_DragType == ui::DragType::NONE);
	CHECK(canvas.m_ContextMenuCount == 0);
	CHECK(canvas.m_MovedNodeCount == 0);
}

TEST_CASE("UiRightClickOnEmptyCanvasOpensAContextMenuWithoutPanning")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f }));
	const ui::View before = canvas.m_State.m_View;
	canvas.SetButton(ImGuiMouseButton_Right, true);
	canvas.SetButton(ImGuiMouseButton_Right, false);

	CHECK(canvas.m_ContextMenuCount == 1);
	CHECK(canvas.m_State.m_View.m_Pan == before.m_Pan);
	CHECK(canvas.m_State.m_View.m_Zoom == before.m_Zoom);
}

TEST_CASE("UiMixedWheelGesturesPanAndZoomInOneFrame")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f }));
	const ui::View before = canvas.m_State.m_View;
	canvas.m_State.m_HasWheelFrameTotals = true;
	canvas.m_State.m_WheelPan = { .x = 1.0f, .y = 2.0f };
	canvas.m_State.m_WheelZoom = 1.0f;
	canvas.DrawFrame();
	CHECK(canvas.m_State.m_View.m_Zoom > before.m_Zoom);
	CHECK(canvas.m_State.m_View.m_Pan.x != before.m_Pan.x);
	CHECK(canvas.m_State.m_View.m_Pan.y != before.m_Pan.y);
}

TEST_CASE("UiZoomingDuringABoxSelectKeepsItsAnchor")
{
	HeadlessCanvas canvas;
	// From empty canvas above and left of SOURCE_NODE to far inside TARGET_NODE: the box covers both.
	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f }));
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(canvas.ScreenPoint({ .x = 600.0f, .y = 12.0f }));
	REQUIRE(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 1);

	// Zoomed in around the cursor, the screen point of the press now lies right of SOURCE_NODE; the world point the
	// box was started at does not move.
	ImGui::GetIO().AddMouseWheelEvent(0.0f, WHEEL_NOTCHES * 2.0f);
	canvas.DrawFrame();
	canvas.DrawFrame();
	REQUIRE(canvas.m_State.m_View.m_Zoom > 2.0f);
	CHECK(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 1);
	CHECK(canvas.m_State.m_IsNodeSelected[TARGET_NODE] == 1);
	canvas.SetButton(LEFT_BUTTON, false);
}

TEST_CASE("UiMakingANodeActiveKeepsItsDrag")
{
	HeadlessCanvas canvas;
	const ui::Vec2 start = canvas.HeaderPoint(SOURCE_NODE);
	canvas.m_State.m_IsNodeSelected = { 1, 0 };
	canvas.MoveMouse(start);
	canvas.SetKey(ImGuiMod_Ctrl, true);
	canvas.SetKey(ImGuiMod_Shift, true);
	canvas.SetButton(LEFT_BUTTON, true);
	++canvas.m_Revision; // the document applies the new active node
	canvas.DrawFrame();
	canvas.MoveMouse(start + ui::Vec2{ .x = 0.0f, .y = DRAG_PIXELS });
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_MovedNodeCount == 1);
}

TEST_CASE("UiMakingAnUnselectedNodeActiveDragsNothing")
{
	HeadlessCanvas canvas;
	const ui::Vec2 start = canvas.HeaderPoint(SOURCE_NODE);
	canvas.m_State.m_IsNodeSelected = { 0, 1 };
	canvas.MoveMouse(start);
	canvas.SetKey(ImGuiMod_Ctrl, true);
	canvas.SetKey(ImGuiMod_Shift, true);
	canvas.SetButton(LEFT_BUTTON, true);
	CHECK(canvas.m_State.m_ActiveNode == SOURCE_NODE);
	canvas.MoveMouse(start + ui::Vec2{ .x = 0.0f, .y = DRAG_PIXELS });
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_MovedNodeCount == 0);
	CHECK(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 0);
	CHECK(canvas.m_State.m_IsNodeSelected[TARGET_NODE] == 1);
}

TEST_CASE("UiEscapeDuringAValueDragReportsTheStartValue")
{
	HeadlessCanvas canvas;
	const ui::Vec2 start = canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)));

	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(start + ui::Vec2{ .x = DRAG_PIXELS, .y = 0.0f });
	REQUIRE(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value != FREE_FLOAT_START);

	canvas.TapKey(ImGuiKey_Escape);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value == FREE_FLOAT_START);
}

TEST_CASE("UiATapThatRollsOnACardValueChangesNothingAtAPhonesScale")
{
	constexpr f32 PHONE_SCALE = 3.0f;
	constexpr f32 ROLL_PIXELS = 8.0f; // under 3 pixels at UI scale 1
	constexpr u32 DOUBLE_CLICK_FRAMES = 60; // one second, longer than the time between the clicks of a double click
	HeadlessCanvas canvas;
	ui::ApplyScaledStyle(canvas.m_Ui, ImGui::GetStyle(), PHONE_SCALE);
	canvas.m_State.m_View.m_Zoom = 0.5f; // the card stays in the window

	for (u32 frame = 0; frame < WARM_UP_FRAMES; ++frame)
	{
		canvas.DrawFrame();
	}

	const ui::Vec2 start = canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)));
	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(start + ui::Vec2{ .x = ROLL_PIXELS, .y = 0.0f });
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value == FREE_FLOAT_START);

	// a second press at once would be a double click
	for (u32 frame = 0; frame < DOUBLE_CLICK_FRAMES; ++frame)
	{
		canvas.DrawFrame();
	}

	// a real drag still changes it
	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(start + ui::Vec2{ .x = DRAG_PIXELS, .y = 0.0f });
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value > FREE_FLOAT_START);
}

TEST_CASE("UiShiftMakesACardValueDragTenTimesFiner")
{
	HeadlessCanvas canvas;
	const ui::Vec2 start = canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)));

	canvas.SetKey(ImGuiMod_Shift, true);
	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(start + ui::Vec2{ .x = DRAG_PIXELS, .y = 0.0f });
	const f32 change = canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value - FREE_FLOAT_START;
	const f32 expected = DRAG_PIXELS * ui::FLOAT_VALUE_PER_PIXEL * ui::FINE_VALUE_DRAG_SCALE;
	CHECK(std::fabs(change - expected) < VALUE_TOLERANCE);

	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(std::fabs(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value - FREE_FLOAT_START) < VALUE_TOLERANCE);
}

TEST_CASE("UiACardValueDraggedBackEndsOnExactlyItsStart")
{
	HeadlessCanvas canvas;
	const ui::Vec2 start = canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)));

	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, true);

	for (const f32 offset : { 7.0f, 23.0f, DRAG_PIXELS, 11.0f, 0.0f })
	{
		canvas.MoveMouse(start + ui::Vec2{ .x = offset, .y = 0.0f });
	}

	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value == FREE_FLOAT_START);
}

// A number typed in another panel without Enter is applied by the press that leaves its field.
TEST_CASE("UiAPressOnACardValueSurvivesTheNumberItAppliesElsewhere")
{
	constexpr f32 NEW_VALUE = 5.0f;

	for (const bool isSameInput : { false, true })
	{
		CAPTURE(isSameInput);
		HeadlessCanvas canvas;
		const ui::Vec2 start = canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)));
		canvas.MoveMouse(start);
		canvas.SetButton(LEFT_BUTTON, true);
		const f32 before = isSameInput ? NEW_VALUE : FREE_FLOAT_START;
		canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value = before;
		++canvas.m_Revision;
		canvas.MoveMouse(start);
		canvas.MoveMouse(start + ui::Vec2{ .x = DRAG_PIXELS, .y = 0.0f });
		const f32 change = canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value - before;
		CHECK(std::fabs(change - DRAG_PIXELS * ui::FLOAT_VALUE_PER_PIXEL) < VALUE_TOLERANCE);
		canvas.SetButton(LEFT_BUTTON, false);
	}
}

TEST_CASE("UiTheValueDragSpeedFactorIsFinerWithShiftOnly")
{
	CHECK(ui::ValueDragSpeedFactor(false) == 1.0f);
	CHECK(ui::ValueDragSpeedFactor(true) == ui::FINE_VALUE_DRAG_SCALE);
}

TEST_CASE("UiShiftMakesALibraryDragWidgetTenTimesFiner")
{
	const f32 plain = DragWidgetChange(false);
	const f32 fine = DragWidgetChange(true);
	CHECK(std::fabs(plain - DRAG_PIXELS) < VALUE_TOLERANCE);
	CHECK(std::fabs(fine - DRAG_PIXELS * ui::FINE_VALUE_DRAG_SCALE) < VALUE_TOLERANCE);
}

TEST_CASE("UiAVectorComponentDragsOnItsOwnAndEscapeRestoresIt")
{
	HeadlessCanvas canvas;
	MakeFreeSocketVector(canvas);
	const ui::SocketRow& socket = canvas.m_Sockets[FREE_FLOAT_SOCKET];
	const ui::Vec2 start = canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET, 2)));

	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(start + ui::Vec2{ .x = DRAG_PIXELS, .y = 0.0f });
	REQUIRE(socket.m_Vector[2] > FREE_FLOAT_START);
	CHECK(socket.m_Vector[0] == FREE_FLOAT_START);
	CHECK(socket.m_Vector[1] == FREE_FLOAT_START);

	canvas.TapKey(ImGuiKey_Escape);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(socket.m_Vector[2] == FREE_FLOAT_START);
}

TEST_CASE("UiATypedValueGoesIntoTheVectorComponentThatWasDoubleClicked")
{
	HeadlessCanvas canvas;
	MakeFreeSocketVector(canvas);
	canvas.MoveMouse(canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET, 1))));

	for (u32 click = 0; click < 2; ++click) // a double click opens the typed input
	{
		canvas.SetButton(LEFT_BUTTON, true);
		canvas.SetButton(LEFT_BUTTON, false);
	}
	for (u32 frame = 0; frame < POPUP_FRAMES; ++frame)
	{
		canvas.DrawFrame();
	}

	REQUIRE(canvas.m_State.m_ValueEdit.m_Type == ui::ValueEditType::TEXT_INPUT);
	ImGui::GetIO().AddInputCharactersUTF8("9");
	canvas.DrawFrame();
	canvas.TapKey(ImGuiKey_Enter);
	canvas.DrawFrame();

	const ui::SocketRow& socket = canvas.m_Sockets[FREE_FLOAT_SOCKET];
	CHECK(socket.m_Vector[0] == FREE_FLOAT_START);
	CHECK(socket.m_Vector[1] == TYPED_VALUE);
	CHECK(socket.m_Vector[2] == FREE_FLOAT_START);
}

TEST_CASE("UiARightClickOnAVectorFieldNamesItsComponent")
{
	HeadlessCanvas canvas;
	MakeFreeSocketVector(canvas);
	canvas.MoveMouse(canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET, 1))));

	canvas.SetButton(RIGHT_BUTTON, true);
	canvas.SetButton(RIGHT_BUTTON, false);

	REQUIRE(canvas.m_ContextMenuCount == 1);
	CHECK(canvas.m_ContextMenuSocket == FREE_FLOAT_SOCKET);
	CHECK(canvas.m_ContextMenuComponent == 1);
}

TEST_CASE("UiAPickedUpLinkDroppedOnEmptyCanvasIsRemoved")
{
	HeadlessCanvas canvas;
	StartLinkPickUp(canvas);
	REQUIRE(canvas.m_State.m_DetachedLink == 0u);

	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f }));
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_ChangedLinkCount == 1);
	CHECK(canvas.m_EmptyDropCount == 0);
}

TEST_CASE("UiANewLinkDroppedOnEmptyCanvasAsksForANode")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint(canvas.m_State.m_SocketPositions[0]));
	canvas.SetButton(LEFT_BUTTON, true);

	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f }));
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_ChangedLinkCount == 0);
	CHECK(canvas.m_EmptyDropCount == 1);
}

TEST_CASE("UiAPickedUpLinkDroppedOnAnOverlayOrOutsideTheCanvasStays")
{
	HeadlessCanvas canvas;
	canvas.m_Options.m_ShowMinimap = true;
	canvas.DrawFrame();
	const ui::Vec2 canvasEnd = canvas.m_State.m_ScreenOrigin + canvas.m_State.m_ScreenSize;
	const ui::Vec2 onMinimap = canvasEnd -
		ui::Vec2
		{
			.x = MINIMAP_MARGIN + MINIMAP_CORNER_INSET,
			.y = MINIMAP_MARGIN + MINIMAP_CORNER_INSET,
		};

	const ui::Vec2 outside = canvasEnd + ui::Vec2{ .x = DRAG_PIXELS, .y = DRAG_PIXELS };

	for (const ui::Vec2 release : { onMinimap, outside })
	{
		StartLinkPickUp(canvas);
		REQUIRE(canvas.m_State.m_DetachedLink == 0u);

		canvas.MoveMouse(release);
		canvas.SetButton(LEFT_BUTTON, false);
		CHECK(canvas.m_State.m_DragType == ui::DragType::NONE);
		CHECK(canvas.m_ChangedLinkCount == 0);
		CHECK(canvas.m_EmptyDropCount == 0);
	}
}

TEST_CASE("UiAClickOnALinkedInputReportsNoLinkChange")
{
	HeadlessCanvas canvas;
	StartLinkPickUp(canvas);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_ChangedLinkCount == 0);
	CHECK(canvas.m_EmptyDropCount == 0);
}

TEST_CASE("UiAClickOnALinkSelectsOnlyThatLink")
{
	HeadlessCanvas canvas;
	canvas.m_State.m_IsNodeSelected = { 1, 0 };

	ClickAt(canvas, LinkMiddle(canvas));
	CHECK(ui::SelectedLink(canvas.m_State, canvas.View()) == 0u);
	CHECK(ui::SelectedNodeCount(canvas.m_State) == 0);
}

TEST_CASE("UiDeleteRemovesTheSelectedLinkOnly")
{
	HeadlessCanvas canvas;
	ClickAt(canvas, LinkMiddle(canvas));

	canvas.TapKey(ImGuiKey_Delete);
	REQUIRE(canvas.m_RemovedLinks.size() == 1);
	CHECK(canvas.m_RemovedLinks[0] == 0u);
	CHECK(canvas.m_DeleteRequestCount == 0);
}

// Both are link indices of the drawn graph: a removal applied first would make the move take the next link.
TEST_CASE("UiDeleteInTheFrameThatMovesALinkRemovesNothing")
{
	HeadlessCanvas canvas;
	ClickAt(canvas, LinkMiddle(canvas));
	StartLinkPickUp(canvas);
	canvas.MoveMouse(canvas.ScreenPoint(canvas.m_State.m_SocketPositions[FREE_FLOAT_SOCKET]));
	REQUIRE(ui::SelectedLink(canvas.m_State, canvas.View()) == 0u);

	// the key goes down and the button up between two frames
	ImGui::GetIO().AddKeyEvent(ImGuiKey_X, true);
	canvas.SetButton(LEFT_BUTTON, false);
	REQUIRE(canvas.m_Events.m_MovedLinks.size() == 1);
	CHECK(canvas.m_RemovedLinks.empty());
	CHECK(canvas.m_DeleteRequestCount == 0);
}

TEST_CASE("UiCtrlXAsksForACutAndDeletesNothing")
{
	HeadlessCanvas canvas;
	ClickAt(canvas, LinkMiddle(canvas));

	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_X);
	CHECK(canvas.m_CutRequestCount == 1);
	CHECK(canvas.m_RemovedLinks.empty());
	CHECK(canvas.m_DeleteRequestCount == 0);
}

TEST_CASE("UiXAloneDeletesAndAsksForNoCut")
{
	HeadlessCanvas canvas;
	ClickAt(canvas, canvas.HeaderPoint(SOURCE_NODE));

	canvas.TapKey(ImGuiKey_X);
	CHECK(canvas.m_DeleteRequestCount == 1);
	CHECK(canvas.m_CutRequestCount == 0);
}

// X is this canvas's other delete key: a panel that took Delete takes it too.
TEST_CASE("UiXLeavesTheSelectionWhenAnotherPanelTookTheDeleteKey")
{
	HeadlessCanvas canvas;
	ClickAt(canvas, canvas.HeaderPoint(SOURCE_NODE));
	canvas.m_Options.m_IsDeleteKeyTaken = true;

	canvas.TapKey(ImGuiKey_X);
	CHECK(canvas.m_DeleteRequestCount == 0);
}

TEST_CASE("UiDeleteAndXWithCtrlOrAltDeleteNothing")
{
	HeadlessCanvas canvas;
	ClickAt(canvas, canvas.HeaderPoint(SOURCE_NODE));

	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_Delete);
	canvas.TapChord(ImGuiMod_Alt, ImGuiKey_Delete);
	canvas.TapChord(ImGuiMod_Alt, ImGuiKey_X);
	CHECK(canvas.m_DeleteRequestCount == 0);
}

TEST_CASE("UiCtrlDeleteAndCtrlBackspaceAskToDeleteAndReconnect")
{
	HeadlessCanvas canvas;
	ClickAt(canvas, canvas.HeaderPoint(SOURCE_NODE));

	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_Delete);
	CHECK(canvas.m_DeleteAndReconnectRequestCount == 1);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_Backspace);
	CHECK(canvas.m_DeleteAndReconnectRequestCount == 2);
	canvas.TapKey(ImGuiKey_Delete);
	canvas.TapKey(ImGuiKey_Backspace);
	CHECK(canvas.m_DeleteAndReconnectRequestCount == 2);
	CHECK(canvas.m_DeleteRequestCount == 1);
}

TEST_CASE("UiAltShiftANeitherClearsTheSelectionNorAsksForANode")
{
	HeadlessCanvas canvas;
	ClickAt(canvas, canvas.HeaderPoint(SOURCE_NODE));

	canvas.SetKey(ImGuiMod_Shift, true);
	canvas.TapChord(ImGuiMod_Alt, ImGuiKey_A);
	canvas.SetKey(ImGuiMod_Shift, false);
	CHECK(ui::SelectedNodeCount(canvas.m_State) == 1);
	CHECK(canvas.m_AddNodeRequestCount == 0);
}

TEST_CASE("UiShiftAAsksForANodeAndAltAClearsTheSelection")
{
	HeadlessCanvas canvas;
	ClickAt(canvas, canvas.HeaderPoint(SOURCE_NODE));

	canvas.TapChord(ImGuiMod_Shift, ImGuiKey_A);
	CHECK(canvas.m_AddNodeRequestCount == 1);
	CHECK(ui::SelectedNodeCount(canvas.m_State) == 1);

	canvas.TapChord(ImGuiMod_Alt, ImGuiKey_A);
	CHECK(canvas.m_AddNodeRequestCount == 1);
	CHECK(ui::SelectedNodeCount(canvas.m_State) == 0);
}

TEST_CASE("UiCtrlCAsksForACopy")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f })); // empty canvas

	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_C);
	CHECK(canvas.m_CopyRequestCount == 1);
	CHECK(canvas.m_PasteRequestCount == 0);
}

TEST_CASE("UiCtrlVAsksForAPasteAtThePointer")
{
	HeadlessCanvas canvas;
	const ui::Vec2 world = { .x = -50.0f, .y = -40.0f }; // empty canvas
	canvas.MoveMouse(canvas.ScreenPoint(world));

	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_V);
	REQUIRE(canvas.m_PasteRequestCount == 1);
	CHECK(canvas.m_WasPasteOnCanvas);
	CHECK(std::fabs(canvas.m_PastePosition.x - world.x) < WORLD_TOLERANCE);
	CHECK(std::fabs(canvas.m_PastePosition.y - world.y) < WORLD_TOLERANCE);
}

TEST_CASE("UiShiftDAndCtrlDAskForADuplicate")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f })); // empty canvas

	canvas.TapChord(ImGuiMod_Shift, ImGuiKey_D);
	CHECK(canvas.m_DuplicateRequestCount == 1);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_D);
	CHECK(canvas.m_DuplicateRequestCount == 2);
}

TEST_CASE("UiNoClipboardKeyActsDuringANodeDrag")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);
	REQUIRE(canvas.m_State.m_DragType == ui::DragType::MOVE);

	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_C);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_X);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_V);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_D);
	canvas.TapChord(ImGuiMod_Shift, ImGuiKey_D);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_Delete);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_Backspace);
	CHECK(canvas.m_DeleteAndReconnectRequestCount == 0);
	CHECK(canvas.m_CopyRequestCount == 0);
	CHECK(canvas.m_CutRequestCount == 0);
	CHECK(canvas.m_PasteRequestCount == 0);
	CHECK(canvas.m_DuplicateRequestCount == 0);

	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_MovedNodeCount == 1);
}

// Bypass and framing change the graph, which ends a drag: their keys wait for the release, as the clipboard keys do.
TEST_CASE("UiBypassAndFrameKeysWaitForARunningDrag")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);
	REQUIRE(canvas.m_State.m_DragType == ui::DragType::MOVE);

	canvas.TapKey(ImGuiKey_M);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_J);
	CHECK(canvas.m_BypassRequestCount == 0);
	CHECK(canvas.m_FrameRequestCount == 0);

	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_MovedNodeCount == 1);
	canvas.TapKey(ImGuiKey_M);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_J);
	CHECK(canvas.m_BypassRequestCount == 1);
	CHECK(canvas.m_FrameRequestCount == 1);
}

TEST_CASE("UiNoClipboardKeyActsWhileAValueIsTyped")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET))));

	for (u32 click = 0; click < 2; ++click) // a double click opens the typed input
	{
		canvas.SetButton(LEFT_BUTTON, true);
		canvas.SetButton(LEFT_BUTTON, false);
	}
	for (u32 frame = 0; frame < POPUP_FRAMES; ++frame)
	{
		canvas.DrawFrame();
	}

	REQUIRE(canvas.m_State.m_ValueEdit.m_Type == ui::ValueEditType::TEXT_INPUT);

	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_C);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_X);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_V);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_D);
	canvas.TapChord(ImGuiMod_Shift, ImGuiKey_D);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_Delete);
	canvas.TapChord(ImGuiMod_Ctrl, ImGuiKey_Backspace);
	CHECK(canvas.m_DeleteAndReconnectRequestCount == 0);
	CHECK(canvas.m_CopyRequestCount == 0);
	CHECK(canvas.m_CutRequestCount == 0);
	CHECK(canvas.m_PasteRequestCount == 0);
	CHECK(canvas.m_DuplicateRequestCount == 0);
}

TEST_CASE("UiABoxDragThatStartsOnALinkSelectsNoLink")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(LinkMiddle(canvas));
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(canvas.HeaderPoint(SOURCE_NODE));
	canvas.SetButton(LEFT_BUTTON, false);

	CHECK(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 1);
	CHECK(ui::SelectedLink(canvas.m_State, canvas.View()) == ui::INVALID_INDEX);
}

TEST_CASE("UiAGraphChangeDropsTheLinkSelection")
{
	HeadlessCanvas canvas;
	ClickAt(canvas, LinkMiddle(canvas));
	REQUIRE(ui::SelectedLink(canvas.m_State, canvas.View()) == 0u);

	++canvas.m_Revision; // such as an undo by key
	canvas.TapKey(ImGuiKey_Delete);
	CHECK(canvas.m_RemovedLinks.empty());
}

TEST_CASE("UiAnAltClickOnALinkRemovesIt")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(LinkMiddle(canvas));
	canvas.SetKey(ImGuiMod_Alt, true);

	canvas.SetButton(LEFT_BUTTON, true);
	canvas.SetButton(LEFT_BUTTON, false);
	REQUIRE(canvas.m_RemovedLinks.size() == 1);
	CHECK(canvas.m_RemovedLinks[0] == 0u);
}

TEST_CASE("UiAnAltClickOnASocketRemovesAllItsLinksInOneFrame")
{
	HeadlessCanvas canvas;
	canvas.m_Links.push_back({ .m_FromSocket = 0, .m_ToSocket = FREE_FLOAT_SOCKET });
	canvas.DrawFrame();
	canvas.MoveMouse(canvas.ScreenPoint(canvas.m_State.m_SocketPositions[0]));
	canvas.SetKey(ImGuiMod_Alt, true);

	canvas.SetButton(LEFT_BUTTON, true);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Events.m_RemovedLinks.size() == 2);
	CHECK(canvas.m_Events.m_AddedLinks.empty());
	CHECK(canvas.m_EmptyDropCount == 0);
}

TEST_CASE("UiAnAltDragFromASocketStillDragsALink")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint(canvas.m_State.m_SocketPositions[0]));
	canvas.SetKey(ImGuiMod_Alt, true);

	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(canvas.ScreenPoint(canvas.m_State.m_SocketPositions[FREE_FLOAT_SOCKET]));
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Events.m_AddedLinks.size() == 1);
	CHECK(canvas.m_RemovedLinks.empty());
}

TEST_CASE("UiAnAltBoxDragThatStartsOnALinkRemovesFromTheSelectionAndKeepsTheLink")
{
	HeadlessCanvas canvas;
	canvas.m_State.m_IsNodeSelected = { 1, 1 };
	canvas.MoveMouse(LinkMiddle(canvas));
	canvas.SetKey(ImGuiMod_Alt, true);

	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(canvas.HeaderPoint(SOURCE_NODE));
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 0);
	CHECK(canvas.m_State.m_IsNodeSelected[TARGET_NODE] == 1);
	CHECK(canvas.m_RemovedLinks.empty());
}

TEST_CASE("UiALinkDroppedOnANodeBodyConnectsItsFirstFreeInput")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint(canvas.m_State.m_SocketPositions[0]));
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(canvas.HeaderPoint(TARGET_NODE));
	// the live link shows where it will go
	CHECK(canvas.m_State.m_HoveredSocket == FREE_FLOAT_SOCKET);

	canvas.SetButton(LEFT_BUTTON, false);
	REQUIRE(canvas.m_Events.m_AddedLinks.size() == 1);
	CHECK(canvas.m_Events.m_AddedLinks[0].m_FromSocket == 0u);
	CHECK(canvas.m_Events.m_AddedLinks[0].m_ToSocket == FREE_FLOAT_SOCKET);
}

TEST_CASE("UiALinkDraggedFromAnInputToANodeBodyConnectsItsFirstFittingOutput")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint(canvas.m_State.m_SocketPositions[FREE_FLOAT_SOCKET]));
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(canvas.HeaderPoint(SOURCE_NODE));

	canvas.SetButton(LEFT_BUTTON, false);
	REQUIRE(canvas.m_Events.m_AddedLinks.size() == 1);
	CHECK(canvas.m_Events.m_AddedLinks[0].m_FromSocket == 0u);
	CHECK(canvas.m_Events.m_AddedLinks[0].m_ToSocket == FREE_FLOAT_SOCKET);
}

TEST_CASE("UiALinkDroppedOnANodeWithoutAFreeInputChangesNothing")
{
	HeadlessCanvas canvas;
	canvas.m_Links.push_back({ .m_FromSocket = 0, .m_ToSocket = FREE_FLOAT_SOCKET });
	canvas.DrawFrame();
	canvas.MoveMouse(canvas.ScreenPoint(canvas.m_State.m_SocketPositions[0]));
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(canvas.HeaderPoint(TARGET_NODE));

	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_ChangedLinkCount == 0);
	CHECK(canvas.m_EmptyDropCount == 0);
}

TEST_CASE("UiAPickedUpLinkDroppedOnTheBodyOfItsNodeStays")
{
	HeadlessCanvas canvas;
	StartLinkPickUp(canvas);
	REQUIRE(canvas.m_State.m_DetachedLink == 0u);

	canvas.MoveMouse(canvas.HeaderPoint(TARGET_NODE));
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_ChangedLinkCount == 0);
}

TEST_CASE("UiANodeDroppedOnALinkIsPutIntoIt")
{
	HeadlessCanvas canvas;
	AddFreeNode(canvas);
	DragFreeNodeOntoTheLink(canvas);
	CHECK(canvas.m_State.m_InsertTarget.m_Link == 0u); // the target shows while the node hovers

	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Events.m_NodeInsert.m_Link == 0u);
	CHECK(canvas.m_Events.m_NodeInsert.m_Node == FREE_NODE);
	CHECK(canvas.m_Events.m_NodeInsert.m_InputSocket == FREE_NODE_INPUT);
	CHECK(canvas.m_Events.m_NodeInsert.m_OutputSocket == FREE_NODE_OUTPUT);
	CHECK(canvas.m_MovedNodeCount == 1);
}

TEST_CASE("UiANodeWithALinkDroppedOnALinkIsOnlyMoved")
{
	HeadlessCanvas canvas;
	AddFreeNode(canvas);
	canvas.m_Links.push_back({ .m_FromSocket = FREE_NODE_OUTPUT, .m_ToSocket = FREE_FLOAT_SOCKET });
	canvas.DrawFrame();
	DragFreeNodeOntoTheLink(canvas);

	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Events.m_NodeInsert.m_Link == ui::INVALID_INDEX);
	CHECK(canvas.m_MovedNodeCount == 1);
}

TEST_CASE("UiAltHeldDuringANodeDragOnlyMovesTheNode")
{
	HeadlessCanvas canvas;
	AddFreeNode(canvas);
	DragFreeNodeOntoTheLink(canvas);
	REQUIRE(canvas.m_State.m_InsertTarget.m_Link == 0u);
	const ui::SelectionBitset selection = canvas.m_State.m_IsNodeSelected;

	canvas.SetKey(ImGuiMod_Alt, true);
	CHECK(canvas.m_State.m_InsertTarget.m_Link == ui::INVALID_INDEX); // the highlight goes away

	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Events.m_NodeInsert.m_Link == ui::INVALID_INDEX);
	CHECK(canvas.m_MovedNodeCount == 1);
	CHECK(canvas.m_ChangedLinkCount == 0);
	CHECK(canvas.m_State.m_IsNodeSelected == selection);
}

TEST_CASE("UiAltLetGoDuringANodeDragBringsTheInsertBack")
{
	HeadlessCanvas canvas;
	AddFreeNode(canvas);
	DragFreeNodeOntoTheLink(canvas);
	canvas.SetKey(ImGuiMod_Alt, true);

	canvas.SetKey(ImGuiMod_Alt, false);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Events.m_NodeInsert.m_Link == 0u);
}

TEST_CASE("UiANodeDragHeldAtTheEdgePansAndTheNodeFollows")
{
	HeadlessCanvas canvas;
	const ui::Vec2 start = canvas.HeaderPoint(SOURCE_NODE);
	StartNodeDrag(canvas);

	const ui::Vec2 edge = RightEdgePoint(canvas, DEEP_EDGE_INSET);
	const f32 panned = HeldPanDistance(canvas, edge);
	CHECK(panned > 0.0f);

	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_MoveDelta.x >= edge.x - start.x + panned - WORLD_TOLERANCE);
}

TEST_CASE("UiABoxSelectHeldAtTheEdgePans")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f }));
	canvas.SetButton(LEFT_BUTTON, true);

	CHECK(HeldPanDistance(canvas, RightEdgePoint(canvas, DEEP_EDGE_INSET)) > 0.0f);
}

TEST_CASE("UiALinkDragPansFasterNearerTheEdge")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse(canvas.ScreenPoint(canvas.m_State.m_SocketPositions[0]));
	canvas.SetButton(LEFT_BUTTON, true);

	// Both distances are measured after the delay, over the same number of frames.
	canvas.MoveMouse(RightEdgePoint(canvas, SHALLOW_EDGE_INSET));
	PanDuringFrames(canvas, FRAMES_PAST_EDGE_PAN_DELAY);
	const f32 shallow = PanDuringFrames(canvas, HELD_FRAMES);
	const f32 deep = HeldPanDistance(canvas, RightEdgePoint(canvas, DEEP_EDGE_INSET));
	CHECK(shallow > 0.0f);
	CHECK(deep > shallow);
}

TEST_CASE("UiADragInAnEdgeZonePansOnlyAfterADelay")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);

	canvas.MoveMouse(RightEdgePoint(canvas, DEEP_EDGE_INSET));
	CHECK(PanDuringFrames(canvas, FRAMES_BEFORE_EDGE_PAN) == 0.0f);
	CHECK(PanDuringFrames(canvas, FRAMES_PAST_EDGE_PAN_DELAY) > 0.0f);
}

TEST_CASE("UiADragBeyondTheEdgePansAtOnce")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);
	const f32 start = canvas.m_State.m_View.m_Pan.x;

	canvas.MoveMouse(RightEdgePoint(canvas, BEYOND_EDGE));
	CHECK(canvas.m_State.m_View.m_Pan.x > start);
}

TEST_CASE("UiLeavingAnEdgeZoneStartsItsDelayAgain")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);
	const ui::Vec2 edge = RightEdgePoint(canvas, DEEP_EDGE_INSET);
	const ui::Vec2 inside = RightEdgePoint(canvas, ui::EDGE_PAN_ZONE + SHALLOW_EDGE_INSET);
	canvas.MoveMouse(edge);
	REQUIRE(PanDuringFrames(canvas, FRAMES_PAST_EDGE_PAN_DELAY) > 0.0f);

	canvas.MoveMouse(inside);
	canvas.MoveMouse(edge);
	CHECK(PanDuringFrames(canvas, FRAMES_BEFORE_EDGE_PAN) == 0.0f);
}

TEST_CASE("UiADragInsideTheEdgeZonesHoldsTheViewStill")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);

	const ui::Vec2 inside = RightEdgePoint(canvas, ui::EDGE_PAN_ZONE + SHALLOW_EDGE_INSET);
	CHECK(HeldPanDistance(canvas, inside) == 0.0f);
}

TEST_CASE("UiAViewWithSocketsOutOfRangeIsDrawnAndItsOrphanLinkIgnored")
{
	HeadlessCanvas canvas;
	canvas.m_Nodes[SOURCE_NODE].m_OutputCount = 0; // the link's output belongs to no card
	canvas.m_Nodes[TARGET_NODE].m_InputCount = 20; // more sockets than the view has
	canvas.DrawFrame();

	StartLinkPickUp(canvas);
	CHECK(canvas.m_State.m_DetachedLink == ui::INVALID_INDEX);
	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f }));
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_ChangedLinkCount == 0);
}

TEST_CASE("UiACursorHeldOnTheMinimapHoldsTheViewStill")
{
	HeadlessCanvas canvas;
	StartMinimapDrag(canvas);
	REQUIRE(canvas.m_State.m_DragType == ui::DragType::MINIMAP);
	canvas.DrawFrame();
	const ui::Vec2 pan = canvas.m_State.m_View.m_Pan;

	for (u32 frame = 0; frame < HELD_FRAMES; ++frame)
	{
		canvas.DrawFrame();
	}

	CHECK(canvas.m_State.m_View.m_Pan == pan);
}

TEST_CASE("UiAMinimapDragFarOutsideTheMinimapKeepsTheViewNearTheGraph")
{
	HeadlessCanvas canvas;
	StartMinimapDrag(canvas);
	const ui::Vec2 minimapSizeAway = MINIMAP_SIZE * 8.0f;
	canvas.MoveMouse(canvas.m_State.m_ScreenOrigin + canvas.m_State.m_ScreenSize - minimapSizeAway);

	for (u32 frame = 0; frame < HELD_FRAMES; ++frame)
	{
		canvas.DrawFrame();
	}

	REQUIRE(IsPanWithin(canvas, NEAR_GRAPH_PAN));
	canvas.SetButton(LEFT_BUTTON, false);
	canvas.m_Options.m_ShowGrid = true;
	canvas.DrawFrame();
	CHECK(IsPanWithin(canvas, NEAR_GRAPH_PAN));
}

TEST_CASE("UiAViewFarAwayOrNotFiniteIsBoundedBeforeItIsDrawn")
{
	HeadlessCanvas canvas;
	canvas.m_Options.m_ShowGrid = false;
	canvas.m_State.m_View.m_Pan = { .x = 1.0e30f, .y = std::numeric_limits<f32>::quiet_NaN() };
	canvas.DrawFrame();
	REQUIRE(IsPanWithin(canvas, LARGEST_PAN));

	canvas.m_Options.m_ShowGrid = true;
	canvas.DrawFrame(); // must return: the number of grid dots per axis is limited
	CHECK(IsPanWithin(canvas, LARGEST_PAN));
}

TEST_CASE("UiClickingAwayFromATypedValueCommitsItAndKeepsTheSelection")
{
	HeadlessCanvas canvas;
	canvas.m_State.m_IsNodeSelected = { 1, 1 };
	canvas.MoveMouse(canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET))));

	for (u32 click = 0; click < 2; ++click) // a double click opens the typed input
	{
		canvas.SetButton(LEFT_BUTTON, true);
		canvas.SetButton(LEFT_BUTTON, false);
	}
	for (u32 frame = 0; frame < POPUP_FRAMES; ++frame)
	{
		canvas.DrawFrame();
	}

	REQUIRE(canvas.m_State.m_ValueEdit.m_Type == ui::ValueEditType::TEXT_INPUT);
	ImGui::GetIO().AddInputCharactersUTF8("9");
	canvas.DrawFrame();

	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f })); // empty canvas
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.SetButton(LEFT_BUTTON, false);
	canvas.DrawFrame();
	CHECK(canvas.m_State.m_ValueEdit.m_Type == ui::ValueEditType::NONE);
	CHECK(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value == TYPED_VALUE);
	CHECK(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 1);
	CHECK(canvas.m_State.m_IsNodeSelected[TARGET_NODE] == 1);
}

// The fields take the operators of ImGui's number filter: an expression is not read as its first number.
TEST_CASE("UiATypedValueThatIsNotAWholeNumberChangesNothing")
{
	HeadlessCanvas canvas;
	canvas.m_State.m_IsNodeSelected = { 1, 1 };
	canvas.MoveMouse(canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET))));

	for (u32 click = 0; click < 2; ++click) // a double click opens the typed input
	{
		canvas.SetButton(LEFT_BUTTON, true);
		canvas.SetButton(LEFT_BUTTON, false);
	}
	for (u32 frame = 0; frame < POPUP_FRAMES; ++frame)
	{
		canvas.DrawFrame();
	}

	REQUIRE(canvas.m_State.m_ValueEdit.m_Type == ui::ValueEditType::TEXT_INPUT);
	ImGui::GetIO().AddInputCharactersUTF8("1/3");
	canvas.DrawFrame();

	canvas.MoveMouse(canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f })); // empty canvas
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.SetButton(LEFT_BUTTON, false);
	canvas.DrawFrame();
	CHECK(canvas.m_State.m_ValueEdit.m_Type == ui::ValueEditType::NONE);
	CHECK(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value == FREE_FLOAT_START);
	CHECK(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 1);
	CHECK(canvas.m_State.m_IsNodeSelected[TARGET_NODE] == 1);
}

TEST_CASE("UiAPressOnACardValueSelectsItsNode")
{
	HeadlessCanvas canvas;
	canvas.m_State.m_IsNodeSelected = { 1, 0 };
	canvas.MoveMouse(canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET))));

	canvas.SetButton(LEFT_BUTTON, true);
	CHECK(canvas.m_State.m_DragType == ui::DragType::VALUE);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 0);
	CHECK(canvas.m_State.m_IsNodeSelected[TARGET_NODE] == 1);
	CHECK(canvas.m_MovedNodeCount == 0);
}

TEST_CASE("CanvasDrawsTextAndPreviewsAtEveryZoom")
{
	HeadlessCanvas canvas;
	canvas.m_Nodes[SOURCE_NODE].m_Category = ui::NodeCategory::TEXTURE;
	const u32 previewPixels[] = { IM_COL32(200, 100, 50, 255) };
	canvas.m_Nodes[SOURCE_NODE].m_PreviewPixels = previewPixels;
	canvas.m_Nodes[SOURCE_NODE].m_PreviewResolution = 1;

	// below ui::CANVAS_LOD_LOW_ZOOM cards are drawn without previews and labels (CanvasLod... tests)
	for (const f32 zoom : { 0.4f, 1.0f })
	{
		canvas.m_State.m_View.m_Zoom = zoom;
		canvas.m_Nodes[SOURCE_NODE].m_Flags = ui::NODE_SHOW_PREVIEW;
		canvas.DrawFrame();
		const int verticesWithPreview = ImGui::GetDrawData()->TotalVtxCount;
		canvas.m_Nodes[SOURCE_NODE].m_Flags = 0;
		canvas.DrawFrame();
		const int verticesWithText = ImGui::GetDrawData()->TotalVtxCount;
		CHECK(verticesWithPreview > verticesWithText);

		canvas.m_Nodes[SOURCE_NODE].m_Title = "";
		canvas.m_Nodes[TARGET_NODE].m_Title = "";

		for (ui::SocketRow& socket : canvas.m_Sockets)
		{
			socket.m_Name = "";
		}

		canvas.DrawFrame();
		const int verticesWithoutLabels = ImGui::GetDrawData()->TotalVtxCount;
		CHECK(verticesWithText > verticesWithoutLabels);
		canvas.m_Sockets[FREE_FLOAT_SOCKET].m_HasValue = false;
		canvas.DrawFrame();
		CHECK(verticesWithoutLabels > ImGui::GetDrawData()->TotalVtxCount);
		canvas.m_Sockets[FREE_FLOAT_SOCKET].m_HasValue = true;
		canvas.m_Nodes[SOURCE_NODE].m_Title = "Source";
		canvas.m_Nodes[TARGET_NODE].m_Title = "Target";
		canvas.m_Sockets[0].m_Name = "Out";
		canvas.m_Sockets[1].m_Name = "A";
		canvas.m_Sockets[2].m_Name = "B";
	}
}

// A cell that ends between two pixels only half covers them, and the background shows as a dark line between the cells.
TEST_CASE("TheCellsOfAThumbnailMeetOnWholePixels")
{
	constexpr u32 RESOLUTION = 3;
	const u32 cellColor = IM_COL32(201, 101, 51, 255); // used by nothing else
	std::array<u32, RESOLUTION * RESOLUTION> previewPixels;
	previewPixels.fill(cellColor);
	HeadlessCanvas canvas;
	canvas.m_Nodes[SOURCE_NODE].m_PreviewPixels = previewPixels.data();
	canvas.m_Nodes[SOURCE_NODE].m_PreviewResolution = RESOLUTION;
	canvas.m_Nodes[SOURCE_NODE].m_Flags = ui::NODE_SHOW_PREVIEW;
	canvas.m_State.m_View.m_Zoom = 0.93f;
	canvas.DrawFrame();
	u32 cornerCount = 0;

	for (const ImDrawList* const drawList : ImGui::GetDrawData()->CmdLists)
	{
		for (const ImDrawVert& vertex : drawList->VtxBuffer)
		{
			if (vertex.col == cellColor)
			{
				++cornerCount;
				CHECK(vertex.pos.x == std::round(vertex.pos.x));
				CHECK(vertex.pos.y == std::round(vertex.pos.y));
			}
		}
	}

	CHECK(cornerCount == 4 * RESOLUTION * RESOLUTION);
}

TEST_CASE("TooltipSwitchHidesTheTooltipOfAHoveredItem")
{
	// two seconds at the default frame time, past Dear ImGui's hover delay
	constexpr u32 HOVER_FRAMES = 120;
	HeadlessCanvas canvas; // only for its Dear ImGui context
	auto isTooltipDrawn = [](bool areShown)
	{
		ui::SetTooltipsShown(areShown);
		ImVec2 centre = {};
		bool isDrawn = false;

		for (u32 frame = 0; frame < HOVER_FRAMES; ++frame)
		{
			ImGui::GetIO().AddMousePosEvent(centre.x, centre.y);
			ImGui::NewFrame();
			ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
			ImGui::Begin("Tooltip test");
			ImGui::Button("Fit");
			centre = ImVec2
			(
				(ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f,
				(ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f
			);

			ui::ItemTooltip("Show the whole graph.");
			// Dear ImGui names its first tooltip window so.
			const ImGuiWindow* tooltip = ImGui::FindWindowByName("##Tooltip_00");
			isDrawn = tooltip != nullptr && tooltip->Active;
			ImGui::End();
			ImGui::Render();
		}

		ui::SetTooltipsShown(true);

		return isDrawn;
	};

	CHECK_FALSE(isTooltipDrawn(false));
	CHECK(isTooltipDrawn(true));
}

TEST_CASE("MSDF canvas text clips glyph geometry and brackets it with callbacks")
{
	HeadlessCanvas canvas;
	ui::MSDFAtlas atlas;
	atlas.m_Width = 100;
	atlas.m_Height = 100;
	atlas.m_AscentEm = 1.0f;
	atlas.m_Glyphs.push_back
	(
		{
			.m_Codepoint = 'A',
			.m_AdvanceEm = 1.0f,
			.m_LeftEm = 0.0f,
			.m_BottomEm = 0.0f,
			.m_RightEm = 1.0f,
			.m_TopEm = 1.0f,
			.m_AtlasX = 10,
			.m_AtlasY = 20,
			.m_AtlasWidth = 20,
			.m_AtlasHeight = 20,
		}
	);

	ui::MSDFTextBackend backend;
	backend.m_Atlas = &atlas;
	backend.m_AtlasTexture = static_cast<ImTextureID>(1);
	backend.m_BeginCallback = [](const ImDrawList*, const ImDrawCmd*)
	{
	};

	backend.m_EndCallback = [](const ImDrawList*, const ImDrawCmd*)
	{
	};

	ImGui::NewFrame();
	ImGui::Begin("MSDF text");
	ImDrawList* drawList = ImGui::GetWindowDrawList();
	const int firstVertex = drawList->VtxBuffer.Size;
	const int firstIndex = drawList->IdxBuffer.Size;
	const int firstCommand = drawList->CmdBuffer.Size - 1;
	const ImVec4 clip(5.0f, 0.0f, 10.0f, 10.0f);
	ui::AddMSDFText(drawList, backend, 10.0f, ImVec2(0.0f, 0.0f), 0xffffffffu, "A", &clip);
	REQUIRE(drawList->VtxBuffer.Size == firstVertex + 4);
	CHECK(drawList->IdxBuffer.Size == firstIndex + 6);
	CHECK(drawList->VtxBuffer[firstVertex].pos.x == doctest::Approx(5.0f));
	CHECK(drawList->VtxBuffer[firstVertex].uv.x == doctest::Approx(0.2f));
	CHECK(drawList->VtxBuffer[firstVertex + 2].pos.x == doctest::Approx(10.0f));
	CHECK(drawList->VtxBuffer[firstVertex + 2].uv.x == doctest::Approx(0.3f));
	bool sawBegin = false;
	bool sawEnd = false;

	for (int command = firstCommand; command < drawList->CmdBuffer.Size; ++command)
	{
		const ImDrawCmd& drawCommand = drawList->CmdBuffer[command];

		if (drawCommand.UserCallback == backend.m_BeginCallback)
		{
			sawBegin = true;
			CHECK(drawCommand.UserCallbackData == &backend);
		}

		if (drawCommand.UserCallback == backend.m_EndCallback)
		{
			CHECK(sawBegin);
			sawEnd = true;
			CHECK(drawCommand.UserCallbackData == &backend);
		}
	}

	CHECK(sawBegin);
	CHECK(sawEnd);
	ImGui::End();
	ImGui::Render();
}

namespace
{
	// Texture ids of the fake MSDF fonts (any distinct non-zero values).
	constexpr ImTextureID REGULAR_ATLAS_TEXTURE = 1;
	constexpr ImTextureID BOLD_ATLAS_TEXTURE = 2;
	constexpr u32 OPAQUE_WHITE = 0xffffffffu;
	constexpr f32 TEST_LINE_HEIGHT = 10.0f; // pixels
	constexpr u32 SEPARATE_CARD_COLUMNS = 6;
	constexpr u32 SEPARATE_CARD_ROWS = 4;
	// world units, far more than a card and its shadow
	constexpr f32 SEPARATE_CARD_SPACING = 400.0f;
	constexpr f32 ZOOMED_OUT = 0.35f; // shows the whole grid of cards

	// An atlas whose only glyph is '?': every character of any string draws one quad.
	ui::MSDFAtlas MakeQuestionMarkAtlas()
	{
		ui::MSDFAtlas atlas;
		atlas.m_Width = 100;
		atlas.m_Height = 100;
		atlas.m_AscentEm = 1.0f;
		atlas.m_Glyphs.push_back
		(
			{
				.m_Codepoint = '?',
				.m_AdvanceEm = 1.0f,
				.m_LeftEm = 0.0f,
				.m_BottomEm = 0.0f,
				.m_RightEm = 1.0f,
				.m_TopEm = 1.0f,
				.m_AtlasX = 10,
				.m_AtlasY = 20,
				.m_AtlasWidth = 20,
				.m_AtlasHeight = 20,
			}
		);

		return atlas;
	}

	// Distinct bodies: identical empty functions may share one address (MSVC /OPT:ICF), and the tests tell them apart by address.
	[[maybe_unused]] u32 g_TestMSDFBeginCount = 0;
	[[maybe_unused]] u32 g_TestMSDFEndCount = 0;

	void BeginTestMSDF(const ImDrawList*, const ImDrawCmd*)
	{
		++g_TestMSDFBeginCount;
	}

	void EndTestMSDF(const ImDrawList*, const ImDrawCmd*)
	{
		++g_TestMSDFEndCount;
	}

	ui::MSDFTextBackend MakeTestBackend(const ui::MSDFAtlas& atlas, ImTextureID texture)
	{
		ui::MSDFTextBackend backend;
		backend.m_Atlas = &atlas;
		backend.m_AtlasTexture = texture;
		backend.m_BeginCallback = BeginTestMSDF;
		backend.m_EndCallback = EndTestMSDF;

		return backend;
	}

	u32 CountCallbacks(const ImDrawList& drawList, ImDrawCallback callback)
	{
		u32 count = 0;

		for (const ImDrawCmd& command : drawList.CmdBuffer)
		{
			count += command.UserCallback == callback ? 1u : 0u;
		}

		return count;
	}

	// Draws one frame of the canvas with every font on `backend` and returns how often its text was flushed (begin callbacks).
	u32 DrawCanvasWithMSDFText(HeadlessCanvas& canvas)
	{
		canvas.DrawFrame();
		const ImDrawData* drawData = ImGui::GetDrawData();
		u32 flushCount = 0;

		for (const ImDrawList* list : drawData->CmdLists)
		{
			flushCount += CountCallbacks(*list, BeginTestMSDF);
		}

		return flushCount;
	}

	// Adds a card with one output at `position`.
	void AddCardAt(HeadlessCanvas& canvas, ui::Vec2 position)
	{
		canvas.m_Sockets.push_back({ .m_Name = "Out", .m_Type = ui::SocketType::FLOAT });
		canvas.m_Nodes.push_back
		(
			{
				.m_Title = "Card",
				.m_Position = position,
				.m_FirstSocket = static_cast<u32>(canvas.m_Sockets.size() - 1),
				.m_OutputCount = 1,
			}
		);

		++canvas.m_Revision;
	}
} // namespace

TEST_CASE("MSDF text batch gives a backend without an atlas no font slot")
{
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	ui::MSDFTextBackend withoutAtlas = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	withoutAtlas.m_Atlas = nullptr;
	ui::MSDFTextBatch batch;

	CHECK(ui::QueueMSDFText(batch, withoutAtlas, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "ab", nullptr));
	CHECK(batch.m_FontCount == 0);
	CHECK(ui::IsMSDFTextBatchEmpty(batch));
}

TEST_CASE("MSDF text batch draws each font's queued strings in one draw after one begin callback")
{
	HeadlessCanvas canvas;
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MSDFTextBackend regular = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	const ui::MSDFTextBackend bold = MakeTestBackend(atlas, BOLD_ATLAS_TEXTURE);
	ui::MSDFTextBatch batch;

	ImGui::NewFrame();
	ImGui::Begin("MSDF batch");
	ImDrawList* drawList = ImGui::GetWindowDrawList();
	const int firstVertex = drawList->VtxBuffer.Size;
	const int firstCommand = drawList->CmdBuffer.Size;
	// no glyph of a string at the origin reaches it
	const ImVec4 outside(100.0f, 100.0f, 200.0f, 200.0f);

	CHECK(ui::QueueMSDFText(batch, regular, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "ab", nullptr));

	CHECK(ui::QueueMSDFText(batch, bold, TEST_LINE_HEIGHT, ImVec2(0, 20), OPAQUE_WHITE, "xyz", nullptr));

	CHECK(ui::QueueMSDFText(batch, regular, TEST_LINE_HEIGHT, ImVec2(0, 40), OPAQUE_WHITE, "c", nullptr));

	CHECK(ui::QueueMSDFText(batch, regular, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "dropped", &outside));

	// queuing draws nothing yet
	CHECK(drawList->VtxBuffer.Size == firstVertex);
	CHECK_FALSE(ui::IsMSDFTextBatchEmpty(batch));

	const u32 glyphCount = ui::FlushMSDFTextBatch(batch, drawList);
	CHECK(glyphCount == 6); // "ab" + "c" regular, "xyz" bold; the clipped string drops out
	CHECK(drawList->VtxBuffer.Size == firstVertex + 6 * static_cast<int>(ui::VERTICES_PER_GLYPH));
	CHECK(ui::IsMSDFTextBatchEmpty(batch));

	// begin regular, regular glyphs, begin bold, bold glyphs, one end callback
	u32 regularBegins = 0;
	u32 ends = 0;
	u32 regularDraws = 0;
	u32 boldDraws = 0;

	for (int command = firstCommand - 1; command < drawList->CmdBuffer.Size; ++command)
	{
		const ImDrawCmd& drawCommand = drawList->CmdBuffer[command];

		if (drawCommand.UserCallback != nullptr)
		{
			regularBegins += drawCommand.UserCallbackData == &regular ? 1u : 0u;
			ends += drawCommand.UserCallback == EndTestMSDF ? 1u : 0u;
		}
		else if (drawCommand.ElemCount > 0)
		{
			regularDraws += drawCommand.TexRef.GetTexID() == REGULAR_ATLAS_TEXTURE ? 1u : 0u;
			boldDraws += drawCommand.TexRef.GetTexID() == BOLD_ATLAS_TEXTURE ? 1u : 0u;

			if (drawCommand.TexRef.GetTexID() == REGULAR_ATLAS_TEXTURE)
			{
				CHECK(drawCommand.ElemCount == 3 * ui::INDICES_PER_GLYPH);
			}
		}
	}

	CHECK(regularBegins == 1);
	CHECK(ends == 1);
	CHECK(regularDraws == 1);
	CHECK(boldDraws == 1);
	CHECK(CountCallbacks(*drawList, BeginTestMSDF) == 2);

	// an empty batch adds nothing
	const int commandsAfterFlush = drawList->CmdBuffer.Size;
	CHECK(ui::FlushMSDFTextBatch(batch, drawList) == 0);
	CHECK(drawList->CmdBuffer.Size == commandsAfterFlush);
	ImGui::End();
	ImGui::Render();
}

TEST_CASE("MSDF text batch starts a new run for a font with another style")
{
	HeadlessCanvas canvas;
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MSDFTextBackend plain = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::MSDFTextBackend outlined = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	outlined.m_Style.m_OutlineWidth = 0.1f;
	ui::MSDFTextBatch batch;

	ImGui::NewFrame();
	ImGui::Begin("MSDF style batch");
	ImDrawList* drawList = ImGui::GetWindowDrawList();

	// the same sheet, callbacks and host, but the second font asks for an outline: one begin callback would draw it plain
	CHECK(ui::QueueMSDFText(batch, plain, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "a", nullptr));
	CHECK(ui::QueueMSDFText(batch, outlined, TEST_LINE_HEIGHT, ImVec2(0, 20), OPAQUE_WHITE, "b", nullptr));
	CHECK(ui::FlushMSDFTextBatch(batch, drawList) == 2);
	CHECK(CountCallbacks(*drawList, BeginTestMSDF) == 2);
	ImGui::End();
	ImGui::Render();
}

TEST_CASE("An MSDF text backend without an atlas measures nothing and draws nothing")
{
	HeadlessCanvas canvas;
	const ui::MSDFTextBackend noAtlas;
	ui::MSDFTextBatch batch;

	ImGui::NewFrame();
	ImGui::Begin("MSDF no atlas");
	ImDrawList* drawList = ImGui::GetWindowDrawList();
	const int commandsBefore = drawList->CmdBuffer.Size;

	CHECK(ui::MSDFTextWidth(noAtlas, TEST_LINE_HEIGHT, "ab") == 0.0f);
	ui::AddMSDFText(drawList, noAtlas, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "ab", nullptr);
	CHECK(drawList->CmdBuffer.Size == commandsBefore);
	CHECK(ui::QueueMSDFText(batch, noAtlas, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "ab", nullptr));
	CHECK(ui::FlushMSDFTextBatch(batch, drawList) == 0);
	ImGui::End();
	ImGui::Render();
}

TEST_CASE("MSDF text batch reports a full font table and draws again after a flush")
{
	HeadlessCanvas canvas;
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	ui::MSDFTextBackend backends[ui::MSDF_TEXT_BATCH_MAX_FONTS + 1];

	for (u32 i = 0; i <= ui::MSDF_TEXT_BATCH_MAX_FONTS; ++i)
	{
		backends[i] = MakeTestBackend(atlas, static_cast<ImTextureID>(i + 1));
	}

	ui::MSDFTextBatch batch;
	ImGui::NewFrame();
	ImGui::Begin("MSDF batch fonts");
	ImDrawList* drawList = ImGui::GetWindowDrawList();

	for (u32 i = 0; i < ui::MSDF_TEXT_BATCH_MAX_FONTS; ++i)
	{
		CHECK(ui::QueueMSDFText(batch, backends[i], TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "a", nullptr));
	}

	const ui::MSDFTextBackend& extra = backends[ui::MSDF_TEXT_BATCH_MAX_FONTS];
	CHECK_FALSE(ui::QueueMSDFText(batch, extra, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "a", nullptr));

	CHECK(ui::FlushMSDFTextBatch(batch, drawList) == ui::MSDF_TEXT_BATCH_MAX_FONTS);
	CHECK(ui::QueueMSDFText(batch, extra, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "a", nullptr));

	CHECK(ui::FlushMSDFTextBatch(batch, drawList) == 1);
	ImGui::End();
	ImGui::Render();
}

namespace
{
	// 80,000 vertices: past the 65,536 a 16-bit index reaches
	constexpr u32 BIG_BATCH_GLYPHS = 20000;
	constexpr u32 FIRST_16_BIT_OVERFLOW_VERTEX = 65536;

	// Draw commands of the list that draw elements with `texture` (callbacks excluded).
	u32 CountTextureDraws(const ImDrawList& drawList, ImTextureID texture)
	{
		u32 count = 0;

		for (const ImDrawCmd& command : drawList.CmdBuffer)
		{
			count +=
				(command.UserCallback == nullptr && command.ElemCount > 0 && command.TexRef.GetTexID() == texture)
					? 1u
					: 0u;
		}

		return count;
	}
} // namespace

TEST_CASE("MSDF text of fonts that share one texture and callbacks is one begin, one draw and one end")
{
	HeadlessCanvas canvas;
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	// regular, bold and monospace of the editor: three backends, one packed sheet, one render state (the host)
	int hostData = 0;
	ui::MSDFTextBackend fonts[3];

	for (ui::MSDFTextBackend& font : fonts)
	{
		font = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
		font.m_HostData = &hostData;
	}

	ui::MSDFTextBatch batch;
	ImGui::NewFrame();
	ImGui::Begin("MSDF shared sheet");
	ImDrawList* drawList = ImGui::GetWindowDrawList();
	const u32 beginsBefore = CountCallbacks(*drawList, BeginTestMSDF);
	const u32 endsBefore = CountCallbacks(*drawList, EndTestMSDF);

	for (const ui::MSDFTextBackend& font : fonts)
	{
		CHECK(ui::QueueMSDFText(batch, font, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "???", nullptr));
	}

	CHECK(batch.m_FontCount == 1); // one run for all three
	CHECK(ui::FlushMSDFTextBatch(batch, drawList) == 9);
	CHECK(CountCallbacks(*drawList, BeginTestMSDF) == beginsBefore + 1);
	CHECK(CountCallbacks(*drawList, EndTestMSDF) == endsBefore + 1);
	CHECK(CountTextureDraws(*drawList, REGULAR_ATLAS_TEXTURE) == 1);
	ImGui::End();
	ImGui::Render();
}

TEST_CASE("Dear ImGui draws with 32-bit indices, so 80,000 glyph vertices are one draw with no vertex-offset split")
{
	static_assert(sizeof(ImDrawIdx) == 4, "ThirdParty/ImGuiUserConfig.h must make ImDrawIdx 32-bit");
	HeadlessCanvas canvas;
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MSDFTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	const std::string text(BIG_BATCH_GLYPHS, '?');
	ui::MSDFTextBatch batch;
	ImGui::NewFrame();
	ImGui::Begin("MSDF 32-bit");
	ImDrawList* drawList = ImGui::GetWindowDrawList();
	CHECK(ui::QueueMSDFText(batch, backend, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, text.c_str(), nullptr));

	CHECK(ui::FlushMSDFTextBatch(batch, drawList) == BIG_BATCH_GLYPHS);
	CHECK(CountTextureDraws(*drawList, REGULAR_ATLAS_TEXTURE) == 1);

	for (const ImDrawCmd& command : drawList->CmdBuffer)
	{
		CHECK(command.VtxOffset == 0);
	}

	// the last glyph's indices name vertices beyond 16 bits
	CHECK(drawList->VtxBuffer.Size >= static_cast<int>(BIG_BATCH_GLYPHS * ui::VERTICES_PER_GLYPH));
	CHECK(drawList->IdxBuffer.back() >= FIRST_16_BIT_OVERFLOW_VERTEX);
	ImGui::End();
	ImGui::Render();
}

TEST_CASE("Canvas MSDF text costs the same draw commands for 2 cards and for 26 separate cards")
{
	HeadlessCanvas canvas;
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MSDFTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMSDFText(canvas.m_Ui, &backend, &backend, &backend);
	canvas.m_State.m_View.m_Zoom = ZOOMED_OUT;

	const u32 twoCardFlushes = DrawCanvasWithMSDFText(canvas);
	const u32 twoCardCommands = canvas.m_State.m_Stats.m_DrawCommandCount;
	// frame layer (no frames: nothing) and card layer: one flush
	CHECK(twoCardFlushes == 1);

	for (u32 column = 0; column < SEPARATE_CARD_COLUMNS; ++column)
	{
		for (u32 row = 0; row < SEPARATE_CARD_ROWS; ++row)
		{
			AddCardAt
			(
				canvas,
				ui::Vec2
				{
					.x = static_cast<f32>(column) * SEPARATE_CARD_SPACING,
					.y = SEPARATE_CARD_SPACING + static_cast<f32>(row) * SEPARATE_CARD_SPACING,
				}
			);
		}
	}

	const u32 manyCardFlushes = DrawCanvasWithMSDFText(canvas);
	REQUIRE(canvas.m_State.m_Stats.m_VisibleNodeCount == canvas.m_Nodes.size());
	CHECK(manyCardFlushes == 1);
	CHECK(canvas.m_State.m_Stats.m_DrawCommandCount == twoCardCommands);
	ui::SetMSDFText(canvas.m_Ui, nullptr, nullptr, nullptr);
}

// The draw-call budget of a full canvas: the "stress" scene is 200 separate cards, and they must stay a handful of draw commands (one
// per layer and texture), never one per card.
TEST_CASE("Canvas of 200 separate cards stays within the draw command budget")
{
	constexpr u32 STRESS_COLUMNS = 20;
	constexpr u32 STRESS_ROWS = 10;
	constexpr f32 STRESS_ZOOM = 0.07f; // shows the whole grid
	constexpr u32 MAX_DRAW_COMMANDS = 20;

	HeadlessCanvas canvas;
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MSDFTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMSDFText(canvas.m_Ui, &backend, &backend, &backend);
	canvas.m_State.m_View.m_Zoom = STRESS_ZOOM;
	const size_t startCards = canvas.m_Nodes.size(); // the canvas starts with two

	for (u32 column = 0; column < STRESS_COLUMNS; ++column)
	{
		for (u32 row = 0; row < STRESS_ROWS; ++row)
		{
			AddCardAt
			(
				canvas,
				ui::Vec2
				{
					.x = static_cast<f32>(column) * SEPARATE_CARD_SPACING,
					.y = SEPARATE_CARD_SPACING + static_cast<f32>(row) * SEPARATE_CARD_SPACING,
				}
			);
		}
	}

	DrawCanvasWithMSDFText(canvas);
	REQUIRE(canvas.m_Nodes.size() == startCards + STRESS_COLUMNS * STRESS_ROWS);
	CHECK(canvas.m_State.m_Stats.m_VisibleNodeCount == canvas.m_Nodes.size());
	CHECK(canvas.m_State.m_Stats.m_DrawCommandCount <= MAX_DRAW_COMMANDS);
	ui::SetMSDFText(canvas.m_Ui, nullptr, nullptr, nullptr);
}

namespace
{
	// A card with one output and one input (a link target and source), at `position`; the output of `previous` feeds the input
	// when `previous` is a card of this type.
	void AddChainedCardAt(HeadlessCanvas& canvas, ui::Vec2 position, u32 previousOutputSocket)
	{
		const u32 outputSocket = static_cast<u32>(canvas.m_Sockets.size());
		canvas.m_Sockets.push_back({ .m_Name = "Out", .m_Type = ui::SocketType::FLOAT });
		canvas.m_Sockets.push_back({ .m_Name = "In", .m_Type = ui::SocketType::FLOAT });
		canvas.m_Nodes.push_back
		(
			{
				.m_Title = "Card",
				.m_Flags = ui::NODE_SHOW_PREVIEW,
				.m_Position = position,
				.m_FirstSocket = outputSocket,
				.m_OutputCount = 1,
				.m_InputCount = 1,
			}
		);

		if (previousOutputSocket != ui::INVALID_INDEX)
		{
			canvas.m_Links.push_back
			(
				{
					.m_FromSocket = previousOutputSocket,
					.m_ToSocket = outputSocket + 1,
				}
			);
		}

		++canvas.m_Revision;
	}

	// The 200-node stress grid as chained cards (every card but the first of a column is linked to the one above).
	void FillChainedGrid(HeadlessCanvas& canvas)
	{
		constexpr u32 GRID_COLUMNS = 20;
		constexpr u32 GRID_ROWS = 10;

		for (u32 column = 0; column < GRID_COLUMNS; ++column)
		{
			u32 previousOutput = ui::INVALID_INDEX;

			for (u32 row = 0; row < GRID_ROWS; ++row)
			{
				AddChainedCardAt
				(
					canvas,
					ui::Vec2
					{
						.x = static_cast<f32>(column) * SEPARATE_CARD_SPACING,
						.y = SEPARATE_CARD_SPACING + static_cast<f32>(row) * SEPARATE_CARD_SPACING,
					},
					previousOutput
				);

				previousOutput = static_cast<u32>(canvas.m_Sockets.size() - 2);
			}
		}
	}
} // namespace

// Level of detail: zoomed out, 200 cards and their links are drawn as blocks and short lines, with at most half the vertices of
// the full drawing and within the draw command budget.
TEST_CASE("CanvasLod at low zoom draws a 200-node grid with at most half the vertices in few draw commands")
{
	constexpr f32 LOD_ZOOM = 0.17f;
	constexpr u32 MAX_DRAW_COMMANDS = 20;
	constexpr int MIN_VERTEX_REDUCTION = 2;
	static_assert(LOD_ZOOM < ui::CANVAS_LOD_LOW_ZOOM);

	HeadlessCanvas canvas;
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MSDFTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMSDFText(canvas.m_Ui, &backend, &backend, &backend);
	canvas.m_State.m_View.m_Zoom = LOD_ZOOM;
	FillChainedGrid(canvas);

	canvas.m_Options.m_IsLowZoomLodEnabled = false;
	DrawCanvasWithMSDFText(canvas);
	const int fullVertices = ImGui::GetDrawData()->TotalVtxCount;
	const u32 fullVisibleNodes = canvas.m_State.m_Stats.m_VisibleNodeCount;

	canvas.m_Options.m_IsLowZoomLodEnabled = true;
	DrawCanvasWithMSDFText(canvas);
	const int lodVertices = ImGui::GetDrawData()->TotalVtxCount;

	MESSAGE("vertices at zoom " << LOD_ZOOM << ": full " << fullVertices << ", level of detail " << lodVertices);

	REQUIRE(fullVisibleNodes > 100); // the view shows most of the 200 cards
	CHECK(canvas.m_State.m_Stats.m_VisibleNodeCount == fullVisibleNodes);
	CHECK(canvas.m_State.m_Stats.m_VisibleLinkCount > 0);
	CHECK(lodVertices * MIN_VERTEX_REDUCTION <= fullVertices);
	CHECK(canvas.m_State.m_Stats.m_DrawCommandCount <= MAX_DRAW_COMMANDS);

	// above the threshold the full drawing comes back, whatever the option says
	canvas.m_State.m_View.m_Zoom = ui::CANVAS_LOD_LOW_ZOOM;
	DrawCanvasWithMSDFText(canvas);
	const int atThresholdVertices = ImGui::GetDrawData()->TotalVtxCount;
	canvas.m_Options.m_IsLowZoomLodEnabled = false;
	DrawCanvasWithMSDFText(canvas);
	CHECK(atThresholdVertices == ImGui::GetDrawData()->TotalVtxCount);
	ui::SetMSDFText(canvas.m_Ui, nullptr, nullptr, nullptr);
}

TEST_CASE("CanvasLod keeps hit testing and selection of cards at low zoom")
{
	constexpr f32 LOD_ZOOM = 0.17f;

	for (const bool isLodEnabled : { true, false })
	{
		HeadlessCanvas canvas;
		canvas.m_Options.m_IsLowZoomLodEnabled = isLodEnabled;
		canvas.m_State.m_View.m_Zoom = LOD_ZOOM;
		canvas.DrawFrame();
		REQUIRE(canvas.m_State.m_Stats.m_VisibleNodeCount == canvas.m_Nodes.size());
		const ui::Vec2 center = canvas.ScreenPoint(ui::RectCenter(canvas.m_State.m_NodeLayouts[TARGET_NODE].m_Rect));

		canvas.MoveMouse(center);
		CHECK(canvas.m_State.m_HoveredNode == TARGET_NODE);
		ClickAt(canvas, center);
		CHECK(canvas.m_State.m_IsNodeSelected[TARGET_NODE] == 1);
		CHECK(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 0);
	}
}

TEST_CASE("CanvasLod moves a card that is dragged by a value it does not draw")
{
	HeadlessCanvas canvas;
	canvas.m_State.m_View.m_Zoom = 0.3f; // below CANVAS_LOD_LOW_ZOOM
	canvas.DrawFrame();
	const ui::Vec2 start = canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)));
	canvas.MoveMouse(start);
	CHECK(canvas.m_State.m_HoveredValueSocket == ui::INVALID_INDEX);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(start + ui::Vec2{ .x = DRAG_PIXELS, .y = 0.0f });
	CHECK(canvas.m_State.m_DragType == ui::DragType::MOVE);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value == FREE_FLOAT_START);
}

TEST_CASE("Canvas MSDF text of a card is drawn before a later card that covers it")
{
	HeadlessCanvas canvas;
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MSDFTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMSDFText(canvas.m_Ui, &backend, &backend, &backend);

	// on top of SOURCE_NODE, a little lower: its body hides part of the source card and its text
	AddCardAt(canvas, ui::Vec2{ .x = 20.0f, .y = 30.0f });
	const u32 flushes = DrawCanvasWithMSDFText(canvas);
	// the source card's text before the covering card, the rest after it
	CHECK(flushes == 2);

	// the source card's text (queued first) ends before the covering card's shapes start: find the first flush's last vertex
	const ImDrawList* list = nullptr;

	for (const ImDrawList* candidate : ImGui::GetDrawData()->CmdLists)
	{
		if (CountCallbacks(*candidate, BeginTestMSDF) == 2)
		{
			list = candidate;
		}
	}

	REQUIRE(list != nullptr);
	int firstFlushEnd = -1;
	int secondFlush = -1;

	for (int command = 0; command < list->CmdBuffer.Size; ++command)
	{
		if (list->CmdBuffer[command].UserCallback == EndTestMSDF)
		{
			if (firstFlushEnd < 0)
			{
				firstFlushEnd = command;
			}
		}
		else if (list->CmdBuffer[command].UserCallback == BeginTestMSDF && firstFlushEnd >= 0)
		{
			secondFlush = command;
		}
	}

	REQUIRE(firstFlushEnd >= 0);
	REQUIRE(secondFlush > firstFlushEnd);
	u32 shapeElementsBetween = 0;

	for (int command = firstFlushEnd + 1; command < secondFlush; ++command)
	{
		shapeElementsBetween += list->CmdBuffer[command].ElemCount;
	}

	CHECK(shapeElementsBetween > 0); // the covering card is drawn between the two text flushes
	ui::SetMSDFText(canvas.m_Ui, nullptr, nullptr, nullptr);
}

namespace
{
	// 40 characters: far wider than a card, so the right-aligned output label reaches past the card's left edge.
	constexpr const char* LONG_OUTPUT_LABEL = "????????????????????????????????????????";
	// world units between the covering card and the source card
	constexpr f32 GAP_LEFT_OF_SOURCE = 100.0f;
	constexpr size_t UTF8_CAP = 255; // MAX_SHORTENED_TEXT_BYTES of CanvasParts.h
	constexpr u32 OVERLONG_TITLE_BYTES = 300;
	constexpr f32 FAR_BELOW_VIEW = 2000.0f; // world units
} // namespace

TEST_CASE("Canvas MSDF text that sticks out of its card is drawn before a later card that covers the label")
{
	HeadlessCanvas canvas;
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MSDFTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMSDFText(canvas.m_Ui, &backend, &backend, &backend);
	canvas.m_Sockets[0].m_Name = LONG_OUTPUT_LABEL;
	// left of the source card (no overlap with its rectangle), over the part of the label that sticks out
	AddCardAt(canvas, ui::Vec2{ .x = -ui::NODE_WIDTH - GAP_LEFT_OF_SOURCE, .y = 0.0f });

	const u32 flushes = DrawCanvasWithMSDFText(canvas);
	REQUIRE(canvas.m_State.m_Stats.m_VisibleNodeCount == canvas.m_Nodes.size());
	// the label (queued first) before the covering card, the rest after it
	CHECK(flushes == 2);
	ui::SetMSDFText(canvas.m_Ui, nullptr, nullptr, nullptr);
}

TEST_CASE("Canvas strike-through of a bypassed card is drawn after the one text flush, not in the middle of it")
{
	HeadlessCanvas canvas;
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MSDFTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMSDFText(canvas.m_Ui, &backend, &backend, &backend);
	canvas.m_Nodes[SOURCE_NODE].m_Flags = ui::NODE_BYPASSED;
	canvas.m_Nodes[TARGET_NODE].m_Position.y = FAR_BELOW_VIEW; // only the bypassed card is drawn

	// the title and the rest of the card's text are one flush; the line follows it
	CHECK(DrawCanvasWithMSDFText(canvas) == 1);
	const ImDrawList* cardList = nullptr;

	for (const ImDrawList* candidate : ImGui::GetDrawData()->CmdLists)
	{
		if (CountCallbacks(*candidate, BeginTestMSDF) == 1)
		{
			cardList = candidate;
		}
	}

	REQUIRE(cardList != nullptr);
	int end = -1;

	for (int command = 0; command < cardList->CmdBuffer.Size; ++command)
	{
		if (cardList->CmdBuffer[command].UserCallback == EndTestMSDF)
		{
			end = command;
		}
	}

	REQUIRE(end >= 0);
	u32 elementsAfter = 0;

	for (int command = end + 1; command < cardList->CmdBuffer.Size; ++command)
	{
		elementsAfter += cardList->CmdBuffer[command].ElemCount;
	}

	CHECK(elementsAfter > 0); // the strike-through line
	ui::SetMSDFText(canvas.m_Ui, nullptr, nullptr, nullptr);
}

TEST_CASE("UTF8PrefixLength never ends inside a multibyte character at the 255-byte cap")
{
	// 254 ASCII bytes, then U+00E9 (2 bytes) straddling the cap
	std::string text(UTF8_CAP - 1, 'a');
	text += "\xc3\xa9";
	text.append(OVERLONG_TITLE_BYTES - text.size(), 'b');
	CHECK(ui::UTF8PrefixLength(text.c_str(), UTF8_CAP) == UTF8_CAP - 1);

	// a 3-byte character cut after its first or second byte
	std::string euro(UTF8_CAP - 2, 'a');
	euro += "\xe2\x82\xac";
	euro.append(OVERLONG_TITLE_BYTES - euro.size(), 'b');
	CHECK(ui::UTF8PrefixLength(euro.c_str(), UTF8_CAP) == UTF8_CAP - 2);

	std::string euroSplitLate(UTF8_CAP - 1, 'a');
	euroSplitLate += "\xe2\x82\xac";
	euroSplitLate.append(OVERLONG_TITLE_BYTES - euroSplitLate.size(), 'b');
	CHECK(ui::UTF8PrefixLength(euroSplitLate.c_str(), UTF8_CAP) == UTF8_CAP - 1);

	// a character that ends exactly at the cap stays, a short text is kept whole, a text of only continuation bytes shrinks to 0
	std::string fits(UTF8_CAP - 2, 'a');
	fits += "\xc3\xa9";
	fits += "tail";
	CHECK(ui::UTF8PrefixLength(fits.c_str(), UTF8_CAP) == UTF8_CAP);
	CHECK(ui::UTF8PrefixLength("short", UTF8_CAP) == 5);
	CHECK(ui::UTF8PrefixLength("\xa9\xa9\xa9", 2) == 0);
}

// How many vertices of the last frame carry `color`: a probe for a shape drawn in a colour nothing else of the frame uses.
static int CountVerticesOfColor(u32 color)
{
	int count = 0;

	for (const ImDrawList* list : ImGui::GetDrawData()->CmdLists)
	{
		for (int vertex = 0; vertex < list->VtxBuffer.Size; ++vertex)
		{
			count += list->VtxBuffer[vertex].col == color ? 1 : 0;
		}
	}

	return count;
}

TEST_CASE("CanvasLod still draws the sockets a dragged link can drop on at low zoom")
{
	constexpr f32 LOD_ZOOM = 0.17f;
	constexpr u32 GLOW_ALPHA = 220; // the glow ring of a compatible socket (CanvasCards.cpp)
	const u32 glowColor = ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED), GLOW_ALPHA);

	HeadlessCanvas canvas;
	canvas.m_State.m_View.m_Zoom = LOD_ZOOM;
	canvas.DrawFrame();
	REQUIRE(canvas.m_State.m_Stats.m_VisibleNodeCount == canvas.m_Nodes.size());
	CHECK(CountVerticesOfColor(glowColor) == 0); // no drag, no glow at low zoom

	// pick the output of SOURCE_NODE up and pull it into empty canvas, past the click threshold
	const ui::Vec2 output = canvas.ScreenPoint(canvas.m_State.m_SocketPositions[0]);
	canvas.MoveMouse(output);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(output + ui::Vec2{ .x = 0.0f, .y = DRAG_PIXELS });
	canvas.DrawFrame();

	REQUIRE(canvas.m_State.m_DragType == ui::DragType::LINK);
	CHECK(CountVerticesOfColor(glowColor) > 0); // the free float inputs of TARGET_NODE glow

	canvas.SetButton(LEFT_BUTTON, false);
}

TEST_CASE("LogRing past its capacity drops the oldest lines and keeps the order")
{
	constexpr std::size_t EXTRA_LINES = 37; // not a multiple of the capacity
	constexpr std::size_t PUSHED = editor::LOG_CAPACITY + EXTRA_LINES;

	editor::LogRing ring;

	for (std::size_t line = 0; line < editor::LOG_CAPACITY; ++line)
	{
		ring.push_back({ .m_Text = std::to_string(line) });
	}

	REQUIRE(ring.size() == editor::LOG_CAPACITY);
	CHECK(ring[0].m_Text == "0");

	for (std::size_t line = editor::LOG_CAPACITY; line < PUSHED; ++line)
	{
		ring.push_back({ .m_Text = std::to_string(line) });
	}

	REQUIRE(ring.size() == editor::LOG_CAPACITY);
	std::size_t checked = 0;

	for (std::size_t index = 0; index < editor::LOG_CAPACITY; ++index)
	{
		// the first EXTRA_LINES lines are gone: index 0 is now line EXTRA_LINES
		CHECK(ring[index].m_Text == std::to_string(index + EXTRA_LINES));
		++checked;
	}

	CHECK(checked == editor::LOG_CAPACITY);
	CHECK(ring.back().m_Text == std::to_string(PUSHED - 1));

	std::size_t position = 0;

	for (const editor::LogLine& line : ring)
	{
		CHECK(line.m_Text == ring[position].m_Text);
		++position;
	}

	CHECK(position == editor::LOG_CAPACITY);
}

// ---- Hit grid: the hit tests read one cell and give the answers of the brute-force tests ---------------------------------------
namespace
{
	constexpr f32 HIT_SCREEN_WIDTH = 1920.0f;
	constexpr f32 HIT_SCREEN_HEIGHT = 1080.0f;
	// a card is 240 wide: neighbours get close, the jitter makes some overlap
	constexpr f32 HIT_COLUMN_SPACING = 280.0f;
	constexpr f32 HIT_ROW_SPACING = 150.0f;
	constexpr f32 HIT_JITTER = 70.0f;
	constexpr u32 HIT_REROUTE_EVERY = 7;
#ifdef NDEBUG
	constexpr u32 HIT_RANDOM_POINTS = 6000;
	constexpr u32 HIT_MIN_FIELD_HITS = 100;
#else
	// an unoptimized build runs the brute-force answer for every point about 50 times slower: fewer points keep the test inside its time limit
	constexpr u32 HIT_RANDOM_POINTS = 1500;
	// fewer random points find fewer field hits (about 70)
	constexpr u32 HIT_MIN_FIELD_HITS = 50;
#endif
	// a big graph checks every this-many-th card and link on its edges (each point costs a pass over all of them without the grid)
	constexpr u32 HIT_MAX_EDGE_CASES = 300;
	// enough cards that the grid's entry storage has to grow
	constexpr u32 HIT_TOO_MANY_NODES = 9000;
	// the radius the canvas gives HitTestSocket at zoom 1 (CanvasInput.cpp: SOCKET_HIT_RADIUS * 0.8)
	constexpr f32 HIT_PIN_RADIUS = ui::SOCKET_HIT_RADIUS * 0.8f;
	// the hover distance (7) and the slack of the cells (2)
	constexpr f32 HIT_LINK_REACH_PIXELS = 9.0f;
	constexpr ui::Vec2 HIT_SCREEN_SIZE = { .x = HIT_SCREEN_WIDTH, .y = HIT_SCREEN_HEIGHT };

	// Deterministic numbers in [0, 1).
	struct HitRandom
	{
		u32 m_State = 12345;

		f32 Next()
		{
			m_State = m_State * 1664525u + 1013904223u;

			return static_cast<f32>(m_State >> 8) / static_cast<f32>(1u << 24);
		}
	};

	// Cards in rows and columns, pushed about so that some overlap, one reroute in HIT_REROUTE_EVERY, links to the next card and the
	// card below, and frames laid over the cards.
	struct DenseGraph
	{
		std::vector<ui::NodeRow> m_Nodes;
		std::vector<ui::SocketRow> m_Sockets;
		std::vector<ui::LinkRow> m_Links;
		std::vector<ui::FrameRow> m_Frames;
		u32 m_Columns = 1;
		u32 m_Revision = 1;

		ui::GraphView View() const
		{
			ui::GraphView view;
			view.m_Nodes = m_Nodes;
			view.m_Sockets = m_Sockets;
			view.m_Links = m_Links;
			view.m_Frames = m_Frames;
			view.m_Revision = m_Revision;

			return view;
		}
	};

	DenseGraph MakeDenseGraph(u32 nodeCount, u32 columns)
	{
		DenseGraph graph;
		graph.m_Columns = columns;
		HitRandom random;

		for (u32 i = 0; i < nodeCount; ++i)
		{
			const bool isReroute = i % HIT_REROUTE_EVERY == HIT_REROUTE_EVERY - 1;
			ui::NodeRow node;
			node.m_Title = "Node";
			node.m_Flags = isReroute ? ui::NODE_REROUTE : 0;
			node.m_Position =
			{
				.x = static_cast<f32>(i % columns) * HIT_COLUMN_SPACING +
				(random.Next() - 0.5f) * 2.0f * HIT_JITTER,
				.y = static_cast<f32>(i / columns) * HIT_ROW_SPACING +
				(random.Next() - 0.5f) * 2.0f * HIT_JITTER,
			};

			node.m_FirstSocket = static_cast<u32>(graph.m_Sockets.size());
			node.m_OutputCount = 1;
			node.m_InputCount = isReroute ? 1 : 2;
			graph.m_Sockets.push_back({ .m_Name = "Out", .m_Type = ui::SocketType::FLOAT });
			graph.m_Sockets.push_back
			(
				{
					.m_Name = "A",
					.m_Type = ui::SocketType::FLOAT,
					.m_Value = 0.5f,
				}
			);

			if (!isReroute)
			{
				graph.m_Sockets.push_back
				(
					{
						.m_Name = "B",
						.m_Type = ui::SocketType::FLOAT,
						.m_Value = 0.25f,
					}
				);
			}

			graph.m_Nodes.push_back(node);
		}

		const auto inputOf = [&graph](u32 node, u32 input)
		{
			return graph.m_Nodes[node].m_FirstSocket + graph.m_Nodes[node].m_OutputCount + input;
		};

		for (u32 i = 0; i < nodeCount; ++i)
		{
			const u32 outputSocket = graph.m_Nodes[i].m_FirstSocket;

			if (i + 1 < nodeCount && (i + 1) % columns != 0)
			{
				graph.m_Links.push_back
				(
					{
						.m_FromSocket = outputSocket,
						.m_ToSocket = inputOf(i + 1, 0),
					}
				);
			}

			if (i + columns < nodeCount && graph.m_Nodes[i + columns].m_InputCount > 1)
			{
				graph.m_Links.push_back
				(
					{
						.m_FromSocket = outputSocket,
						.m_ToSocket = inputOf(i + columns, 1),
					}
				);
			}
		}

		const f32 worldWidth = static_cast<f32>(columns) * HIT_COLUMN_SPACING;
		const f32 worldHeight = static_cast<f32>(nodeCount / columns + 1) * HIT_ROW_SPACING;

		for (u32 f = 0; f < 6; ++f)
		{
			const f32 t = static_cast<f32>(f) / 6.0f;
			graph.m_Frames.push_back
			(
				{
					.m_Title = "Frame",
					.m_Position = { .x = worldWidth * t * 0.9f, .y = worldHeight * (1.0f - t) * 0.5f },
					.m_Size = { .x = worldWidth * 0.2f + 300.0f, .y = worldHeight * 0.25f + 200.0f },
					.m_NestingDepth = static_cast<u8>(f % 3),
				}
			);
		}

		return graph;
	}

	// The same graph in two canvas states: `m_Grid` with a hit grid over the screen, `m_Brute` without one.
	struct HitScene
	{
		DenseGraph m_Graph;
		ui::CanvasState m_Grid;
		ui::CanvasState m_Brute;
		ui::CanvasOptions m_Options;
		f32 m_PinRadius = HIT_PIN_RADIUS;

		void Prepare(u32 nodeCount, u32 columns, bool isFitted, f32 zoom, ui::Vec2 pan)
		{
			m_Graph = MakeDenseGraph(nodeCount, columns);
			const ui::GraphView view = m_Graph.View();
			ui::View screenView = { .m_Pan = pan, .m_Zoom = zoom };

			m_Grid.m_ScreenSize = HIT_SCREEN_SIZE;
			m_Brute.m_ScreenSize = HIT_SCREEN_SIZE;
			m_Grid.m_View = screenView;
			m_Brute.m_View = screenView;
			ui::ComputeLayout(m_Grid, view);

			if (isFitted)
			{
				screenView = ui::FitViewToRect(m_Grid.m_Bounds, HIT_SCREEN_SIZE, 0.0f, 1.0f);
				m_Grid.m_View = screenView;
				m_Brute.m_View = screenView;
			}

			ui::ComputeLayout(m_Grid, view);
			ui::ComputeLayout(m_Brute, view);
			BuildGrid();
		}

		void BuildGrid()
		{
			const f32 pixelsPerUnit = ui::PixelsPerWorldUnit(m_Grid.m_View);
			m_PinRadius = std::max(HIT_PIN_RADIUS, 9.0f / pixelsPerUnit);
			ui::BuildHitGrid
			(
				m_Grid,
				m_Graph.View(),
				ui::VisibleWorldRect(m_Grid.m_View, HIT_SCREEN_SIZE),
				m_PinRadius,
				HIT_LINK_REACH_PIXELS / pixelsPerUnit
			);
		}

		ui::Vec2 ToScreen(ui::Vec2 world) const
		{
			return ui::WorldToScreen(m_Grid.m_View, m_Grid.m_ScreenOrigin, world);
		}
	};

	struct HitCounts
	{
		u32 m_Points = 0;
		u32 m_Nodes = 0;
		u32 m_Sockets = 0;
		u32 m_Frames = 0;
		u32 m_Links = 0;
		u32 m_Fields = 0;
		u32 m_Mismatches = 0;
	};

	// Compares every hit test through the grid with the same test on the state that has no grid, at world point `world`.
	void CompareHitTests(HitScene& scene, ui::Vec2 world, HitCounts& counts)
	{
		const ui::GraphView view = scene.m_Graph.View();
		const ui::Vec2 screen = scene.ToScreen(world);
		++counts.m_Points;

		const u32 node = ui::HitTestNode(scene.m_Grid, view, world);
		counts.m_Nodes += node != ui::INVALID_INDEX ? 1 : 0;
		counts.m_Mismatches += node != ui::HitTestNode(scene.m_Brute, view, world) ? 1 : 0;

		// the radius of the grid, a smaller one, and one the grid does not cover (tested without the grid)
		for (const f32 radius : { scene.m_PinRadius, scene.m_PinRadius * 0.5f, scene.m_PinRadius * 1.7f })
		{
			const u32 socket = ui::HitTestSocket(scene.m_Grid, view, world, radius);
			counts.m_Sockets += socket != ui::INVALID_INDEX ? 1 : 0;
			counts.m_Mismatches += socket != ui::HitTestSocket(scene.m_Brute, view, world, radius) ? 1 : 0;
		}

		const u32 frame = ui::HitTestFrameHeader(scene.m_Grid, view, world);
		counts.m_Frames += frame != ui::INVALID_INDEX ? 1 : 0;
		counts.m_Mismatches += frame != ui::HitTestFrameHeader(view, world) ? 1 : 0;
		counts.m_Mismatches += frame != ui::HitTestFrameHeader(scene.m_Brute, view, world) ? 1 : 0;

		u32 gridComponent = 99;
		u32 bruteComponent = 99;
		const u32 field = ui::HitTestValueField(scene.m_Grid, view, world, &gridComponent);
		counts.m_Fields += field != ui::INVALID_INDEX ? 1 : 0;
		counts.m_Mismatches += field != ui::HitTestValueField(scene.m_Brute, view, world, &bruteComponent) ? 1 : 0;
		counts.m_Mismatches += field != ui::INVALID_INDEX && gridComponent != bruteComponent ? 1 : 0;

		const u32 link = ui::HitTestLink(scene.m_Grid, view, scene.m_Options, screen);
		counts.m_Links += link != ui::INVALID_INDEX ? 1 : 0;
		counts.m_Mismatches += link != ui::HitTestLink(scene.m_Brute, view, scene.m_Options, screen) ? 1 : 0;
	}

	// Points at random over the screen (and a margin around it, outside the grid's area), then on and around every card edge, socket,
	// value field and link curve: the places a test changes its answer.
	HitCounts CompareAllHitTests(HitScene& scene)
	{
		const u32 nodeStride = static_cast<u32>(scene.m_Graph.m_Nodes.size()) / HIT_MAX_EDGE_CASES + 1;
		const u32 linkStride = static_cast<u32>(scene.m_Graph.m_Links.size()) / HIT_MAX_EDGE_CASES + 1;
		HitCounts counts;
		HitRandom random;
		const ui::GraphView view = scene.m_Graph.View();
		const ui::Rect visible = ui::VisibleWorldRect(scene.m_Grid.m_View, HIT_SCREEN_SIZE);
		const ui::Vec2 size = ui::RectSize(visible);

		for (u32 i = 0; i < HIT_RANDOM_POINTS; ++i)
		{
			CompareHitTests
			(
				scene,
				{
					.x = visible.min.x + (random.Next() * 1.3f - 0.15f) * size.x,
					.y = visible.min.y + (random.Next() * 1.3f - 0.15f) * size.y,
				},
				counts
			);
		}

		const f32 edges[] =
		{
			0.0f,
			0.001f,
			-0.001f,
			3.0f,
			-3.0f,
			scene.m_PinRadius,
			-scene.m_PinRadius,
		};

		for (u32 n = 0; n < view.m_Nodes.size(); n += nodeStride)
		{
			const ui::Rect rect = scene.m_Grid.m_NodeLayouts[n].m_Rect;

			for (const f32 dx : edges)
			{
				for (const f32 dy : edges)
				{
					CompareHitTests(scene, { .x = rect.min.x + dx, .y = rect.min.y + dy }, counts);
					CompareHitTests(scene, { .x = rect.max.x + dx, .y = rect.max.y + dy }, counts);
				}
			}

			const ui::NodeRow& node = view.m_Nodes[n];

			for (u32 s = 0; s < static_cast<u32>(node.m_OutputCount) + node.m_InputCount; ++s)
			{
				const ui::Vec2 pin = scene.m_Grid.m_SocketPositions[node.m_FirstSocket + s];

				for (const f32 dx : edges)
				{
					CompareHitTests(scene, { .x = pin.x + dx, .y = pin.y }, counts);
					CompareHitTests(scene, { .x = pin.x, .y = pin.y + dx }, counts);
				}
			}

			// the value fields, and the places of those that a link hides
			for (u32 input = 0; input < node.m_InputCount; ++input)
			{
				const ui::Rect field = ui::ValueFieldRect(scene.m_Grid, node.m_FirstSocket + node.m_OutputCount + input);
				const ui::Vec2 center = ui::RectCenter(field);

				for (const f32 offset : edges)
				{
					CompareHitTests(scene, { .x = field.min.x + offset, .y = center.y }, counts);
					CompareHitTests(scene, { .x = field.max.x + offset, .y = center.y }, counts);
					CompareHitTests(scene, { .x = center.x, .y = field.min.y + offset }, counts);
					CompareHitTests(scene, { .x = center.x, .y = field.max.y + offset }, counts);
				}
			}
		}

		for (const ui::FrameRow& frame : view.m_Frames)
		{
			for (const f32 dy : edges)
			{
				CompareHitTests
				(
					scene,
					{
						.x = frame.m_Position.x + 5.0f,
						.y = frame.m_Position.y + ui::FRAME_HEADER_HEIGHT + dy,
					},
					counts
				);

				CompareHitTests
				(
					scene,
					{
						.x = frame.m_Position.x + frame.m_Size.x + dy,
						.y = frame.m_Position.y + 5.0f,
					},
					counts
				);
			}
		}

		// along every link, on and beside its curve, in screen pixels
		for (u32 l = 0; l < view.m_Links.size(); l += linkStride)
		{
			const ui::LinkRow& link = view.m_Links[l];
			const ui::Vec2 from = scene.ToScreen(scene.m_Grid.m_SocketPositions[link.m_FromSocket]);
			const ui::Vec2 to = scene.ToScreen(scene.m_Grid.m_SocketPositions[link.m_ToSocket]);
			ui::Bezier curve = ui::MakeLinkCurve(from, to);
			const f32 zoom = ui::PixelsPerWorldUnit(scene.m_Grid.m_View);
			const f32 handle = std::clamp
			(
				std::fabs(to.x - from.x) * 0.5f,
				ui::MIN_LINK_HANDLE_LENGTH * zoom,
				ui::MAX_LINK_HANDLE_LENGTH * zoom
			);

			curve.p1 = { .x = from.x + handle, .y = from.y };
			curve.p2 = { .x = to.x - handle, .y = to.y };

			for (const f32 t : { 0.1f, 0.35f, 0.5f, 0.8f })
			{
				const ui::Vec2 on = ui::EvaluateBezier(curve, t);

				for (const f32 offset : { 0.0f, 3.0f, -3.0f, 6.9f, 7.1f, -7.1f, 8.9f, 12.0f })
				{
					const ui::Vec2 world =
						ui::ScreenToWorld(scene.m_Grid.m_View, scene.m_Grid.m_ScreenOrigin, { .x = on.x, .y = on.y + offset });

					CompareHitTests(scene, world, counts);
				}
			}
		}

		return counts;
	}

	template <typename Body>
	f64 NanosecondsPerCall(u32 repeats, u32 callsPerRepeat, Body&& body)
	{
		const auto start = std::chrono::steady_clock::now();

		for (u32 r = 0; r < repeats; ++r)
		{
			body();
		}

		const auto end = std::chrono::steady_clock::now();

		return static_cast<f64>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()) /
			(static_cast<f64>(repeats) * callsPerRepeat);
	}
} // namespace

TEST_CASE("HitGridGivesTheBruteForceAnswerOnADenseCanvas")
{
	// 288 cards, 6 frames and about 500 links; the view shows the part of the canvas around the top left, so some cards are cut by the
	// edge of the grid and some are outside it
	HitScene scene;
	scene.Prepare(288, 24, false, 1.0f, { .x = -50.0f, .y = -50.0f });
	REQUIRE(scene.m_Grid.m_HitGrid.m_Cards.m_IsReady);
	CHECK(scene.m_Grid.m_HitGrid.m_EntryCount > 0);
	CHECK(!scene.m_Brute.m_HitGrid.m_Cards.m_IsReady);

	const HitCounts counts = CompareAllHitTests(scene);
	CHECK(scene.m_Grid.m_HitGrid.m_Links.m_IsReady);
	CHECK(counts.m_Mismatches == 0);
	// the comparison was not between two empty answers
	CHECK(counts.m_Points > HIT_RANDOM_POINTS);
	CHECK(counts.m_Nodes > 1000);
	CHECK(counts.m_Sockets > 500);
	CHECK(counts.m_Frames > 100);
	CHECK(counts.m_Fields > HIT_MIN_FIELD_HITS);
	CHECK(counts.m_Links > 300);
	std::printf
	(
		"hit grid parity: %u points, %u node hits, %u socket hits, %u frame hits, %u field hits, %u link hits, %u mismatches, %u cell entries\n",
		counts.m_Points,
		counts.m_Nodes,
		counts.m_Sockets,
		counts.m_Frames,
		counts.m_Fields,
		counts.m_Links,
		counts.m_Mismatches,
		scene.m_Grid.m_HitGrid.m_EntryCount
	);
}

TEST_CASE("HitGridGivesTheBruteForceAnswerWhenTheWholeGraphIsShown")
{
	for (const u32 nodeCount : { 240u, 2000u })
	{
		CAPTURE(nodeCount);
		HitScene scene;
		scene.Prepare(nodeCount, nodeCount == 240 ? 20 : 50, true, 1.0f, {});
		const HitCounts counts = CompareAllHitTests(scene);
		CHECK(counts.m_Mismatches == 0);
		CHECK(counts.m_Nodes > 1000);
		std::printf
		(
			"hit grid, %u nodes fitted (zoom %.3f): cards %s, links %s, %u cell entries, %u mismatches\n",
			nodeCount,
			ui::PixelsPerWorldUnit(scene.m_Grid.m_View),
			scene.m_Grid.m_HitGrid.m_Cards.m_IsReady ? "indexed" : "brute force",
			scene.m_Grid.m_HitGrid.m_Links.m_IsReady ? "indexed" : "brute force",
			scene.m_Grid.m_HitGrid.m_EntryCount,
			counts.m_Mismatches
		);
	}
}

TEST_CASE("HitGridGrowsToIndexDense9000NodeCanvas")
{
	// a zoomed-out canvas of 9000 cards grows the hit grid instead of falling back to brute-force scans
	HitScene scene;
	scene.Prepare(HIT_TOO_MANY_NODES, 90, true, 1.0f, {});
	CHECK(scene.m_Grid.m_HitGrid.m_Cards.m_IsReady);
	const HitCounts counts = CompareAllHitTests(scene);
	CHECK(scene.m_Grid.m_HitGrid.m_Links.m_IsReady);
	CHECK(scene.m_Grid.m_HitGrid.m_EntryCount > 8192);
	CHECK(counts.m_Mismatches == 0);
	CHECK(counts.m_Nodes > 1000);
}

TEST_CASE("HitGridSurvivesAnUnchangedLayoutAndIsEmptiedByAChangedOne")
{
	HitScene scene;
	scene.Prepare(288, 24, false, 1.0f, { .x = -50.0f, .y = -50.0f });
	REQUIRE(scene.m_Grid.m_HitGrid.m_Cards.m_IsReady);
	const u32 firstEntry = scene.m_Grid.m_HitGrid.m_Entries[0];

	// the same layout again (the mouse moved over a still canvas): the grid is kept, and building again changes nothing
	ui::ComputeLayout(scene.m_Grid, scene.m_Graph.View());
	CHECK(scene.m_Grid.m_HitGrid.m_Cards.m_IsReady);
	scene.BuildGrid();
	CHECK(scene.m_Grid.m_HitGrid.m_Entries[0] == firstEntry);

	// a card moved: the grid is emptied, and the hit tests find the card where it is now
	const ui::Vec2 oldCenter = ui::RectCenter(scene.m_Grid.m_NodeLayouts[3].m_Rect);
	scene.m_Graph.m_Nodes[3].m_Position.x += 5.0f;
	++scene.m_Graph.m_Revision;
	ui::ComputeLayout(scene.m_Grid, scene.m_Graph.View());
	CHECK(!scene.m_Grid.m_HitGrid.m_Cards.m_IsReady);
	scene.BuildGrid();
	CHECK(scene.m_Grid.m_HitGrid.m_Cards.m_IsReady);
	ui::ComputeLayout(scene.m_Brute, scene.m_Graph.View());
	HitCounts counts;
	CompareHitTests(scene, oldCenter, counts);
	CompareHitTests(scene, { .x = oldCenter.x + 5.0f, .y = oldCenter.y }, counts);
	CHECK(counts.m_Mismatches == 0);

	// a link changed: the grid is emptied, link layer included
	CHECK(scene.m_Grid.m_HitGrid.m_WasBuilt);
	scene.m_Graph.m_Links.pop_back();
	++scene.m_Graph.m_Revision;
	ui::ComputeLayout(scene.m_Grid, scene.m_Graph.View());
	CHECK(!scene.m_Grid.m_HitGrid.m_WasBuilt);
}

TEST_CASE("HitGridReusesStorageAcrossSteadyRebuilds")
{
	HitScene scene;
	scene.Prepare(288, 24, false, 1.0f, { .x = -50.0f, .y = -50.0f });
	MARK_UNUSED(ui::HitTestLink(scene.m_Grid, scene.m_Graph.View(), scene.m_Options, { .x = 400.0f, .y = 300.0f }));

	const void* const entries = scene.m_Grid.m_HitGrid.m_Entries.data();

	// building again, any number of times, reuses the retained entry vector without reallocating
	for (u32 i = 0; i < 50; ++i)
	{
		scene.BuildGrid();
		MARK_UNUSED(ui::HitTestLink(scene.m_Grid, scene.m_Graph.View(), scene.m_Options, { .x = 400.0f, .y = 300.0f }));
	}

	CHECK(scene.m_Grid.m_HitGrid.m_Entries.data() == entries);
	CHECK(scene.m_Grid.m_HitGrid.m_Cards.m_IsReady);
}

TEST_CASE("HitGridMicrobenchmarkAt200And2000Nodes")
{
	constexpr u32 QUERIES = 4096;
#ifdef NDEBUG
	constexpr u32 REPEATS = 20;
	constexpr bool IS_TIMING_COMPARED = true;
#else
	// timings of an unoptimized build compare nothing: a few repeats show that the benchmark runs
	constexpr u32 REPEATS = 2;
	constexpr bool IS_TIMING_COMPARED = false;
#endif

	for (const u32 nodeCount : { 200u, 2000u })
	{
		HitScene scene;
		const u32 columns = nodeCount == 200 ? 20 : 50;
		// the part of the canvas a 1920 x 1080 window shows at its fitted zoom
		scene.Prepare(nodeCount, columns, true, 1.0f, {});
		const ui::GraphView view = scene.m_Graph.View();
		const ui::Rect visible = ui::VisibleWorldRect(scene.m_Grid.m_View, HIT_SCREEN_SIZE);
		const ui::Vec2 size = ui::RectSize(visible);
		HitRandom random;
		std::vector<ui::Vec2> points;

		for (u32 i = 0; i < QUERIES; ++i)
		{
			points.push_back
			(
				{
					.x = visible.min.x + random.Next() * size.x,
					.y = visible.min.y + random.Next() * size.y,
				}
			);
		}

		u32 sink = 0; // keeps the calls from being removed
		const auto time = [&](ui::CanvasState& state, auto&& test)
		{
			return NanosecondsPerCall
			(
				REPEATS,
				QUERIES,
				[&]
				{
					for (const ui::Vec2 point : points)
					{
						sink += test(state, point);
					}
				}
			);
		};

		const auto nodeTest = [&](ui::CanvasState& state, ui::Vec2 p) { return ui::HitTestNode(state, view, p); };

		const auto socketTest = [&](ui::CanvasState& state, ui::Vec2 p) { return ui::HitTestSocket(state, view, p, scene.m_PinRadius); };

		const auto frameTest = [&](ui::CanvasState& state, ui::Vec2 p) { return ui::HitTestFrameHeader(state, view, p); };

		const auto linkTest = [&](ui::CanvasState& state, ui::Vec2 p) { return ui::HitTestLink(state, view, scene.m_Options, scene.ToScreen(p)); };

		// a hover frame over a still canvas: ComputeLayout finds nothing changed and BuildHitGrid keeps the grid
		const f64 keptMicroseconds = NanosecondsPerCall
		(
			REPEATS,
			1,
			[&]
			{
				ui::ComputeLayout(scene.m_Grid, view);
				scene.BuildGrid();
			}
		) *
			0.001;
		const f64 recomputeMicroseconds = NanosecondsPerCall
		(
			REPEATS,
			1,
			[&] { ui::ComputeLayout(scene.m_Brute, view); }
		) *
			0.001;

		const f64 nodeBrute = time(scene.m_Brute, nodeTest);
		const f64 nodeGrid = time(scene.m_Grid, nodeTest);
		const f64 socketBrute = time(scene.m_Brute, socketTest);
		const f64 socketGrid = time(scene.m_Grid, socketTest);
		const f64 frameBrute = time(scene.m_Brute, frameTest);
		const f64 frameGrid = time(scene.m_Grid, frameTest);
		MARK_UNUSED(linkTest(scene.m_Grid, points[0])); // builds the link layer once
		const f64 linkBrute = time(scene.m_Brute, linkTest);
		const f64 linkGrid = time(scene.m_Grid, linkTest);
		const f64 buildMicroseconds = NanosecondsPerCall
		(
			REPEATS,
			1,
			[&]
			{
				ui::InvalidateHitGrid(scene.m_Grid.m_HitGrid);
				scene.BuildGrid();
			}
		) *
			0.001;
		const f64 linkBuildMicroseconds = NanosecondsPerCall
		(
			REPEATS,
			1,
			[&]
			{
				ui::InvalidateHitGrid(scene.m_Grid.m_HitGrid);
				scene.BuildGrid();
				MARK_UNUSED(linkTest(scene.m_Grid, points[0]));
			}
		) *
			0.001;

		std::printf
		(
			"hit grid benchmark, %u nodes, %zu links, zoom %.3f, cards %s, links %s (%u / %zu cell entries)\n"
			"  node test   brute %8.1f ns   grid %8.1f ns   %6.1fx\n"
			"  socket test brute %8.1f ns   grid %8.1f ns   %6.1fx\n"
			"  frame test  brute %8.1f ns   grid %8.1f ns   %6.1fx\n"
			"  link test   brute %8.1f ns   grid %8.1f ns   %6.1fx\n"
			"  build from scratch: cards and frames %.1f us, with the link layer %.1f us; hover frame over a still canvas: ComputeLayout + BuildHitGrid %.1f us, ComputeLayout alone %.1f us (sink %u)\n",
			nodeCount,
			view.m_Links.size(),
			ui::PixelsPerWorldUnit(scene.m_Grid.m_View),
			scene.m_Grid.m_HitGrid.m_Cards.m_IsReady ? "indexed" : "brute force",
			scene.m_Grid.m_HitGrid.m_Links.m_IsReady ? "indexed" : "brute force",
			scene.m_Grid.m_HitGrid.m_EntryCount,
			scene.m_Grid.m_HitGrid.m_Entries.capacity(),
			nodeBrute,
			nodeGrid,
			nodeBrute / nodeGrid,
			socketBrute,
			socketGrid,
			socketBrute / socketGrid,
			frameBrute,
			frameGrid,
			frameBrute / frameGrid,
			linkBrute,
			linkGrid,
			linkBrute / linkGrid,
			buildMicroseconds,
			linkBuildMicroseconds,
			keptMicroseconds,
			recomputeMicroseconds,
			sink
		);

		if (scene.m_Grid.m_HitGrid.m_Cards.m_IsReady)
		{
			// a loose bound (the real ratio is far larger): the grid must not be slower than looking at every card
			CHECK((!IS_TIMING_COMPARED || nodeGrid < nodeBrute));
			CHECK((!IS_TIMING_COMPARED || socketGrid < socketBrute));
		}
	}
}

// ---- GPU-driven canvas (CanvasGPU.h) ------------------------------------------------------------------------------------------

namespace
{
	// Stands for the host's draw callback: the tests read the commands the canvas records, nothing is drawn.
	void NoOpGPUCallback(const ImDrawList*, const ImDrawCmd*) {}

	void EnableGPUCanvas(HeadlessCanvas& canvas)
	{
		canvas.m_Options.m_Gpu.m_DrawCallback = NoOpGPUCallback;
	}

	// Empties the pending ranges the way a host that uploaded every frame slot does.
	void ConsumePendingRanges(ui::CanvasGPUScene& scene)
	{
		for (u32 slot = 0; slot < ui::CANVAS_GPU_FRAME_SLOTS; ++slot)
		{
			scene.m_Nodes.m_Pending[slot].clear();
			scene.m_Wires.m_Pending[slot].clear();
			scene.m_Pins.m_Pending[slot].clear();
		}
	}

	u32 PendingRangeCount(const ui::CanvasGPUScene& scene)
	{
		u32 count = 0;

		for (u32 slot = 0; slot < ui::CANVAS_GPU_FRAME_SLOTS; ++slot)
		{
			count += static_cast<u32>
			(
				scene.m_Nodes.m_Pending[slot].size() + scene.m_Wires.m_Pending[slot].size() +
				scene.m_Pins.m_Pending[slot].size()
			);
		}

		return count;
	}

	u32 CountGPUCommands(const ui::CanvasGPUScene& scene, ui::CanvasGPUCommandType commandType)
	{
		u32 count = 0;

		for (const ui::CanvasGPUCommand& command : scene.m_Commands)
		{
			count += command.m_Type == commandType ? 1u : 0u;
		}

		return count;
	}

	constexpr f32 PAN_STEP = 37.0f; // world units
	constexpr f32 ZOOM_FACTOR = 1.5f;
} // namespace

TEST_CASE("GPU canvas records have the std430 sizes and offsets of the shader")
{
	CHECK(sizeof(ui::NodeGPU) == 64);
	CHECK(sizeof(ui::WireGPU) == 64);
	CHECK(sizeof(ui::PinGPU) == 48);
	CHECK(offsetof(ui::NodeGPU, m_BodyColor) == 32);
	CHECK(offsetof(ui::NodeGPU, m_Flags) == 48);
	CHECK(offsetof(ui::WireGPU, m_FromColor) == 48);
	CHECK(offsetof(ui::PinGPU, m_Flags) == 32);
}

TEST_CASE("GPU canvas draws the grid and the cards through callbacks, without CPU grid dots")
{
	HeadlessCanvas cpuCanvas;
	cpuCanvas.DrawFrame();
	const u32 dotColor = ui::ThemeColor(ui::ColorRole::CANVAS_DOT);
	const int cpuDots = CountVerticesOfColor(dotColor);
	REQUIRE(cpuDots > 0);

	HeadlessCanvas canvas;
	EnableGPUCanvas(canvas);
	canvas.DrawFrame();
	const ui::CanvasGPUScene& scene = canvas.m_State.m_GpuScene;
	CHECK(CountVerticesOfColor(dotColor) == 0);
	CHECK(CountGPUCommands(scene, ui::CanvasGPUCommandType::GRID) == 1);
	CHECK(CountGPUCommands(scene, ui::CanvasGPUCommandType::WIRES) == 1);
	CHECK(CountGPUCommands(scene, ui::CanvasGPUCommandType::NODES) == 1);
	CHECK(scene.m_Nodes.m_Records.size() == canvas.m_Nodes.size());
	CHECK(scene.m_Wires.m_Records.size() == canvas.m_Links.size());
	REQUIRE(scene.m_Commands.size() == 3);
	// grid, then links, then cards; the one card batch covers every card and every pin
	CHECK(scene.m_Commands[0].m_Type == ui::CanvasGPUCommandType::GRID);
	CHECK(scene.m_Commands[1].m_Type == ui::CanvasGPUCommandType::WIRES);
	CHECK(scene.m_Commands[2].m_Type == ui::CanvasGPUCommandType::NODES);
	CHECK(scene.m_Commands[2].m_Count == canvas.m_Nodes.size());
	CHECK(scene.m_Commands[2].m_PinCount == scene.m_Pins.m_Records.size());
}

// The first card's text waits in the text batch while its neighbour, close enough to touch its shadow, starts a new card batch.
// A card over the first one brings that text out, so its own body must come in a batch after the text.
TEST_CASE("GPU canvas draws a card over the text of the card below it, also beside a near neighbour")
{
	constexpr f32 NEAR_GAP = 12.0f; // world units: inside the reach of a shadow and a pin, outside the card
	constexpr f32 COVERING_LEFT = -130.0f; // covers the title of the first card and stays clear of the neighbour
	HeadlessCanvas canvas;
	EnableGPUCanvas(canvas);
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MSDFTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMSDFText(canvas.m_Ui, &backend, &backend, &backend);
	canvas.m_Nodes[TARGET_NODE].m_Position = { .x = ui::NODE_WIDTH + NEAR_GAP, .y = 0.0f };
	AddCardAt(canvas, ui::Vec2{ .x = COVERING_LEFT, .y = 0.0f });
	canvas.DrawFrame();

	u32 textRuns = 0;
	u32 cardBatchesAfterText = 0;

	for (const ImDrawList* list : ImGui::GetDrawData()->CmdLists)
	{
		for (const ImDrawCmd& command : list->CmdBuffer)
		{
			textRuns += command.UserCallback == BeginTestMSDF ? 1u : 0u;
			const bool isAfterText = textRuns > 0;
			cardBatchesAfterText += isAfterText && command.UserCallback == NoOpGPUCallback ? 1u : 0u;
		}
	}

	CHECK(textRuns == 2); // the text of the two lower cards, then that of the covering card
	CHECK(cardBatchesAfterText == 1);
}

TEST_CASE("GPU canvas pan and zoom change only the camera: no record is written")
{
	HeadlessCanvas canvas;
	EnableGPUCanvas(canvas);
	canvas.DrawFrame();
	canvas.DrawFrame();
	ui::CanvasGPUScene& scene = canvas.m_State.m_GpuScene;
	REQUIRE(PendingRangeCount(scene) > 0); // the first upload
	ConsumePendingRanges(scene);
	const f32 translateBefore = scene.m_View.m_TranslateX;
	const f32 scaleBefore = scene.m_View.m_Scale;

	canvas.m_State.m_View.m_Pan.x += PAN_STEP;
	canvas.DrawFrame();
	canvas.m_State.m_View.m_Zoom *= ZOOM_FACTOR;
	canvas.DrawFrame();

	CHECK(PendingRangeCount(scene) == 0); // 0 bytes of nodes, wires and pins
	CHECK(scene.m_View.m_TranslateX != translateBefore);
	CHECK(scene.m_View.m_Scale != scaleBefore);
}

TEST_CASE("GPU canvas writes only the records a graph edit changed")
{
	HeadlessCanvas canvas;
	EnableGPUCanvas(canvas);
	canvas.DrawFrame();
	canvas.DrawFrame();
	ui::CanvasGPUScene& scene = canvas.m_State.m_GpuScene;
	ConsumePendingRanges(scene);

	canvas.m_Nodes[SOURCE_NODE].m_Flags = ui::NODE_BYPASSED;
	++canvas.m_Revision;
	canvas.DrawFrame();

	REQUIRE(scene.m_Nodes.m_Pending[0].size() == 1);
	CHECK(scene.m_Nodes.m_Pending[0][0].m_First == SOURCE_NODE);
	CHECK(scene.m_Nodes.m_Pending[0][0].m_Count == 1);
	CHECK(scene.m_Wires.m_Pending[0].empty());
	CHECK(scene.m_Nodes.m_Pending[0].size() == scene.m_Nodes.m_Pending[1].size());
}

TEST_CASE("GPU canvas ends a card batch where a later card covers an earlier one")
{
	HeadlessCanvas canvas;
	EnableGPUCanvas(canvas);
	// on top of SOURCE_NODE, a little lower, as in the MSDF overlap test
	AddCardAt(canvas, ui::Vec2{ .x = 20.0f, .y = 30.0f });
	canvas.DrawFrame();
	const ui::CanvasGPUScene& scene = canvas.m_State.m_GpuScene;
	std::vector<ui::CanvasGPUCommand> batches;

	for (const ui::CanvasGPUCommand& command : scene.m_Commands)
	{
		if (command.m_Type == ui::CanvasGPUCommandType::NODES)
		{
			batches.push_back(command);
		}
	}

	// every card exactly once, in index order, and the covering card (the last) starts a batch after the card it covers
	REQUIRE(batches.size() >= 2);
	u32 next = 0;

	for (const ui::CanvasGPUCommand& batch : batches)
	{
		CHECK(batch.m_First == next);
		CHECK(batch.m_Count > 0);
		next = batch.m_First + batch.m_Count;
	}

	CHECK(next == canvas.m_Nodes.size());
	CHECK(batches.back().m_First + batches.back().m_Count == canvas.m_Nodes.size());
	CHECK(batches.back().m_First > SOURCE_NODE);
}

TEST_CASE("GPU canvas keeps the MSDF text flush order of a card covered by a later card")
{
	HeadlessCanvas canvas;
	EnableGPUCanvas(canvas);
	const ui::MSDFAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MSDFTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMSDFText(canvas.m_Ui, &backend, &backend, &backend);
	AddCardAt(canvas, ui::Vec2{ .x = 20.0f, .y = 30.0f });
	// the source card's text is flushed before the covering card's shapes, as without the GPU path
	CHECK(DrawCanvasWithMSDFText(canvas) == 2);
	CHECK(CountGPUCommands(canvas.m_State.m_GpuScene, ui::CanvasGPUCommandType::NODES) >= 2);
	ui::SetMSDFText(canvas.m_Ui, nullptr, nullptr, nullptr);
}

TEST_CASE("GPU canvas pending ranges that collapse still cover edits made out of order")
{
	constexpr u32 HIGH_RECORD = 1000;
	constexpr u32 SCATTERED_RECORDS = ui::CANVAS_GPU_MAX_RANGES + 6;
	std::vector<ui::CanvasGPURange> ranges;
	ui::AddPendingRange(ranges, HIGH_RECORD, 1);

	// separate low records after a high one: more ranges than the bound, so they collapse into one cover
	for (u32 index = 0; index < SCATTERED_RECORDS; ++index)
	{
		ui::AddPendingRange(ranges, index * 2, 1);
	}

	REQUIRE(!ranges.empty());
	CHECK(ranges.size() <= ui::CANVAS_GPU_MAX_RANGES);

	for (u32 record = 0; record < SCATTERED_RECORDS * 2; record += 2)
	{
		bool isCovered = false;

		for (const ui::CanvasGPURange& range : ranges)
		{
			isCovered = isCovered || (record >= range.m_First && record < range.m_First + range.m_Count);
		}

		CHECK(isCovered);
	}
}

// What one steady canvas frame costs by view, CPU path, nothing changed since the last frame: at the lowest zoom (low level of
// detail; shows every card of the small scene and the part of the large one that fits the display), at zoom 1 with a few cards
// in view, and with none in view (the cost of rejecting every card and link). It prints microseconds per frame together with
// the cards and links drawn, which shows what the per-link and per-card scans before rejection cost.
TEST_CASE("CanvasFrameCostByViewAt200And2000Cards")
{
#ifdef NDEBUG
	constexpr u32 REPEATS = 30;
#else
	// an unoptimized build compares nothing: a couple of frames show that the benchmark runs
	constexpr u32 REPEATS = 2;
#endif
	constexpr u32 CHAIN_LENGTH = 10; // cards per linked column
	static_assert(ui::MIN_ZOOM < ui::CANVAS_LOD_LOW_ZOOM);
	constexpr f32 FAR_AWAY = ui::MAX_PAN_DISTANCE; // world units: the view is moved here to see nothing

	struct View
	{
		const char* m_Name;
		f32 m_Zoom;
		ui::Vec2 m_Pan;
	};

	for (const u32 cardCount : { 200u, 2000u })
	{
		HeadlessCanvas canvas;

		for (u32 column = 0; column < cardCount / CHAIN_LENGTH; ++column)
		{
			u32 previousOutput = ui::INVALID_INDEX;

			for (u32 row = 0; row < CHAIN_LENGTH; ++row)
			{
				AddChainedCardAt
				(
					canvas,
					ui::Vec2
					{
						.x = static_cast<f32>(column) * SEPARATE_CARD_SPACING,
						.y = SEPARATE_CARD_SPACING + static_cast<f32>(row) * SEPARATE_CARD_SPACING,
					},
					previousOutput
				);

				previousOutput = static_cast<u32>(canvas.m_Sockets.size() - 2);
			}
		}

		const View views[] =
		{
			{
				.m_Name = "lowest zoom, low detail",
				.m_Zoom = ui::MIN_ZOOM,
				.m_Pan = { .x = 0.0f, .y = 0.0f },
			},
			{
				.m_Name = "zoom 1, a few in view",
				.m_Zoom = 1.0f,
				.m_Pan = { .x = 0.0f, .y = 0.0f },
			},
			{
				.m_Name = "none in view",
				.m_Zoom = 1.0f,
				.m_Pan = { .x = FAR_AWAY, .y = FAR_AWAY },
			},
		};

		for (const View& view : views)
		{
			canvas.m_State.m_View.m_Zoom = view.m_Zoom;
			canvas.m_State.m_View.m_Pan = view.m_Pan;
			canvas.DrawFrame();
			canvas.DrawFrame(); // the layout and the hit grid are built; the timed frames change nothing
			const f64 microseconds = NanosecondsPerCall
			(
				REPEATS,
				1,
				[&] { canvas.DrawFrame(); }
			) *
				0.001;
			std::printf
			(
				"canvas frame, %u cards, %s: %.1f us (%u cards and %u links drawn)\n",
				cardCount,
				view.m_Name,
				microseconds,
				canvas.m_State.m_Stats.m_VisibleNodeCount,
				canvas.m_State.m_Stats.m_VisibleLinkCount
			);

			// check that the view shows what its printed label says
			const u32 visibleNodes = canvas.m_State.m_Stats.m_VisibleNodeCount;
			const bool isNoneView = view.m_Pan.x == FAR_AWAY;

			if (isNoneView)
			{
				CHECK(visibleNodes == 0);
				CHECK(canvas.m_State.m_Stats.m_VisibleLinkCount == 0);
			}
			else
			{
				CHECK(visibleNodes > 0);
			}

			if (view.m_Zoom == 1.0f && !isNoneView)
			{
				CHECK(visibleNodes < cardCount);
			}
		}
	}
}

// Prints the cost of one FindLinkedSockets call on 2000 chained cards, and how many 64-byte cache lines a scan over the card
// rows touches.
TEST_CASE("CanvasLinkedSocketScanAndNodeRowSizeAt2000Cards")
{
#ifdef NDEBUG
	constexpr u32 REPEATS = 200;
#else
	constexpr u32 REPEATS = 2;
#endif
	constexpr u32 CARD_COUNT = 2000;
	constexpr u32 CHAIN_LENGTH = 10;
	constexpr u32 CACHE_LINE_BYTES = 64;
	HeadlessCanvas canvas;

	for (u32 column = 0; column < CARD_COUNT / CHAIN_LENGTH; ++column)
	{
		u32 previousOutput = ui::INVALID_INDEX;

		for (u32 row = 0; row < CHAIN_LENGTH; ++row)
		{
			AddChainedCardAt(canvas, ui::Vec2{ .x = static_cast<f32>(column), .y = static_cast<f32>(row) }, previousOutput);
			previousOutput = static_cast<u32>(canvas.m_Sockets.size() - 2);
		}
	}

	const ui::GraphView view = canvas.View();
	size_t linkedCount = 0;
	u64 sink = 0; // read after the timed loop, so the scan cannot be optimized away
	const auto scanLinkedSockets = [&]
	{
		const std::vector<u8> linked = ui::FindLinkedSockets(view);
		linkedCount = linked.size();
		sink += linked.empty() ? 0u : linked[linked.size() / 2];
	};

	const f64 microseconds = NanosecondsPerCall(REPEATS, 1, scanLinkedSockets) * 0.001;
	const std::vector<u8> linkedOnce = ui::FindLinkedSockets(view);
	const size_t markedCount = static_cast<size_t>(std::count_if
	(
		linkedOnce.begin(),
		linkedOnce.end(),
		[](u8 isLinked) { return isLinked != 0; }
	));

	const size_t rowBytes = sizeof(ui::NodeRow);
	const size_t layoutBytes = sizeof(ui::NodeLayout);
	std::printf
	(
		"FindLinkedSockets: %.1f us per call for %zu sockets and %zu links; NodeRow %zu bytes (%.2f cache lines per row, "
		"%zu KiB for %u rows), NodeLayout %zu bytes; scan sink %llu\n",
		microseconds,
		linkedCount,
		view.m_Links.size(),
		rowBytes,
		static_cast<double>(rowBytes) / CACHE_LINE_BYTES,
		rowBytes * CARD_COUNT / 1024,
		CARD_COUNT,
		layoutBytes,
		static_cast<unsigned long long>(sink)
	);

	CHECK(linkedCount == view.m_Sockets.size());
	CHECK(markedCount > 0);
}

// What the layout rebuild costs while a node is dragged.
//
// Why it rebuilds:
//   - A move bypasses the layout cache (ComputeLayout checks DragType::MOVE).
//   - So every frame of the drag reads every NodeRow, SocketRow and LinkRow again.
//   - Nothing changes between the timed calls, so the hit grid stays valid and the time is the rebuild itself.
//
// Output:
//   - It prints microseconds per rebuild and per card with the bytes of the rows read.
//   - It also prints the cost of the same call when the cache holds.
//   - The "ui.layout" profile zone shows the same cost in a trace.
TEST_CASE("CanvasLayoutRebuildDuringNodeDragAt200And2000And10000Cards")
{
#ifdef NDEBUG
	constexpr u32 REPEATS = 100;
	constexpr u32 CACHE_HIT_REPEATS = 1'000'000; // a hit takes a few nanoseconds: a clock tick would be most of a short loop
#else
	// an unoptimized build compares nothing: a couple of calls show that the benchmark runs
	constexpr u32 REPEATS = 2;
	constexpr u32 CACHE_HIT_REPEATS = 2;
#endif
	constexpr u32 CHAIN_LENGTH = 10; // cards per linked column

	for (const u32 cardCount : { 200u, 2000u, 10000u })
	{
		HeadlessCanvas canvas;

		for (u32 column = 0; column < cardCount / CHAIN_LENGTH; ++column)
		{
			u32 previousOutput = ui::INVALID_INDEX;

			for (u32 row = 0; row < CHAIN_LENGTH; ++row)
			{
				AddChainedCardAt
				(
					canvas,
					ui::Vec2
					{
						.x = static_cast<f32>(column) * SEPARATE_CARD_SPACING,
						.y = static_cast<f32>(row) * SEPARATE_CARD_SPACING,
					},
					previousOutput
				);

				previousOutput = static_cast<u32>(canvas.m_Sockets.size() - 2);
			}
		}

		const ui::GraphView view = canvas.View();
		ui::CanvasState& state = canvas.m_State;
		state.m_DragType = ui::DragType::MOVE;
		ui::ComputeLayout(state, view); // sizes the layout and hit grid inputs: the timed calls change nothing
		REQUIRE(state.m_NodeLayouts.size() == view.m_Nodes.size());
		const f64 dragNanoseconds = NanosecondsPerCall
		(
			REPEATS,
			1,
			[&] { ui::ComputeLayout(state, view); }
		);

		state.m_DragType = ui::DragType::NONE;
		ui::ComputeLayout(state, view); // the first call after a drag rebuilds once and fills the cache
		// A view with revision 0 never fills the cache: the loop below would then rebuild the whole layout on each of its
		// CACHE_HIT_REPEATS calls instead of timing a hit.
		REQUIRE(view.m_Revision != 0);
		REQUIRE(state.m_LayoutCache.m_IsValid);
		const f64 cachedNanoseconds = NanosecondsPerCall
		(
			CACHE_HIT_REPEATS,
			1,
			[&] { ui::ComputeLayout(state, view); }
		);

		std::printf
		(
			"layout rebuild, %u cards, node drag: %.1f us (%.1f ns per node); cache hit: %.3f us; rows: NodeRow %zu B x %zu, "
			"SocketRow %zu B x %zu, LinkRow %zu B x %zu\n",
			cardCount,
			dragNanoseconds * 0.001,
			dragNanoseconds / static_cast<f64>(view.m_Nodes.size()),
			cachedNanoseconds * 0.001,
			sizeof(ui::NodeRow),
			view.m_Nodes.size(),
			sizeof(ui::SocketRow),
			view.m_Sockets.size(),
			sizeof(ui::LinkRow),
			view.m_Links.size()
		);

		CHECK(view.m_Nodes.size() == cardCount + 2u); // the two cards every headless canvas starts with
		CHECK(state.m_NodeLayouts.size() == view.m_Nodes.size());
	}
}

// Dear ImGui releases every button and drops the mouse position when the window loses focus (Alt+Tab, a dialog).
TEST_CASE("UiAFocusLossEndsANodeDragWhereTheCursorWasLastSeen")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);

	ImGui::GetIO().AddFocusEvent(false);
	canvas.DrawFrame();

	CHECK(canvas.m_State.m_DragType == ui::DragType::NONE);
	CHECK(canvas.m_MovedNodeCount == 1);
	CHECK(std::fabs(canvas.m_MoveDelta.x) < WORLD_TOLERANCE);
	CHECK(std::fabs(canvas.m_MoveDelta.y - DRAG_PIXELS) < WORLD_TOLERANCE);
}

TEST_CASE("UiAFocusLossDuringAValueDragKeepsTheLastValue")
{
	HeadlessCanvas canvas;
	canvas.m_Sockets[FREE_FLOAT_SOCKET].m_HasValue = true;
	++canvas.m_Revision;
	canvas.DrawFrame();
	const ui::Vec2 field = canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)));
	canvas.MoveMouse(field);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(field + ui::Vec2{ .x = DRAG_PIXELS, .y = 0.0f });
	const f32 dragged = canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value;
	REQUIRE(dragged > FREE_FLOAT_START);

	ImGui::GetIO().AddFocusEvent(false);
	canvas.DrawFrame();

	CHECK(canvas.m_State.m_DragType == ui::DragType::NONE);
	CHECK(std::fabs(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value - dragged) < VALUE_TOLERANCE);
}

TEST_CASE("UiAFocusLossDuringARightDragLeavesTheViewWhereItIs")
{
	HeadlessCanvas canvas;
	const ui::Vec2 start = canvas.ScreenPoint({ .x = 200.0f, .y = 300.0f });
	canvas.MoveMouse(start);
	canvas.SetButton(RIGHT_BUTTON, true);
	const ui::Vec2 pan = canvas.m_State.m_View.m_Pan;

	ImGui::GetIO().AddFocusEvent(false);
	canvas.DrawFrame();

	CHECK(canvas.m_State.m_DragType == ui::DragType::NONE);
	CHECK(std::fabs(canvas.m_State.m_View.m_Pan.x - pan.x) < WORLD_TOLERANCE);
	CHECK(std::fabs(canvas.m_State.m_View.m_Pan.y - pan.y) < WORLD_TOLERANCE);
}

TEST_CASE("UiAPressCutOffByAFocusLossIsNoClick")
{
	HeadlessCanvas canvas;
	canvas.SetKey(ImGuiMod_Alt, true);
	canvas.MoveMouse(LinkMiddle(canvas));
	canvas.SetButton(LEFT_BUTTON, true);

	ImGui::GetIO().AddFocusEvent(false);
	canvas.DrawFrame();

	CHECK(canvas.m_State.m_DragType == ui::DragType::NONE);
	CHECK(canvas.m_ChangedLinkCount == 0);
}

TEST_CASE("UiALinkIsPickedUpFromThePinOfACollapsedCard")
{
	HeadlessCanvas canvas;
	canvas.m_Nodes[TARGET_NODE].m_Flags = ui::NODE_COLLAPSED;
	++canvas.m_Revision;
	canvas.DrawFrame();

	// the collapsed card has one input pin, and the link into its first input ends on it
	const ui::Vec2 pin = StartLinkPickUp(canvas);
	canvas.MoveMouse(pin + ui::Vec2{ .x = -DRAG_PIXELS, .y = DRAG_PIXELS * 3.0f });
	canvas.SetButton(LEFT_BUTTON, false);

	CHECK(canvas.m_RemovedLinks == std::vector<u32>{ 0u });
	CHECK(canvas.m_EmptyDropCount == 0);
}

TEST_CASE("UiALinkDroppedOnThePinOfACollapsedCardTakesAnInputThatFits")
{
	HeadlessCanvas canvas;
	canvas.m_Links.clear();
	canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Type = ui::SocketType::SHADER; // the last input does not take a float
	canvas.m_Nodes[TARGET_NODE].m_Flags = ui::NODE_COLLAPSED;
	++canvas.m_Revision;
	canvas.DrawFrame();

	canvas.MoveMouse(canvas.ScreenPoint(canvas.m_State.m_SocketPositions[0]));
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(canvas.ScreenPoint(canvas.m_State.m_SocketPositions[LINKED_SOCKET]));
	canvas.SetButton(LEFT_BUTTON, false);

	CHECK(canvas.m_ChangedLinkCount == 1);
	CHECK(canvas.m_State.m_DragType == ui::DragType::NONE);
}

TEST_CASE("UiAFrameMovesInTheMinimapWhileItIsDragged")
{
	constexpr u8 MINIMAP_FRAME_ALPHA = 45; // CanvasOverlay.cpp
	HeadlessCanvas canvas;
	canvas.m_Options.m_ShowMinimap = true;
	canvas.m_Frames.push_back
	(
		{
			.m_Title = "Group",
			.m_Position = { .x = -40.0f, .y = -60.0f },
			.m_Size = { .x = 300.0f, .y = 260.0f },
		}
	);

	++canvas.m_Revision;
	canvas.DrawFrame();

	const u32 frameColor = ui::WithAlpha(ui::FrameColor(0), MINIMAP_FRAME_ALPHA);
	const ui::Vec2 header = canvas.ScreenPoint(canvas.m_Frames[0].m_Position + HEADER_OFFSET);
	canvas.MoveMouse(header);
	canvas.SetButton(LEFT_BUTTON, true);
	const ui::Rect before = DrawnBounds(frameColor);
	REQUIRE(before.min.y < before.max.y);

	canvas.MoveMouse(header + ui::Vec2{ .x = 0.0f, .y = DRAG_PIXELS });
	REQUIRE(canvas.m_State.m_DragType == ui::DragType::MOVE);
	canvas.DrawFrame(); // the cards and the frame follow in the next picture
	CHECK(DrawnBounds(frameColor).min.y > before.min.y + 1.0f);
}

TEST_CASE("UiAColourSwatchOfACardShowsTheDisplayColour")
{
	HeadlessCanvas canvas;
	canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Type = ui::SocketType::COLOR;
	canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Color =
	{
		.r = 0.5f,
		.g = 0.5f,
		.b = 0.5f,
		.a = 1.0f,
	};

	++canvas.m_Revision;
	canvas.DrawFrame();

	// linear 0.5 is 186 of 255 on the screen, as in the picture of the card
	const ui::Rect swatch = DrawnBounds(IM_COL32(186, 186, 186, 255));
	CHECK(swatch.min.x < swatch.max.x);
}

TEST_CASE("UiADraggedFrameStaysWithItsCards")
{
	constexpr u8 MINIMAP_FRAME_ALPHA = 45; // CanvasOverlay.cpp
	HeadlessCanvas canvas;
	canvas.m_Options.m_ShowMinimap = true;
	canvas.m_Frames.push_back
	(
		{
			.m_Title = "Group",
			.m_Position = { .x = -40.0f, .y = -60.0f },
			.m_Size = { .x = 300.0f, .y = 260.0f },
		}
	);

	++canvas.m_Revision;
	canvas.DrawFrame();

	const u32 frameColor = ui::WithAlpha(ui::FrameColor(0), MINIMAP_FRAME_ALPHA);
	const f32 cardStart = canvas.m_State.m_NodeLayouts[SOURCE_NODE].m_Rect.min.y;
	const f32 frameStart = DrawnBounds(frameColor).min.y;
	const ui::Vec2 header = canvas.ScreenPoint(canvas.m_Frames[0].m_Position + HEADER_OFFSET);
	canvas.MoveMouse(header);
	canvas.SetButton(LEFT_BUTTON, true);

	// in the picture of the move itself neither has moved yet
	canvas.MoveMouse(header + ui::Vec2{ .x = 0.0f, .y = DRAG_PIXELS });
	CHECK(canvas.m_State.m_NodeLayouts[SOURCE_NODE].m_Rect.min.y == cardStart);
	CHECK(DrawnBounds(frameColor).min.y == frameStart);

	// in the picture of the release both stand where the drag has brought them
	canvas.SetButton(LEFT_BUTTON, false);
	REQUIRE(canvas.m_State.m_DragType == ui::DragType::NONE);
	CHECK(canvas.m_State.m_NodeLayouts[SOURCE_NODE].m_Rect.min.y > cardStart + 1.0f);
	CHECK(DrawnBounds(frameColor).min.y > frameStart + 1.0f);
}

TEST_CASE("UiADoubleClickOnALinkOrWithSpaceHeldIsNotOneOnTheEmptyCanvas")
{
	HeadlessCanvas canvas;
	ClickAt(canvas, LinkMiddle(canvas));
	canvas.SetButton(LEFT_BUTTON, true);
	CHECK_FALSE(canvas.m_Events.m_WasEmptyDoubleClicked);
	canvas.SetButton(LEFT_BUTTON, false);

	// above the cards there is only canvas; Space makes the button pan
	const ui::Vec2 emptyCanvas = canvas.ScreenPoint({ .x = -50.0f, .y = -50.0f });
	canvas.SetKey(ImGuiKey_Space, true);
	ClickAt(canvas, emptyCanvas);
	canvas.SetButton(LEFT_BUTTON, true);
	CHECK_FALSE(canvas.m_Events.m_WasEmptyDoubleClicked);
	canvas.SetButton(LEFT_BUTTON, false);
	canvas.SetKey(ImGuiKey_Space, false);
}

TEST_CASE("UiADoubleClickOnAFrameTitleIsNotOneOnTheEmptyCanvas")
{
	HeadlessCanvas canvas;
	canvas.m_Frames.push_back
	(
		{
			.m_Title = "Group",
			.m_Position = { .x = -40.0f, .y = -60.0f },
			.m_Size = { .x = 300.0f, .y = 260.0f },
		}
	);

	++canvas.m_Revision;
	canvas.DrawFrame();

	// above the frame there is only canvas
	const ui::Vec2 title = canvas.m_Frames[0].m_Position + HEADER_OFFSET;
	const ui::Vec2 emptyCanvas = canvas.m_Frames[0].m_Position - HEADER_OFFSET;

	for (const bool isOnTitle : { true, false })
	{
		canvas.MoveMouse(canvas.ScreenPoint(isOnTitle ? title : emptyCanvas));
		canvas.SetButton(LEFT_BUTTON, true);
		canvas.SetButton(LEFT_BUTTON, false);
		canvas.SetButton(LEFT_BUTTON, true);
		CHECK(canvas.m_Events.m_WasEmptyDoubleClicked == !isOnTitle);
		canvas.SetButton(LEFT_BUTTON, false);
	}
}

TEST_CASE("UiTheHintOfAnEmptyCanvasFollowsTheUIScale")
{
	constexpr f32 DOUBLE_SCALE = 2.0f;
	HeadlessCanvas canvas;
	canvas.m_Nodes.clear();
	canvas.m_Sockets.clear();
	canvas.m_Links.clear();
	++canvas.m_Revision;
	canvas.DrawFrame();
	const u32 hintColor = ui::ThemeColor(ui::ColorRole::TEXT_DIMMED);
	const ui::Vec2 smallSize = ui::RectSize(DrawnBounds(hintColor));
	REQUIRE(smallSize.y > 0.0f);

	ui::ApplyScaledStyle(canvas.m_Ui, ImGui::GetStyle(), DOUBLE_SCALE);
	canvas.DrawFrame();
	canvas.DrawFrame();
	CHECK(ui::RectSize(DrawnBounds(hintColor)).x == doctest::Approx(smallSize.x * DOUBLE_SCALE).epsilon(0.05));
}
