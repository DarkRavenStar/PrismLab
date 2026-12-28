// Source/Editor/SelfTestInput.cpp
// The helpers the self test cases share: scripted mouse and keys, points on the canvas, node and link counts.

#include <cmath>
#include <cstddef>
#include <initializer_list>

#include "imgui.h"

#include "Editor/Document.h"
#include "Editor/SelfTestParts.h"
#include "UI/Canvas.h"

namespace
{
	// True when no node, frame header, socket or frame covers the world point.
	bool IsWorldPointEmpty(const ui::CanvasState& canvas, const ui::GraphView& view, ui::Vec2 worldPoint)
	{
		const u32 hitNode = ui::HitTestNode(canvas, view, worldPoint);

		if (hitNode != ui::INVALID_INDEX)
		{
			return false;
		}

		const u32 hitFrame = ui::HitTestFrameHeader(view, worldPoint);

		if (hitFrame != ui::INVALID_INDEX)
		{
			return false;
		}

		const u32 hitSocket = ui::HitTestSocket(canvas, view, worldPoint, 40.0f);

		if (hitSocket != ui::INVALID_INDEX)
		{
			return false;
		}

		bool insideFrame = false;

		for (const ui::FrameRow& f : view.m_Frames)
		{
			insideFrame = insideFrame ||
				ui::ContainsPoint(ui::MakeRect(f.m_Position, f.m_Size), worldPoint);
		}

		return !insideFrame;
	}

	// The first empty screen point of one row of the search grid; false when the row has none.
	bool FindEmptyPointInRow(const ui::CanvasState& canvas, const ui::GraphView& view, f32 fy, ui::Vec2& emptyPoint)
	{
		for (f32 fx = 0.1f; fx < 0.7f; fx += 0.05f)
		{
			const ui::Vec2 screenPoint =
				canvas.m_ScreenOrigin +
				ui::Vec2{ .x = canvas.m_ScreenSize.x * fx, .y = canvas.m_ScreenSize.y * fy };

			const ui::Vec2 worldPoint = ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, screenPoint);

			const bool isEmpty = IsWorldPointEmpty(canvas, view, worldPoint);

			if (!isEmpty)
			{
				continue;
			}

			emptyPoint = screenPoint;

			return true;
		}

		return false;
	}
} // namespace

namespace editor::self_test
{
	// The graph the open document shows right now.
	ui::GraphView CurrentGraphView(const TestContext& context)
	{
		const editor::Workspace& workspace = context.m_Workspace;

		return workspace.m_Document->View();
	}

	ui::Vec2 ToScreen(const TestContext& context, ui::Vec2 world)
	{
		return ui::WorldToScreen(context.m_Workspace.m_Canvas.m_View, context.m_Workspace.m_Canvas.m_ScreenOrigin, world);
	}

	ui::Vec2 NodeHeaderPoint(const TestContext& context, u32 node)
	{
		const ui::Rect& nodeRect = context.m_Workspace.m_Canvas.m_NodeLayouts[node].m_Rect;

		return ToScreen(context, { .x = nodeRect.min.x + 70.0f, .y = nodeRect.min.y + ui::NODE_HEADER_HEIGHT * 0.5f });
	}

	ui::Vec2 SocketPoint(const TestContext& context, u32 socket)
	{
		return ToScreen(context, context.m_Workspace.m_Canvas.m_SocketPositions[socket]);
	}

	ui::Vec2 MousePoint(const TestContext& context)
	{
		return { .x = context.m_Io.MousePos.x, .y = context.m_Io.MousePos.y };
	}

	ui::Vec2 CanvasCenter(const TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;

		return canvas.m_ScreenOrigin + canvas.m_ScreenSize * 0.5f;
	}

	void MoveMouse(TestContext& context, ui::Vec2 point)
	{
		context.m_Io.AddMousePosEvent(point.x, point.y);
	}

	// A scripted drag over DRAG_FRAMES frames: t0 move there, t1 press, t2.. move in steps, then release.
	void Drag(TestContext& context, i32 caseFrame, int button, ui::Vec2 from, ui::Vec2 to)
	{
		if (caseFrame == 0)
		{
			MoveMouse(context, from);
		}
		else if (caseFrame == 1)
		{
			context.m_Io.AddMouseButtonEvent(button, true);
		}
		else if (caseFrame >= 2 && caseFrame < 2 + DRAG_STEPS)
		{
			const f32 progress = static_cast<f32>(caseFrame - 1) / static_cast<f32>(DRAG_STEPS);
			MoveMouse(context, from + (to - from) * progress);
		}
		else if (caseFrame == 2 + DRAG_STEPS)
		{
			context.m_Io.AddMouseButtonEvent(button, false);
		}
	}

	// A screen point inside the canvas that hits no node, frame or overlay.
	ui::Vec2 FindEmptyPoint(const TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		const ui::GraphView view = CurrentGraphView(context);

		for (f32 fy = 0.1f; fy < 0.9f; fy += 0.05f)
		{
			ui::Vec2 emptyPoint{};
			const bool hasEmptyPoint = FindEmptyPointInRow(canvas, view, fy, emptyPoint);

			if (hasEmptyPoint)
			{
				return emptyPoint;
			}
		}

		return CanvasCenter(context);
	}

	size_t NodeCount(const TestContext& context)
	{
		return CurrentGraphView(context).m_Nodes.size();
	}

	size_t LinkCount(const TestContext& context)
	{
		return CurrentGraphView(context).m_Links.size();
	}

	bool IsNear(f32 a, f32 b, f32 tolerance)
	{
		return std::fabs(a - b) <= tolerance;
	}

	void FitViewOnFirstFrame(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			ui::FitView(context.m_Workspace.m_Canvas, CurrentGraphView(context), false);

			ui::ClearSelection(context.m_Workspace.m_Canvas);
		}
	}

	// Zoomed view on the right half of the material graph (sockets need a zoom above the detail threshold).
	void ZoomViewOnFirstFrame(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
			canvas.m_View.m_Zoom = 0.8f;
			canvas.m_View = ui::CenterViewOn(canvas.m_View, canvas.m_ScreenSize, { .x = 1560.0f, .y = 200.0f });

			ui::ClearSelection(canvas);
		}
	}

	// Selects exactly these nodes (the Inspector shows the first of them).
	void SelectNodes(TestContext& context, std::initializer_list<u32> nodes)
	{
		ui::ClearSelection(context.m_Workspace.m_Canvas);

		for (u32 node : nodes)
		{
			context.m_Workspace.m_Canvas.m_IsNodeSelected.Set(node);
		}
	}

	// ------------------------------------------------------------------------------- right button and values on cards
	// A click over three frames: move there, press, release.
	void Click(TestContext& context, i32 caseFrame, int button, ui::Vec2 point)
	{
		if (caseFrame == 0)
		{
			MoveMouse(context, point);
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddMouseButtonEvent(button, true);
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddMouseButtonEvent(button, false);
		}
	}

	void TapKey(TestContext& context, i32 caseFrame, ImGuiKey key)
	{
		if (caseFrame == 0)
		{
			context.m_Io.AddKeyEvent(key, true);
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddKeyEvent(key, false);
		}
	}

	u32 InputSocket(const TestContext& context, u32 node, u32 inputOffset)
	{
		const ui::NodeRow row = context.m_Workspace.m_Document->View().m_Nodes[node];

		return row.m_FirstSocket + row.m_OutputCount + inputOffset;
	}

	f32 SocketValue(const TestContext& context, u32 socket)
	{
		return CurrentGraphView(context).m_Sockets[socket].m_Value;
	}

	// A screen point on the value field of an input; `widthFraction` is measured across the card.
	ui::Vec2 ValueFieldPoint(const TestContext& context, u32 node, u32 inputOffset, f32 widthFraction)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		const ui::Rect& card = canvas.m_NodeLayouts[node].m_Rect;
		const ui::Vec2 socket = canvas.m_SocketPositions[InputSocket(context, node, inputOffset)];

		return ToScreen(context, { .x = card.min.x + (card.max.x - card.min.x) * widthFraction, .y = socket.y });
	}

	bool IsAnyPopupOpen()
	{
		return ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
	}

	bool IsSelectionExactly(const TestContext& context, std::initializer_list<u32> nodes)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		bool areAllSelected = true;

		for (u32 node : nodes)
		{
			areAllSelected = areAllSelected && canvas.m_IsNodeSelected[node] != 0;
		}

		const u32 selectedCount = ui::SelectedNodeCount(canvas);
		const size_t nodeCount = nodes.size();

		return areAllSelected && selectedCount == nodeCount;
	}
} // namespace editor::self_test
