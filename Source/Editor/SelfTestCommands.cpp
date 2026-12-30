// Source/Editor/SelfTestCommands.cpp
// Self test cases of commands: node search, command palette, main menu, graph keys and the commands they run.

#include <cstddef>
#include <cstring>
#include <memory>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/Document.h"
#include "Editor/NodeClipboard.h"
#include "Editor/SelfTestParts.h"
#include "Editor/Tour.h"
#include "UI/Canvas.h"
#include "Undo/UndoHistory.h"

namespace
{
	using PaletteCase = editor::self_test::PaletteCase;

	template <PaletteCase CASE>
	const char* PaletteQuery()
	{
		switch (CASE)
		{
			case PaletteCase::UNDO: return "Edit: Undo";
			case PaletteCase::REDO: return "Edit: Redo";
			case PaletteCase::SELECT_ALL: return "Select: All";
			case PaletteCase::DELETE_NODE: return "Node: Delete selection";
			case PaletteCase::DUPLICATE: return "Node: Duplicate selection";
			case PaletteCase::BYPASS: return "Node: Bypass selection";
			case PaletteCase::FRAME: return "Node: Frame selection";
			case PaletteCase::MINIMAP: return "View: Toggle minimap";
			case PaletteCase::ADD_NODE: return "Node: Add node...";
			case PaletteCase::EARLIER: return "Edit: Earlier state (any branch)";
			case PaletteCase::LATER: return "Edit: Later state (any branch)";
			case PaletteCase::DELETE_RECONNECT: return "Node: Delete and reconnect";
			case PaletteCase::CUT: return "Edit: Cut nodes";
			case PaletteCase::COPY: return "Edit: Copy nodes";
			case PaletteCase::PASTE: return "Edit: Paste nodes";
			default: return "Help: Keyboard shortcuts";
		}
	}

	// The first frame of a palette case: notes the start state, sets up the command and opens the palette with Ctrl+P.
	template <PaletteCase CASE>
	void PreparePaletteCommand(editor::self_test::TestContext& context)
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
	bool PostPaletteHistoryEffect(editor::self_test::TestContext& context)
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
	bool PostPaletteRemoveEffect(editor::self_test::TestContext& context)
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
	const char* MainMenuItemLabel()
	{
		switch (CASE)
		{
			case PaletteCase::UNDO: return "UNDO";
			case PaletteCase::REDO: return "REDO";
			case PaletteCase::SELECT_ALL: return "Select all";
			case PaletteCase::DELETE_NODE: return "Delete";
			case PaletteCase::DUPLICATE: return "Duplicate";
			case PaletteCase::BYPASS: return "Bypass";
			case PaletteCase::FRAME: return "Frame selection";
			default: return "Add node...";
		}
	}

	// The first frame of a main-menu case: notes the start state, sets up the command and picks the menu to open.
	template <PaletteCase CASE>
	void PrepareMainMenuCommand(editor::self_test::TestContext& context)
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

	// ---- Palette commands that fit the view, focus a panel, reset the layout, start a tour or replace the document -----------
	// Each case runs the command through the palette (Ctrl+P, the full name, Enter) and asserts what the command changes.

	// a zoom the fit commands never choose for the graph: far out
	constexpr f32 COMMAND_PRESET_ZOOM = 0.2f;
	// where the preset view looks at, far from every node (world pixels)
	constexpr f32 COMMAND_PRESET_WORLD_OFFSET = -5000.0f;
	// how far a fitted rectangle's centre may be from the canvas centre (screen pixels)
	constexpr f32 COMMAND_CENTER_TOLERANCE = 4.0f;
	// a fitted view keeps the fitted nodes inside the canvas, give or take a rounding error (screen pixels)
	constexpr f32 COMMAND_EDGE_TOLERANCE = 1.0f;

	template <editor::self_test::CommandCase CASE>
	const char* CommandQuery()
	{
		switch (CASE)
		{
			case editor::self_test::CommandCase::FIT_ALL: return "View: Fit all";
			case editor::self_test::CommandCase::FIT_SELECTION: return "View: Fit selection";
			case editor::self_test::CommandCase::SHOW_HISTORY: return "View: History";
			case editor::self_test::CommandCase::RESET_LAYOUT: return "View: Reset Dock Layout";
			case editor::self_test::CommandCase::START_TOUR: return "Help: Tour";
			case editor::self_test::CommandCase::SCENE_STRESS: return "Scene: Stress";
			case editor::self_test::CommandCase::SCENE_SHOWCASE: return "Scene: Showcase";
			case editor::self_test::CommandCase::SCENE_EMPTY: return "Scene: Empty";
			default: return "Scene: Material";
		}
	}

	// The scene name a SCENE_* case loads; null for the other cases.
	template <editor::self_test::CommandCase CASE>
	const char* CommandSceneName()
	{
		switch (CASE)
		{
			case editor::self_test::CommandCase::SCENE_STRESS: return "stress";
			case editor::self_test::CommandCase::SCENE_SHOWCASE: return "showcase";
			case editor::self_test::CommandCase::SCENE_EMPTY: return "material_empty";
			case editor::self_test::CommandCase::SCENE_MATERIAL: return "pbr";
			default: return nullptr;
		}
	}

	// The view of a fit case before the command: zoomed far out and looking at an empty place.
	void PresetCommandView(editor::self_test::TestContext& context)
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
	template <editor::self_test::CommandCase CASE>
	void PrepareCommand(editor::self_test::TestContext& context)
	{
		editor::Workspace& workspace = context.m_Workspace;

		// an unsaved document would put the discard question before a new scene or a tour
		workspace.m_Document->MarkSaved();
		editor::StopTour(workspace.m_Tour);
		context.m_Case.m_NodeCount = NodeCount(context);
		context.m_Case.m_DocumentSerial = workspace.m_DocumentSerial;

		if constexpr (CASE == editor::self_test::CommandCase::FIT_ALL || CASE == editor::self_test::CommandCase::FIT_SELECTION)
		{
			PresetCommandView(context);
			ui::ClearSelection(workspace.m_Canvas);
		}
		if constexpr (CASE == editor::self_test::CommandCase::FIT_SELECTION)
		{
			SelectNodes(context, { context.m_Nodes.m_Mix });
		}
		if constexpr (CASE == editor::self_test::CommandCase::RESET_LAYOUT)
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
	bool HasFitAllEffect(const editor::self_test::TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;

		const bool isBoundsOnCanvas = IsWorldRectOnCanvas(canvas, canvas.m_Bounds);

		return canvas.m_View.m_Zoom != COMMAND_PRESET_ZOOM && isBoundsOnCanvas;
	}

	// Fit selection: one node fills the canvas (the zoom went up from the preset) and sits in its middle.
	bool HasFitSelectionEffect(const editor::self_test::TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		const ui::Rect& node = canvas.m_NodeLayouts[context.m_Nodes.m_Mix].m_Rect;
		const ui::Vec2 center = ui::WorldToScreen(canvas.m_View, canvas.m_ScreenOrigin, ui::RectCenter(node));

		const ui::Vec2 canvasCenter = canvas.m_ScreenOrigin + canvas.m_ScreenSize * 0.5f;

		const bool isNodeOnCanvas = IsWorldRectOnCanvas(canvas, node);
		const bool isCenteredX = editor::self_test::IsNear(center.x, canvasCenter.x, COMMAND_CENTER_TOLERANCE);
		const bool isCenteredY = editor::self_test::IsNear(center.y, canvasCenter.y, COMMAND_CENTER_TOLERANCE);

		return canvas.m_View.m_Zoom > COMMAND_PRESET_ZOOM && isNodeOnCanvas && isCenteredX && isCenteredY;
	}

	// A new scene: another document, with the nodes the scene has when it is made fresh.
	bool HasSceneEffect(const editor::self_test::TestContext& context, const char* sceneName)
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
} // namespace

namespace editor::self_test
{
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
		switch (CASE)
		{
			case GraphKeyCase::CLEAR_SELECTION: return ui::SelectedNodeCount(context.m_Workspace.m_Canvas) == 0;

			default:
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
			hasEffect = workspace.m_Tour.m_Status == editor::TourStatus::RUNNING &&
				!workspace.m_Tour.m_File.m_Name.empty() &&
				workspace.m_DocumentSerial != context.m_Case.m_DocumentSerial;

			editor::StopTour(workspace.m_Tour);
		}
		else
		{
			hasEffect = HasSceneEffect(context, CommandSceneName<CASE>());
		}

		return context.m_Case.m_HasSeenPopup && !workspace.m_IsPaletteOpen && hasEffect;
	}

	void PreFramesPerSecondChoice(TestContext&, i32) {}

	// The self test has no window, so the host leaves the frame rate out.
	bool PostFramesPerSecondChoice(TestContext& context)
	{
		return !context.m_Workspace.m_ShouldShowFramesPerSecond;
	}

	// The case table in SelfTest.cpp uses these.
	template void PrePaletteCommand<PaletteCase::UNDO>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::REDO>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::SELECT_ALL>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::DELETE_NODE>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::DUPLICATE>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::BYPASS>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::FRAME>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::MINIMAP>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::SHORTCUTS>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::ADD_NODE>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::EARLIER>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::LATER>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::DELETE_RECONNECT>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::CUT>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::COPY>(TestContext& context, i32 caseFrame);
	template void PrePaletteCommand<PaletteCase::PASTE>(TestContext& context, i32 caseFrame);
	template bool PostPaletteCommand<PaletteCase::UNDO>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::REDO>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::SELECT_ALL>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::DELETE_NODE>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::DUPLICATE>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::BYPASS>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::FRAME>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::MINIMAP>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::SHORTCUTS>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::ADD_NODE>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::EARLIER>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::LATER>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::DELETE_RECONNECT>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::CUT>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::COPY>(TestContext& context);
	template bool PostPaletteCommand<PaletteCase::PASTE>(TestContext& context);
	template void PreMainMenuCommand<PaletteCase::UNDO>(TestContext& context, i32 caseFrame);
	template void PreMainMenuCommand<PaletteCase::REDO>(TestContext& context, i32 caseFrame);
	template void PreMainMenuCommand<PaletteCase::SELECT_ALL>(TestContext& context, i32 caseFrame);
	template void PreMainMenuCommand<PaletteCase::DELETE_NODE>(TestContext& context, i32 caseFrame);
	template void PreMainMenuCommand<PaletteCase::DUPLICATE>(TestContext& context, i32 caseFrame);
	template void PreMainMenuCommand<PaletteCase::BYPASS>(TestContext& context, i32 caseFrame);
	template void PreMainMenuCommand<PaletteCase::FRAME>(TestContext& context, i32 caseFrame);
	template void PreMainMenuCommand<PaletteCase::ADD_NODE>(TestContext& context, i32 caseFrame);
	template bool PostMainMenuCommand<PaletteCase::UNDO>(TestContext& context);
	template bool PostMainMenuCommand<PaletteCase::REDO>(TestContext& context);
	template bool PostMainMenuCommand<PaletteCase::SELECT_ALL>(TestContext& context);
	template bool PostMainMenuCommand<PaletteCase::DELETE_NODE>(TestContext& context);
	template bool PostMainMenuCommand<PaletteCase::DUPLICATE>(TestContext& context);
	template bool PostMainMenuCommand<PaletteCase::BYPASS>(TestContext& context);
	template bool PostMainMenuCommand<PaletteCase::FRAME>(TestContext& context);
	template bool PostMainMenuCommand<PaletteCase::ADD_NODE>(TestContext& context);
	template void PreGraphKey<GraphKeyCase::CLEAR_SELECTION>(TestContext& context, i32 caseFrame);
	template void PreGraphKey<GraphKeyCase::DELETE_NODE>(TestContext& context, i32 caseFrame);
	template void PreGraphKey<GraphKeyCase::DUPLICATE>(TestContext& context, i32 caseFrame);
	template bool PostGraphKey<GraphKeyCase::CLEAR_SELECTION>(TestContext& context);
	template bool PostGraphKey<GraphKeyCase::DELETE_NODE>(TestContext& context);
	template bool PostGraphKey<GraphKeyCase::DUPLICATE>(TestContext& context);
	template void PreCommand<CommandCase::FIT_ALL>(TestContext& context, i32 caseFrame);
	template void PreCommand<CommandCase::FIT_SELECTION>(TestContext& context, i32 caseFrame);
	template void PreCommand<CommandCase::SHOW_HISTORY>(TestContext& context, i32 caseFrame);
	template void PreCommand<CommandCase::RESET_LAYOUT>(TestContext& context, i32 caseFrame);
	template void PreCommand<CommandCase::START_TOUR>(TestContext& context, i32 caseFrame);
	template void PreCommand<CommandCase::SCENE_STRESS>(TestContext& context, i32 caseFrame);
	template void PreCommand<CommandCase::SCENE_SHOWCASE>(TestContext& context, i32 caseFrame);
	template void PreCommand<CommandCase::SCENE_EMPTY>(TestContext& context, i32 caseFrame);
	template void PreCommand<CommandCase::SCENE_MATERIAL>(TestContext& context, i32 caseFrame);
	template bool PostCommand<CommandCase::FIT_ALL>(TestContext& context);
	template bool PostCommand<CommandCase::FIT_SELECTION>(TestContext& context);
	template bool PostCommand<CommandCase::SHOW_HISTORY>(TestContext& context);
	template bool PostCommand<CommandCase::RESET_LAYOUT>(TestContext& context);
	template bool PostCommand<CommandCase::START_TOUR>(TestContext& context);
	template bool PostCommand<CommandCase::SCENE_STRESS>(TestContext& context);
	template bool PostCommand<CommandCase::SCENE_SHOWCASE>(TestContext& context);
	template bool PostCommand<CommandCase::SCENE_EMPTY>(TestContext& context);
	template bool PostCommand<CommandCase::SCENE_MATERIAL>(TestContext& context);
} // namespace editor::self_test
