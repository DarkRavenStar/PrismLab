// Source/Editor/SelfTestCanvas.cpp
// Self test cases of the canvas: view menu, wheel, pan, node move, link drags, box select, delete, search and
// context menu.

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <string>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/Document.h"
#include "Editor/NodeClipboard.h"
#include "Editor/SelfTestParts.h"
#include "Editor/Tour.h"
#include "Reflect/Registry.h"
#include "UI/Canvas.h"
#include "Undo/UndoHistory.h"

namespace
{
	using ContextCommand = editor::self_test::ContextCommand;

	constexpr f32 TOLERANCE_PIXELS = 1.5f;
	// Cursor travel of the scripted drags, in screen pixels
	constexpr f32 PAN_DRAG_X_PIXELS = 90.0f;
	constexpr f32 PAN_DRAG_Y_PIXELS = 45.0f;
	constexpr f32 NODE_DRAG_X_PIXELS = 60.0f;
	constexpr f32 NODE_DRAG_Y_PIXELS = 36.0f;

	template <editor::self_test::ViewToggle TOGGLE>
	bool& ViewToggleValue(editor::Workspace& workspace)
	{
		switch (TOGGLE)
		{
			case editor::self_test::ViewToggle::MINIMAP: return workspace.m_CanvasOptions.m_ShowMinimap;
			case editor::self_test::ViewToggle::OVERLAYS: return workspace.m_CanvasOptions.m_ShowOverlays;
			default: return workspace.m_ShowTooltips;
		}
	}

	template <ContextCommand COMMAND>
	const char* ContextCommandLabel()
	{
		switch (COMMAND)
		{
			case ContextCommand::BYPASS: return "Bypass";
			case ContextCommand::FRAME: return "Frame selection";
			case ContextCommand::PREVIEW: return "Preview this node";
			case ContextCommand::CUT: return "Cut";
			case ContextCommand::COPY: return "Copy";
			case ContextCommand::PASTE: return "Paste";
			case ContextCommand::DUPLICATE: return "Duplicate";
			case ContextCommand::DELETE_NODE: return "Delete";
			default: return "Delete and reconnect";
		}
	}

	// The first frame of a context-menu command case: selects the Mix node, notes the start state and sets up the command.
	template <ContextCommand COMMAND>
	void PrepareContextCommand(editor::self_test::TestContext& context)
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
	bool UndoContextEffect(editor::self_test::TestContext& context, bool hasEffect)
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
} // namespace

namespace editor::self_test
{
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
			isModelListEmpty &&
			panel.m_ModelIndex == -1 &&
			panel.m_Request.m_ModelPath[0] == '\0';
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

	// The Tour window must lie wholly inside the Graph window, which no text panel shares (clipped text lines of another
	// panel would show around its edges).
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

		return context.m_Case.m_HasLinkDragStarted &&
			isLinkCountSame &&
			!isValueLinked &&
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

		return isLinkCountSame &&
			context.m_Workspace.m_IsSearchOpen &&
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

		return context.m_Workspace.m_IsContextMenuOpen &&
			context.m_Workspace.m_ContextMenuNode == context.m_Nodes.m_Mix &&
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
		hasEffect = hasEffect &&
			LinkCount(context) + 2 == context.m_Case.m_LinkCount &&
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

	// The case table in SelfTest.cpp uses these.
	template void PreViewToggle<ViewToggle::MINIMAP>(TestContext& context, i32 caseFrame);
	template void PreViewToggle<ViewToggle::OVERLAYS>(TestContext& context, i32 caseFrame);
	template void PreViewToggle<ViewToggle::TOOLTIPS>(TestContext& context, i32 caseFrame);
	template bool PostViewToggle<ViewToggle::MINIMAP>(TestContext& context);
	template bool PostViewToggle<ViewToggle::OVERLAYS>(TestContext& context);
	template bool PostViewToggle<ViewToggle::TOOLTIPS>(TestContext& context);
	template void PreContextCommand<ContextCommand::BYPASS>(TestContext& context, i32 caseFrame);
	template void PreContextCommand<ContextCommand::FRAME>(TestContext& context, i32 caseFrame);
	template void PreContextCommand<ContextCommand::PREVIEW>(TestContext& context, i32 caseFrame);
	template void PreContextCommand<ContextCommand::CUT>(TestContext& context, i32 caseFrame);
	template void PreContextCommand<ContextCommand::COPY>(TestContext& context, i32 caseFrame);
	template void PreContextCommand<ContextCommand::PASTE>(TestContext& context, i32 caseFrame);
	template void PreContextCommand<ContextCommand::DUPLICATE>(TestContext& context, i32 caseFrame);
	template void PreContextCommand<ContextCommand::DELETE_NODE>(TestContext& context, i32 caseFrame);
	template void PreContextCommand<ContextCommand::DELETE_AND_RECONNECT>(TestContext& context, i32 caseFrame);
	template bool PostContextCommand<ContextCommand::BYPASS>(TestContext& context);
	template bool PostContextCommand<ContextCommand::FRAME>(TestContext& context);
	template bool PostContextCommand<ContextCommand::PREVIEW>(TestContext& context);
	template bool PostContextCommand<ContextCommand::CUT>(TestContext& context);
	template bool PostContextCommand<ContextCommand::COPY>(TestContext& context);
	template bool PostContextCommand<ContextCommand::PASTE>(TestContext& context);
	template bool PostContextCommand<ContextCommand::DUPLICATE>(TestContext& context);
	template bool PostContextCommand<ContextCommand::DELETE_NODE>(TestContext& context);
	template bool PostContextCommand<ContextCommand::DELETE_AND_RECONNECT>(TestContext& context);
} // namespace editor::self_test
