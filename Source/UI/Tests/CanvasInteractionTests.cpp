// Source/UI/Tests/CanvasInteractionTests.cpp
// The node canvas driven by mouse and key events, headless: one ImGui context, no window and no renderer backend. The
// cases check what DrawCanvas reports to the document while a drag is cancelled or the graph changes under it.
#include <cmath>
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

	// The minimap sits in the bottom right corner of the canvas (CanvasDraw.cpp).
	constexpr ui::Vec2 MINIMAP_SIZE = { .x = 210.0f, .y = 140.0f };
	constexpr f32 MINIMAP_MARGIN = 12.0f;
	constexpr f32 MINIMAP_CORNER_INSET = 10.0f;
	constexpr u32 HELD_FRAMES = 60;
	// Dear ImGui's frame time while a test sets none
	constexpr f32 TEST_FRAME_SECONDS = 1.0f / 60.0f;
	// Frames that end well before, and well after, the stay in an edge zone after which the view pans.
	constexpr u32 FRAMES_BEFORE_EDGE_PAN =
		static_cast<u32>(ui::EDGE_PAN_DELAY_SECONDS * 0.5f / TEST_FRAME_SECONDS);
	constexpr u32 FRAMES_PAST_EDGE_PAN_DELAY =
		static_cast<u32>(ui::EDGE_PAN_DELAY_SECONDS * 2.0f / TEST_FRAME_SECONDS);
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
			unsigned char* pixels = nullptr;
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
			view.m_Revision = m_Revision;

			return view;
		}

		void DrawFrame()
		{
			ImGui::NewFrame();
			ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
			ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
			ImGui::Begin
			(
				"Canvas",
				nullptr,
				ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
			);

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

			m_ChangedLinkCount += static_cast<u32>
			(
				m_Events.m_AddedLinks.size() + m_Events.m_RemovedLinks.size() +
				m_Events.m_MovedLinks.size()
			);

			m_EmptyDropCount += m_Events.m_WasLinkDroppedOnEmpty ? 1 : 0;
			m_DeleteRequestCount += m_Events.m_IsDeleteRequested ? 1 : 0;
			m_DeleteAndReconnectRequestCount += m_Events.m_IsDeleteAndReconnectRequested ? 1 : 0;
			m_AddNodeRequestCount += m_Events.m_IsAddNodeRequested ? 1 : 0;
			m_CopyRequestCount += m_Events.m_IsCopyRequested ? 1 : 0;
			m_CutRequestCount += m_Events.m_IsCutRequested ? 1 : 0;
			m_DuplicateRequestCount += m_Events.m_IsDuplicateRequested ? 1 : 0;

			if (m_Events.m_IsPasteRequested)
			{
				++m_PasteRequestCount;
				m_WasPasteOnCanvas = m_Events.m_IsPointerOnCanvas;
				m_PastePosition = m_Events.m_ClickWorldPosition;
			}

			m_RemovedLinks.insert
			(
				m_RemovedLinks.end(),
				m_Events.m_RemovedLinks.begin(),
				m_Events.m_RemovedLinks.end()
			);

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
			ImGui::Begin
			(
				"Widget",
				nullptr,
				ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
			);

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
			ui::Vec2{ .x = MINIMAP_MARGIN + MINIMAP_CORNER_INSET,
					  .y = MINIMAP_MARGIN + MINIMAP_CORNER_INSET };

		canvas.MoveMouse(corner);
		canvas.SetButton(LEFT_BUTTON, true);

		return corner;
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
		canvas.m_Nodes.push_back({
			.m_Title = "Free",
			.m_Position = FREE_NODE_POSITION,
			.m_FirstSocket = FREE_NODE_OUTPUT,
			.m_OutputCount = 1,
			.m_InputCount = 1,
		});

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

		return std::isfinite(pan.x) && std::isfinite(pan.y) && std::fabs(pan.x) <= limit &&
			std::fabs(pan.y) <= limit;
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
	CHECK
	(
		canvas.m_State.m_NodeLayouts[SOURCE_NODE].m_Rect.min ==
		canvas.m_Nodes[SOURCE_NODE].m_Position
	);
}

TEST_CASE("UiARequestedCancelDropsANodeDrag")
{
	HeadlessCanvas canvas;
	StartNodeDrag(canvas);

	// a second finger: the release that follows is not the user's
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

TEST_CASE("UiZoomingDuringANodeDragKeepsTheNodeUnderTheCursor")
{
	HeadlessCanvas canvas;
	const ui::Vec2 startWorld = canvas.m_Nodes[SOURCE_NODE].m_Position + HEADER_OFFSET;
	const ui::Vec2 end = StartNodeDrag(canvas);

	ImGui::GetIO().AddMouseWheelEvent(0.0f, -WHEEL_NOTCHES);
	canvas.DrawFrame();
	canvas.DrawFrame();
	REQUIRE(canvas.m_State.m_View.m_Zoom < 1.0f);
	const ui::Vec2 endWorld =
		ui::ScreenToWorld(canvas.m_State.m_View, canvas.m_State.m_ScreenOrigin, end);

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
	CHECK
	(
		std::fabs(canvas.m_State.m_View.m_Pan.x - (before.m_Pan.x - DRAG_PIXELS)) < WORLD_TOLERANCE
	);

	CHECK
	(
		std::fabs(canvas.m_State.m_View.m_Pan.y - (before.m_Pan.y - DRAG_PIXELS)) < WORLD_TOLERANCE
	);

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
	const ui::Vec2 start =
		canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)));

	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(start + ui::Vec2{ .x = DRAG_PIXELS, .y = 0.0f });
	REQUIRE(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value != FREE_FLOAT_START);

	canvas.TapKey(ImGuiKey_Escape);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value == FREE_FLOAT_START);
}

TEST_CASE("UiShiftMakesACardValueDragTenTimesFiner")
{
	HeadlessCanvas canvas;
	const ui::Vec2 start =
		canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)));

	canvas.SetKey(ImGuiMod_Shift, true);
	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, true);
	canvas.MoveMouse(start + ui::Vec2{ .x = DRAG_PIXELS, .y = 0.0f });
	const f32 change = canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value - FREE_FLOAT_START;
	const f32 expected = DRAG_PIXELS * ui::FLOAT_VALUE_PER_PIXEL * ui::FINE_VALUE_DRAG_SCALE;
	CHECK(std::fabs(change - expected) < VALUE_TOLERANCE);

	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, false);
	CHECK
	(
		std::fabs(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value - FREE_FLOAT_START) < VALUE_TOLERANCE
	);
}

TEST_CASE("UiACardValueDraggedBackEndsOnExactlyItsStart")
{
	HeadlessCanvas canvas;
	const ui::Vec2 start =
		canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)));

	canvas.MoveMouse(start);
	canvas.SetButton(LEFT_BUTTON, true);

	for (const f32 offset : { 7.0f, 23.0f, DRAG_PIXELS, 11.0f, 0.0f })
	{
		canvas.MoveMouse(start + ui::Vec2{ .x = offset, .y = 0.0f });
	}

	canvas.SetButton(LEFT_BUTTON, false);
	CHECK(canvas.m_Sockets[FREE_FLOAT_SOCKET].m_Value == FREE_FLOAT_START);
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
	const ui::Vec2 start =
		canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET, 2))
		);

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
	canvas.MoveMouse
	(
		canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET, 1)))
	);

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
	canvas.MoveMouse
	(
		canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET, 1)))
	);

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
		ui::Vec2{ .x = MINIMAP_MARGIN + MINIMAP_CORNER_INSET,
				  .y = MINIMAP_MARGIN + MINIMAP_CORNER_INSET };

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

TEST_CASE("UiNoClipboardKeyActsWhileAValueIsTyped")
{
	HeadlessCanvas canvas;
	canvas.MoveMouse
	(
		canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)))
	);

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
	const std::vector<u8> selection = canvas.m_State.m_IsNodeSelected;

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
	canvas.DrawFrame(); // ends: the grid loops are counted
	CHECK(IsPanWithin(canvas, LARGEST_PAN));
}

TEST_CASE("UiClickingAwayFromATypedValueCommitsItAndKeepsTheSelection")
{
	HeadlessCanvas canvas;
	canvas.m_State.m_IsNodeSelected = { 1, 1 };
	canvas.MoveMouse
	(
		canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)))
	);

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

TEST_CASE("UiAPressOnACardValueSelectsItsNode")
{
	HeadlessCanvas canvas;
	canvas.m_State.m_IsNodeSelected = { 1, 0 };
	canvas.MoveMouse
	(
		canvas.ScreenPoint(ui::RectCenter(ui::ValueFieldRect(canvas.m_State, FREE_FLOAT_SOCKET)))
	);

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

	// below ui::CANVAS_LOD_LOW_ZOOM cards drop their previews and labels on purpose (CanvasLod... tests)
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
	ui::MsdfAtlas atlas;
	atlas.m_Width = 100;
	atlas.m_Height = 100;
	atlas.m_AscentEm = 1.0f;
	atlas.m_Glyphs.push_back({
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
	});

	ui::MsdfTextBackend backend;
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
	ui::AddMsdfText(drawList, backend, 10.0f, ImVec2(0.0f, 0.0f), 0xffffffffu, "A", &clip);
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
	ui::MsdfAtlas MakeQuestionMarkAtlas()
	{
		ui::MsdfAtlas atlas;
		atlas.m_Width = 100;
		atlas.m_Height = 100;
		atlas.m_AscentEm = 1.0f;
		atlas.m_Glyphs.push_back({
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
		});

		return atlas;
	}

	// Distinct bodies: identical empty functions may share one address (MSVC /OPT:ICF), and the tests tell them apart by address.
	u32 g_TestMsdfBeginCount = 0;
	u32 g_TestMsdfEndCount = 0;

	void BeginTestMSDF(const ImDrawList*, const ImDrawCmd*)
	{
		++g_TestMsdfBeginCount;
	}

	void EndTestMSDF(const ImDrawList*, const ImDrawCmd*)
	{
		++g_TestMsdfEndCount;
	}

	ui::MsdfTextBackend MakeTestBackend(const ui::MsdfAtlas& atlas, ImTextureID texture)
	{
		ui::MsdfTextBackend backend;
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
		canvas.m_Nodes.push_back({
			.m_Title = "Card",
			.m_Position = position,
			.m_FirstSocket = static_cast<u32>(canvas.m_Sockets.size() - 1),
			.m_OutputCount = 1,
		});

		++canvas.m_Revision;
	}
} // namespace

TEST_CASE("MSDF text batch draws each font's queued strings in one draw after one begin callback")
{
	HeadlessCanvas canvas;
	const ui::MsdfAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MsdfTextBackend regular = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	const ui::MsdfTextBackend bold = MakeTestBackend(atlas, BOLD_ATLAS_TEXTURE);
	ui::MSDFTextBatch batch;

	ImGui::NewFrame();
	ImGui::Begin("MSDF batch");
	ImDrawList* drawList = ImGui::GetWindowDrawList();
	const int firstVertex = drawList->VtxBuffer.Size;
	const int firstCommand = drawList->CmdBuffer.Size;
	// no glyph of a string at the origin reaches it
	const ImVec4 outside(100.0f, 100.0f, 200.0f, 200.0f);

	CHECK(ui::QueueMSDFText
	(
		batch,
		regular,
		TEST_LINE_HEIGHT,
		ImVec2(0, 0),
		OPAQUE_WHITE,
		"ab",
		nullptr
	));

	CHECK(ui::QueueMSDFText
	(
		batch,
		bold,
		TEST_LINE_HEIGHT,
		ImVec2(0, 20),
		OPAQUE_WHITE,
		"xyz",
		nullptr
	));

	CHECK(ui::QueueMSDFText
	(
		batch,
		regular,
		TEST_LINE_HEIGHT,
		ImVec2(0, 40),
		OPAQUE_WHITE,
		"c",
		nullptr
	));

	CHECK(ui::QueueMSDFText
	(
		batch,
		regular,
		TEST_LINE_HEIGHT,
		ImVec2(0, 0),
		OPAQUE_WHITE,
		"dropped",
		&outside
	));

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

TEST_CASE("MSDF text batch reports a full font table and draws again after a flush")
{
	HeadlessCanvas canvas;
	const ui::MsdfAtlas atlas = MakeQuestionMarkAtlas();
	ui::MsdfTextBackend backends[ui::MSDF_TEXT_BATCH_MAX_FONTS + 1];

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
		CHECK(ui::QueueMSDFText
		(
			batch,
			backends[i],
			TEST_LINE_HEIGHT,
			ImVec2(0, 0),
			OPAQUE_WHITE,
			"a",
			nullptr
		));
	}

	const ui::MsdfTextBackend& extra = backends[ui::MSDF_TEXT_BATCH_MAX_FONTS];
	CHECK_FALSE
	(
		ui::QueueMSDFText(batch, extra, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "a", nullptr)
	);

	CHECK(ui::FlushMSDFTextBatch(batch, drawList) == ui::MSDF_TEXT_BATCH_MAX_FONTS);
	CHECK
	(
		ui::QueueMSDFText(batch, extra, TEST_LINE_HEIGHT, ImVec2(0, 0), OPAQUE_WHITE, "a", nullptr)
	);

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
			count += (command.UserCallback == nullptr && command.ElemCount > 0 &&
					  command.GetTexID() == texture)
				? 1u
				: 0u;
		}

		return count;
	}
} // namespace

TEST_CASE(
	"MSDF text of fonts that share one texture and callbacks is one begin, one draw and one end"
)
{
	HeadlessCanvas canvas;
	const ui::MsdfAtlas atlas = MakeQuestionMarkAtlas();
	// regular, bold and monospace of the editor: three backends, one packed sheet, one render state (the host)
	int hostData = 0;
	ui::MsdfTextBackend fonts[3];

	for (ui::MsdfTextBackend& font : fonts)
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

	for (const ui::MsdfTextBackend& font : fonts)
	{
		CHECK(ui::QueueMSDFText
		(
			batch,
			font,
			TEST_LINE_HEIGHT,
			ImVec2(0, 0),
			OPAQUE_WHITE,
			"???",
			nullptr
		));
	}

	CHECK(batch.m_FontCount == 1); // one run for all three
	CHECK(ui::FlushMSDFTextBatch(batch, drawList) == 9);
	CHECK(CountCallbacks(*drawList, BeginTestMSDF) == beginsBefore + 1);
	CHECK(CountCallbacks(*drawList, EndTestMSDF) == endsBefore + 1);
	CHECK(CountTextureDraws(*drawList, REGULAR_ATLAS_TEXTURE) == 1);
	ImGui::End();
	ImGui::Render();
}

TEST_CASE(
	"Dear ImGui draws with 32-bit indices, so 80,000 glyph vertices are one draw with no vertex-offset split"
)
{
	static_assert(
		sizeof(ImDrawIdx) == 4,
		"ThirdParty/imgui_user_config.h must make ImDrawIdx 32-bit"
	);
	HeadlessCanvas canvas;
	const ui::MsdfAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MsdfTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	const std::string text(BIG_BATCH_GLYPHS, '?');
	ui::MSDFTextBatch batch;
	ImGui::NewFrame();
	ImGui::Begin("MSDF 32-bit");
	ImDrawList* drawList = ImGui::GetWindowDrawList();
	CHECK(ui::QueueMSDFText
	(
		batch,
		backend,
		TEST_LINE_HEIGHT,
		ImVec2(0, 0),
		OPAQUE_WHITE,
		text.c_str(),
		nullptr
	));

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
	const ui::MsdfAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MsdfTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMsdfText(canvas.m_Ui, &backend, &backend, &backend);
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
				ui::Vec2{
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
	ui::SetMsdfText(canvas.m_Ui, nullptr, nullptr, nullptr);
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
	const ui::MsdfAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MsdfTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMsdfText(canvas.m_Ui, &backend, &backend, &backend);
	canvas.m_State.m_View.m_Zoom = STRESS_ZOOM;
	const size_t startCards = canvas.m_Nodes.size(); // the canvas starts with two

	for (u32 column = 0; column < STRESS_COLUMNS; ++column)
	{
		for (u32 row = 0; row < STRESS_ROWS; ++row)
		{
			AddCardAt
			(
				canvas,
				ui::Vec2{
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
	ui::SetMsdfText(canvas.m_Ui, nullptr, nullptr, nullptr);
}

namespace
{
	// A card with one output and one input (a link target and source), at `position`; the output of `previous` feeds the input
	// when `previous` is a card of this kind.
	void AddChainedCardAt(HeadlessCanvas& canvas, ui::Vec2 position, u32 previousOutputSocket)
	{
		const u32 outputSocket = static_cast<u32>(canvas.m_Sockets.size());
		canvas.m_Sockets.push_back({ .m_Name = "Out", .m_Type = ui::SocketType::FLOAT });
		canvas.m_Sockets.push_back({ .m_Name = "In", .m_Type = ui::SocketType::FLOAT });
		canvas.m_Nodes.push_back({
			.m_Title = "Card",
			.m_Flags = ui::NODE_SHOW_PREVIEW,
			.m_Position = position,
			.m_FirstSocket = outputSocket,
			.m_OutputCount = 1,
			.m_InputCount = 1,
		});

		if (previousOutputSocket != ui::INVALID_INDEX)
		{
			canvas.m_Links.push_back({ .m_FromSocket = previousOutputSocket,
									   .m_ToSocket = outputSocket + 1 });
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
					ui::Vec2{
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

// Level of detail: zoomed out, 200 cards and their links are drawn as blocks and short lines, with at least half the vertices of
// the full drawing, and the draw commands stay a handful.
TEST_CASE(
	"CanvasLod at low zoom draws a 200-node grid with at least half the vertices in few draw commands"
)
{
	constexpr f32 LOD_ZOOM = 0.17f;
	constexpr u32 MAX_DRAW_COMMANDS = 20;
	constexpr int MIN_VERTEX_REDUCTION = 2;
	static_assert(LOD_ZOOM < ui::CANVAS_LOD_LOW_ZOOM);

	HeadlessCanvas canvas;
	const ui::MsdfAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MsdfTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMsdfText(canvas.m_Ui, &backend, &backend, &backend);
	canvas.m_State.m_View.m_Zoom = LOD_ZOOM;
	FillChainedGrid(canvas);

	canvas.m_Options.m_IsLowZoomLodEnabled = false;
	DrawCanvasWithMSDFText(canvas);
	const int fullVertices = ImGui::GetDrawData()->TotalVtxCount;
	const u32 fullVisibleNodes = canvas.m_State.m_Stats.m_VisibleNodeCount;

	canvas.m_Options.m_IsLowZoomLodEnabled = true;
	DrawCanvasWithMSDFText(canvas);
	const int lodVertices = ImGui::GetDrawData()->TotalVtxCount;

	MESSAGE
	(
		"vertices at zoom " << LOD_ZOOM << ": full " << fullVertices << ", level of detail "
							<< lodVertices
	);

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
	ui::SetMsdfText(canvas.m_Ui, nullptr, nullptr, nullptr);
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
		const ui::Vec2 center =
			canvas.ScreenPoint(ui::RectCenter(canvas.m_State.m_NodeLayouts[TARGET_NODE].m_Rect));

		canvas.MoveMouse(center);
		CHECK(canvas.m_State.m_HoveredNode == TARGET_NODE);
		ClickAt(canvas, center);
		CHECK(canvas.m_State.m_IsNodeSelected[TARGET_NODE] == 1);
		CHECK(canvas.m_State.m_IsNodeSelected[SOURCE_NODE] == 0);
	}
}

TEST_CASE("Canvas MSDF text of a card is drawn before a later card that covers it")
{
	HeadlessCanvas canvas;
	const ui::MsdfAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MsdfTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMsdfText(canvas.m_Ui, &backend, &backend, &backend);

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
	ui::SetMsdfText(canvas.m_Ui, nullptr, nullptr, nullptr);
}

namespace
{
	// 40 characters: far wider than a card, so the right-aligned output label reaches past the card's left edge.
	constexpr const char* LONG_OUTPUT_LABEL = "????????????????????????????????????????";
	// world units between the covering card and the source card
	constexpr f32 GAP_LEFT_OF_SOURCE = 100.0f;
	constexpr size_t UTF8_CAP = 255; // MAX_SHORTENED_TEXT_BYTES of CanvasDraw.cpp
	constexpr u32 OVERLONG_TITLE_BYTES = 300;
	constexpr f32 FAR_BELOW_VIEW = 2000.0f; // world units
} // namespace

TEST_CASE(
	"Canvas MSDF text that sticks out of its card is drawn before a later card that covers the label"
)
{
	HeadlessCanvas canvas;
	const ui::MsdfAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MsdfTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMsdfText(canvas.m_Ui, &backend, &backend, &backend);
	canvas.m_Sockets[0].m_Name = LONG_OUTPUT_LABEL;
	// left of the source card (no overlap with its rectangle), over the part of the label that sticks out
	AddCardAt(canvas, ui::Vec2{ .x = -ui::NODE_WIDTH - GAP_LEFT_OF_SOURCE, .y = 0.0f });

	const u32 flushes = DrawCanvasWithMSDFText(canvas);
	REQUIRE(canvas.m_State.m_Stats.m_VisibleNodeCount == canvas.m_Nodes.size());
	// the label (queued first) before the covering card, the rest after it
	CHECK(flushes == 2);
	ui::SetMsdfText(canvas.m_Ui, nullptr, nullptr, nullptr);
}

TEST_CASE(
	"Canvas strike-through of a bypassed card is drawn after the one text flush, not in the middle of it"
)
{
	HeadlessCanvas canvas;
	const ui::MsdfAtlas atlas = MakeQuestionMarkAtlas();
	const ui::MsdfTextBackend backend = MakeTestBackend(atlas, REGULAR_ATLAS_TEXTURE);
	ui::SetMsdfText(canvas.m_Ui, &backend, &backend, &backend);
	canvas.m_Nodes[SOURCE_NODE].m_Flags = ui::NODE_BYPASSED;
	canvas.m_Nodes[TARGET_NODE].m_Position.y = FAR_BELOW_VIEW; // only the bypassed card is drawn

	// the title and the rest of the card's text are one flush; the line follows it (it used to force a second flush)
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
	ui::SetMsdfText(canvas.m_Ui, nullptr, nullptr, nullptr);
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
	constexpr u32 GLOW_ALPHA = 220; // the glow ring of a compatible socket (CanvasDraw.cpp)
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
