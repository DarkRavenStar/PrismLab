// Source/Editor/SelfTest.cpp
// Scripted interaction test: injects mouse and key events into ImGui's input queue and checks the editor state afterwards.

#include "Editor/SelfTest.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/Document.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/NodeClipboard.h"
#include "Editor/Tour.h"
#include "Reflect/Registry.h"
#include "Scene/SceneJSON.h"
#include "UI/Canvas.h"
#include "UI/Theme.h"
#include "Undo/UndoHistory.h"

namespace
{
	// the dock layout settles and the canvas fits during the first frames
	constexpr i32 WARMUP_FRAMES = 6;
	constexpr i32 DRAG_STEPS = 6;
	constexpr i32 DRAG_FRAMES = DRAG_STEPS + 4;
	constexpr f32 TOLERANCE_PIXELS = 1.5f;
	// Cursor travel of the scripted drags, in screen pixels
	constexpr f32 PAN_DRAG_X_PIXELS = 90.0f;
	constexpr f32 PAN_DRAG_Y_PIXELS = 45.0f;
	constexpr f32 NODE_DRAG_X_PIXELS = 60.0f;
	constexpr f32 NODE_DRAG_Y_PIXELS = 36.0f;
	constexpr f32 FIELD_DRAG_X_PIXELS = 100.0f;
	constexpr f32 FINE_FIELD_DRAG_Y_PIXELS = 60.0f; // the fine drag also moves down, to prove it starts no box select
	// Where the field drags start, as a fraction of the Mix Color card width (see ValueFieldPoint)
	constexpr f32 MIX_FACTOR_FIELD_FRACTION = 0.75f; // on the factor field, right of its label
	constexpr f32 FINE_DRAG_FIELD_FRACTION = 0.85f; // further right on the same field
	constexpr f32 CANVAS_CORNER_INSET_PIXELS = 12.0f; // the corner click lands this far inside the canvas

	struct SceneNodeIndices
	{
		u32 m_Value = ui::INVALID_INDEX;
		u32 m_Principled = ui::INVALID_INDEX;
		u32 m_Mix = ui::INVALID_INDEX;
		u32 m_Output = ui::INVALID_INDEX;
		u32 m_ColorRamp = ui::INVALID_INDEX;
		u32 m_Image = ui::INVALID_INDEX;
		u32 m_NormalMap = ui::INVALID_INDEX;
		u32 m_Reroute = ui::INVALID_INDEX;
		u32 m_TextureCoordinate = ui::INVALID_INDEX;
		u32 m_Mapping = ui::INVALID_INDEX;
	};

	[[nodiscard]] u32 FindSceneNode(const ui::GraphView& view, const char* title)
	{
		for (u32 node = 0; node < view.m_Nodes.size(); ++node)
		{
			if (std::strcmp(view.m_Nodes[node].m_Title, title) == 0)
			{
				return node;
			}
		}

		return ui::INVALID_INDEX;
	}

	[[nodiscard]] SceneNodeIndices FindSceneNodes(const editor::Workspace& workspace)
	{
		const ui::GraphView view = workspace.m_Document->View();

		return
		{
			.m_Value = FindSceneNode(view, "Value"),
			.m_Principled = FindSceneNode(view, "Principled BSDF"),
			.m_Mix = FindSceneNode(view, "Mix Color"),
			.m_Output = FindSceneNode(view, "Material Output"),
			.m_ColorRamp = FindSceneNode(view, "Color Ramp"),
			.m_Image = FindSceneNode(view, "Image Texture"),
			.m_NormalMap = FindSceneNode(view, "Normal Map"),
			.m_Reroute = FindSceneNode(view, "Reroute"),
			.m_TextureCoordinate = FindSceneNode(view, "Texture Coordinate"),
			.m_Mapping = FindSceneNode(view, "Mapping"),
		};
	}

	struct TestContext
	{
		editor::Workspace& m_Workspace;
		ImGuiIO& m_Io;
		editor::SelfTestCaseMemory& m_Case; // the memories live in the SelfTest that runs the cases
		editor::SelfTestOutlinerNodes& m_Outliner;
		editor::SelfTestHistoryRouting& m_HistoryRouting;
		const editor::WidgetProbe& m_Probe;
		SceneNodeIndices m_Nodes;
	};

	TestContext MakeTestContext(editor::SelfTest& test, editor::Workspace& workspace, ImGuiIO& io)
	{
		return TestContext
		{
			.m_Workspace = workspace,
			.m_Io = io,
			.m_Case = test.m_Case,
			.m_Outliner = test.m_Outliner,
			.m_HistoryRouting = test.m_HistoryRouting,
			.m_Probe = test.m_Probe,
			.m_Nodes = FindSceneNodes(workspace),
		};
	}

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

	struct SelfTestCase
	{
		const char* m_Name;
		i32 m_FrameCount;
		void (*m_Pre)(TestContext&, i32);
		bool (*m_Post)(TestContext&);
	};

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

	// ---- cases ---------------------------------------------------------------------------------------------------------

	void Click(TestContext& context, i32 caseFrame, int button, ui::Vec2 point);

	void PreModelFolder(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			ImGui::SetWindowFocus("Model Viewer");
		}

		if (caseFrame == 3)
		{
			context.m_Case.m_From = ui::RectCenter(context.m_Probe.m_ModelFolderRect);
		}

		if (caseFrame >= 3 && caseFrame < 6)
		{
			Click(context, caseFrame - 3, ImGuiMouseButton_Left, context.m_Case.m_From);
		}

		if (caseFrame == 7)
		{
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
			context.m_Io.AddKeyEvent(ImGuiKey_A, true);
		}

		if (caseFrame == 8)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_A, false);
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
			context.m_Io.AddInputCharactersUTF8("?invalid-model-folder?");
		}
	}

	bool PostModelFolder(TestContext& context)
	{
		editor::ModelViewerPanel& panel = context.m_Workspace.m_ModelViewerPanel;
		const bool isFolderTyped = std::strcmp(panel.m_ModelFolder, "?invalid-model-folder?") == 0;
		const bool isModelListEmpty = panel.m_ModelFileNames.empty();
		const bool isChanged =
			isFolderTyped &&
			isModelListEmpty && panel.m_ModelIndex == -1 && panel.m_Request.m_ModelPath[0] == '\0';
		panel.m_IsScanned = false;
		ImGui::SetWindowFocus("Log");

		return isChanged;
	}

	void PreViewGridMenu(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			context.m_Case.m_IsStartRight = context.m_Workspace.m_CanvasOptions.m_ShowGrid;
			context.m_Case.m_From = ui::RectCenter(context.m_Probe.m_ViewMenuRect);
		}

		if (caseFrame < 3)
		{
			Click(context, caseFrame, ImGuiMouseButton_Left, context.m_Case.m_From);
		}

		if (caseFrame == 5)
		{
			context.m_Case.m_To = ui::RectCenter(context.m_Probe.m_ViewGridRect);
		}

		if (caseFrame >= 5 && caseFrame < 8)
		{
			Click(context, caseFrame - 5, ImGuiMouseButton_Left, context.m_Case.m_To);
		}
	}

	bool PostViewGridMenu(TestContext& context)
	{
		ui::CanvasOptions& canvasOptions = context.m_Workspace.m_CanvasOptions;
		bool& isGridShown = canvasOptions.m_ShowGrid;
		const bool isChanged = isGridShown != context.m_Case.m_IsStartRight;
		isGridShown = context.m_Case.m_IsStartRight;

		return isChanged;
	}

	// A one-step tour (no command, no highlight): only the Tour window is drawn, over the graph.
	void PreTourWindowPlacement(TestContext& context, i32 caseFrame)
	{
		if (caseFrame != 0)
		{
			return;
		}

		editor::TourFile file;
		file.m_Name = "Self test";
		editor::TourStep step;
		step.m_Title = "Placement";
		step.m_Text = "The Tour window sits over the graph, not over a panel.";
		file.m_Steps.push_back(step);

		editor::TourRun& run = context.m_Workspace.m_Tour;
		editor::StartTour(run, file, false);
		editor::BeginTour(run, *context.m_Workspace.m_Document);
		editor::TourNext(run, *context.m_Workspace.m_Document);
	}

	// Regression: the Tour window sat over the Inspector, whose clipped text lines showed around its edges. It must lie
	// wholly inside the Graph window, which no text panel shares.
	bool PostTourWindowPlacement(TestContext& context)
	{
		const ImGuiWindow* tour = ImGui::FindWindowByName("Tour");
		const ImGuiWindow* graph = ImGui::FindWindowByName("Graph");
		editor::StopTour(context.m_Workspace.m_Tour);

		if (tour == nullptr || graph == nullptr)
		{
			return false;
		}

		if (!tour->WasActive)
		{
			return false;
		}

		const bool isInsideGraph = graph->Rect().Contains(tour->Rect());

		return isInsideGraph;
	}

	enum class ViewToggle
	{
		MINIMAP,
		OVERLAYS,
		TOOLTIPS,
	};

	template <ViewToggle TOGGLE>
	bool& ViewToggleValue(editor::Workspace& workspace)
	{
		if constexpr (TOGGLE == ViewToggle::MINIMAP)
		{
			return workspace.m_CanvasOptions.m_ShowMinimap;
		}
		else if constexpr (TOGGLE == ViewToggle::OVERLAYS)
		{
			return workspace.m_CanvasOptions.m_ShowOverlays;
		}
		else
		{
			return workspace.m_ShowTooltips;
		}
	}

	template <ViewToggle TOGGLE>
	void PreViewToggle(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			context.m_Case.m_IsStartRight = ViewToggleValue<TOGGLE>(context.m_Workspace);
			context.m_Case.m_From = ui::RectCenter(context.m_Probe.m_ViewMenuRect);
		}

		if (caseFrame < 3)
		{
			Click(context, caseFrame, ImGuiMouseButton_Left, context.m_Case.m_From);
		}

		if (caseFrame == 5)
		{
			if constexpr (TOGGLE == ViewToggle::MINIMAP)
			{
				context.m_Case.m_To = ui::RectCenter(context.m_Probe.m_ViewMinimapRect);
			}
			else if constexpr (TOGGLE == ViewToggle::OVERLAYS)
			{
				context.m_Case.m_To = ui::RectCenter(context.m_Probe.m_ViewOverlaysRect);
			}
			else
			{
				context.m_Case.m_To = ui::RectCenter(context.m_Probe.m_ViewTooltipsRect);
			}
		}

		if (caseFrame >= 5 && caseFrame < 8)
		{
			Click(context, caseFrame - 5, ImGuiMouseButton_Left, context.m_Case.m_To);
		}
	}

	template <ViewToggle TOGGLE>
	bool PostViewToggle(TestContext& context)
	{
		bool& value = ViewToggleValue<TOGGLE>(context.m_Workspace);
		const bool isChanged = value != context.m_Case.m_IsStartRight;
		value = context.m_Case.m_IsStartRight;

		return isChanged;
	}

	void PreWheel(TestContext& context, i32 caseFrame)
	{
		FitViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			MoveMouse(context, CanvasCenter(context) + ui::Vec2{ .x = 120.0f, .y = 60.0f });
		}

		if (caseFrame == 2)
		{
			const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
			context.m_Case.m_WorldPoint = ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, MousePoint(context));

			context.m_Case.m_PixelsPerWorldUnit = ui::PixelsPerWorldUnit(canvas.m_View);
			context.m_Io.AddMouseWheelEvent(0.0f, 3.0f);
		}
	}

	bool PostWheel(TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		const ui::Vec2 after = ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, MousePoint(context));

		const editor::SelfTestCaseMemory& before = context.m_Case;

		const bool isXNear = IsNear(after.x, before.m_WorldPoint.x, 0.05f);
		const bool isYNear = IsNear(after.y, before.m_WorldPoint.y, 0.05f);
		const bool isZoomedIn = ui::PixelsPerWorldUnit(canvas.m_View) > before.m_PixelsPerWorldUnit * 1.2f;

		return isXNear && isYNear && isZoomedIn;
	}

	void PrePan(TestContext& context, i32 caseFrame)
	{
		FitViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			context.m_Case.m_Pan = context.m_Workspace.m_Canvas.m_View.m_Pan;
		}

		if (caseFrame == 1)
		{
			context.m_Case.m_From = FindEmptyPoint(context);
			context.m_Case.m_To = context.m_Case.m_From + ui::Vec2{ .x = PAN_DRAG_X_PIXELS, .y = PAN_DRAG_Y_PIXELS };
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Middle, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool PostPan(TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		// the mouse moves in screen pixels: a UI scale above 1 makes each one fewer world units
		const f32 zoom = ui::PixelsPerWorldUnit(canvas.m_View);

		const f32 tolerance = 1.0f / zoom + 0.5f;
		const bool isPanXNear = IsNear(canvas.m_View.m_Pan.x, context.m_Case.m_Pan.x - PAN_DRAG_X_PIXELS / zoom, tolerance);
		const bool isPanYNear = IsNear(canvas.m_View.m_Pan.y, context.m_Case.m_Pan.y - PAN_DRAG_Y_PIXELS / zoom, tolerance);

		return isPanXNear && isPanYNear;
	}

	void PreMoveNode(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
			context.m_Case.m_NodePosition = CurrentGraphView(context).m_Nodes[context.m_Nodes.m_Mix].m_Position;
			context.m_Case.m_PixelsPerWorldUnit = ui::PixelsPerWorldUnit(canvas.m_View);

			context.m_Case.m_From = NodeHeaderPoint(context, context.m_Nodes.m_Mix);
			context.m_Case.m_To = context.m_Case.m_From + ui::Vec2{ .x = NODE_DRAG_X_PIXELS, .y = NODE_DRAG_Y_PIXELS };
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool PostMoveNode(TestContext& context)
	{
		const ui::Vec2 nodePosition = CurrentGraphView(context).m_Nodes[context.m_Nodes.m_Mix].m_Position;
		const f32 z = context.m_Case.m_PixelsPerWorldUnit;
		const ui::Vec2 movedBy = nodePosition - context.m_Case.m_NodePosition;
		const bool isMovedX = IsNear(movedBy.x, NODE_DRAG_X_PIXELS / z, TOLERANCE_PIXELS / z);
		const bool isMovedY = IsNear(movedBy.y, NODE_DRAG_Y_PIXELS / z, TOLERANCE_PIXELS / z);
		const bool moved = isMovedX && isMovedY;

		editor::IDocument& document = *context.m_Workspace.m_Document;
		const bool canUndo = document.CanUndo();
		const bool isMoveLabel = std::string(document.UndoLabel()) == "Move"; // the label is "" when there is nothing to undo
		const bool oneUndoStep = canUndo && isMoveLabel;
		document.Undo();
		const ui::Vec2 undone = CurrentGraphView(context).m_Nodes[context.m_Nodes.m_Mix].m_Position;

		return moved && oneUndoStep && undone == context.m_Case.m_NodePosition;
	}

	void PreConnect(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 0)
		{
			context.m_Case.m_HistoryStartStep = context.m_Workspace.m_Document->History()->m_Current;
		}

		if (caseFrame == 1)
		{
			context.m_Case.m_LinkCount = LinkCount(context);
			const ui::GraphView view = CurrentGraphView(context);
			const u32 from = view.m_Nodes[context.m_Nodes.m_Value].m_FirstSocket; // Value output (float)
			const ui::NodeRow& principled = view.m_Nodes[context.m_Nodes.m_Principled];
			// Metallic input (float)
			const u32 to = principled.m_FirstSocket + principled.m_OutputCount + 1;
			context.m_Case.m_From = SocketPoint(context, from);
			context.m_Case.m_To = SocketPoint(context, to);
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool PostConnect(TestContext& context)
	{
		const ui::GraphView view = CurrentGraphView(context);
		const ui::NodeRow& p = view.m_Nodes[context.m_Nodes.m_Principled];
		const u32 metallic = p.m_FirstSocket + p.m_OutputCount + 1;
		bool found = false;

		for (const ui::LinkRow& l : view.m_Links)
		{
			found =
				found ||
				(l.m_ToSocket == metallic &&
					l.m_FromSocket == view.m_Nodes[context.m_Nodes.m_Value].m_FirstSocket);
		}

		const size_t linkCount = view.m_Links.size();
		const bool isConnected = found && linkCount == context.m_Case.m_LinkCount + 1;
		const bool isRestored = context.m_Workspace.m_Document->JumpToStep(context.m_Case.m_HistoryStartStep);

		return isConnected && isRestored;
	}

	void PreRejectIncompatible(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			context.m_Case.m_LinkCount = LinkCount(context);
			const ui::GraphView view = CurrentGraphView(context);
			const u32 from = view.m_Nodes[context.m_Nodes.m_Value].m_FirstSocket; // Value output (float)
			// Volume (shader), fed by Emission: a float output may not replace that link.
			const u32 shaderInput = view.m_Nodes[context.m_Nodes.m_Output].m_FirstSocket + 1;
			context.m_Case.m_From = SocketPoint(context, from);
			context.m_Case.m_To = SocketPoint(context, shaderInput);
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
		}

		// Nothing changing proves a refusal only when a link was being dragged.
		if (context.m_Workspace.m_Canvas.m_DragType == ui::DragType::LINK)
		{
			context.m_Case.m_HasLinkDragStarted = true;
		}
	}

	bool PostRejectIncompatible(TestContext& context)
	{
		// An accepted link would replace the one into Volume and leave the count: the two ends are looked at too.
		const ui::GraphView view = CurrentGraphView(context);
		const u32 volume = view.m_Nodes[context.m_Nodes.m_Output].m_FirstSocket + 1;
		const bool isValueLinked = std::any_of
		(
			view.m_Links.begin(),
			view.m_Links.end(),
			[&](const ui::LinkRow& link)
			{
				return link.m_ToSocket == volume &&
					link.m_FromSocket == view.m_Nodes[context.m_Nodes.m_Value].m_FirstSocket;
			}
		);

		const bool isLinkCountSame = LinkCount(context) == context.m_Case.m_LinkCount;

		return context.m_Case.m_HasLinkDragStarted && isLinkCountSame && !isValueLinked &&
			!context.m_Workspace.m_IsSearchOpen;
	}

	void PreDropOnEmpty(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 0)
		{
			context.m_Case.m_HistoryStartStep = context.m_Workspace.m_Document->History()->m_Current;
		}

		if (caseFrame == 1)
		{
			context.m_Case.m_LinkCount = LinkCount(context);
			const ui::GraphView view = CurrentGraphView(context);
			const ui::NodeRow& p = view.m_Nodes[context.m_Nodes.m_Principled];
			// linked from Mix Color: dragging picks the link up
			const u32 baseColor = p.m_FirstSocket + p.m_OutputCount;
			context.m_Case.m_From = SocketPoint(context, baseColor);
			context.m_Case.m_To = FindEmptyPoint(context);
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool PostDropOnEmpty(TestContext& context)
	{
		// The picked-up link is removed and nothing else happens.
		const bool isLinkRemoved = LinkCount(context) + 1 == context.m_Case.m_LinkCount;
		const bool isDisconnected = isLinkRemoved && !context.m_Workspace.m_IsSearchOpen;
		const bool isRestored = context.m_Workspace.m_Document->JumpToStep(context.m_Case.m_HistoryStartStep);

		return isDisconnected && isRestored;
	}

	void PreDropNewLinkOnEmpty(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			context.m_Case.m_LinkCount = LinkCount(context);
			const ui::GraphView view = CurrentGraphView(context);
			// Value output (float)
			context.m_Case.m_Socket = view.m_Nodes[context.m_Nodes.m_Value].m_FirstSocket;
			context.m_Case.m_From = SocketPoint(context, context.m_Case.m_Socket);
			context.m_Case.m_To = FindEmptyPoint(context);
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool PostDropNewLinkOnEmpty(TestContext& context)
	{
		// The add-node search opens, filtered by the dragged float link; no link changes.
		const bool isLinkCountSame = LinkCount(context) == context.m_Case.m_LinkCount;

		return isLinkCountSame && context.m_Workspace.m_IsSearchOpen &&
			context.m_Workspace.m_SearchFromSocket == context.m_Case.m_Socket;
	}

	void PreEscape(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 1)
		{
			// Remember whether the search was open when Escape went down, so a case whose opener did nothing cannot pass.
			context.m_Case.m_HasSeenPopup = context.m_Workspace.m_IsSearchOpen;
			context.m_Io.AddKeyEvent(ImGuiKey_Escape, true);
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_Escape, false);
		}
	}

	bool PostEscape(TestContext& context)
	{
		return context.m_Case.m_HasSeenPopup && !context.m_Workspace.m_IsSearchOpen;
	}

	void PreBoxSelect(TestContext& context, i32 caseFrame)
	{
		FitViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
			const ui::Rect both = ui::RectUnion
			(
				canvas.m_NodeLayouts[context.m_Nodes.m_TextureCoordinate].m_Rect,
				canvas.m_NodeLayouts[context.m_Nodes.m_Mapping].m_Rect
			);

			context.m_Case.m_From = ToScreen(context, { .x = both.min.x - 14.0f, .y = both.min.y - 14.0f });

			context.m_Case.m_To = ToScreen(context, { .x = both.max.x + 6.0f, .y = both.max.y + 6.0f });
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool PostBoxSelect(TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;

		if (!canvas.m_IsNodeSelected[context.m_Nodes.m_TextureCoordinate] ||
			!canvas.m_IsNodeSelected[context.m_Nodes.m_Mapping])
		{
			return false;
		}

		const u32 selectedCount = ui::SelectedNodeCount(canvas);

		if (selectedCount < 2)
		{
			return false;
		}

		const size_t nodeCount = NodeCount(context);

		return selectedCount < nodeCount;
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

	void PreDelete(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			const std::initializer_list<u32> targets =
			{
				context.m_Nodes.m_Mix,
				context.m_Nodes.m_Value,
			};

			SelectNodes(context, targets);
			ImGui::SetWindowFocus("Graph");
			context.m_Case.m_HistoryStartStep = context.m_Workspace.m_Document->History()->m_Current;
			context.m_Case.m_NodeCount = NodeCount(context);
			context.m_Case.m_SelectedCount = ui::SelectedNodeCount(context.m_Workspace.m_Canvas);
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_X, true);
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_X, false);
		}
	}

	bool PostDelete(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		bool isDeleted = false;

		if (context.m_Case.m_SelectedCount > 0)
		{
			const size_t expectedCount = context.m_Case.m_NodeCount - context.m_Case.m_SelectedCount;
			const size_t nodeCount = NodeCount(context);

			if (nodeCount == expectedCount)
			{
				isDeleted = document.CanUndo();
			}
		}

		const bool isRestored = document.JumpToStep(context.m_Case.m_HistoryStartStep);

		return isDeleted && isRestored;
	}

	void PreUndoKey(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			PreDelete(context, 0);
			ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
			context.m_Workspace.m_Document->DeleteSelection(canvas.m_IsNodeSelected, canvas.m_IsFrameSelected);
			context.m_Case.m_IsStartRight = NodeCount(context) + context.m_Case.m_SelectedCount == context.m_Case.m_NodeCount;
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
			context.m_Io.AddKeyEvent(ImGuiKey_Z, true);
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_Z, false);
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
		}
	}

	bool PostUndoKey(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		bool isUndone = false;

		if (context.m_Case.m_IsStartRight)
		{
			const size_t nodeCount = NodeCount(context);

			if (nodeCount == context.m_Case.m_NodeCount)
			{
				isUndone = document.CanRedo();
			}
		}

		const bool isRestored = document.JumpToStep(context.m_Case.m_HistoryStartStep);

		return isUndone && isRestored;
	}

	void PreShiftA(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			MoveMouse(context, CanvasCenter(context));
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddKeyEvent(ImGuiMod_Shift, true);
			context.m_Io.AddKeyEvent(ImGuiKey_A, true);
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_A, false);
			context.m_Io.AddKeyEvent(ImGuiMod_Shift, false);
		}
	}

	bool PostShiftA(TestContext& context)
	{
		return context.m_Workspace.m_IsSearchOpen &&
			context.m_Workspace.m_SearchFromSocket == ui::INVALID_INDEX;
	}

	void PreViewportHover(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 1)
		{
			const editor::ViewportSlot& slot = context.m_Workspace.m_Viewport;
			MoveMouse(context, slot.m_PanelOrigin + ui::Vec2{ .x = 120.0f, .y = 80.0f });
		}

		if (caseFrame == 3)
		{
			context.m_Io.AddMouseWheelEvent(0.0f, 2.0f);
		}
	}

	bool PostViewportHover(TestContext& context)
	{
		const editor::ViewportSlot& slot = context.m_Workspace.m_Viewport;

		const ui::Vec2 mousePosition = slot.m_Input.m_MousePosition;
		const bool isMouseXNear = IsNear(mousePosition.x, 120.0f, 1.0f);
		const bool isMouseYNear = IsNear(mousePosition.y, 80.0f, 1.0f);

		return slot.m_PanelWidth > 100 && slot.m_PanelHeight > 50 && slot.m_Input.m_IsHovered && isMouseXNear && isMouseYNear;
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

	void PreRightPan(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			context.m_Workspace.m_IsContextMenuOpen = false;
			context.m_Case.m_Pan = context.m_Workspace.m_Canvas.m_View.m_Pan;
			context.m_Case.m_NodePosition = CurrentGraphView(context).m_Nodes[context.m_Nodes.m_Mix].m_Position;
			// Starting over a node: the right button pans there too and moves nothing.
			context.m_Case.m_From = NodeHeaderPoint(context, context.m_Nodes.m_Mix);
			context.m_Case.m_To = context.m_Case.m_From + ui::Vec2{ .x = PAN_DRAG_X_PIXELS, .y = PAN_DRAG_Y_PIXELS };
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Right, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool PostRightPan(TestContext& context)
	{
		if (!PostPan(context))
		{
			return false;
		}

		const ui::Vec2 nodePosition = CurrentGraphView(context).m_Nodes[context.m_Nodes.m_Mix].m_Position;

		if (nodePosition != context.m_Case.m_NodePosition || context.m_Workspace.m_IsContextMenuOpen)
		{
			return false;
		}

		return !IsAnyPopupOpen();
	}

	void PreRightClick(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			context.m_Workspace.m_IsContextMenuOpen = false;
			context.m_Case.m_From = NodeHeaderPoint(context, context.m_Nodes.m_Mix);
		}

		if (caseFrame >= 1)
		{
			Click(context, caseFrame - 1, ImGuiMouseButton_Right, context.m_Case.m_From);
		}
	}

	bool PostRightClick(TestContext& context)
	{
		const bool isPopupOpen = IsAnyPopupOpen();

		return context.m_Workspace.m_IsContextMenuOpen && context.m_Workspace.m_ContextMenuNode == context.m_Nodes.m_Mix &&
			isPopupOpen;
	}

	void PreContextEscape(TestContext& context, i32 caseFrame)
	{
		PreEscape(context, caseFrame);

		if (caseFrame == 1)
		{
			context.m_Case.m_HasSeenPopup = IsAnyPopupOpen();
		}
	}

	bool PostNoPopup(TestContext& context)
	{
		if (!context.m_Case.m_HasSeenPopup)
		{
			return false;
		}

		return !IsAnyPopupOpen();
	}

	void PreContextAdd(TestContext& context, i32 caseFrame)
	{
		if (caseFrame < 8)
		{
			PreRightClick(context, caseFrame);
		}

		if (caseFrame == 8)
		{
			context.m_Case.m_HasSeenPopup = context.m_Workspace.m_IsContextMenuOpen;
			context.m_Case.m_To = ui::RectCenter(context.m_Probe.m_ContextAddRect);
		}

		if (caseFrame >= 8 && caseFrame < 11)
		{
			Click(context, caseFrame - 8, ImGuiMouseButton_Left, context.m_Case.m_To);
		}
	}

	bool PostContextAdd(TestContext& context)
	{
		return context.m_Case.m_HasSeenPopup && context.m_Workspace.m_IsSearchOpen;
	}

	enum class ContextCommand
	{
		BYPASS,
		FRAME,
		PREVIEW,
		CUT,
		COPY,
		PASTE,
		DUPLICATE,
		DELETE_NODE,
		DELETE_AND_RECONNECT,
	};

	template <ContextCommand COMMAND>
	const char* ContextCommandLabel()
	{
		if constexpr (COMMAND == ContextCommand::BYPASS)
		{
			return "Bypass";
		}
		else if constexpr (COMMAND == ContextCommand::FRAME)
		{
			return "Frame selection";
		}
		else if constexpr (COMMAND == ContextCommand::PREVIEW)
		{
			return "Preview this node";
		}
		else if constexpr (COMMAND == ContextCommand::CUT)
		{
			return "Cut";
		}
		else if constexpr (COMMAND == ContextCommand::COPY)
		{
			return "Copy";
		}
		else if constexpr (COMMAND == ContextCommand::PASTE)
		{
			return "Paste";
		}
		else if constexpr (COMMAND == ContextCommand::DUPLICATE)
		{
			return "Duplicate";
		}
		else if constexpr (COMMAND == ContextCommand::DELETE_NODE)
		{
			return "Delete";
		}
		else
		{
			return "Delete and reconnect";
		}
	}

	// The first frame of a context-menu command case: selects the Mix node, notes the start state and sets up the command.
	template <ContextCommand COMMAND>
	void PrepareContextCommand(TestContext& context)
	{
		editor::Workspace& workspace = context.m_Workspace;
		editor::IDocument& document = *workspace.m_Document;

		ZoomViewOnFirstFrame(context, 0);
		SelectNodes(context, { context.m_Nodes.m_Mix });
		context.m_Case.m_NodeCount = NodeCount(context);
		context.m_Case.m_NodeFrameCount = document.View().m_Frames.size();
		context.m_Case.m_LinkCount = LinkCount(context);
		context.m_Case.m_IsStartRight = (document.View().m_Nodes[context.m_Nodes.m_Mix].m_Flags & ui::NODE_BYPASSED) != 0;

		if constexpr (COMMAND == ContextCommand::DELETE_AND_RECONNECT)
		{
			const ui::GraphView view = document.View();
			context.m_Case.m_IsStartRight = document.Connect
			(
				view.m_Nodes[context.m_Nodes.m_Mix].m_FirstSocket,
				InputSocket(context, context.m_Nodes.m_Principled, 0)
			);

			context.m_Case.m_LinkCount = LinkCount(context);
		}
		context.m_Case.m_ActiveNode = ui::INVALID_INDEX;

		for (u32 node = 0; node < document.View().m_Nodes.size(); ++node)
		{
			if ((document.View().m_Nodes[node].m_Flags & ui::NODE_ACTIVE) != 0)
			{
				context.m_Case.m_ActiveNode = node;
			}
		}

		if constexpr (COMMAND == ContextCommand::PREVIEW)
		{
			if (context.m_Case.m_ActiveNode == context.m_Nodes.m_Mix)
			{
				document.SetActiveNode(context.m_Nodes.m_Value);
			}
		}
		if constexpr (COMMAND == ContextCommand::COPY || COMMAND == ContextCommand::CUT || COMMAND == ContextCommand::PASTE)
		{
			if constexpr (COMMAND == ContextCommand::PASTE)
			{
				editor::CopySelectedNodes(workspace);
			}
			else
			{
				ImGui::SetClipboardText("self-test clipboard marker");
			}
		}
		workspace.m_Probe->m_ContextItemLabel = ContextCommandLabel<COMMAND>();
		workspace.m_Probe->m_ContextItemRect = {};
	}

	template <ContextCommand COMMAND>
	void PreContextCommand(TestContext& context, i32 caseFrame)
	{
		editor::Workspace& workspace = context.m_Workspace;

		if (caseFrame == 0)
		{
			PrepareContextCommand<COMMAND>(context);
		}

		if (caseFrame == 1)
		{
			context.m_Case.m_From = NodeHeaderPoint(context, context.m_Nodes.m_Mix);
		}

		if (caseFrame >= 1 && caseFrame < 4)
		{
			Click(context, caseFrame - 1, ImGuiMouseButton_Right, context.m_Case.m_From);
		}

		if (caseFrame == 8)
		{
			context.m_Case.m_HasSeenPopup = workspace.m_IsContextMenuOpen && IsAnyPopupOpen();
			context.m_Case.m_To = ui::RectCenter(context.m_Probe.m_ContextItemRect);
		}

		if (caseFrame >= 8 && caseFrame < 11)
		{
			Click(context, caseFrame - 8, ImGuiMouseButton_Left, context.m_Case.m_To);
		}
	}

	// True when the clipboard text parses as exactly one node.
	bool ClipboardHoldsOneNode(TestContext& context)
	{
		editor::Workspace& workspace = context.m_Workspace;
		const char* clipboard = ImGui::GetClipboardText();
		editor::DocumentFile copied;
		std::string error;

		if (clipboard == nullptr || workspace.m_Engine.m_Registry == nullptr)
		{
			return false;
		}

		const bool isRead = editor::ReadClipboardText
		(
			*workspace.m_Engine.m_Registry,
			clipboard,
			editor::ClipboardType(*workspace.m_Document),
			copied,
			&error
		);

		if (!isRead)
		{
			return false;
		}

		return copied.m_Nodes.size() == 1;
	}

	// Narrows hasEffect for the delete-and-reconnect commands: the step label, the link count and the new link.
	bool IsDeleteReconnectDone(TestContext& context, bool hasEffect)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		hasEffect = hasEffect && LinkCount(context) + 2 == context.m_Case.m_LinkCount &&
			std::string(document.UndoLabel()) == editor::DELETE_AND_RECONNECT_STEP_LABEL;

		if (hasEffect)
		{
			const ui::GraphView view = document.View();
			const u32 destination = InputSocket(context, context.m_Nodes.m_Principled, 0);
			const u32 source = view.m_Nodes[context.m_Nodes.m_ColorRamp].m_FirstSocket;
			hasEffect = std::any_of
			(
				view.m_Links.begin(),
				view.m_Links.end(),
				[source, destination](const ui::LinkRow& link)
				{
					return link.m_FromSocket == source && link.m_ToSocket == destination;
				}
			);
		}

		return hasEffect;
	}

	template <ContextCommand COMMAND>
	bool UndoContextEffect(TestContext& context, bool hasEffect)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;

		if constexpr (COMMAND != ContextCommand::COPY && COMMAND != ContextCommand::PREVIEW)
		{
			bool shouldUndo = hasEffect;

			if (!shouldUndo && COMMAND == ContextCommand::DELETE_AND_RECONNECT)
			{
				shouldUndo = NodeCount(context) + 1 == context.m_Case.m_NodeCount;
			}

			if (shouldUndo)
			{
				shouldUndo = document.CanUndo();
			}

			if (shouldUndo)
			{
				document.Undo();
			}
			else
			{
				hasEffect = false;
			}
		}
		if constexpr (COMMAND == ContextCommand::DELETE_AND_RECONNECT)
		{
			if (context.m_Case.m_IsStartRight)
			{
				document.Undo();
			}

			hasEffect = hasEffect && context.m_Case.m_IsStartRight;
		}

		return hasEffect;
	}

	template <ContextCommand COMMAND>
	bool PostContextCommand(TestContext& context)
	{
		editor::Workspace& workspace = context.m_Workspace;
		editor::IDocument& document = *workspace.m_Document;
		bool hasEffect = false;

		if constexpr (COMMAND == ContextCommand::BYPASS)
		{
			hasEffect = ((document.View().m_Nodes[context.m_Nodes.m_Mix].m_Flags & ui::NODE_BYPASSED) != 0) !=
				context.m_Case.m_IsStartRight;
		}
		else if constexpr (COMMAND == ContextCommand::FRAME)
		{
			hasEffect = document.View().m_Frames.size() == context.m_Case.m_NodeFrameCount + 1;
		}
		else if constexpr (COMMAND == ContextCommand::PREVIEW)
		{
			hasEffect = (document.View().m_Nodes[context.m_Nodes.m_Mix].m_Flags & ui::NODE_ACTIVE) != 0;

			if (hasEffect)
			{
				document.Undo();
			}

			if (context.m_Case.m_ActiveNode == context.m_Nodes.m_Mix)
			{
				document.Undo();
			}
		}
		else if constexpr (COMMAND == ContextCommand::COPY)
		{
			hasEffect = ClipboardHoldsOneNode(context) && NodeCount(context) == context.m_Case.m_NodeCount;
		}
		else if constexpr (COMMAND == ContextCommand::PASTE || COMMAND == ContextCommand::DUPLICATE)
		{
			hasEffect = NodeCount(context) == context.m_Case.m_NodeCount + 1;
		}
		else
		{
			hasEffect = NodeCount(context) + 1 == context.m_Case.m_NodeCount;

			if constexpr (COMMAND == ContextCommand::CUT)
			{
				hasEffect = hasEffect && ClipboardHoldsOneNode(context);
			}
			if constexpr (COMMAND == ContextCommand::DELETE_AND_RECONNECT)
			{
				hasEffect = IsDeleteReconnectDone(context, hasEffect);
			}
		}

		hasEffect = UndoContextEffect<COMMAND>(context, hasEffect);

		workspace.m_Probe->m_ContextItemLabel = nullptr;

		return context.m_Case.m_HasSeenPopup && hasEffect;
	}

	// Remembers the Mix Color factor (an unlinked float input) and where its field is.
	void RememberMixFactor(TestContext& context, f32 widthFraction)
	{
		context.m_Case.m_Socket = InputSocket(context, context.m_Nodes.m_Mix, 0);
		context.m_Case.m_Value = SocketValue(context, context.m_Case.m_Socket);
		context.m_Case.m_NodePosition = context.m_Workspace.m_Document->View().m_Nodes[context.m_Nodes.m_Mix].m_Position;
		context.m_Case.m_From = ValueFieldPoint(context, context.m_Nodes.m_Mix, 0, widthFraction);
	}

	void PreFieldDrag(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			RememberMixFactor(context, MIX_FACTOR_FIELD_FRACTION);
			context.m_Case.m_To = context.m_Case.m_From + ui::Vec2{ .x = FIELD_DRAG_X_PIXELS, .y = 0.0f };
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	// The value moved by `change`, the node stayed, and one undo brings the old value back.
	bool IsOneFieldDrag(TestContext& context, f32 change)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const editor::SelfTestCaseMemory& before = context.m_Case;
		const bool isChanged = IsNear(SocketValue(context, before.m_Socket), before.m_Value + change, 0.011f * change);

		const bool isNodeStill = document.View().m_Nodes[context.m_Nodes.m_Mix].m_Position == before.m_NodePosition;
		const bool isLabelled = std::string(document.UndoLabel()) == "Edit value";

		if (!isLabelled)
		{
			return false;
		}

		document.Undo();

		const f32 restoredValue = SocketValue(context, before.m_Socket);

		return isChanged && isNodeStill && restoredValue == before.m_Value;
	}

	bool PostFieldDrag(TestContext& context)
	{
		return IsOneFieldDrag(context, FIELD_DRAG_X_PIXELS * 0.005f);
	}

	// Shift held, and a drag that also moves down: finer steps, no box select.
	void PreFineFieldDrag(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			RememberMixFactor(context, FINE_DRAG_FIELD_FRACTION);
			context.m_Case.m_To = context.m_Case.m_From + ui::Vec2{ .x = FIELD_DRAG_X_PIXELS, .y = FINE_FIELD_DRAG_Y_PIXELS };
			context.m_Workspace.m_Canvas.m_IsNodeSelected.Set(context.m_Nodes.m_Principled);
			context.m_Io.AddKeyEvent(ImGuiMod_Shift, true);
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
		}

		if (caseFrame == 2 + DRAG_FRAMES)
		{
			context.m_Io.AddKeyEvent(ImGuiMod_Shift, false);
		}
	}

	bool PostFineFieldDrag(TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		// The press selects the node whose value it changes; with Shift it joins the selection instead of replacing it.
		const u32 selectedCount = ui::SelectedNodeCount(canvas);
		const bool isNodeAdded = selectedCount == 2 &&
			canvas.m_IsNodeSelected[context.m_Nodes.m_Principled] != 0 &&
			canvas.m_IsNodeSelected[context.m_Nodes.m_Mix] != 0;
		const bool isOneFieldDrag = IsOneFieldDrag(context, FIELD_DRAG_X_PIXELS * 0.0005f);

		return isOneFieldDrag && isNodeAdded;
	}

	constexpr i32 DOUBLE_CLICK_FRAME = 2;
	constexpr i32 TYPING_FRAME = DOUBLE_CLICK_FRAME + 8;
	constexpr i32 TYPED_CASE_FRAMES = TYPING_FRAME + 8;

	// Double-click the factor field, type `text`, then press `lastKey`.
	void TypeIntoMixFactor(TestContext& context, i32 caseFrame, f32 widthFraction, const char* text, ImGuiKey lastKey)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			RememberMixFactor(context, widthFraction);
			MoveMouse(context, context.m_Case.m_From);
		}

		const i32 clickFrame = caseFrame - DOUBLE_CLICK_FRAME;

		if (clickFrame >= 0 && clickFrame < 4)
		{
			context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Left, clickFrame % 2 == 0);
		}

		if (caseFrame == TYPING_FRAME)
		{
			context.m_Io.AddInputCharactersUTF8(text);
		}

		if (caseFrame >= TYPING_FRAME + 2)
		{
			TapKey(context, caseFrame - (TYPING_FRAME + 2), lastKey);
		}
	}

	void PreTypedValue(TestContext& context, i32 caseFrame)
	{
		TypeIntoMixFactor(context, caseFrame, 0.6f, "0.25", ImGuiKey_Enter);
	}

	bool PostTypedValue(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;

		if (!IsNear(SocketValue(context, context.m_Case.m_Socket), 0.25f, 0.0001f))
		{
			return false;
		}

		document.Undo();

		const f32 restoredValue = SocketValue(context, context.m_Case.m_Socket);
		const bool isPopupOpen = IsAnyPopupOpen();

		return restoredValue == context.m_Case.m_Value && !isPopupOpen;
	}

	void PreBoolClick(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
			const ui::Vec2 center = ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, CanvasCenter(context));

			context.m_Case.m_Node = context.m_Workspace.m_Document->AddNode
			(
				editor::FindNodeType("Boolean Math"),
				center - ui::Vec2{ .x = 120.0f, .y = 40.0f }
			);
		}

		if (caseFrame == 3)
		{
			context.m_Case.m_Socket = InputSocket(context, context.m_Case.m_Node, 0);
			context.m_Case.m_Value = SocketValue(context, context.m_Case.m_Socket);
			context.m_Case.m_From = ValueFieldPoint(context, context.m_Case.m_Node, 0, 0.7f);
		}

		if (caseFrame >= 3)
		{
			Click(context, caseFrame - 3, ImGuiMouseButton_Left, context.m_Case.m_From);
		}
	}

	bool PostBoolClick(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const f32 toggled = context.m_Case.m_Value > 0.5f ? 0.0f : 1.0f;
		const bool isToggled = SocketValue(context, context.m_Case.m_Socket) == toggled;

		if (isToggled)
		{
			document.Undo();
		}

		const bool isRestored = SocketValue(context, context.m_Case.m_Socket) == context.m_Case.m_Value;
		document.Undo(); // the added node

		return isToggled && isRestored;
	}

	void PreTypedEscape(TestContext& context, i32 caseFrame)
	{
		TypeIntoMixFactor(context, caseFrame, 0.9f, "9", ImGuiKey_Escape);

		if (caseFrame == TYPING_FRAME)
		{
			context.m_Case.m_HasSeenPopup =
				context.m_Workspace.m_Canvas.m_ValueEdit.m_Type == ui::ValueEditType::TEXT_INPUT &&
				IsAnyPopupOpen();
		}
	}

	bool PostTypedEscape(TestContext& context)
	{
		if (!context.m_Case.m_HasSeenPopup)
		{
			return false;
		}

		const bool isPopupOpen = IsAnyPopupOpen();

		if (isPopupOpen)
		{
			return false;
		}

		const f32 currentValue = SocketValue(context, context.m_Case.m_Socket);

		if (currentValue != context.m_Case.m_Value)
		{
			return false;
		}

		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;

		return canvas.m_ValueEdit.m_Type == ui::ValueEditType::NONE;
	}

	constexpr u32 PRINCIPLED_IOR_INPUT = 3;
	constexpr u32 PRINCIPLED_EMISSION_INPUT = 5;
	constexpr f32 COLOR_SWATCH_FIELD_FRACTION = 0.55f;
	constexpr f32 COLOR_PICKER_CLICK_OFFSET_X = 90.0f;
	constexpr f32 COLOR_PICKER_CLICK_OFFSET_Y = 60.0f;
	constexpr ui::ColorRGBA CHANGED_EMISSION =
	{
		.r = 1.0f,
		.g = 0.0f,
		.b = 0.0f,
		.a = 1.0f,
	};

	// Click the Emission colour of the Principled node, click inside the picker that opens, close it with Escape.
	void PreColorPick(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			context.m_Case.m_Socket = InputSocket(context, context.m_Nodes.m_Principled, PRINCIPLED_EMISSION_INPUT);

			context.m_Case.m_Color = context.m_Workspace.m_Document->View().m_Sockets[context.m_Case.m_Socket].m_Color;
			context.m_Case.m_From =
				ValueFieldPoint(context, context.m_Nodes.m_Principled, PRINCIPLED_EMISSION_INPUT, COLOR_SWATCH_FIELD_FRACTION);
		}

		if (caseFrame >= 1)
		{
			Click(context, caseFrame - 1, ImGuiMouseButton_Left, context.m_Case.m_From);
		}

		if (caseFrame == 7)
		{
			const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
			context.m_Case.m_HasSeenPopup = canvas.m_ValueEdit.m_Type == ui::ValueEditType::COLOR_PICKER && IsAnyPopupOpen();

			const ui::Rect field = ui::ValueFieldRect(canvas, context.m_Case.m_Socket);
			// Inside the saturation and value square of the picker, which opens under the field.
			context.m_Case.m_To = ToScreen(context, { .x = field.min.x, .y = field.max.y }) +
				ui::Vec2{ .x = COLOR_PICKER_CLICK_OFFSET_X, .y = COLOR_PICKER_CLICK_OFFSET_Y };
		}

		if (caseFrame >= 7)
		{
			Click(context, caseFrame - 7, ImGuiMouseButton_Left, context.m_Case.m_To);
		}

		if (caseFrame >= 12)
		{
			TapKey(context, caseFrame - 12, ImGuiKey_Escape);
		}
	}

	bool PostColorPick(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const u32 socket = context.m_Case.m_Socket;
		const bool isPicked = document.View().m_Sockets[socket].m_Color != context.m_Case.m_Color;

		if (isPicked)
		{
			document.Undo();
		}

		if (!context.m_Case.m_HasSeenPopup || !isPicked)
		{
			return false;
		}

		const bool isPopupOpen = IsAnyPopupOpen();

		if (isPopupOpen)
		{
			return false;
		}

		const ui::ColorRGBA restoredColor = document.View().m_Sockets[socket].m_Color;

		return restoredColor == context.m_Case.m_Color;
	}

	enum class InspectorInputCase
	{
		FLOAT,
		INTEGER,
		BOOLEAN,
		VECTOR_X,
		VECTOR_Y,
		VECTOR_Z,
	};

	template <InspectorInputCase CASE>
	constexpr u32 InspectorComponent()
	{
		if constexpr (CASE == InspectorInputCase::VECTOR_Y)
		{
			return 1;
		}
		else if constexpr (CASE == InspectorInputCase::VECTOR_Z)
		{
			return 2;
		}
		else
		{
			return 0;
		}
	}

	template <InspectorInputCase CASE>
	void PreInspectorInput(TestContext& context, i32 caseFrame)
	{
		editor::Workspace& workspace = context.m_Workspace;

		if (caseFrame == 0)
		{
			if constexpr (CASE == InspectorInputCase::FLOAT)
			{
				context.m_Case.m_Node = context.m_Nodes.m_Mix;
			}
			else
			{
				const char* type = CASE == InspectorInputCase::INTEGER ? "Integer"
					: CASE == InspectorInputCase::BOOLEAN              ? "Boolean Math"
																	   : "Vector Math";
				context.m_Case.m_Node = workspace.m_Document->AddNode(editor::FindNodeType(type), { .x = 800.0f, .y = 800.0f });
			}

			ImGui::SetWindowFocus("Inspector");
		}

		if (caseFrame == 2)
		{
			SelectNodes(context, { context.m_Case.m_Node });
			context.m_Case.m_Socket = InputSocket(context, context.m_Case.m_Node, 0);
			const ui::SocketRow socket = workspace.m_Document->View().m_Sockets[context.m_Case.m_Socket];

			if constexpr (CASE == InspectorInputCase::VECTOR_X || CASE == InspectorInputCase::VECTOR_Y ||
						  CASE == InspectorInputCase::VECTOR_Z)
			{
				context.m_Case.m_Value = socket.m_Vector[InspectorComponent<CASE>()];
			}
			else
			{
				context.m_Case.m_Value = socket.m_Value;
			}

			workspace.m_Probe->m_InspectorSocket = context.m_Case.m_Socket;
			workspace.m_Probe->m_InspectorComponent = InspectorComponent<CASE>();
			workspace.m_Probe->m_InspectorSocketRect = {};
		}

		if (caseFrame == 6)
		{
			context.m_Case.m_From = ui::RectCenter(context.m_Probe.m_InspectorSocketRect);
			context.m_Case.m_To = context.m_Case.m_From + ui::Vec2{ .x = 80.0f, .y = 0.0f };
		}

		if (caseFrame >= 6)
		{
			if constexpr (CASE == InspectorInputCase::BOOLEAN)
			{
				Click(context, caseFrame - 6, ImGuiMouseButton_Left, context.m_Case.m_From);
			}
			else
			{
				Drag(context, caseFrame - 6, ImGuiMouseButton_Left, context.m_Case.m_From, context.m_Case.m_To);
			}
		}
	}

	template <InspectorInputCase CASE>
	bool PostInspectorInput(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const ui::SocketRow socket = document.View().m_Sockets[context.m_Case.m_Socket];
		f32 value = socket.m_Value;

		if constexpr (CASE == InspectorInputCase::VECTOR_X || CASE == InspectorInputCase::VECTOR_Y ||
					  CASE == InspectorInputCase::VECTOR_Z)
		{
			value = socket.m_Vector[InspectorComponent<CASE>()];
		}
		const bool isChanged = value != context.m_Case.m_Value;

		if (isChanged)
		{
			document.Undo();
		}

		const ui::SocketRow restored = document.View().m_Sockets[context.m_Case.m_Socket];
		f32 restoredValue = restored.m_Value;

		if constexpr (CASE == InspectorInputCase::VECTOR_X || CASE == InspectorInputCase::VECTOR_Y ||
					  CASE == InspectorInputCase::VECTOR_Z)
		{
			restoredValue = restored.m_Vector[InspectorComponent<CASE>()];
		}
		const bool isRestored = restoredValue == context.m_Case.m_Value;

		if constexpr (CASE != InspectorInputCase::FLOAT)
		{
			document.Undo();
		}
		context.m_Workspace.m_Probe->m_InspectorSocket = ui::INVALID_INDEX;
		ImGui::SetWindowFocus("Graph");

		return isChanged && isRestored;
	}

	const editor::ResetButtonRect* FindResetButton(const TestContext& context, u32 socket)
	{
		for (const editor::ResetButtonRect& button : context.m_Probe.m_ResetButtonRects)
		{
			if (button.m_Socket == socket)
			{
				return &button;
			}
		}

		return nullptr;
	}

	constexpr f32 CHANGED_FACTOR = 0.9f;

	void ChangeMixFactor(TestContext& context)
	{
		context.m_Case.m_Socket = InputSocket(context, context.m_Nodes.m_Mix, 0);
		context.m_Case.m_Value = SocketValue(context, context.m_Case.m_Socket);
		context.m_Workspace.m_Document->SetSocketValue(context.m_Case.m_Socket, CHANGED_FACTOR);
		context.m_Workspace.m_Document->EndCoalescing();
	}

	// The changed factor went back to the default (0.5, also the scene's value) as one step; leaves the scene as it was.
	bool IsFactorReset(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const u32 socket = context.m_Case.m_Socket;
		const f32 factorValue = SocketValue(context, socket);
		const bool isResetLabel = std::string(document.UndoLabel()) == "Reset to default";
		const bool isDefault = factorValue == 0.5f && isResetLabel;

		if (!isDefault)
		{
			return false;
		}

		document.Undo();
		const bool isUndone = SocketValue(context, socket) == CHANGED_FACTOR;
		document.Undo(); // the change the case made

		const f32 restoredValue = SocketValue(context, socket);

		return isUndone && restoredValue == context.m_Case.m_Value;
	}

	void PreInspectorReset(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			ChangeMixFactor(context);
			SelectNodes(context, { context.m_Nodes.m_Mix });
		}

		if (caseFrame == 5)
		{
			const editor::ResetButtonRect* button = FindResetButton(context, context.m_Case.m_Socket);
			context.m_Case.m_From = button ? ui::RectCenter(button->m_Rect) : ui::Vec2{};
		}

		if (caseFrame >= 5)
		{
			Click(context, caseFrame - 5, ImGuiMouseButton_Left, context.m_Case.m_From);
		}
	}

	bool PostInspectorReset(TestContext& context)
	{
		return IsFactorReset(context);
	}

	// Changes IOR and Emission, two inputs that no earlier case links (a linked input is not reset).
	void PreResetAll(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			editor::IDocument& document = *context.m_Workspace.m_Document;
			const u32 ior = InputSocket(context, context.m_Nodes.m_Principled, PRINCIPLED_IOR_INPUT);
			const u32 emission = InputSocket(context, context.m_Nodes.m_Principled, PRINCIPLED_EMISSION_INPUT);

			context.m_Case.m_Value = SocketValue(context, ior);
			context.m_Case.m_Color = document.View().m_Sockets[emission].m_Color;
			document.SetSocketValue(ior, 2.0f);
			document.EndCoalescing();
			document.SetSocketColor(emission, CHANGED_EMISSION);
			document.EndCoalescing();
			SelectNodes(context, { context.m_Nodes.m_Principled });
		}

		if (caseFrame == 5)
		{
			const editor::ResetButtonRect* button = FindResetButton(context, ui::INVALID_INDEX);
			context.m_Case.m_From = button ? ui::RectCenter(button->m_Rect) : ui::Vec2{};
		}

		if (caseFrame >= 5)
		{
			Click(context, caseFrame - 5, ImGuiMouseButton_Left, context.m_Case.m_From);
		}
	}

	bool PostResetAll(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const u32 ior = InputSocket(context, context.m_Nodes.m_Principled, PRINCIPLED_IOR_INPUT);
		const u32 emission = InputSocket(context, context.m_Nodes.m_Principled, PRINCIPLED_EMISSION_INPUT);
		const f32 defaultedIor = SocketValue(context, ior);
		const ui::ColorRGBA defaultedEmission = document.View().m_Sockets[emission].m_Color;
		const bool isResetLabel = std::string(document.UndoLabel()) == "Reset to default";
		const ui::ColorRGBA defaultEmission =
		{
			.r = 0.0f,
			.g = 0.0f,
			.b = 0.0f,
			.a = 1.0f,
		};

		const bool isDefault = defaultedIor == 1.45f && defaultedEmission == defaultEmission && isResetLabel;

		if (!isDefault)
		{
			return false;
		}

		document.Undo(); // one step brings both back
		const f32 undoneIor = SocketValue(context, ior);
		const ui::ColorRGBA undoneEmission = document.View().m_Sockets[emission].m_Color;
		const bool isUndone = undoneIor == 2.0f && undoneEmission == CHANGED_EMISSION;
		document.Undo();
		document.Undo();

		if (!isUndone)
		{
			return false;
		}

		const f32 restoredIor = SocketValue(context, ior);

		if (restoredIor != context.m_Case.m_Value)
		{
			return false;
		}

		const ui::ColorRGBA restoredEmission = document.View().m_Sockets[emission].m_Color;

		return restoredEmission == context.m_Case.m_Color;
	}

	// Right-click the changed factor field, then click "Reset to default" in the menu.
	void PreMenuReset(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			ChangeMixFactor(context);
		}

		if (caseFrame == 3)
		{
			context.m_Case.m_From = ValueFieldPoint(context, context.m_Nodes.m_Mix, 0, MIX_FACTOR_FIELD_FRACTION);
		}

		if (caseFrame >= 3 && caseFrame < 6)
		{
			Click(context, caseFrame - 3, ImGuiMouseButton_Right, context.m_Case.m_From);
		}

		if (caseFrame == 10)
		{
			context.m_Case.m_To = ui::RectCenter(context.m_Probe.m_ContextResetRect);
		}

		if (caseFrame >= 10)
		{
			Click(context, caseFrame - 10, ImGuiMouseButton_Left, context.m_Case.m_To);
		}
	}

	bool PostMenuReset(TestContext& context)
	{
		const bool isPopupOpen = IsAnyPopupOpen();

		if (isPopupOpen)
		{
			return false;
		}

		const bool isFactorReset = IsFactorReset(context);

		return isFactorReset;
	}

	void PreMenuResetAll(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			context.m_Workspace.m_Probe->m_ContextItemLabel = "Reset all inputs";
			context.m_Workspace.m_Probe->m_ContextItemRect = {};
		}

		if (caseFrame < 10)
		{
			PreMenuReset(context, caseFrame);
		}

		if (caseFrame == 10)
		{
			context.m_Case.m_HasSeenPopup = IsAnyPopupOpen();
			context.m_Case.m_To = ui::RectCenter(context.m_Probe.m_ContextItemRect);
		}

		if (caseFrame >= 10 && caseFrame < 13)
		{
			Click(context, caseFrame - 10, ImGuiMouseButton_Left, context.m_Case.m_To);
		}
	}

	bool PostMenuResetAll(TestContext& context)
	{
		editor::Workspace& workspace = context.m_Workspace;
		workspace.m_Probe->m_ContextItemLabel = nullptr;

		if (!context.m_Case.m_HasSeenPopup)
		{
			return false;
		}

		const bool isPopupOpen = IsAnyPopupOpen();

		if (isPopupOpen)
		{
			return false;
		}

		const bool isFactorReset = IsFactorReset(context);

		return isFactorReset;
	}

	// ------------------------------------------------------------------- selection (the canvas key bindings)
	constexpr u32 SCENE_DETAIL_FRAME = 1; // "Surface detail", around the image and the normal map

	// A left drag with a modifier key held (ImGuiMod_None: no key).
	void ModifiedDrag(TestContext& context, i32 caseFrame, ImGuiKey modifier, ui::Vec2 from, ui::Vec2 to)
	{
		if (modifier != ImGuiMod_None && (caseFrame == 0 || caseFrame == DRAG_FRAMES - 1))
		{
			context.m_Io.AddKeyEvent(modifier, caseFrame == 0);
		}

		Drag(context, caseFrame, ImGuiMouseButton_Left, from, to);
	}

	constexpr i32 CLICK_FRAMES = 5;

	// A left click with a modifier key held, over CLICK_FRAMES frames.
	void ModifiedClick(TestContext& context, i32 caseFrame, ImGuiKey modifier, ui::Vec2 point)
	{
		if (modifier != ImGuiMod_None && (caseFrame == 0 || caseFrame == CLICK_FRAMES - 2))
		{
			context.m_Io.AddKeyEvent(modifier, caseFrame == 0);
		}

		Click(context, caseFrame, ImGuiMouseButton_Left, point);
	}

	// No node and no frame header under the point.
	bool IsEmptyCanvas(const TestContext& context, ui::Vec2 screen)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		const ui::GraphView view = CurrentGraphView(context);
		const ui::Vec2 world = ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, screen);

		const u32 hitNode = ui::HitTestNode(canvas, view, world);

		if (hitNode != ui::INVALID_INDEX)
		{
			return false;
		}

		const u32 hitFrame = ui::HitTestFrameHeader(view, world);

		return hitFrame == ui::INVALID_INDEX;
	}

	// The drag from empty canvas above Mix Color to past the lower right of the Value node.
	void AimBoxOverMixAndValue(TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		const ui::Rect both = ui::RectUnion
		(
			canvas.m_NodeLayouts[context.m_Nodes.m_Mix].m_Rect,
			canvas.m_NodeLayouts[context.m_Nodes.m_Value].m_Rect
		);

		context.m_Case.m_From = ToScreen(context, { .x = both.min.x - 20.0f, .y = both.min.y - 30.0f });

		context.m_Case.m_To = ToScreen(context, { .x = both.max.x + 5.0f, .y = both.max.y + 5.0f });
		context.m_Case.m_IsStartRight = IsEmptyCanvas(context, context.m_Case.m_From);
	}

	void BoxOverMixAndValue(TestContext& context, i32 caseFrame, ImGuiKey modifier, std::initializer_list<u32> before)
	{
		FitViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			SelectNodes(context, before);
			AimBoxOverMixAndValue(context);
		}

		if (caseFrame >= 2)
		{
			ModifiedDrag(context, caseFrame - 2, modifier, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool IsBoxSelected(const TestContext& context, u32 node)
	{
		return context.m_Workspace.m_Canvas.m_IsNodeSelected[node] != 0;
	}

	void PreBoxReplace(TestContext& context, i32 caseFrame)
	{
		BoxOverMixAndValue(context, caseFrame, ImGuiMod_None, { context.m_Nodes.m_Principled });
	}

	bool PostBoxReplace(TestContext& context)
	{
		if (!context.m_Case.m_IsStartRight)
		{
			return false;
		}

		const bool isMixSelected = IsBoxSelected(context, context.m_Nodes.m_Mix);
		const bool isValueSelected = IsBoxSelected(context, context.m_Nodes.m_Value);
		const bool isPrincipledSelected = IsBoxSelected(context, context.m_Nodes.m_Principled);
		const bool isImageSelected = IsBoxSelected(context, context.m_Nodes.m_Image);

		return isMixSelected && isValueSelected && !isPrincipledSelected && !isImageSelected;
	}

	void PreBoxInFrame(TestContext& context, i32 caseFrame)
	{
		FitViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
			const ui::GraphView view = CurrentGraphView(context);
			const ui::Rect& image = canvas.m_NodeLayouts[context.m_Nodes.m_Image].m_Rect;
			const ui::Rect both = ui::RectUnion(image, canvas.m_NodeLayouts[context.m_Nodes.m_NormalMap].m_Rect);

			const ui::Vec2 start = { .x = image.min.x - 15.0f, .y = image.min.y - 20.0f };
			const ui::FrameRow& frame = view.m_Frames[SCENE_DETAIL_FRAME];
			SelectNodes(context, { context.m_Nodes.m_Principled });
			context.m_Case.m_From = ToScreen(context, start);
			context.m_Case.m_To = ToScreen(context, { .x = both.max.x + 5.0f, .y = both.max.y + 5.0f });

			context.m_Case.m_NodePosition = frame.m_Position;
			context.m_Case.m_IsStartRight = IsEmptyCanvas(context, context.m_Case.m_From) &&
				ui::ContainsPoint(ui::MakeRect(frame.m_Position, frame.m_Size), start);
		}

		if (caseFrame >= 2)
		{
			ModifiedDrag(context, caseFrame - 2, ImGuiMod_None, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool PostBoxInFrame(TestContext& context)
	{
		if (!context.m_Case.m_IsStartRight)
		{
			return false;
		}

		const bool isImageSelected = IsBoxSelected(context, context.m_Nodes.m_Image);

		if (!isImageSelected)
		{
			return false;
		}

		const bool isNormalMapSelected = IsBoxSelected(context, context.m_Nodes.m_NormalMap);

		if (!isNormalMapSelected)
		{
			return false;
		}

		const bool isPrincipledSelected = IsBoxSelected(context, context.m_Nodes.m_Principled);

		if (isPrincipledSelected)
		{
			return false;
		}

		const bool isMixSelected = IsBoxSelected(context, context.m_Nodes.m_Mix);

		if (isMixSelected)
		{
			return false;
		}

		const ui::GraphView view = CurrentGraphView(context);
		const bool isFrameUnmoved = view.m_Frames[SCENE_DETAIL_FRAME].m_Position == context.m_Case.m_NodePosition;

		return isFrameUnmoved;
	}

	void PreShiftBox(TestContext& context, i32 caseFrame)
	{
		BoxOverMixAndValue(context, caseFrame, ImGuiMod_Shift, { context.m_Nodes.m_Principled });
	}

	bool PostShiftBox(TestContext& context)
	{
		const std::initializer_list<u32> expected =
		{
			context.m_Nodes.m_Mix,
			context.m_Nodes.m_Value,
			context.m_Nodes.m_Principled,
			context.m_Nodes.m_Reroute,
		};

		const bool isSelectionExact = IsSelectionExactly(context, expected);

		return context.m_Case.m_IsStartRight && isSelectionExact;
	}

	// Ctrl inverts what the box covers against the selection at the press: Mix Color leaves, Value joins.
	void PreCtrlBox(TestContext& context, i32 caseFrame)
	{
		BoxOverMixAndValue(context, caseFrame, ImGuiMod_Ctrl, { context.m_Nodes.m_Mix, context.m_Nodes.m_Principled });
	}

	bool PostCtrlBox(TestContext& context)
	{
		if (!context.m_Case.m_IsStartRight)
		{
			return false;
		}

		const bool isMixSelected = IsBoxSelected(context, context.m_Nodes.m_Mix);
		const bool isValueSelected = IsBoxSelected(context, context.m_Nodes.m_Value);
		const bool isPrincipledSelected = IsBoxSelected(context, context.m_Nodes.m_Principled);

		return !isMixSelected && isValueSelected && isPrincipledSelected;
	}

	void PreAltBox(TestContext& context, i32 caseFrame)
	{
		const std::initializer_list<u32> before =
		{
			context.m_Nodes.m_Mix,
			context.m_Nodes.m_Value,
			context.m_Nodes.m_Principled,
		};

		BoxOverMixAndValue(context, caseFrame, ImGuiMod_Alt, before);
	}

	bool PostAltBox(TestContext& context)
	{
		const bool isSelectionExact = IsSelectionExactly(context, { context.m_Nodes.m_Principled });

		return context.m_Case.m_IsStartRight && isSelectionExact;
	}

	void PreEmptyClick(TestContext& context, i32 caseFrame)
	{
		FitViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			SelectNodes(context, { context.m_Nodes.m_Mix, context.m_Nodes.m_Principled });
			AimBoxOverMixAndValue(context);
		}

		if (caseFrame >= 2)
		{
			ModifiedClick(context, caseFrame - 2, ImGuiMod_None, context.m_Case.m_From);
		}
	}

	bool PostEmptyClick(TestContext& context)
	{
		const u32 selectedCount = ui::SelectedNodeCount(context.m_Workspace.m_Canvas);

		return context.m_Case.m_IsStartRight && selectedCount == 0;
	}

	void PreShiftClick(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			SelectNodes(context, { context.m_Nodes.m_Mix });
			context.m_Case.m_From = NodeHeaderPoint(context, context.m_Nodes.m_Principled);
		}

		// Twice: the second click must not take the node out again.
		if (caseFrame >= 2 && caseFrame < 2 + CLICK_FRAMES)
		{
			ModifiedClick(context, caseFrame - 2, ImGuiMod_Shift, context.m_Case.m_From);
		}

		if (caseFrame >= 30)
		{
			ModifiedClick(context, caseFrame - 30, ImGuiMod_Shift, context.m_Case.m_From);
		}
	}

	bool PostShiftClick(TestContext& context)
	{
		return IsSelectionExactly(context, { context.m_Nodes.m_Mix, context.m_Nodes.m_Principled });
	}

	void PreCtrlClick(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			SelectNodes(context, { context.m_Nodes.m_Mix });
			context.m_Case.m_From = NodeHeaderPoint(context, context.m_Nodes.m_Principled);
			context.m_Case.m_To = NodeHeaderPoint(context, context.m_Nodes.m_Mix);
		}

		if (caseFrame >= 2 && caseFrame < 2 + CLICK_FRAMES)
		{
			ModifiedClick(context, caseFrame - 2, ImGuiMod_Ctrl, context.m_Case.m_From);
		}

		if (caseFrame == 2 + CLICK_FRAMES)
		{
			context.m_Case.m_IsStartRight =
				IsSelectionExactly(context, { context.m_Nodes.m_Mix, context.m_Nodes.m_Principled });
		}

		if (caseFrame >= 30)
		{
			ModifiedClick(context, caseFrame - 30, ImGuiMod_Ctrl, context.m_Case.m_To);
		}
	}

	bool PostCtrlClick(TestContext& context)
	{
		const bool isSelectionExact = IsSelectionExactly(context, { context.m_Nodes.m_Principled });

		return context.m_Case.m_IsStartRight && isSelectionExact;
	}

	// Mix Color and Principled BSDF are dragged by the header of `dragged`, with `before` selected at the press.
	void DragTwoNodes(TestContext& context, i32 caseFrame, ImGuiKey modifier, u32 dragged, std::initializer_list<u32> before)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			const ui::GraphView view = CurrentGraphView(context);
			const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
			SelectNodes(context, before);
			context.m_Case.m_NodePosition = view.m_Nodes[context.m_Nodes.m_Mix].m_Position;
			context.m_Case.m_OtherPosition = view.m_Nodes[context.m_Nodes.m_Principled].m_Position;
			context.m_Case.m_PixelsPerWorldUnit = ui::PixelsPerWorldUnit(canvas.m_View);

			context.m_Case.m_From = NodeHeaderPoint(context, dragged);
			context.m_Case.m_To = context.m_Case.m_From + ui::Vec2{ .x = 64.0f, .y = 32.0f };
		}

		if (caseFrame >= 2)
		{
			ModifiedDrag(context, caseFrame - 2, modifier, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	// Both nodes stayed selected and moved by the same distance, and one undo puts both back.
	bool IsOneMoveOfTwoNodes(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const editor::SelfTestCaseMemory& before = context.m_Case;
		const ui::Vec2 mix = document.View().m_Nodes[context.m_Nodes.m_Mix].m_Position - before.m_NodePosition;
		const ui::Vec2 principled = document.View().m_Nodes[context.m_Nodes.m_Principled].m_Position - before.m_OtherPosition;
		// With Ctrl held the distance snaps to the grid: the expectation is only roughly the mouse distance.
		const bool isMixXMoved = IsNear(mix.x, 64.0f / before.m_PixelsPerWorldUnit, ui::GRID_SPACING);
		const bool isMixYMoved = IsNear(mix.y, 32.0f / before.m_PixelsPerWorldUnit, ui::GRID_SPACING);
		const bool isSameX = IsNear(mix.x, principled.x, 0.01f);
		const bool isSameY = IsNear(mix.y, principled.y, 0.01f);
		const bool isMoved = isMixXMoved && isMixYMoved && isSameX && isSameY;

		const bool isBothSelected = IsSelectionExactly(context, { context.m_Nodes.m_Mix, context.m_Nodes.m_Principled });

		if (std::string(document.UndoLabel()) != "Move")
		{
			return false;
		}

		document.Undo();

		if (!isMoved || !isBothSelected)
		{
			return false;
		}

		const ui::GraphView view = document.View();
		const bool isMixRestored = view.m_Nodes[context.m_Nodes.m_Mix].m_Position == before.m_NodePosition;
		const bool isPrincipledRestored = view.m_Nodes[context.m_Nodes.m_Principled].m_Position == before.m_OtherPosition;

		return isMixRestored && isPrincipledRestored;
	}

	void PreMoveSelection(TestContext& context, i32 caseFrame)
	{
		const std::initializer_list<u32> before =
		{
			context.m_Nodes.m_Mix,
			context.m_Nodes.m_Principled,
		};

		DragTwoNodes(context, caseFrame, ImGuiMod_None, context.m_Nodes.m_Mix, before);
	}

	void PreCtrlMoveSelected(TestContext& context, i32 caseFrame)
	{
		const std::initializer_list<u32> before =
		{
			context.m_Nodes.m_Mix,
			context.m_Nodes.m_Principled,
		};

		DragTwoNodes(context, caseFrame, ImGuiMod_Ctrl, context.m_Nodes.m_Principled, before);
	}

	void PreCtrlMoveUnselected(TestContext& context, i32 caseFrame)
	{
		DragTwoNodes(context, caseFrame, ImGuiMod_Ctrl, context.m_Nodes.m_Principled, { context.m_Nodes.m_Mix });
	}

	void PreShiftMoveUnselected(TestContext& context, i32 caseFrame)
	{
		DragTwoNodes(context, caseFrame, ImGuiMod_Shift, context.m_Nodes.m_Principled, { context.m_Nodes.m_Mix });
	}

	void PrePlainMoveUnselected(TestContext& context, i32 caseFrame)
	{
		DragTwoNodes(context, caseFrame, ImGuiMod_None, context.m_Nodes.m_Mix, { context.m_Nodes.m_Principled });
	}

	// Only the dragged node is selected and moved.
	bool PostPlainMoveUnselected(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const editor::SelfTestCaseMemory& before = context.m_Case;
		const bool isMixSelected = IsSelectionExactly(context, { context.m_Nodes.m_Mix });
		const ui::GraphView view = document.View();
		const bool isMixMoved = view.m_Nodes[context.m_Nodes.m_Mix].m_Position != before.m_NodePosition;
		const bool isPrincipledStill = view.m_Nodes[context.m_Nodes.m_Principled].m_Position == before.m_OtherPosition;
		const bool isOnlyDragged = isMixSelected && isMixMoved && isPrincipledStill;

		if (std::string(document.UndoLabel()) != "Move")
		{
			return false;
		}

		document.Undo();

		const ui::GraphView restoredView = document.View();
		const bool isMixRestored = restoredView.m_Nodes[context.m_Nodes.m_Mix].m_Position == before.m_NodePosition;

		return isOnlyDragged && isMixRestored;
	}

	void PreClickOneOfSelected(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			SelectNodes(context, { context.m_Nodes.m_Mix, context.m_Nodes.m_Principled });
			context.m_Case.m_From = NodeHeaderPoint(context, context.m_Nodes.m_Mix);
		}

		if (caseFrame >= 2)
		{
			ModifiedClick(context, caseFrame - 2, ImGuiMod_None, context.m_Case.m_From);
		}
	}

	bool PostClickOneOfSelected(TestContext& context)
	{
		return IsSelectionExactly(context, { context.m_Nodes.m_Mix });
	}

	void PreMakeActive(TestContext& context, i32 caseFrame)
	{
		ZoomViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			SelectNodes(context, { context.m_Nodes.m_Principled });
			context.m_Case.m_From = NodeHeaderPoint(context, context.m_Nodes.m_Mix);
			context.m_Io.AddKeyEvent(ImGuiMod_Shift, true);
		}

		if (caseFrame >= 2)
		{
			ModifiedClick(context, caseFrame - 2, ImGuiMod_Ctrl, context.m_Case.m_From);
		}

		if (caseFrame == 2 + CLICK_FRAMES)
		{
			context.m_Io.AddKeyEvent(ImGuiMod_Shift, false);
		}
	}

	bool PostMakeActive(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const bool isActive = (document.View().m_Nodes[context.m_Nodes.m_Mix].m_Flags & ui::NODE_ACTIVE) != 0;
		const bool isSelectionKept = IsSelectionExactly(context, { context.m_Nodes.m_Principled });
		document.SetActiveNode(context.m_Nodes.m_Principled);

		return isActive && isSelectionKept;
	}

	void PreSelectAllKeys(TestContext& context, i32 caseFrame)
	{
		FitViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			MoveMouse(context, FindEmptyPoint(context));
		}

		if (caseFrame >= 3)
		{
			TapKey(context, caseFrame - 3, ImGuiKey_A);
		}

		if (caseFrame == 8)
		{
			context.m_Case.m_IsStartRight = ui::SelectedNodeCount(context.m_Workspace.m_Canvas) == NodeCount(context);

			ui::ClearSelection(context.m_Workspace.m_Canvas);
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
		}

		if (caseFrame >= 10)
		{
			TapKey(context, caseFrame - 10, ImGuiKey_A);
		}

		if (caseFrame == 13)
		{
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
		}
	}

	bool PostSelectAllKeys(TestContext& context)
	{
		if (!context.m_Case.m_IsStartRight)
		{
			return false;
		}

		const u32 selectedCount = ui::SelectedNodeCount(context.m_Workspace.m_Canvas);
		const size_t totalCount = NodeCount(context);

		return selectedCount == totalCount;
	}

	// The context menu is opened at the far end of the box, so it does not cover the point the drag starts from.
	void PreBoxUnderMenu(TestContext& context, i32 caseFrame)
	{
		FitViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			AimBoxOverMixAndValue(context);
		}

		if (caseFrame >= 2 && caseFrame < 2 + CLICK_FRAMES)
		{
			Click(context, caseFrame - 2, ImGuiMouseButton_Right, context.m_Case.m_To);
		}

		if (caseFrame == 12)
		{
			context.m_Case.m_HasSeenPopup = IsAnyPopupOpen();
		}

		if (caseFrame >= 12)
		{
			ModifiedDrag(context, caseFrame - 12, ImGuiMod_None, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool PostBoxUnderMenu(TestContext& context)
	{
		if (!context.m_Case.m_IsStartRight || !context.m_Case.m_HasSeenPopup)
		{
			return false;
		}

		const bool isPopupOpen = IsAnyPopupOpen();

		if (isPopupOpen)
		{
			return false;
		}

		const bool isMixSelected = IsBoxSelected(context, context.m_Nodes.m_Mix);

		if (!isMixSelected)
		{
			return false;
		}

		const bool isValueSelected = IsBoxSelected(context, context.m_Nodes.m_Value);

		return isValueSelected;
	}

	// A number in the Inspector is being typed into (it holds ImGui's active item) when the drag starts.
	void PreBoxWhileTyping(TestContext& context, i32 caseFrame)
	{
		FitViewOnFirstFrame(context, caseFrame);

		if (caseFrame == 1)
		{
			// shows the reset button, which marks where the number widget is
			ChangeMixFactor(context);

			SelectNodes(context, { context.m_Nodes.m_Mix });
			AimBoxOverMixAndValue(context);
		}

		if (caseFrame == 5)
		{
			const editor::ResetButtonRect* button = FindResetButton(context, context.m_Case.m_Socket);
			context.m_Case.m_ScreenPoint =
				button ? ui::Vec2{ .x = button->m_Rect.min.x - 30.0f,
					.y = ui::RectCenter(button->m_Rect).y } : ui::Vec2{};
		}

		if (caseFrame >= 5 && caseFrame < 8)
		{
			Click(context, caseFrame - 5, ImGuiMouseButton_Left, context.m_Case.m_ScreenPoint);
		}

		if (caseFrame >= 8 && caseFrame < 11)
		{
			Click(context, caseFrame - 8, ImGuiMouseButton_Left, context.m_Case.m_ScreenPoint);
		}

		if (caseFrame == 14)
		{
			context.m_Case.m_HasSeenPopup = context.m_Io.WantTextInput;
		}

		if (caseFrame >= 14)
		{
			ModifiedDrag(context, caseFrame - 14, ImGuiMod_None, context.m_Case.m_From, context.m_Case.m_To);
		}
	}

	bool PostBoxWhileTyping(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const bool isSelected = IsBoxSelected(context, context.m_Nodes.m_Value);
		document.Undo(); // the change the case made

		const f32 restoredValue = SocketValue(context, context.m_Case.m_Socket);

		return context.m_Case.m_IsStartRight && context.m_Case.m_HasSeenPopup && isSelected &&
			restoredValue == context.m_Case.m_Value;
	}

	// A screen point just inside the upper right corner of the canvas, over no node.
	ui::Vec2 CanvasCornerPoint(const TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;

		const ui::Vec2 inset = { .x = canvas.m_ScreenSize.x - CANVAS_CORNER_INSET_PIXELS, .y = CANVAS_CORNER_INSET_PIXELS };

		return canvas.m_ScreenOrigin + inset;
	}

	void PreUndoValueSelection(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			ChangeMixFactor(context);
			MoveMouse(context, CanvasCornerPoint(context));
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		}

		if (caseFrame == 3)
		{
			// after the click: its release still sets the selection
			SelectNodes(context, { context.m_Nodes.m_Value });
		}

		if (caseFrame == 4)
		{
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
			context.m_Io.AddKeyEvent(ImGuiKey_Z, true);
		}

		if (caseFrame == 5)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_Z, false);
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
		}
	}

	bool PostUndoValueSelection(TestContext& context)
	{
		const f32 currentValue = SocketValue(context, context.m_Case.m_Socket);

		if (currentValue != context.m_Case.m_Value)
		{
			return false;
		}

		const bool isMixSelected = IsSelectionExactly(context, { context.m_Nodes.m_Mix });

		return isMixSelected;
	}

	// What a failed history case saw: whether the key reached the document, and which nodes ended up selected.
	void ReportHistoryState(const TestContext& context)
	{
		const editor::IDocument& document = *context.m_Workspace.m_Document;
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		std::printf
		(
			"    nodes %u (expected %u), selected %u, can undo %d (%s), text input %d, history keys taken %d\n",
			static_cast<u32>(NodeCount(context)),
			static_cast<u32>(context.m_Case.m_NodeCount),
			static_cast<u32>(ui::SelectedNodeCount(canvas)),
			document.CanUndo() ? 1 : 0,
			document.CanUndo() ? document.UndoLabel() : "",
			context.m_Io.WantTextInput ? 1 : 0,
			context.m_Workspace.m_OutlinerPanel.m_IsHistoryKeyConsumed ? 1 : 0
		);

		canvas.m_IsNodeSelected.ForEachSetBit([](u32 node) { std::printf("    selected node %u\n", node); });
	}

	void PreUndoAddedNodeSelection(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			MoveMouse(context, CanvasCornerPoint(context));
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		}

		if (caseFrame == 3)
		{
			// after the click: its release still sets the selection
			SelectNodes(context, { context.m_Nodes.m_Mix });

			context.m_Case.m_NodeCount = NodeCount(context);
			context.m_Workspace.m_Document->AddNode(0, { .x = 800.0f, .y = 800.0f });
		}

		if (caseFrame == 4)
		{
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
			context.m_Io.AddKeyEvent(ImGuiKey_Z, true);
		}

		if (caseFrame == 5)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_Z, false);
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
		}
	}

	bool PostUndoAddedNodeSelection(TestContext& context)
	{
		const bool isNodeCountSame = NodeCount(context) == context.m_Case.m_NodeCount;
		const bool isMixSelected = IsSelectionExactly(context, { context.m_Nodes.m_Mix });
		const bool isPassed = isNodeCountSame && isMixSelected;

		if (!isPassed)
		{
			ReportHistoryState(context);
		}

		return isPassed;
	}

	// ------------------------------------------------------------------------------------------------ outliner
	const editor::OutlinerRowRect* FindOutlinerRow(const TestContext& context, scene::NodeHandle node)
	{
		for (const editor::OutlinerRowRect& rect : context.m_Workspace.m_OutlinerPanel.m_RowRects)
		{
			if (rect.m_Node == node)
			{
				return &rect;
			}
		}

		return nullptr;
	}

	// The point on a row that is safe to press: the label area, left of the visibility checkbox.
	bool OutlinerRowPoint(const TestContext& context, scene::NodeHandle node, ui::Vec2& point)
	{
		const editor::OutlinerRowRect* rect = FindOutlinerRow(context, node);

		if (rect == nullptr)
		{
			return false;
		}

		// The indent and the tree arrow grow with the UI scale: an unscaled offset lands on the arrow at scale 2.
		point = { .x = rect->m_MinX + ui::Scaled(60.0f),
			.y = (rect->m_MinY + rect->m_MaxY) * 0.5f };

		return true;
	}

	// The visibility checkbox of a row; false (and `point` untouched) when the row is not drawn.
	bool OutlinerVisibilityPoint(const TestContext& context, scene::NodeHandle node, ui::Vec2& point)
	{
		const editor::OutlinerRowRect* row = FindOutlinerRow(context, node);

		if (row == nullptr)
		{
			return false;
		}

		point = { .x = row->m_VisibilityX, .y = row->m_VisibilityY };

		return true;
	}

	// How many undo steps the outliner's scene history holds.
	u32 SceneUndoStepCount(const editor::OutlinerPanel& panel)
	{
		const scene::SceneHistory& history = panel.m_History;

		return history.m_Undo.m_Current;
	}

	std::string OutlinerNameOf(editor::OutlinerPanel& panel, scene::NodeHandle node)
	{
		scene::NodeRecord record;

		return scene::FindNodeRecord(panel.m_Scene, node, record) ? record.m_Name : std::string("<dead>");
	}

	void PreOutlinerSetup(TestContext& context, i32 caseFrame)
	{
		if (caseFrame != 0)
		{
			return;
		}

		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
		scene::ClearScene(panel.m_Scene);
		scene::ClearHistory(panel.m_Scene, panel.m_History);
		panel.m_ModelKey = "selftest";
		panel.m_ModelInstanceCount = 0;
		panel.m_Active = {};
		editor::SelfTestOutlinerNodes& nodes = context.m_Outliner;
		nodes.m_Rig = scene::CreateNode(panel.m_Scene, { .m_Name = "Rig" });
		nodes.m_Arm = scene::CreateNode(panel.m_Scene, { .m_Parent = nodes.m_Rig, .m_Name = "Arm" });

		nodes.m_Hand = scene::CreateNode(panel.m_Scene, { .m_Parent = nodes.m_Arm, .m_Name = "Hand" });

		nodes.m_Leg = scene::CreateNode(panel.m_Scene, { .m_Parent = nodes.m_Rig, .m_Name = "Leg" });

		nodes.m_Prop = scene::CreateNode(panel.m_Scene, { .m_Name = "Prop" });
	}

	bool PostOutlinerSetup(TestContext& context)
	{
		const editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;

		const size_t rowRectCount = panel.m_RowRects.size();

		if (panel.m_DrawnRowCount != 5 || rowRectCount != 5)
		{
			return false;
		}

		const editor::SelfTestOutlinerNodes& nodes = context.m_Outliner;
		const scene::NodeHandle expected[] = { nodes.m_Rig,
			nodes.m_Arm,
			nodes.m_Hand,
			nodes.m_Leg,
			nodes.m_Prop };

		const u32 depths[] = { 0, 1, 2, 1, 0 };

		for (u32 index = 0; index < 5; ++index)
		{
			if (panel.m_RowRects[index].m_Node != expected[index] ||
				panel.m_Tree.m_Lines[index].m_Depth != depths[index])
			{
				return false;
			}
		}

		return true;
	}

	enum class OutlinerToolbarCase
	{
		UNDO,
		REDO,
		ADD,
		DELETE_NODE,
	};

	// The first frame of a toolbar case: the arm is selected, and the undo and redo cases start with it hidden.
	template <OutlinerToolbarCase CASE>
	void SetUpOutlinerToolbarCase(TestContext& context)
	{
		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
		PreOutlinerSetup(context, 0);
		editor::OutlinerSelect(panel, context.m_Outliner.m_Arm, false);

		if constexpr (CASE == OutlinerToolbarCase::UNDO || CASE == OutlinerToolbarCase::REDO)
		{
			scene::EditSetVisible(panel.m_Scene, panel.m_History, context.m_Outliner.m_Arm, false);

			if constexpr (CASE == OutlinerToolbarCase::REDO)
			{
				editor::OutlinerUndo(panel);
			}
		}
		ImGui::SetWindowFocus("Outliner");
	}

	template <OutlinerToolbarCase CASE>
	void PreOutlinerToolbar(TestContext& context, i32 caseFrame)
	{
		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;

		if (caseFrame == 0)
		{
			SetUpOutlinerToolbarCase<CASE>(context);
		}

		if (caseFrame == 3)
		{
			constexpr u32 index = static_cast<u32>(CASE);
			context.m_Case.m_From =
			{
				.x = panel.m_ToolbarButtonCenters[index][0],
				.y = panel.m_ToolbarButtonCenters[index][1],
			};
		}

		if (caseFrame >= 3 && caseFrame < 6)
		{
			Click(context, caseFrame - 3, ImGuiMouseButton_Left, context.m_Case.m_From);
		}
	}

	template <OutlinerToolbarCase CASE>
	bool PostOutlinerToolbar(TestContext& context)
	{
		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;

		if constexpr (CASE == OutlinerToolbarCase::UNDO || CASE == OutlinerToolbarCase::REDO)
		{
			scene::NodeRecord record;
			const bool hasRecord = scene::FindNodeRecord(panel.m_Scene, context.m_Outliner.m_Arm, record);

			if (!hasRecord)
			{
				return false;
			}

			if (record.m_IsVisible != (CASE == OutlinerToolbarCase::UNDO))
			{
				return false;
			}

			const bool hasHistoryState =
				CASE == OutlinerToolbarCase::UNDO
				? scene::CanRedo(panel.m_History)
				: scene::CanUndo(panel.m_History);

			return hasHistoryState;
		}
		else if constexpr (CASE == OutlinerToolbarCase::ADD)
		{
			const u32 nodeCount = scene::NodeCount(panel.m_Scene);

			if (nodeCount != 6)
			{
				return false;
			}

			const std::string activeName = OutlinerNameOf(panel, panel.m_Active);

			if (activeName != "New node")
			{
				return false;
			}

			const scene::NodeHandle activeParent = scene::ParentOf(panel.m_Scene, panel.m_Active);

			return activeParent == context.m_Outliner.m_Arm;
		}
		else
		{
			const u32 nodeCount = scene::NodeCount(panel.m_Scene);

			if (nodeCount != 3)
			{
				return false;
			}

			const bool isArmAlive = scene::IsAlive(panel.m_Scene, context.m_Outliner.m_Arm);

			if (isArmAlive)
			{
				return false;
			}

			return !scene::IsAlive(panel.m_Scene, context.m_Outliner.m_Hand);
		}
	}

	void PreOutlinerVisibility(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			PreOutlinerSetup(context, caseFrame);
		}

		if (caseFrame == 3)
		{
			OutlinerVisibilityPoint(context, context.m_Outliner.m_Arm, context.m_Case.m_From);
		}

		if (caseFrame >= 3)
		{
			Click(context, caseFrame - 3, ImGuiMouseButton_Left, context.m_Case.m_From);
		}
	}

	bool PostOutlinerVisibility(TestContext& context)
	{
		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
		scene::NodeRecord record;
		const bool hasHiddenRecord = scene::FindNodeRecord(panel.m_Scene, context.m_Outliner.m_Arm, record);
		const bool canUndo = scene::CanUndo(panel.m_History);
		const bool isHidden = hasHiddenRecord && !record.m_IsVisible && canUndo;

		const bool isUndone = editor::OutlinerUndo(panel);
		const bool hasRestoredRecord = scene::FindNodeRecord(panel.m_Scene, context.m_Outliner.m_Arm, record);
		const bool isRestored = hasRestoredRecord && record.m_IsVisible;
		scene::ClearHistory(panel.m_Scene, panel.m_History);

		return isHidden && isUndone && isRestored;
	}

	void PreOutlinerClick(TestContext& context, i32 caseFrame)
	{
		ui::Vec2 point;

		if (caseFrame == 0)
		{
			const bool hasRowPoint = OutlinerRowPoint(context, context.m_Outliner.m_Arm, point);

			if (hasRowPoint)
			{
				MoveMouse(context, point);
			}
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddMouseButtonEvent(0, true);
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddMouseButtonEvent(0, false);
		}
	}

	bool PostOutlinerClick(TestContext& context)
	{
		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
		const scene::NodeHandle arm = context.m_Outliner.m_Arm;

		const u32 selectionCount = scene::SelectionCount(panel.m_Scene);

		if (selectionCount != 1)
		{
			return false;
		}

		const bool isArmSelected = scene::IsSelected(panel.m_Scene, arm);

		return isArmSelected && panel.m_Active == arm;
	}

	void PreOutlinerCtrlClick(TestContext& context, i32 caseFrame)
	{
		ui::Vec2 point;

		if (caseFrame == 0)
		{
			const bool hasRowPoint = OutlinerRowPoint(context, context.m_Outliner.m_Leg, point);

			if (hasRowPoint)
			{
				MoveMouse(context, point);
			}
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
			context.m_Io.AddMouseButtonEvent(0, true);
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddMouseButtonEvent(0, false);
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
		}
	}

	bool PostOutlinerCtrlClick(TestContext& context)
	{
		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
		const editor::SelfTestOutlinerNodes& nodes = context.m_Outliner;

		const u32 selectionCount = scene::SelectionCount(panel.m_Scene);

		if (selectionCount != 2)
		{
			return false;
		}

		const bool isArmSelected = scene::IsSelected(panel.m_Scene, nodes.m_Arm);

		if (!isArmSelected)
		{
			return false;
		}

		const bool isLegSelected = scene::IsSelected(panel.m_Scene, nodes.m_Leg);

		return isLegSelected;
	}

	// F2 renames the active node (the leg, clicked last): the text box opens, the typed name replaces the old one, Enter commits.
	void PreOutlinerRename(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			PreOutlinerSetup(context, caseFrame);
			editor::OutlinerSelect(context.m_Workspace.m_OutlinerPanel, context.m_Outliner.m_Leg, false);
			ImGui::SetWindowFocus("Outliner");
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_F2, true);
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_F2, false);
		}

		if (caseFrame == 4)
		{
			context.m_Io.AddInputCharactersUTF8("Foot");
		}

		if (caseFrame == 6)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_Enter, true);
		}

		if (caseFrame == 7)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_Enter, false);
		}
	}

	bool PostOutlinerRename(TestContext& context)
	{
		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;

		const bool isRenamed = OutlinerNameOf(panel, context.m_Outliner.m_Leg) == "Foot";
		const u32 undoStepCount = SceneUndoStepCount(panel);

		return isRenamed && undoStepCount == 1 && panel.m_Renaming.m_Generation == 0;
	}

	void PreOutlinerDrag(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			PreOutlinerSetup(context, caseFrame);
			editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
			scene::EditRename(panel.m_Scene, panel.m_History, context.m_Outliner.m_Leg, "Foot");
		}

		if (caseFrame == 1)
		{
			OutlinerRowPoint(context, context.m_Outliner.m_Hand, context.m_Outliner.m_DragFrom);
			OutlinerRowPoint(context, context.m_Outliner.m_Prop, context.m_Outliner.m_DragTo);
		}

		if (caseFrame >= 1)
		{
			Drag(context, caseFrame - 1, 0, context.m_Outliner.m_DragFrom, context.m_Outliner.m_DragTo);
		}
	}

	bool PostOutlinerDrag(TestContext& context)
	{
		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;

		const scene::NodeHandle handParent = scene::ParentOf(panel.m_Scene, context.m_Outliner.m_Hand);

		if (handParent != context.m_Outliner.m_Prop)
		{
			return false;
		}

		const u32 undoStepCount = SceneUndoStepCount(panel);

		if (undoStepCount != 2)
		{
			return false;
		}

		const bool areInvariantsValid = scene::CheckInvariants(panel.m_Scene).m_IsValid;

		return areInvariantsValid;
	}

	void PreOutlinerUndo(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			PreOutlinerSetup(context, caseFrame);
			editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
			scene::EditRename(panel.m_Scene, panel.m_History, context.m_Outliner.m_Leg, "Foot");
			const scene::SceneResult result =
				scene::EditReparent(panel.m_Scene, panel.m_History, context.m_Outliner.m_Hand, context.m_Outliner.m_Prop);

			context.m_Case.m_IsStartRight = result == scene::SceneResult::OK;
		}

		if (caseFrame == 1)
		{
			editor::OutlinerUndo(context.m_Workspace.m_OutlinerPanel);
		}
	}

	bool PostOutlinerUndo(TestContext& context)
	{
		if (!context.m_Case.m_IsStartRight)
		{
			return false;
		}

		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;

		const scene::NodeHandle handParent = scene::ParentOf(panel.m_Scene, context.m_Outliner.m_Hand);

		if (handParent != context.m_Outliner.m_Arm)
		{
			return false;
		}

		const bool canRedo = scene::CanRedo(panel.m_History);

		if (!canRedo)
		{
			return false;
		}

		const std::string legName = OutlinerNameOf(panel, context.m_Outliner.m_Leg);

		return legName == "Foot";
	}

	// Ctrl+Z with the Outliner focused undoes the scene edit and nothing in the material graph (one key press, one document).
	void PreOutlinerUndoKey(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			PreOutlinerSetup(context, caseFrame);
			editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
			scene::EditRename(panel.m_Scene, panel.m_History, context.m_Outliner.m_Leg, "Foot");
			ImGui::SetWindowFocus("Outliner");
		}

		if (caseFrame == 4)
		{
			const editor::IDocument& document = *context.m_Workspace.m_Document;
			context.m_HistoryRouting.m_UndoLabel = document.UndoLabel();
			context.m_HistoryRouting.m_CanRedo = document.CanRedo();
			context.m_HistoryRouting.m_Revision = document.Revision();
			context.m_HistoryRouting.m_SceneUndoCount = SceneUndoStepCount(context.m_Workspace.m_OutlinerPanel);
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
			context.m_Io.AddKeyEvent(ImGuiKey_Z, true);
		}

		if (caseFrame == 5)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_Z, false);
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
		}
	}

	bool PostOutlinerUndoKey(TestContext& context)
	{
		const editor::IDocument& document = *context.m_Workspace.m_Document;
		const editor::SelfTestHistoryRouting& before = context.m_HistoryRouting;
		const u32 sceneUndoCount = SceneUndoStepCount(context.m_Workspace.m_OutlinerPanel);
		const char* undoLabel = document.UndoLabel();
		const bool canRedo = document.CanRedo();
		const u32 revision = document.Revision();

		return before.m_SceneUndoCount > 0 && sceneUndoCount == before.m_SceneUndoCount - 1 &&
			before.m_UndoLabel == undoLabel && before.m_CanRedo == canRedo && before.m_Revision == revision;
	}

	template <bool USE_SHIFT_Z>
	void PreOutlinerRedoKey(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			PreOutlinerSetup(context, caseFrame);
			editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
			const bool isRenamed = scene::EditRename(panel.m_Scene, panel.m_History, context.m_Outliner.m_Leg, "Foot");
			const bool isUndone = editor::OutlinerUndo(panel);
			ImGui::SetWindowFocus("Outliner");
			context.m_HistoryRouting.m_Revision = context.m_Workspace.m_Document->Revision();
			const bool isOriginalName = OutlinerNameOf(panel, context.m_Outliner.m_Leg) == "Leg";
			context.m_Case.m_IsStartRight = isRenamed && isUndone && isOriginalName;
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);

			if constexpr (USE_SHIFT_Z)
			{
				context.m_Io.AddKeyEvent(ImGuiMod_Shift, true);
				context.m_Io.AddKeyEvent(ImGuiKey_Z, true);
			}
			else
			{
				context.m_Io.AddKeyEvent(ImGuiKey_Y, true);
			}
		}

		if (caseFrame == 3)
		{
			if constexpr (USE_SHIFT_Z)
			{
				context.m_Io.AddKeyEvent(ImGuiKey_Z, false);
				context.m_Io.AddKeyEvent(ImGuiMod_Shift, false);
			}
			else
			{
				context.m_Io.AddKeyEvent(ImGuiKey_Y, false);
			}

			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
		}
	}

	bool PostOutlinerRedoKey(TestContext& context)
	{
		if (!context.m_Case.m_IsStartRight)
		{
			return false;
		}

		const std::string legName = OutlinerNameOf(context.m_Workspace.m_OutlinerPanel, context.m_Outliner.m_Leg);

		if (legName != "Foot")
		{
			return false;
		}

		const editor::IDocument& document = *context.m_Workspace.m_Document;
		const u64 revision = document.Revision();

		return revision == context.m_HistoryRouting.m_Revision;
	}

	// Move the arm and the hand, let the frame loop propagate (the job path), and check the hand's world matrix follows the arm.
	void PreOutlinerPropagate(TestContext& context, i32 caseFrame)
	{
		PreOutlinerSetup(context, caseFrame);

		if (caseFrame == 1)
		{
			editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
			scene::LocalTransformComponent local;
			local.m_Position[0] = 5.0f;
			scene::EditSetLocal(panel.m_Scene, panel.m_History, context.m_Outliner.m_Arm, local);
			local.m_Position[1] = 2.0f;
			scene::EditSetLocal(panel.m_Scene, panel.m_History, context.m_Outliner.m_Hand, local);
		}
	}

	bool PostOutlinerPropagate(TestContext& context)
	{
		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
		const core::Affine& world = scene::WorldOf(panel.m_Scene, context.m_Outliner.m_Hand);

		const bool isXNear = IsNear(world.m_Values[3], 10.0f, 1e-4f);
		const bool isYNear = IsNear(world.m_Values[7], 2.0f, 1e-4f);

		return isXNear && isYNear;
	}

	// The scene saved through reflection and loaded back gives the same names, parents and world matrices.
	void PreOutlinerJSON(TestContext& context, i32 caseFrame)
	{
		PreOutlinerSetup(context, caseFrame);

		if (caseFrame != 1)
		{
			return;
		}

		editor::OutlinerPanel& panel = context.m_Workspace.m_OutlinerPanel;
		scene::UpdateTransformsSerial(panel.m_Scene);
		const u32 nodeCount = scene::NodeCount(panel.m_Scene);
		const u64 checksum = scene::SceneChecksum(panel.m_Scene);

		if (panel.m_Registry == nullptr)
		{
			context.m_Case.m_IsRoundTripEqual = false;

			return;
		}

		const std::string text = scene::SceneToJSON(panel.m_Scene, *panel.m_Registry);
		scene::SceneTables loaded;
		const scene::SceneCheck result = scene::SceneFromJSON(loaded, text, *panel.m_Registry);
		scene::UpdateTransformsSerial(loaded);
		context.m_Case.m_IsRoundTripEqual = !text.empty() && result.m_IsValid && scene::NodeCount(loaded) == nodeCount &&
			scene::SceneChecksum(loaded) == checksum;
	}

	bool PostOutlinerJSON(TestContext& context)
	{
		return context.m_Case.m_IsRoundTripEqual;
	}

	// Open the search through its shortcut, filter it, and add the matching node with Enter.
	void PreSearchAddNode(TestContext& context, i32 caseFrame)
	{
		PreShiftA(context, caseFrame);

		if (caseFrame == 0)
		{
			context.m_Case.m_NodeCount = NodeCount(context);
		}

		if (caseFrame == 5)
		{
			context.m_Io.AddInputCharactersUTF8("A constant number");
		}

		if (caseFrame == 8)
		{
			context.m_Case.m_IsStartRight =
				context.m_Workspace.m_IsSearchOpen &&
				std::strcmp(context.m_Workspace.m_SearchQuery, "A constant number") == 0;
			context.m_Io.AddKeyEvent(ImGuiKey_Enter, true);
		}

		if (caseFrame == 9)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_Enter, false);
		}
	}

	bool PostSearchAddNode(TestContext& context)
	{
		const ui::GraphView view = CurrentGraphView(context);
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		bool isValueSelected = false;

		for (u32 index = 0; index < view.m_Nodes.size(); ++index)
		{
			const bool isIndexInRange = index < canvas.m_IsNodeSelected.Size();

			if (!isIndexInRange || canvas.m_IsNodeSelected[index] == 0)
			{
				continue;
			}

			const bool isValueTitle = std::strcmp(view.m_Nodes[index].m_Title, "Value") == 0;

			if (isValueTitle)
			{
				isValueSelected = true;
			}
		}

		if (!context.m_Case.m_IsStartRight || context.m_Workspace.m_IsSearchOpen)
		{
			return false;
		}

		if (view.m_Nodes.size() != context.m_Case.m_NodeCount + 1)
		{
			return false;
		}

		const u32 selectedCount = ui::SelectedNodeCount(canvas);

		if (selectedCount != 1 || !isValueSelected)
		{
			return false;
		}

		const bool canUndo = context.m_Workspace.m_Document->CanUndo();

		return canUndo;
	}

	void PrePaletteToggleGrid(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			context.m_Case.m_IsStartRight = context.m_Workspace.m_CanvasOptions.m_ShowGrid;
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
			context.m_Io.AddKeyEvent(ImGuiKey_P, true);
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_P, false);
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
		}

		if (caseFrame == 4)
		{
			context.m_Io.AddInputCharactersUTF8("View: Toggle grid");
		}

		if (caseFrame == 7)
		{
			context.m_Case.m_HasSeenPopup = context.m_Workspace.m_IsPaletteOpen &&
				std::strcmp(context.m_Workspace.m_PaletteQuery, "View: Toggle grid") == 0;
			context.m_Io.AddKeyEvent(ImGuiKey_Enter, true);
		}

		if (caseFrame == 8)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_Enter, false);
		}
	}

	bool PostPaletteToggleGrid(TestContext& context)
	{
		ui::CanvasOptions& canvasOptions = context.m_Workspace.m_CanvasOptions;
		const bool isChanged = canvasOptions.m_ShowGrid != context.m_Case.m_IsStartRight;
		canvasOptions.m_ShowGrid = context.m_Case.m_IsStartRight;

		return context.m_Case.m_HasSeenPopup && !context.m_Workspace.m_IsPaletteOpen && isChanged;
	}

	// Every palette case enters the complete command name and verifies its document or workspace effect.
	enum class PaletteCase
	{
		UNDO,
		REDO,
		SELECT_ALL,
		DELETE_NODE,
		DUPLICATE,
		BYPASS,
		FRAME,
		MINIMAP,
		ADD_NODE,
		EARLIER,
		LATER,
		DELETE_RECONNECT,
		CUT,
		COPY,
		PASTE,
		SHORTCUTS,
	};

	template <PaletteCase CASE>
	const char* PaletteQuery()
	{
		if constexpr (CASE == PaletteCase::UNDO)
		{
			return "Edit: Undo";
		}
		else if constexpr (CASE == PaletteCase::REDO)
		{
			return "Edit: Redo";
		}
		else if constexpr (CASE == PaletteCase::SELECT_ALL)
		{
			return "Select: All";
		}
		else if constexpr (CASE == PaletteCase::DELETE_NODE)
		{
			return "Node: Delete selection";
		}
		else if constexpr (CASE == PaletteCase::DUPLICATE)
		{
			return "Node: Duplicate selection";
		}
		else if constexpr (CASE == PaletteCase::BYPASS)
		{
			return "Node: Bypass selection";
		}
		else if constexpr (CASE == PaletteCase::FRAME)
		{
			return "Node: Frame selection";
		}
		else if constexpr (CASE == PaletteCase::MINIMAP)
		{
			return "View: Toggle minimap";
		}
		else if constexpr (CASE == PaletteCase::ADD_NODE)
		{
			return "Node: Add node...";
		}
		else if constexpr (CASE == PaletteCase::EARLIER)
		{
			return "Edit: Earlier state (any branch)";
		}
		else if constexpr (CASE == PaletteCase::LATER)
		{
			return "Edit: Later state (any branch)";
		}
		else if constexpr (CASE == PaletteCase::DELETE_RECONNECT)
		{
			return "Node: Delete and reconnect";
		}
		else if constexpr (CASE == PaletteCase::CUT)
		{
			return "Edit: Cut nodes";
		}
		else if constexpr (CASE == PaletteCase::COPY)
		{
			return "Edit: Copy nodes";
		}
		else if constexpr (CASE == PaletteCase::PASTE)
		{
			return "Edit: Paste nodes";
		}
		else
		{
			return "Help: Keyboard shortcuts";
		}
	}

	// The first frame of a palette case: notes the start state, sets up the command and opens the palette with Ctrl+P.
	template <PaletteCase CASE>
	void PreparePaletteCommand(TestContext& context)
	{
		editor::Workspace& workspace = context.m_Workspace;
		editor::IDocument& document = *workspace.m_Document;

		context.m_Case.m_NodeCount = NodeCount(context);
		context.m_Case.m_NodeFrameCount = document.View().m_Frames.size();
		context.m_Case.m_IsStartRight = workspace.m_CanvasOptions.m_ShowMinimap;
		SelectNodes(context, { context.m_Nodes.m_Mix });

		if constexpr (CASE == PaletteCase::BYPASS)
		{
			context.m_Case.m_IsStartRight = (document.View().m_Nodes[context.m_Nodes.m_Mix].m_Flags & ui::NODE_BYPASSED) != 0;
		}
		if constexpr (CASE == PaletteCase::UNDO || CASE == PaletteCase::REDO)
		{
			document.AddNode(0, { .x = 800.0f, .y = 800.0f });

			if constexpr (CASE == PaletteCase::REDO)
			{
				document.Undo();
			}
		}
		if constexpr (CASE == PaletteCase::EARLIER || CASE == PaletteCase::LATER)
		{
			context.m_Case.m_HistoryStartStep = document.History()->m_Current;
			document.AddNode(0, { .x = 800.0f, .y = 800.0f });

			if constexpr (CASE == PaletteCase::LATER)
			{
				document.Undo();
			}
			context.m_Case.m_HistoryCommandStep = document.History()->m_Current;
		}
		if constexpr (CASE == PaletteCase::COPY || CASE == PaletteCase::CUT || CASE == PaletteCase::PASTE)
		{
			if constexpr (CASE != PaletteCase::PASTE)
			{
				ImGui::SetClipboardText("self-test clipboard marker");
			}
		}
		if constexpr (CASE == PaletteCase::DELETE_RECONNECT)
		{
			const ui::GraphView view = document.View();
			context.m_Case.m_IsStartRight = document.Connect
			(
				view.m_Nodes[context.m_Nodes.m_Mix].m_FirstSocket,
				InputSocket(context, context.m_Nodes.m_Principled, 0)
			);

			context.m_Case.m_LinkCount = LinkCount(context);
		}
		if constexpr (CASE == PaletteCase::PASTE)
		{
			context.m_Case.m_IsStartRight = editor::CopySelectedNodes(workspace);
		}
		if constexpr (CASE == PaletteCase::SHORTCUTS)
		{
			workspace.m_IsShortcutsWindowOpen = false;
		}
		context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
		context.m_Io.AddKeyEvent(ImGuiKey_P, true);
	}

	template <PaletteCase CASE>
	void PrePaletteCommand(TestContext& context, i32 caseFrame)
	{
		editor::Workspace& workspace = context.m_Workspace;

		if (caseFrame == 0)
		{
			PreparePaletteCommand<CASE>(context);
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_P, false);
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
		}

		if (caseFrame == 4)
		{
			context.m_Io.AddInputCharactersUTF8(PaletteQuery<CASE>());
		}

		if (caseFrame == 7)
		{
			context.m_Case.m_HasSeenPopup =
				workspace.m_IsPaletteOpen &&
				std::strcmp(workspace.m_PaletteQuery, PaletteQuery<CASE>()) == 0;
			context.m_Io.AddKeyEvent(ImGuiKey_Enter, true);
		}

		if (caseFrame == 8)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_Enter, false);
		}
	}

	template <PaletteCase CASE>
	bool PostPaletteHistoryEffect(TestContext& context)
	{
		[[maybe_unused]] editor::Workspace& workspace = context.m_Workspace;
		[[maybe_unused]] editor::IDocument& document = *workspace.m_Document;
		bool hasEffect = false;

		if constexpr (CASE == PaletteCase::UNDO)
		{
			hasEffect = NodeCount(context) == context.m_Case.m_NodeCount && document.CanRedo();
		}
		if constexpr (CASE == PaletteCase::REDO)
		{
			hasEffect = NodeCount(context) == context.m_Case.m_NodeCount + 1;

			if (hasEffect)
			{
				document.Undo();
			}
		}
		if constexpr (CASE == PaletteCase::SELECT_ALL)
		{
			hasEffect = ui::SelectedNodeCount(workspace.m_Canvas) == NodeCount(context);
		}
		if constexpr (CASE == PaletteCase::DELETE_NODE)
		{
			hasEffect = NodeCount(context) + 1 == context.m_Case.m_NodeCount && document.CanUndo();

			if (hasEffect)
			{
				document.Undo();
			}
		}
		if constexpr (CASE == PaletteCase::DUPLICATE)
		{
			hasEffect = NodeCount(context) == context.m_Case.m_NodeCount + 1 && document.CanUndo();

			if (hasEffect)
			{
				document.Undo();
			}
		}
		if constexpr (CASE == PaletteCase::BYPASS)
		{
			hasEffect = ((document.View().m_Nodes[context.m_Nodes.m_Mix].m_Flags & ui::NODE_BYPASSED) != 0) !=
				context.m_Case.m_IsStartRight;

			if (hasEffect)
			{
				document.Undo();
			}
		}
		if constexpr (CASE == PaletteCase::FRAME)
		{
			hasEffect = document.View().m_Frames.size() == context.m_Case.m_NodeFrameCount + 1 && document.CanUndo();

			if (hasEffect)
			{
				document.Undo();
			}
		}
		if constexpr (CASE == PaletteCase::MINIMAP)
		{
			hasEffect = workspace.m_CanvasOptions.m_ShowMinimap != context.m_Case.m_IsStartRight;
			workspace.m_CanvasOptions.m_ShowMinimap = context.m_Case.m_IsStartRight;
		}
		if constexpr (CASE == PaletteCase::ADD_NODE)
		{
			// The search stays open: the next case ("escape closes the palette's node search") closes it with the key.
			hasEffect = workspace.m_IsSearchOpen;
		}

		return hasEffect;
	}

	// Delete-and-reconnect and cut: the node is gone, and the undo puts it back (and removes the new link of the reconnect).
	template <PaletteCase CASE>
	bool PostPaletteRemoveEffect(TestContext& context)
	{
		editor::IDocument& document = *context.m_Workspace.m_Document;
		const bool isNodeRemoved = NodeCount(context) + 1 == context.m_Case.m_NodeCount;
		const bool canUndoRemoval = document.CanUndo();
		bool hasEffect = isNodeRemoved && canUndoRemoval;

		if constexpr (CASE == PaletteCase::CUT)
		{
			hasEffect = hasEffect && ClipboardHoldsOneNode(context);
		}
		if constexpr (CASE == PaletteCase::DELETE_RECONNECT)
		{
			hasEffect = IsDeleteReconnectDone(context, hasEffect);
		}
		const bool canUndo = document.CanUndo();
		const std::size_t nodeCount = NodeCount(context);

		if (canUndo && nodeCount + 1 == context.m_Case.m_NodeCount)
		{
			document.Undo();
		}

		if constexpr (CASE == PaletteCase::DELETE_RECONNECT)
		{
			if (context.m_Case.m_IsStartRight)
			{
				document.Undo();
			}

			hasEffect = hasEffect && context.m_Case.m_IsStartRight;
		}

		return hasEffect;
	}

	template <PaletteCase CASE>
	bool PostPaletteCommand(TestContext& context)
	{
		editor::Workspace& workspace = context.m_Workspace;
		editor::IDocument& document = *workspace.m_Document;
		bool hasEffect = false;

		hasEffect = PostPaletteHistoryEffect<CASE>(context);

		if constexpr (CASE == PaletteCase::EARLIER || CASE == PaletteCase::LATER)
		{
			const u32 commandStep = context.m_Case.m_HistoryCommandStep;
			const u32 expectedStep = CASE == PaletteCase::EARLIER ? commandStep - 1 : commandStep + 1;
			hasEffect = document.History()->m_Current == expectedStep;

			// The step the case started from must still exist; a refused jump leaves the document elsewhere, so the case fails.
			const bool hasJumped = document.JumpToStep(context.m_Case.m_HistoryStartStep);
			hasEffect = hasEffect && hasJumped;
		}
		if constexpr (CASE == PaletteCase::DELETE_RECONNECT || CASE == PaletteCase::CUT)
		{
			hasEffect = PostPaletteRemoveEffect<CASE>(context);
		}
		if constexpr (CASE == PaletteCase::COPY)
		{
			hasEffect = NodeCount(context) == context.m_Case.m_NodeCount && ClipboardHoldsOneNode(context);
		}
		if constexpr (CASE == PaletteCase::PASTE)
		{
			hasEffect =
				context.m_Case.m_IsStartRight && NodeCount(context) == context.m_Case.m_NodeCount + 1 && document.CanUndo();

			if (hasEffect)
			{
				document.Undo();
			}
		}
		if constexpr (CASE == PaletteCase::SHORTCUTS)
		{
			hasEffect = workspace.m_IsShortcutsWindowOpen;
			workspace.m_IsShortcutsWindowOpen = false;
		}

		return context.m_Case.m_HasSeenPopup && !workspace.m_IsPaletteOpen && hasEffect;
	}

	template <PaletteCase CASE>
	const char* MainMenuItemLabel()
	{
		if constexpr (CASE == PaletteCase::UNDO)
		{
			return "UNDO";
		}
		else if constexpr (CASE == PaletteCase::REDO)
		{
			return "REDO";
		}
		else if constexpr (CASE == PaletteCase::SELECT_ALL)
		{
			return "Select all";
		}
		else if constexpr (CASE == PaletteCase::DELETE_NODE)
		{
			return "Delete";
		}
		else if constexpr (CASE == PaletteCase::DUPLICATE)
		{
			return "Duplicate";
		}
		else if constexpr (CASE == PaletteCase::BYPASS)
		{
			return "Bypass";
		}
		else if constexpr (CASE == PaletteCase::FRAME)
		{
			return "Frame selection";
		}
		else
		{
			return "Add node...";
		}
	}

	// The first frame of a main-menu case: notes the start state, sets up the command and picks the menu to open.
	template <PaletteCase CASE>
	void PrepareMainMenuCommand(TestContext& context)
	{
		editor::Workspace& workspace = context.m_Workspace;
		editor::IDocument& document = *workspace.m_Document;

		context.m_Case.m_NodeCount = NodeCount(context);
		context.m_Case.m_NodeFrameCount = document.View().m_Frames.size();
		SelectNodes(context, { context.m_Nodes.m_Mix });

		if constexpr (CASE == PaletteCase::BYPASS)
		{
			context.m_Case.m_IsStartRight = (document.View().m_Nodes[context.m_Nodes.m_Mix].m_Flags & ui::NODE_BYPASSED) != 0;
		}
		if constexpr (CASE == PaletteCase::UNDO || CASE == PaletteCase::REDO)
		{
			document.AddNode(0, { .x = 800.0f, .y = 800.0f });

			if constexpr (CASE == PaletteCase::REDO)
			{
				document.Undo();
			}
		}
		workspace.m_Probe->m_CommandMenuItemLabel = MainMenuItemLabel<CASE>();
		workspace.m_Probe->m_CommandMenuItemRect = {};

		if constexpr (CASE == PaletteCase::BYPASS || CASE == PaletteCase::FRAME || CASE == PaletteCase::ADD_NODE)
		{
			context.m_Case.m_From = ui::RectCenter(context.m_Probe.m_NodeMenuRect);
		}
		else
		{
			context.m_Case.m_From = ui::RectCenter(context.m_Probe.m_EditMenuRect);
		}
	}

	template <PaletteCase CASE>
	void PreMainMenuCommand(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			PrepareMainMenuCommand<CASE>(context);
		}

		if (caseFrame < 3)
		{
			Click(context, caseFrame, ImGuiMouseButton_Left, context.m_Case.m_From);
		}

		if (caseFrame == 5)
		{
			context.m_Case.m_To = ui::RectCenter(context.m_Probe.m_CommandMenuItemRect);
			context.m_Case.m_HasSeenPopup = IsAnyPopupOpen();
		}

		if (caseFrame >= 5 && caseFrame < 8)
		{
			Click(context, caseFrame - 5, ImGuiMouseButton_Left, context.m_Case.m_To);
		}
	}

	template <PaletteCase CASE>
	bool PostMainMenuCommand(TestContext& context)
	{
		context.m_Workspace.m_Probe->m_CommandMenuItemLabel = nullptr;

		const bool hasEffect = PostPaletteCommand<CASE>(context);

		if constexpr (CASE == PaletteCase::ADD_NODE)
		{
			// No escape case follows the menu variant, so close the search here instead of leaving it open for the next case.
			context.m_Workspace.m_IsSearchOpen = false;
		}

		return hasEffect;
	}

	enum class GraphKeyCase
	{
		CLEAR_SELECTION,
		DELETE_NODE,
		DUPLICATE,
	};

	template <GraphKeyCase CASE>
	void PreGraphKey(TestContext& context, i32 caseFrame)
	{
		if (caseFrame == 0)
		{
			FitViewOnFirstFrame(context, caseFrame);
			SelectNodes(context, { context.m_Nodes.m_Mix });
			context.m_Case.m_NodeCount = NodeCount(context);
			MoveMouse(context, FindEmptyPoint(context));
		}

		if (caseFrame == 2)
		{
			if constexpr (CASE == GraphKeyCase::CLEAR_SELECTION)
			{
				context.m_Io.AddKeyEvent(ImGuiMod_Alt, true);
				context.m_Io.AddKeyEvent(ImGuiKey_A, true);
			}
			if constexpr (CASE == GraphKeyCase::DELETE_NODE)
			{
				context.m_Io.AddKeyEvent(ImGuiKey_Delete, true);
			}
			if constexpr (CASE == GraphKeyCase::DUPLICATE)
			{
				context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
				context.m_Io.AddKeyEvent(ImGuiKey_D, true);
			}
		}

		if (caseFrame == 3)
		{
			if constexpr (CASE == GraphKeyCase::CLEAR_SELECTION)
			{
				context.m_Io.AddKeyEvent(ImGuiKey_A, false);
				context.m_Io.AddKeyEvent(ImGuiMod_Alt, false);
			}
			if constexpr (CASE == GraphKeyCase::DELETE_NODE)
			{
				context.m_Io.AddKeyEvent(ImGuiKey_Delete, false);
			}
			if constexpr (CASE == GraphKeyCase::DUPLICATE)
			{
				context.m_Io.AddKeyEvent(ImGuiKey_D, false);
				context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
			}
		}
	}

	template <GraphKeyCase CASE>
	bool PostGraphKey(TestContext& context)
	{
		if constexpr (CASE == GraphKeyCase::CLEAR_SELECTION)
		{
			return ui::SelectedNodeCount(context.m_Workspace.m_Canvas) == 0;
		}
		else
		{
			const size_t expected =
				CASE == GraphKeyCase::DELETE_NODE
				? context.m_Case.m_NodeCount - 1
				: context.m_Case.m_NodeCount + 1;
			editor::IDocument& document = *context.m_Workspace.m_Document;
			const bool isCountExpected = NodeCount(context) == expected;
			const bool canUndo = document.CanUndo();
			const bool hasEffect = isCountExpected && canUndo;

			if (hasEffect)
			{
				document.Undo();
			}

			return hasEffect;
		}
	}

	// ---- Palette commands that fit the view, focus a panel, reset the layout, start a tour or replace the document -----------
	// Each case runs the command through the palette (Ctrl+P, the full name, Enter) and asserts what the command changes.

	enum class CommandCase
	{
		FIT_ALL,
		FIT_SELECTION,
		SHOW_HISTORY,
		RESET_LAYOUT,
		START_TOUR,
		SCENE_STRESS,
		SCENE_SHOWCASE,
		SCENE_EMPTY,
		SCENE_MATERIAL,
	};

	// frames of one command case: the palette needs 9, a new scene or a tour one more frame to load
	constexpr i32 COMMAND_CASE_FRAMES = 16;
	// a zoom the fit commands never choose for the graph: far out
	constexpr f32 COMMAND_PRESET_ZOOM = 0.2f;
	// where the preset view looks at, far from every node (world pixels)
	constexpr f32 COMMAND_PRESET_WORLD_OFFSET = -5000.0f;
	// how far a fitted rectangle's centre may be from the canvas centre (screen pixels)
	constexpr f32 COMMAND_CENTER_TOLERANCE = 4.0f;
	// a fitted view keeps the fitted nodes inside the canvas, give or take a rounding error (screen pixels)
	constexpr f32 COMMAND_EDGE_TOLERANCE = 1.0f;

	template <CommandCase CASE>
	const char* CommandQuery()
	{
		if constexpr (CASE == CommandCase::FIT_ALL)
		{
			return "View: Fit all";
		}
		else if constexpr (CASE == CommandCase::FIT_SELECTION)
		{
			return "View: Fit selection";
		}
		else if constexpr (CASE == CommandCase::SHOW_HISTORY)
		{
			return "View: History";
		}
		else if constexpr (CASE == CommandCase::RESET_LAYOUT)
		{
			return "View: Reset Dock Layout";
		}
		else if constexpr (CASE == CommandCase::START_TOUR)
		{
			return "Help: Tour";
		}
		else if constexpr (CASE == CommandCase::SCENE_STRESS)
		{
			return "Scene: Stress";
		}
		else if constexpr (CASE == CommandCase::SCENE_SHOWCASE)
		{
			return "Scene: Showcase";
		}
		else if constexpr (CASE == CommandCase::SCENE_EMPTY)
		{
			return "Scene: Empty";
		}
		else
		{
			return "Scene: Material";
		}
	}

	// The scene name a SCENE_* case loads; null for the other cases.
	template <CommandCase CASE>
	const char* CommandSceneName()
	{
		if constexpr (CASE == CommandCase::SCENE_STRESS)
		{
			return "stress";
		}
		else if constexpr (CASE == CommandCase::SCENE_SHOWCASE)
		{
			return "showcase";
		}
		else if constexpr (CASE == CommandCase::SCENE_EMPTY)
		{
			return "empty";
		}
		else if constexpr (CASE == CommandCase::SCENE_MATERIAL)
		{
			return "material";
		}
		else
		{
			return nullptr;
		}
	}

	// The view of a fit case before the command: zoomed far out and looking at an empty place.
	void PresetCommandView(TestContext& context)
	{
		ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		canvas.m_View.m_Zoom = COMMAND_PRESET_ZOOM;
		canvas.m_View = ui::CenterViewOn
		(
			canvas.m_View,
			canvas.m_ScreenSize,
			{ .x = COMMAND_PRESET_WORLD_OFFSET, .y = COMMAND_PRESET_WORLD_OFFSET }
		);
	}

	// The first frame of a command case: saves the document, notes the start state, presets the view and opens the palette.
	template <CommandCase CASE>
	void PrepareCommand(TestContext& context)
	{
		editor::Workspace& workspace = context.m_Workspace;

		// an unsaved document would put the discard question before a new scene or a tour
		workspace.m_Document->MarkSaved();
		editor::StopTour(workspace.m_Tour);
		context.m_Case.m_NodeCount = NodeCount(context);
		context.m_Case.m_DocumentSerial = workspace.m_DocumentSerial;

		if constexpr (CASE == CommandCase::FIT_ALL || CASE == CommandCase::FIT_SELECTION)
		{
			PresetCommandView(context);
			ui::ClearSelection(workspace.m_Canvas);
		}
		if constexpr (CASE == CommandCase::FIT_SELECTION)
		{
			SelectNodes(context, { context.m_Nodes.m_Mix });
		}
		if constexpr (CASE == CommandCase::RESET_LAYOUT)
		{
			// leave the layout: the Log tab becomes a floating window
			ImGuiWindow* log = ImGui::FindWindowByName("Log");

			if (log != nullptr)
			{
				ImGui::DockContextQueueUndockWindow(ImGui::GetCurrentContext(), log);
			}
		}

		context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, true);
		context.m_Io.AddKeyEvent(ImGuiKey_P, true);
	}

	template <CommandCase CASE>
	void PreCommand(TestContext& context, i32 caseFrame)
	{
		editor::Workspace& workspace = context.m_Workspace;

		if (caseFrame == 0)
		{
			PrepareCommand<CASE>(context);
		}

		if (caseFrame == 1)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_P, false);
			context.m_Io.AddKeyEvent(ImGuiMod_Ctrl, false);
		}

		if (caseFrame == 4)
		{
			context.m_Io.AddInputCharactersUTF8(CommandQuery<CASE>());
		}

		if (caseFrame == 7)
		{
			context.m_Case.m_HasSeenPopup =
				workspace.m_IsPaletteOpen &&
				std::strcmp(workspace.m_PaletteQuery, CommandQuery<CASE>()) == 0;

			if constexpr (CASE == CommandCase::RESET_LAYOUT)
			{
				const ImGuiWindow* log = ImGui::FindWindowByName("Log");
				context.m_Case.m_IsStartRight = log != nullptr && log->DockId == 0;
			}

			context.m_Io.AddKeyEvent(ImGuiKey_Enter, true);
		}

		if (caseFrame == 8)
		{
			context.m_Io.AddKeyEvent(ImGuiKey_Enter, false);
		}
	}

	// Whether `rect` (world) lies inside the canvas on screen with the canvas' current view.
	bool IsWorldRectOnCanvas(const ui::CanvasState& canvas, const ui::Rect& rect)
	{
		const ui::Vec2 low = ui::WorldToScreen(canvas.m_View, canvas.m_ScreenOrigin, rect.min);
		const ui::Vec2 high = ui::WorldToScreen(canvas.m_View, canvas.m_ScreenOrigin, rect.max);

		return low.x >= canvas.m_ScreenOrigin.x - COMMAND_EDGE_TOLERANCE &&
			low.y >= canvas.m_ScreenOrigin.y - COMMAND_EDGE_TOLERANCE &&
			high.x <= canvas.m_ScreenOrigin.x + canvas.m_ScreenSize.x + COMMAND_EDGE_TOLERANCE &&
			high.y <= canvas.m_ScreenOrigin.y + canvas.m_ScreenSize.y + COMMAND_EDGE_TOLERANCE;
	}

	// Fit all: the zoom left the preset, and the box of every node and frame is on the canvas.
	bool HasFitAllEffect(const TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;

		const bool isBoundsOnCanvas = IsWorldRectOnCanvas(canvas, canvas.m_Bounds);

		return canvas.m_View.m_Zoom != COMMAND_PRESET_ZOOM && isBoundsOnCanvas;
	}

	// Fit selection: one node fills the canvas (the zoom went up from the preset) and sits in its middle.
	bool HasFitSelectionEffect(const TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		const ui::Rect& node = canvas.m_NodeLayouts[context.m_Nodes.m_Mix].m_Rect;
		const ui::Vec2 center = ui::WorldToScreen(canvas.m_View, canvas.m_ScreenOrigin, ui::RectCenter(node));

		const ui::Vec2 canvasCenter = canvas.m_ScreenOrigin + canvas.m_ScreenSize * 0.5f;

		const bool isNodeOnCanvas = IsWorldRectOnCanvas(canvas, node);
		const bool isCenteredX = IsNear(center.x, canvasCenter.x, COMMAND_CENTER_TOLERANCE);
		const bool isCenteredY = IsNear(center.y, canvasCenter.y, COMMAND_CENTER_TOLERANCE);

		return canvas.m_View.m_Zoom > COMMAND_PRESET_ZOOM && isNodeOnCanvas && isCenteredX && isCenteredY;
	}

	// A new scene: another document, with the nodes the scene has when it is made fresh.
	bool HasSceneEffect(const TestContext& context, const char* sceneName)
	{
		const std::unique_ptr<editor::IDocument> fresh = editor::MakeScene(sceneName);

		if (fresh == nullptr)
		{
			return false;
		}

		if (context.m_Workspace.m_DocumentSerial == context.m_Case.m_DocumentSerial)
		{
			return false;
		}

		const std::size_t currentCount = NodeCount(context);
		const std::size_t freshCount = fresh->View().m_Nodes.size();

		return currentCount == freshCount;
	}

	template <CommandCase CASE>
	bool PostCommand(TestContext& context)
	{
		editor::Workspace& workspace = context.m_Workspace;
		bool hasEffect = false;

		if constexpr (CASE == CommandCase::FIT_ALL)
		{
			hasEffect = HasFitAllEffect(context);
		}
		else if constexpr (CASE == CommandCase::FIT_SELECTION)
		{
			hasEffect = HasFitSelectionEffect(context);
		}
		else if constexpr (CASE == CommandCase::SHOW_HISTORY)
		{
			// the History window has the focus
			const ImGuiWindow* focused = ImGui::GetCurrentContext()->NavWindow;
			hasEffect = focused != nullptr && std::strcmp(focused->Name, "History") == 0;
		}
		else if constexpr (CASE == CommandCase::RESET_LAYOUT)
		{
			// the Log tab was floating before the command and is docked again, and the request is used up
			const ImGuiWindow* log = ImGui::FindWindowByName("Log");
			hasEffect = context.m_Case.m_IsStartRight && log != nullptr && log->DockId != 0 && !workspace.m_ShouldResetLayout;
		}
		else if constexpr (CASE == CommandCase::START_TOUR)
		{
			// the tour runs on a fresh document of its own, and its file is named; stop it so later cases are unaffected
			hasEffect = workspace.m_Tour.m_Status == editor::TourStatus::RUNNING && !workspace.m_Tour.m_File.m_Name.empty() &&
				workspace.m_DocumentSerial != context.m_Case.m_DocumentSerial;

			editor::StopTour(workspace.m_Tour);
		}
		else
		{
			hasEffect = HasSceneEffect(context, CommandSceneName<CASE>());
		}

		return context.m_Case.m_HasSeenPopup && !workspace.m_IsPaletteOpen && hasEffect;
	}

	const SelfTestCase CASES[] =
	{
		{
			.m_Name = "model viewer: editing the model folder rescans the choices",
			.m_FrameCount = 12,
			.m_Pre = PreModelFolder,
			.m_Post = PostModelFolder,
		},
		{
			.m_Name = "outliner: visibility toggles and undo restores it",
			.m_FrameCount = 9,
			.m_Pre = PreOutlinerVisibility,
			.m_Post = PostOutlinerVisibility,
		},
		{ .m_Name = "outliner toolbar: undo restores visibility",
		  .m_FrameCount = 9,
		  .m_Pre = PreOutlinerToolbar<OutlinerToolbarCase::UNDO>,
		  .m_Post = PostOutlinerToolbar<OutlinerToolbarCase::UNDO> },
		{ .m_Name = "outliner toolbar: redo reapplies visibility",
		  .m_FrameCount = 9,
		  .m_Pre = PreOutlinerToolbar<OutlinerToolbarCase::REDO>,
		  .m_Post = PostOutlinerToolbar<OutlinerToolbarCase::REDO> },
		{ .m_Name = "outliner toolbar: add creates a child",
		  .m_FrameCount = 9,
		  .m_Pre = PreOutlinerToolbar<OutlinerToolbarCase::ADD>,
		  .m_Post = PostOutlinerToolbar<OutlinerToolbarCase::ADD> },
		{ .m_Name = "outliner toolbar: delete removes the selected subtree",
		  .m_FrameCount = 9,
		  .m_Pre = PreOutlinerToolbar<OutlinerToolbarCase::DELETE_NODE>,
		  .m_Post = PostOutlinerToolbar<OutlinerToolbarCase::DELETE_NODE> },
		{
			.m_Name = "view menu: grid changes the canvas option",
			.m_FrameCount = 11,
			.m_Pre = PreViewGridMenu,
			.m_Post = PostViewGridMenu,
		},
		{
			.m_Name = "tour: the Tour window lies inside the graph, clear of the panels",
			.m_FrameCount = 4,
			.m_Pre = PreTourWindowPlacement,
			.m_Post = PostTourWindowPlacement,
		},
		{ .m_Name = "main menu: undo",
		  .m_FrameCount = 11,
		  .m_Pre = PreMainMenuCommand<PaletteCase::UNDO>,
		  .m_Post = PostMainMenuCommand<PaletteCase::UNDO> },
		{ .m_Name = "main menu: redo",
		  .m_FrameCount = 11,
		  .m_Pre = PreMainMenuCommand<PaletteCase::REDO>,
		  .m_Post = PostMainMenuCommand<PaletteCase::REDO> },
		{ .m_Name = "main menu: select all",
		  .m_FrameCount = 11,
		  .m_Pre = PreMainMenuCommand<PaletteCase::SELECT_ALL>,
		  .m_Post = PostMainMenuCommand<PaletteCase::SELECT_ALL> },
		{ .m_Name = "main menu: delete",
		  .m_FrameCount = 11,
		  .m_Pre = PreMainMenuCommand<PaletteCase::DELETE_NODE>,
		  .m_Post = PostMainMenuCommand<PaletteCase::DELETE_NODE> },
		{ .m_Name = "main menu: duplicate",
		  .m_FrameCount = 11,
		  .m_Pre = PreMainMenuCommand<PaletteCase::DUPLICATE>,
		  .m_Post = PostMainMenuCommand<PaletteCase::DUPLICATE> },
		{ .m_Name = "main menu: bypass",
		  .m_FrameCount = 11,
		  .m_Pre = PreMainMenuCommand<PaletteCase::BYPASS>,
		  .m_Post = PostMainMenuCommand<PaletteCase::BYPASS> },
		{ .m_Name = "main menu: frame selection",
		  .m_FrameCount = 11,
		  .m_Pre = PreMainMenuCommand<PaletteCase::FRAME>,
		  .m_Post = PostMainMenuCommand<PaletteCase::FRAME> },
		{ .m_Name = "main menu: add node",
		  .m_FrameCount = 11,
		  .m_Pre = PreMainMenuCommand<PaletteCase::ADD_NODE>,
		  .m_Post = PostMainMenuCommand<PaletteCase::ADD_NODE> },
		{ .m_Name = "view menu: minimap changes the canvas option",
		  .m_FrameCount = 11,
		  .m_Pre = PreViewToggle<ViewToggle::MINIMAP>,
		  .m_Post = PostViewToggle<ViewToggle::MINIMAP> },
		{ .m_Name = "view menu: zoom controls and status changes the canvas option",
		  .m_FrameCount = 11,
		  .m_Pre = PreViewToggle<ViewToggle::OVERLAYS>,
		  .m_Post = PostViewToggle<ViewToggle::OVERLAYS> },
		{ .m_Name = "view menu: tooltips changes the workspace option",
		  .m_FrameCount = 11,
		  .m_Pre = PreViewToggle<ViewToggle::TOOLTIPS>,
		  .m_Post = PostViewToggle<ViewToggle::TOOLTIPS> },
		{
			.m_Name = "wheel zooms at the cursor (the world point under it stays put)",
			.m_FrameCount = 6,
			.m_Pre = PreWheel,
			.m_Post = PostWheel,
		},
		{
			.m_Name = "middle-drag pans by the mouse delta",
			.m_FrameCount = 4 + DRAG_FRAMES,
			.m_Pre = PrePan,
			.m_Post = PostPan,
		},
		{
			.m_Name = "dragging a node moves it by the mouse delta, one undo step, undo restores",
			.m_FrameCount = 4 + DRAG_FRAMES,
			.m_Pre = PreMoveNode,
			.m_Post = PostMoveNode,
		},
		{
			.m_Name = "dragging output to input connects compatible sockets",
			.m_FrameCount = 4 + DRAG_FRAMES,
			.m_Pre = PreConnect,
			.m_Post = PostConnect,
		},
		{
			.m_Name = "dragging to an incompatible socket makes no link",
			.m_FrameCount = 4 + DRAG_FRAMES,
			.m_Pre = PreRejectIncompatible,
			.m_Post = PostRejectIncompatible,
		},
		{
			.m_Name = "dragging a linked input to empty canvas removes its link and opens no search",
			.m_FrameCount = 4 + DRAG_FRAMES,
			.m_Pre = PreDropOnEmpty,
			.m_Post = PostDropOnEmpty,
		},
		{
			.m_Name = "dragging an output to empty canvas opens the filtered search",
			.m_FrameCount = 4 + DRAG_FRAMES,
			.m_Pre = PreDropNewLinkOnEmpty,
			.m_Post = PostDropNewLinkOnEmpty,
		},
		{
			.m_Name = "escape closes the search popup",
			.m_FrameCount = 6,
			.m_Pre = PreEscape,
			.m_Post = PostEscape,
		},
		{
			.m_Name = "box select selects the nodes it touches",
			.m_FrameCount = 4 + DRAG_FRAMES,
			.m_Pre = PreBoxSelect,
			.m_Post = PostBoxSelect,
		},
		{
			.m_Name = "X deletes the selection",
			.m_FrameCount = 6,
			.m_Pre = PreDelete,
			.m_Post = PostDelete,
		},
		{
			.m_Name = "Ctrl+Z restores the deleted nodes",
			.m_FrameCount = 6,
			.m_Pre = PreUndoKey,
			.m_Post = PostUndoKey,
		},
		{
			.m_Name = "Shift+A opens the add-node search",
			.m_FrameCount = 6,
			.m_Pre = PreShiftA,
			.m_Post = PostShiftA,
		},
		{
			.m_Name = "escape closes it again",
			.m_FrameCount = 6,
			.m_Pre = PreEscape,
			.m_Post = PostEscape,
		},
		{
			.m_Name = "right-drag pans by the mouse delta, moves no node and opens no menu",
			.m_FrameCount = 4 + DRAG_FRAMES,
			.m_Pre = PreRightPan,
			.m_Post = PostRightPan,
		},
		{
			.m_Name = "right click without movement opens the context menu on the node",
			.m_FrameCount = 8,
			.m_Pre = PreRightClick,
			.m_Post = PostRightClick,
		},
		{
			.m_Name = "escape closes the context menu",
			.m_FrameCount = 6,
			.m_Pre = PreContextEscape,
			.m_Post = PostNoPopup,
		},
		{
			.m_Name = "graph context menu: add node opens search",
			.m_FrameCount = 14,
			.m_Pre = PreContextAdd,
			.m_Post = PostContextAdd,
		},
		{
			.m_Name = "escape closes the context search",
			.m_FrameCount = 6,
			.m_Pre = PreEscape,
			.m_Post = PostEscape,
		},
		{ .m_Name = "graph context menu: bypass",
		  .m_FrameCount = 14,
		  .m_Pre = PreContextCommand<ContextCommand::BYPASS>,
		  .m_Post = PostContextCommand<ContextCommand::BYPASS> },
		{ .m_Name = "graph context menu: frame selection",
		  .m_FrameCount = 14,
		  .m_Pre = PreContextCommand<ContextCommand::FRAME>,
		  .m_Post = PostContextCommand<ContextCommand::FRAME> },
		{ .m_Name = "graph context menu: preview",
		  .m_FrameCount = 14,
		  .m_Pre = PreContextCommand<ContextCommand::PREVIEW>,
		  .m_Post = PostContextCommand<ContextCommand::PREVIEW> },
		{ .m_Name = "graph context menu: cut",
		  .m_FrameCount = 14,
		  .m_Pre = PreContextCommand<ContextCommand::CUT>,
		  .m_Post = PostContextCommand<ContextCommand::CUT> },
		{ .m_Name = "graph context menu: copy",
		  .m_FrameCount = 14,
		  .m_Pre = PreContextCommand<ContextCommand::COPY>,
		  .m_Post = PostContextCommand<ContextCommand::COPY> },
		{ .m_Name = "graph context menu: paste",
		  .m_FrameCount = 14,
		  .m_Pre = PreContextCommand<ContextCommand::PASTE>,
		  .m_Post = PostContextCommand<ContextCommand::PASTE> },
		{ .m_Name = "graph context menu: duplicate",
		  .m_FrameCount = 14,
		  .m_Pre = PreContextCommand<ContextCommand::DUPLICATE>,
		  .m_Post = PostContextCommand<ContextCommand::DUPLICATE> },
		{ .m_Name = "graph context menu: delete",
		  .m_FrameCount = 14,
		  .m_Pre = PreContextCommand<ContextCommand::DELETE_NODE>,
		  .m_Post = PostContextCommand<ContextCommand::DELETE_NODE> },
		{ .m_Name = "graph context menu: delete and reconnect",
		  .m_FrameCount = 14,
		  .m_Pre = PreContextCommand<ContextCommand::DELETE_AND_RECONNECT>,
		  .m_Post = PostContextCommand<ContextCommand::DELETE_AND_RECONNECT> },
		{
			.m_Name = "dragging a float field changes the value, not the node, as one undo step",
			.m_FrameCount = 4 + DRAG_FRAMES,
			.m_Pre = PreFieldDrag,
			.m_Post = PostFieldDrag,
		},
		{
			.m_Name = "Shift drags a field ten times finer and a field drag starts no box select",
			.m_FrameCount = 4 + DRAG_FRAMES,
			.m_Pre = PreFineFieldDrag,
			.m_Post = PostFineFieldDrag,
		},
		{
			.m_Name = "double-click on a number types a value, Enter commits it",
			.m_FrameCount = TYPED_CASE_FRAMES,
			.m_Pre = PreTypedValue,
			.m_Post = PostTypedValue,
		},
		{
			.m_Name = "clicking a bool field toggles it, undo restores",
			.m_FrameCount = 10,
			.m_Pre = PreBoolClick,
			.m_Post = PostBoolClick,
		},
		{
			.m_Name = "Escape drops a typed value",
			.m_FrameCount = TYPED_CASE_FRAMES,
			.m_Pre = PreTypedEscape,
			.m_Post = PostTypedEscape,
		},
		{
			.m_Name = "clicking a colour field opens the picker that changes the colour",
			.m_FrameCount = 18,
			.m_Pre = PreColorPick,
			.m_Post = PostColorPick,
		},
		{ .m_Name = "Inspector: edit float input",
		  .m_FrameCount = 20,
		  .m_Pre = PreInspectorInput<InspectorInputCase::FLOAT>,
		  .m_Post = PostInspectorInput<InspectorInputCase::FLOAT> },
		{ .m_Name = "Inspector: edit integer input",
		  .m_FrameCount = 20,
		  .m_Pre = PreInspectorInput<InspectorInputCase::INTEGER>,
		  .m_Post = PostInspectorInput<InspectorInputCase::INTEGER> },
		{ .m_Name = "Inspector: edit boolean input",
		  .m_FrameCount = 20,
		  .m_Pre = PreInspectorInput<InspectorInputCase::BOOLEAN>,
		  .m_Post = PostInspectorInput<InspectorInputCase::BOOLEAN> },
		{ .m_Name = "Inspector: edit vector X",
		  .m_FrameCount = 20,
		  .m_Pre = PreInspectorInput<InspectorInputCase::VECTOR_X>,
		  .m_Post = PostInspectorInput<InspectorInputCase::VECTOR_X> },
		{ .m_Name = "Inspector: edit vector Y",
		  .m_FrameCount = 20,
		  .m_Pre = PreInspectorInput<InspectorInputCase::VECTOR_Y>,
		  .m_Post = PostInspectorInput<InspectorInputCase::VECTOR_Y> },
		{ .m_Name = "Inspector: edit vector Z",
		  .m_FrameCount = 20,
		  .m_Pre = PreInspectorInput<InspectorInputCase::VECTOR_Z>,
		  .m_Post = PostInspectorInput<InspectorInputCase::VECTOR_Z> },
		{
			.m_Name = "the Inspector's reset button restores the default, undo brings the value back",
			.m_FrameCount = 12,
			.m_Pre = PreInspectorReset,
			.m_Post = PostInspectorReset,
		},
		{
			.m_Name = "Reset all inputs restores every changed input as one undo step",
			.m_FrameCount = 12,
			.m_Pre = PreResetAll,
			.m_Post = PostResetAll,
		},
		{
			.m_Name = "right-click on a field resets it from the menu",
			.m_FrameCount = 17,
			.m_Pre = PreMenuReset,
			.m_Post = PostMenuReset,
		},
		{
			.m_Name = "graph context menu: reset all inputs",
			.m_FrameCount = 17,
			.m_Pre = PreMenuResetAll,
			.m_Post = PostMenuResetAll,
		},
		{
			.m_Name = "a left drag on empty canvas box-selects the nodes it covers, replacing the selection",
			.m_FrameCount = 14,
			.m_Pre = PreBoxReplace,
			.m_Post = PostBoxReplace,
		},
		{
			.m_Name = "a left drag from inside a frame body box-selects the nodes",
			.m_FrameCount = 14,
			.m_Pre = PreBoxInFrame,
			.m_Post = PostBoxInFrame,
		},
		{
			.m_Name = "Shift+drag adds the box to the selection",
			.m_FrameCount = 14,
			.m_Pre = PreShiftBox,
			.m_Post = PostShiftBox,
		},
		{
			.m_Name = "Ctrl+drag inverts the selection of what the box covers",
			.m_FrameCount = 14,
			.m_Pre = PreCtrlBox,
			.m_Post = PostCtrlBox,
		},
		{
			.m_Name = "Alt+drag removes the box from the selection",
			.m_FrameCount = 14,
			.m_Pre = PreAltBox,
			.m_Post = PostAltBox,
		},
		{
			.m_Name = "a click on empty canvas clears the selection",
			.m_FrameCount = 9,
			.m_Pre = PreEmptyClick,
			.m_Post = PostEmptyClick,
		},
		{
			.m_Name = "Shift+click adds a node to the selection and never removes it",
			.m_FrameCount = 37,
			.m_Pre = PreShiftClick,
			.m_Post = PostShiftClick,
		},
		{
			.m_Name = "Ctrl+click adds a node and takes a selected one out",
			.m_FrameCount = 37,
			.m_Pre = PreCtrlClick,
			.m_Post = PostCtrlClick,
		},
		{
			.m_Name = "dragging one of the selected nodes moves them all as one undo step",
			.m_FrameCount = 14,
			.m_Pre = PreMoveSelection,
			.m_Post = IsOneMoveOfTwoNodes,
		},
		{
			.m_Name = "a Ctrl press that becomes a drag keeps the node selected and moves the selection",
			.m_FrameCount = 14,
			.m_Pre = PreCtrlMoveSelected,
			.m_Post = IsOneMoveOfTwoNodes,
		},
		{
			.m_Name = "a Ctrl drag of an unselected node adds it and moves the selection",
			.m_FrameCount = 14,
			.m_Pre = PreCtrlMoveUnselected,
			.m_Post = IsOneMoveOfTwoNodes,
		},
		{
			.m_Name = "a Shift drag of an unselected node adds it and moves the selection",
			.m_FrameCount = 14,
			.m_Pre = PreShiftMoveUnselected,
			.m_Post = IsOneMoveOfTwoNodes,
		},
		{
			.m_Name = "a drag of an unselected node selects and moves only that node",
			.m_FrameCount = 14,
			.m_Pre = PrePlainMoveUnselected,
			.m_Post = PostPlainMoveUnselected,
		},
		{
			.m_Name = "a click on one of the selected nodes keeps only that one",
			.m_FrameCount = 9,
			.m_Pre = PreClickOneOfSelected,
			.m_Post = PostClickOneOfSelected,
		},
		{
			.m_Name = "Ctrl+Shift+click makes a node the previewed one and keeps the selection",
			.m_FrameCount = 10,
			.m_Pre = PreMakeActive,
			.m_Post = PostMakeActive,
		},
		{
			.m_Name = "A and Ctrl+A select every node",
			.m_FrameCount = 16,
			.m_Pre = PreSelectAllKeys,
			.m_Post = PostSelectAllKeys,
		},
		{
			.m_Name = "a left drag that starts with the context menu open box-selects",
			.m_FrameCount = 24,
			.m_Pre = PreBoxUnderMenu,
			.m_Post = PostBoxUnderMenu,
		},
		{
			.m_Name = "a left drag that starts while an Inspector number is typed into box-selects",
			.m_FrameCount = 26,
			.m_Pre = PreBoxWhileTyping,
			.m_Post = PostBoxWhileTyping,
		},
		{
			.m_Name = "the viewport panel reports its size and the cursor position for the renderer",
			.m_FrameCount = 6,
			.m_Pre = PreViewportHover,
			.m_Post = PostViewportHover,
		},
		{
			.m_Name = "Ctrl+Z of a value edit selects the node that changed",
			.m_FrameCount = 6,
			.m_Pre = PreUndoValueSelection,
			.m_Post = PostUndoValueSelection,
		},
		{
			.m_Name = "Ctrl+Z of an added node keeps the selection",
			.m_FrameCount = 6,
			.m_Pre = PreUndoAddedNodeSelection,
			.m_Post = PostUndoAddedNodeSelection,
		},
		{
			.m_Name = "search: type a query and press Enter to add a node",
			.m_FrameCount = 12,
			.m_Pre = PreSearchAddNode,
			.m_Post = PostSearchAddNode,
		},
		{
			.m_Name = "palette: type Toggle grid and press Enter to change the grid",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteToggleGrid,
			.m_Post = PostPaletteToggleGrid,
		},
		{ .m_Name = "palette: Edit: Undo",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::UNDO>,
		  .m_Post = PostPaletteCommand<PaletteCase::UNDO> },
		{ .m_Name = "palette: Edit: Redo",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::REDO>,
		  .m_Post = PostPaletteCommand<PaletteCase::REDO> },
		{ .m_Name = "palette: Select: All",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::SELECT_ALL>,
		  .m_Post = PostPaletteCommand<PaletteCase::SELECT_ALL> },
		{ .m_Name = "palette: Node: Delete selection",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::DELETE_NODE>,
		  .m_Post = PostPaletteCommand<PaletteCase::DELETE_NODE> },
		{ .m_Name = "palette: Node: Duplicate selection",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::DUPLICATE>,
		  .m_Post = PostPaletteCommand<PaletteCase::DUPLICATE> },
		{ .m_Name = "palette: Node: Bypass selection",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::BYPASS>,
		  .m_Post = PostPaletteCommand<PaletteCase::BYPASS> },
		{ .m_Name = "palette: Node: Frame selection",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::FRAME>,
		  .m_Post = PostPaletteCommand<PaletteCase::FRAME> },
		{ .m_Name = "palette: View: Toggle minimap",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::MINIMAP>,
		  .m_Post = PostPaletteCommand<PaletteCase::MINIMAP> },
		{ .m_Name = "palette: Help: Keyboard shortcuts",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::SHORTCUTS>,
		  .m_Post = PostPaletteCommand<PaletteCase::SHORTCUTS> },
		{ .m_Name = "palette: Node: Add node...",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::ADD_NODE>,
		  .m_Post = PostPaletteCommand<PaletteCase::ADD_NODE> },
		{
			.m_Name = "escape closes the palette's node search",
			.m_FrameCount = 6,
			.m_Pre = PreEscape,
			.m_Post = PostEscape,
		},
		{ .m_Name = "palette: Edit: Earlier state",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::EARLIER>,
		  .m_Post = PostPaletteCommand<PaletteCase::EARLIER> },
		{ .m_Name = "palette: Edit: Later state",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::LATER>,
		  .m_Post = PostPaletteCommand<PaletteCase::LATER> },
		{ .m_Name = "palette: Node: Delete and reconnect",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::DELETE_RECONNECT>,
		  .m_Post = PostPaletteCommand<PaletteCase::DELETE_RECONNECT> },
		{ .m_Name = "palette: Edit: Cut nodes",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::CUT>,
		  .m_Post = PostPaletteCommand<PaletteCase::CUT> },
		{ .m_Name = "palette: Edit: Copy nodes",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::COPY>,
		  .m_Post = PostPaletteCommand<PaletteCase::COPY> },
		{ .m_Name = "palette: Edit: Paste nodes",
		  .m_FrameCount = 12,
		  .m_Pre = PrePaletteCommand<PaletteCase::PASTE>,
		  .m_Post = PostPaletteCommand<PaletteCase::PASTE> },
		{ .m_Name = "graph: Alt+A clears selection",
		  .m_FrameCount = 7,
		  .m_Pre = PreGraphKey<GraphKeyCase::CLEAR_SELECTION>,
		  .m_Post = PostGraphKey<GraphKeyCase::CLEAR_SELECTION> },
		{ .m_Name = "graph: Delete removes the selected node",
		  .m_FrameCount = 7,
		  .m_Pre = PreGraphKey<GraphKeyCase::DELETE_NODE>,
		  .m_Post = PostGraphKey<GraphKeyCase::DELETE_NODE> },
		{ .m_Name = "graph: Ctrl+D duplicates the selected node",
		  .m_FrameCount = 7,
		  .m_Pre = PreGraphKey<GraphKeyCase::DUPLICATE>,
		  .m_Post = PostGraphKey<GraphKeyCase::DUPLICATE> },
		{
			.m_Name = "outliner: the scene is drawn as a tree",
			.m_FrameCount = 4,
			.m_Pre = PreOutlinerSetup,
			.m_Post = PostOutlinerSetup,
		},
		{
			.m_Name = "outliner: clicking a row selects it",
			.m_FrameCount = 6,
			.m_Pre = PreOutlinerClick,
			.m_Post = PostOutlinerClick,
		},
		{
			.m_Name = "outliner: ctrl-click adds a row to the selection",
			.m_FrameCount = 6,
			.m_Pre = PreOutlinerCtrlClick,
			.m_Post = PostOutlinerCtrlClick,
		},
		{
			.m_Name = "outliner: F2, typing and Enter rename the active node (one undo step)",
			.m_FrameCount = 12,
			.m_Pre = PreOutlinerRename,
			.m_Post = PostOutlinerRename,
		},
		{
			.m_Name = "outliner: dragging a row onto another reparents it (second undo step)",
			.m_FrameCount = 4 + DRAG_FRAMES,
			.m_Pre = PreOutlinerDrag,
			.m_Post = PostOutlinerDrag,
		},
		{
			.m_Name = "outliner: undo puts the dragged row back under its old parent",
			.m_FrameCount = 5,
			.m_Pre = PreOutlinerUndo,
			.m_Post = PostOutlinerUndo,
		},
		{
			.m_Name = "outliner: Ctrl+Z with the outliner focused undoes the scene only, not the material graph",
			.m_FrameCount = 8,
			.m_Pre = PreOutlinerUndoKey,
			.m_Post = PostOutlinerUndoKey,
		},
		{ .m_Name = "outliner: Ctrl+Y redoes the scene rename",
		  .m_FrameCount = 7,
		  .m_Pre = PreOutlinerRedoKey<false>,
		  .m_Post = PostOutlinerRedoKey },
		{ .m_Name = "outliner: Ctrl+Shift+Z redoes the scene rename",
		  .m_FrameCount = 7,
		  .m_Pre = PreOutlinerRedoKey<true>,
		  .m_Post = PostOutlinerRedoKey },
		{
			.m_Name = "outliner: moving a node moves its children's world matrices",
			.m_FrameCount = 5,
			.m_Pre = PreOutlinerPropagate,
			.m_Post = PostOutlinerPropagate,
		},
		{
			.m_Name = "outliner: the scene round-trips through reflected JSON",
			.m_FrameCount = 4,
			.m_Pre = PreOutlinerJSON,
			.m_Post = PostOutlinerJSON,
		},
		{ .m_Name = "palette: View: Fit all frames every node on the canvas",
		  .m_FrameCount = COMMAND_CASE_FRAMES,
		  .m_Pre = PreCommand<CommandCase::FIT_ALL>,
		  .m_Post = PostCommand<CommandCase::FIT_ALL> },
		{ .m_Name = "palette: View: Fit selection centres the selected node",
		  .m_FrameCount = COMMAND_CASE_FRAMES,
		  .m_Pre = PreCommand<CommandCase::FIT_SELECTION>,
		  .m_Post = PostCommand<CommandCase::FIT_SELECTION> },
		{ .m_Name = "palette: View: History focuses the History window",
		  .m_FrameCount = COMMAND_CASE_FRAMES,
		  .m_Pre = PreCommand<CommandCase::SHOW_HISTORY>,
		  .m_Post = PostCommand<CommandCase::SHOW_HISTORY> },
		{ .m_Name = "palette: View: Reset Dock Layout docks a floating panel again",
		  .m_FrameCount = COMMAND_CASE_FRAMES,
		  .m_Pre = PreCommand<CommandCase::RESET_LAYOUT>,
		  .m_Post = PostCommand<CommandCase::RESET_LAYOUT> },
		{ .m_Name = "palette: Help: Tour starts the node editor basics tour on its own document",
		  .m_FrameCount = COMMAND_CASE_FRAMES,
		  .m_Pre = PreCommand<CommandCase::START_TOUR>,
		  .m_Post = PostCommand<CommandCase::START_TOUR> },
		{ .m_Name = "palette: Scene: Stress replaces the document with the stress scene",
		  .m_FrameCount = COMMAND_CASE_FRAMES,
		  .m_Pre = PreCommand<CommandCase::SCENE_STRESS>,
		  .m_Post = PostCommand<CommandCase::SCENE_STRESS> },
		{ .m_Name = "palette: Scene: Showcase replaces the document with the showcase scene",
		  .m_FrameCount = COMMAND_CASE_FRAMES,
		  .m_Pre = PreCommand<CommandCase::SCENE_SHOWCASE>,
		  .m_Post = PostCommand<CommandCase::SCENE_SHOWCASE> },
		{ .m_Name = "palette: Scene: Empty replaces the document with an empty graph",
		  .m_FrameCount = COMMAND_CASE_FRAMES,
		  .m_Pre = PreCommand<CommandCase::SCENE_EMPTY>,
		  .m_Post = PostCommand<CommandCase::SCENE_EMPTY> },
		{ .m_Name = "palette: Scene: Material replaces the document with the copper material",
		  .m_FrameCount = COMMAND_CASE_FRAMES,
		  .m_Pre = PreCommand<CommandCase::SCENE_MATERIAL>,
		  .m_Post = PostCommand<CommandCase::SCENE_MATERIAL> },
	};
	constexpr u32 CASE_COUNT = static_cast<u32>(sizeof(CASES) / sizeof(CASES[0]));

	// A demo's left-button drag: the cursor goes to `from` on case frame 1, presses on frame 2, then moves toward `to` over four frames.
	void DemoDrag(TestContext& context, i32 caseFrame, ui::Vec2 from, ui::Vec2 to)
	{
		if (caseFrame == 1)
		{
			MoveMouse(context, from);
		}

		if (caseFrame == 2)
		{
			context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
		}

		if (caseFrame >= 3)
		{
			MoveMouse(context, from + (to - from) * std::min(static_cast<f32>(caseFrame - 2) / 4.0f, 1.0f));
		}
	}
} // namespace

namespace editor
{
	bool IsDemoName(const char* demoName)
	{
		static const char* const DEMO_NAMES[] = { "link", "box", "hover", "menu" };

		for (const char* name : DEMO_NAMES)
		{
			if (std::strcmp(demoName, name) == 0)
			{
				return true;
			}
		}

		return false;
	}

	void DemoBeforeFrame(const char* demo, i32 frame, Workspace& workspace)
	{
		ImGuiIO& io = ImGui::GetIO();
		io.ConfigInputTrickleEventQueue = false;
		SelfTest unused;
		TestContext context = MakeTestContext(unused, workspace, io);
		constexpr i32 DEMO_START_FRAME = 6;

		if (frame < DEMO_START_FRAME)
		{
			return;
		}

		const i32 caseFrame = frame - DEMO_START_FRAME;

		if (caseFrame == 0)
		{
			ZoomViewOnFirstFrame(context, 0);
		}

		const ui::GraphView view = workspace.m_Document->View();

		if (context.m_Nodes.m_Principled == ui::INVALID_INDEX || context.m_Nodes.m_Value == ui::INVALID_INDEX ||
			context.m_Nodes.m_Mix == ui::INVALID_INDEX)
		{
			// A different document may not contain the material scene nodes the demo needs.
			return;
		}

		if (std::string(demo) == "link") // drag a float link from Value toward Metallic, stopped half way
		{
			const ui::NodeRow& p = view.m_Nodes[context.m_Nodes.m_Principled];
			const ui::Vec2 from = SocketPoint(context, view.m_Nodes[context.m_Nodes.m_Value].m_FirstSocket);

			const ui::Vec2 to =
				SocketPoint(context, p.m_FirstSocket + p.m_OutputCount + 2) +
				ui::Vec2{ .x = -40.0f, .y = 14.0f };

			DemoDrag(context, caseFrame, from, to);
		}
		else if (std::string(demo) == "box") // box select held over the middle nodes
		{
			const ui::Vec2 from = ToScreen(context, { .x = 1280.0f, .y = -60.0f });
			const ui::Vec2 to = ToScreen(context, { .x = 1900.0f, .y = 330.0f });

			DemoDrag(context, caseFrame, from, to);
		}
		else if (std::string(demo) == "hover") // the cursor rests on a socket: tooltip and enlarged socket
		{
			const ui::NodeRow& p = view.m_Nodes[context.m_Nodes.m_Principled];
			MoveMouse(context, SocketPoint(context, p.m_FirstSocket + p.m_OutputCount + 4));
		}
		else if (std::string(demo) == "menu") // right click on a node: context menu
		{
			if (caseFrame == 1)
			{
				MoveMouse(context, NodeHeaderPoint(context, context.m_Nodes.m_Mix));
			}

			if (caseFrame == 2)
			{
				context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
			}

			if (caseFrame == 3)
			{
				context.m_Io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
			}
		}
	}

	SelfTestFrameInfo GetSelfTestFrameInfo(const SelfTest& test)
	{
		if (test.m_IsDone || test.m_WarmupFrames < WARMUP_FRAMES)
		{
			return {};
		}

		return
		{
			.m_Name = CASES[test.m_CaseIndex].m_Name,
			.m_Frame = test.m_FrameInTest,
			.m_FrameCount = CASES[test.m_CaseIndex].m_FrameCount,
		};
	}

	void RestoreSelfTestClipboard(SelfTest& test)
	{
		if (test.m_HasSavedClipboard)
		{
			ImGui::SetClipboardText(test.m_SavedClipboard.c_str());
			test.m_HasSavedClipboard = false;
		}
	}

	void SelfTestBeforeFrame(SelfTest& test, Workspace& workspace)
	{
		ImGuiIO& io = ImGui::GetIO();
		// apply a frame's events together, not one per frame
		io.ConfigInputTrickleEventQueue = false;

		if (test.m_IsDone)
		{
			return;
		}

		workspace.m_Probe = &test.m_Probe;

		if (test.m_WarmupFrames < WARMUP_FRAMES)
		{
			return;
		}

		if (!test.m_HasSavedClipboard)
		{
			const char* clipboard = ImGui::GetClipboardText();
			test.m_SavedClipboard = clipboard != nullptr ? clipboard : "";
			test.m_HasSavedClipboard = true;
		}

		if (test.m_FrameInTest == 0)
		{
			// A case starts from blank memory: a flag or a number an earlier case left behind must not let this one pass or
			// make it fail. (The document, the canvas and the outliner scene still carry over; a case that depends on them
			// says so in its name or comment.)
			test.m_Case = editor::SelfTestCaseMemory{};

			// Cases run back to back: without this, a click where the previous case last clicked counts as a double click
			// whenever the frames between them are quick enough.
			for (double& clickedTime : io.MouseClickedTime)
			{
				clickedTime = -DBL_MAX;
			}
		}

		TestContext context = MakeTestContext(test, workspace, io);
		CASES[test.m_CaseIndex].m_Pre(context, test.m_FrameInTest);
	}

	void SelfTestAfterFrame(SelfTest& test, Workspace& workspace)
	{
		if (test.m_IsDone)
		{
			return;
		}

		if (test.m_WarmupFrames < WARMUP_FRAMES)
		{
			++test.m_WarmupFrames;

			return;
		}

		++test.m_FrameInTest;
		const SelfTestCase& current = CASES[test.m_CaseIndex];

		if (test.m_FrameInTest < current.m_FrameCount)
		{
			return;
		}

		TestContext context = MakeTestContext(test, workspace, ImGui::GetIO());
		const bool isPassed = current.m_Post(context);
		std::printf("  [%s] %s\n", isPassed ? "PASS" : "FAIL", current.m_Name);
		(isPassed ? test.m_PassedCount : test.m_FailedCount) += 1;
		++test.m_CaseIndex;
		test.m_FrameInTest = 0;

		if (test.m_CaseIndex >= CASE_COUNT)
		{
			RestoreSelfTestClipboard(test);
			test.m_IsDone = true;
			workspace.m_Probe = nullptr;
			std::printf("selftest: %u passed, %u failed\n", test.m_PassedCount, test.m_FailedCount);
		}
	}
} // namespace editor
