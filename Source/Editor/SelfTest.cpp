// Source/Editor/SelfTest.cpp
// Scripted interaction test: injects mouse and key events into ImGui's input queue and checks the editor state afterwards.

#include "Editor/SelfTest.h"

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <string>

#include "imgui.h"

#include "Editor/Document.h"
#include "Editor/SelfTestParts.h"
#include "UI/Canvas.h"

namespace
{
	// the dock layout settles and the canvas fits during the first frames
	constexpr i32 WARMUP_FRAMES = 6;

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

	[[nodiscard]] editor::self_test::SceneNodeIndices FindSceneNodes(const editor::Workspace& workspace)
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

	editor::self_test::TestContext MakeTestContext(editor::SelfTest& test, editor::Workspace& workspace, ImGuiIO& io)
	{
		return editor::self_test::TestContext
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

	// A demo's left-button drag: the cursor goes to `from` on case frame 1, presses on frame 2, then moves toward `to` over four frames.
	void DemoDrag(editor::self_test::TestContext& context, i32 caseFrame, ui::Vec2 from, ui::Vec2 to)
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

namespace editor::self_test
{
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
		{
			.m_Name = "outliner toolbar: undo restores visibility",
			.m_FrameCount = 9,
			.m_Pre = PreOutlinerToolbar<OutlinerToolbarCase::UNDO>,
			.m_Post = PostOutlinerToolbar<OutlinerToolbarCase::UNDO>,
		},
		{
			.m_Name = "outliner toolbar: redo reapplies visibility",
			.m_FrameCount = 9,
			.m_Pre = PreOutlinerToolbar<OutlinerToolbarCase::REDO>,
			.m_Post = PostOutlinerToolbar<OutlinerToolbarCase::REDO>,
		},
		{
			.m_Name = "outliner toolbar: add creates a child",
			.m_FrameCount = 9,
			.m_Pre = PreOutlinerToolbar<OutlinerToolbarCase::ADD>,
			.m_Post = PostOutlinerToolbar<OutlinerToolbarCase::ADD>,
		},
		{
			.m_Name = "outliner toolbar: delete removes the selected subtree",
			.m_FrameCount = 9,
			.m_Pre = PreOutlinerToolbar<OutlinerToolbarCase::DELETE_NODE>,
			.m_Post = PostOutlinerToolbar<OutlinerToolbarCase::DELETE_NODE>,
		},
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
		{
			.m_Name = "main menu: undo",
			.m_FrameCount = 11,
			.m_Pre = PreMainMenuCommand<PaletteCase::UNDO>,
			.m_Post = PostMainMenuCommand<PaletteCase::UNDO>,
		},
		{
			.m_Name = "main menu: redo",
			.m_FrameCount = 11,
			.m_Pre = PreMainMenuCommand<PaletteCase::REDO>,
			.m_Post = PostMainMenuCommand<PaletteCase::REDO>,
		},
		{
			.m_Name = "main menu: select all",
			.m_FrameCount = 11,
			.m_Pre = PreMainMenuCommand<PaletteCase::SELECT_ALL>,
			.m_Post = PostMainMenuCommand<PaletteCase::SELECT_ALL>,
		},
		{
			.m_Name = "main menu: delete",
			.m_FrameCount = 11,
			.m_Pre = PreMainMenuCommand<PaletteCase::DELETE_NODE>,
			.m_Post = PostMainMenuCommand<PaletteCase::DELETE_NODE>,
		},
		{
			.m_Name = "main menu: duplicate",
			.m_FrameCount = 11,
			.m_Pre = PreMainMenuCommand<PaletteCase::DUPLICATE>,
			.m_Post = PostMainMenuCommand<PaletteCase::DUPLICATE>,
		},
		{
			.m_Name = "main menu: bypass",
			.m_FrameCount = 11,
			.m_Pre = PreMainMenuCommand<PaletteCase::BYPASS>,
			.m_Post = PostMainMenuCommand<PaletteCase::BYPASS>,
		},
		{
			.m_Name = "main menu: frame selection",
			.m_FrameCount = 11,
			.m_Pre = PreMainMenuCommand<PaletteCase::FRAME>,
			.m_Post = PostMainMenuCommand<PaletteCase::FRAME>,
		},
		{
			.m_Name = "main menu: add node",
			.m_FrameCount = 11,
			.m_Pre = PreMainMenuCommand<PaletteCase::ADD_NODE>,
			.m_Post = PostMainMenuCommand<PaletteCase::ADD_NODE>,
		},
		{
			.m_Name = "view menu: minimap changes the canvas option",
			.m_FrameCount = 11,
			.m_Pre = PreViewToggle<ViewToggle::MINIMAP>,
			.m_Post = PostViewToggle<ViewToggle::MINIMAP>,
		},
		{
			.m_Name = "view menu: zoom controls and status changes the canvas option",
			.m_FrameCount = 11,
			.m_Pre = PreViewToggle<ViewToggle::OVERLAYS>,
			.m_Post = PostViewToggle<ViewToggle::OVERLAYS>,
		},
		{
			.m_Name = "view menu: tooltips changes the workspace option",
			.m_FrameCount = 11,
			.m_Pre = PreViewToggle<ViewToggle::TOOLTIPS>,
			.m_Post = PostViewToggle<ViewToggle::TOOLTIPS>,
		},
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
		{
			.m_Name = "graph context menu: bypass",
			.m_FrameCount = 14,
			.m_Pre = PreContextCommand<ContextCommand::BYPASS>,
			.m_Post = PostContextCommand<ContextCommand::BYPASS>,
		},
		{
			.m_Name = "graph context menu: frame selection",
			.m_FrameCount = 14,
			.m_Pre = PreContextCommand<ContextCommand::FRAME>,
			.m_Post = PostContextCommand<ContextCommand::FRAME>,
		},
		{
			.m_Name = "graph context menu: preview",
			.m_FrameCount = 14,
			.m_Pre = PreContextCommand<ContextCommand::PREVIEW>,
			.m_Post = PostContextCommand<ContextCommand::PREVIEW>,
		},
		{
			.m_Name = "graph context menu: cut",
			.m_FrameCount = 14,
			.m_Pre = PreContextCommand<ContextCommand::CUT>,
			.m_Post = PostContextCommand<ContextCommand::CUT>,
		},
		{
			.m_Name = "graph context menu: copy",
			.m_FrameCount = 14,
			.m_Pre = PreContextCommand<ContextCommand::COPY>,
			.m_Post = PostContextCommand<ContextCommand::COPY>,
		},
		{
			.m_Name = "graph context menu: paste",
			.m_FrameCount = 14,
			.m_Pre = PreContextCommand<ContextCommand::PASTE>,
			.m_Post = PostContextCommand<ContextCommand::PASTE>,
		},
		{
			.m_Name = "graph context menu: duplicate",
			.m_FrameCount = 14,
			.m_Pre = PreContextCommand<ContextCommand::DUPLICATE>,
			.m_Post = PostContextCommand<ContextCommand::DUPLICATE>,
		},
		{
			.m_Name = "graph context menu: delete",
			.m_FrameCount = 14,
			.m_Pre = PreContextCommand<ContextCommand::DELETE_NODE>,
			.m_Post = PostContextCommand<ContextCommand::DELETE_NODE>,
		},
		{
			.m_Name = "graph context menu: delete and reconnect",
			.m_FrameCount = 14,
			.m_Pre = PreContextCommand<ContextCommand::DELETE_AND_RECONNECT>,
			.m_Post = PostContextCommand<ContextCommand::DELETE_AND_RECONNECT>,
		},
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
		{
			.m_Name = "Inspector: edit float input",
			.m_FrameCount = 20,
			.m_Pre = PreInspectorInput<InspectorInputCase::FLOAT>,
			.m_Post = PostInspectorInput<InspectorInputCase::FLOAT>,
		},
		{
			.m_Name = "Inspector: edit integer input",
			.m_FrameCount = 20,
			.m_Pre = PreInspectorInput<InspectorInputCase::INTEGER>,
			.m_Post = PostInspectorInput<InspectorInputCase::INTEGER>,
		},
		{
			.m_Name = "Inspector: edit boolean input",
			.m_FrameCount = 20,
			.m_Pre = PreInspectorInput<InspectorInputCase::BOOLEAN>,
			.m_Post = PostInspectorInput<InspectorInputCase::BOOLEAN>,
		},
		{
			.m_Name = "Inspector: edit vector X",
			.m_FrameCount = 20,
			.m_Pre = PreInspectorInput<InspectorInputCase::VECTOR_X>,
			.m_Post = PostInspectorInput<InspectorInputCase::VECTOR_X>,
		},
		{
			.m_Name = "Inspector: edit vector Y",
			.m_FrameCount = 20,
			.m_Pre = PreInspectorInput<InspectorInputCase::VECTOR_Y>,
			.m_Post = PostInspectorInput<InspectorInputCase::VECTOR_Y>,
		},
		{
			.m_Name = "Inspector: edit vector Z",
			.m_FrameCount = 20,
			.m_Pre = PreInspectorInput<InspectorInputCase::VECTOR_Z>,
			.m_Post = PostInspectorInput<InspectorInputCase::VECTOR_Z>,
		},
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
		{
			.m_Name = "palette: Edit: Undo",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::UNDO>,
			.m_Post = PostPaletteCommand<PaletteCase::UNDO>,
		},
		{
			.m_Name = "palette: Edit: Redo",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::REDO>,
			.m_Post = PostPaletteCommand<PaletteCase::REDO>,
		},
		{
			.m_Name = "palette: Select: All",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::SELECT_ALL>,
			.m_Post = PostPaletteCommand<PaletteCase::SELECT_ALL>,
		},
		{
			.m_Name = "palette: Node: Delete selection",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::DELETE_NODE>,
			.m_Post = PostPaletteCommand<PaletteCase::DELETE_NODE>,
		},
		{
			.m_Name = "palette: Node: Duplicate selection",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::DUPLICATE>,
			.m_Post = PostPaletteCommand<PaletteCase::DUPLICATE>,
		},
		{
			.m_Name = "palette: Node: Bypass selection",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::BYPASS>,
			.m_Post = PostPaletteCommand<PaletteCase::BYPASS>,
		},
		{
			.m_Name = "palette: Node: Frame selection",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::FRAME>,
			.m_Post = PostPaletteCommand<PaletteCase::FRAME>,
		},
		{
			.m_Name = "palette: View: Toggle minimap",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::MINIMAP>,
			.m_Post = PostPaletteCommand<PaletteCase::MINIMAP>,
		},
		{
			.m_Name = "palette: Help: Keyboard shortcuts",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::SHORTCUTS>,
			.m_Post = PostPaletteCommand<PaletteCase::SHORTCUTS>,
		},
		{
			.m_Name = "palette: Node: Add node...",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::ADD_NODE>,
			.m_Post = PostPaletteCommand<PaletteCase::ADD_NODE>,
		},
		{
			.m_Name = "escape closes the palette's node search",
			.m_FrameCount = 6,
			.m_Pre = PreEscape,
			.m_Post = PostEscape,
		},
		{
			.m_Name = "palette: Edit: Earlier state",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::EARLIER>,
			.m_Post = PostPaletteCommand<PaletteCase::EARLIER>,
		},
		{
			.m_Name = "palette: Edit: Later state",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::LATER>,
			.m_Post = PostPaletteCommand<PaletteCase::LATER>,
		},
		{
			.m_Name = "palette: Node: Delete and reconnect",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::DELETE_RECONNECT>,
			.m_Post = PostPaletteCommand<PaletteCase::DELETE_RECONNECT>,
		},
		{
			.m_Name = "palette: Edit: Cut nodes",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::CUT>,
			.m_Post = PostPaletteCommand<PaletteCase::CUT>,
		},
		{
			.m_Name = "palette: Edit: Copy nodes",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::COPY>,
			.m_Post = PostPaletteCommand<PaletteCase::COPY>,
		},
		{
			.m_Name = "palette: Edit: Paste nodes",
			.m_FrameCount = 12,
			.m_Pre = PrePaletteCommand<PaletteCase::PASTE>,
			.m_Post = PostPaletteCommand<PaletteCase::PASTE>,
		},
		{
			.m_Name = "graph: Alt+A clears selection",
			.m_FrameCount = 7,
			.m_Pre = PreGraphKey<GraphKeyCase::CLEAR_SELECTION>,
			.m_Post = PostGraphKey<GraphKeyCase::CLEAR_SELECTION>,
		},
		{
			.m_Name = "graph: Delete removes the selected node",
			.m_FrameCount = 7,
			.m_Pre = PreGraphKey<GraphKeyCase::DELETE_NODE>,
			.m_Post = PostGraphKey<GraphKeyCase::DELETE_NODE>,
		},
		{
			.m_Name = "graph: Ctrl+D duplicates the selected node",
			.m_FrameCount = 7,
			.m_Pre = PreGraphKey<GraphKeyCase::DUPLICATE>,
			.m_Post = PostGraphKey<GraphKeyCase::DUPLICATE>,
		},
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
		{
			.m_Name = "outliner: Ctrl+Y redoes the scene rename",
			.m_FrameCount = 7,
			.m_Pre = PreOutlinerRedoKey<false>,
			.m_Post = PostOutlinerRedoKey,
		},
		{
			.m_Name = "outliner: Ctrl+Shift+Z redoes the scene rename",
			.m_FrameCount = 7,
			.m_Pre = PreOutlinerRedoKey<true>,
			.m_Post = PostOutlinerRedoKey,
		},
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
		{
			.m_Name = "palette: View: Fit all frames every node on the canvas",
			.m_FrameCount = COMMAND_CASE_FRAMES,
			.m_Pre = PreCommand<CommandCase::FIT_ALL>,
			.m_Post = PostCommand<CommandCase::FIT_ALL>,
		},
		{
			.m_Name = "palette: View: Fit selection centres the selected node",
			.m_FrameCount = COMMAND_CASE_FRAMES,
			.m_Pre = PreCommand<CommandCase::FIT_SELECTION>,
			.m_Post = PostCommand<CommandCase::FIT_SELECTION>,
		},
		{
			.m_Name = "palette: View: History focuses the History window",
			.m_FrameCount = COMMAND_CASE_FRAMES,
			.m_Pre = PreCommand<CommandCase::SHOW_HISTORY>,
			.m_Post = PostCommand<CommandCase::SHOW_HISTORY>,
		},
		{
			.m_Name = "palette: View: Reset Dock Layout docks a floating panel again",
			.m_FrameCount = COMMAND_CASE_FRAMES,
			.m_Pre = PreCommand<CommandCase::RESET_LAYOUT>,
			.m_Post = PostCommand<CommandCase::RESET_LAYOUT>,
		},
		{
			.m_Name = "palette: Help: Tour starts the node editor basics tour on its own document",
			.m_FrameCount = COMMAND_CASE_FRAMES,
			.m_Pre = PreCommand<CommandCase::START_TOUR>,
			.m_Post = PostCommand<CommandCase::START_TOUR>,
		},
		{
			.m_Name = "palette: Scene: Stress replaces the document with the stress scene",
			.m_FrameCount = COMMAND_CASE_FRAMES,
			.m_Pre = PreCommand<CommandCase::SCENE_STRESS>,
			.m_Post = PostCommand<CommandCase::SCENE_STRESS>,
		},
		{
			.m_Name = "palette: Scene: Showcase replaces the document with the showcase scene",
			.m_FrameCount = COMMAND_CASE_FRAMES,
			.m_Pre = PreCommand<CommandCase::SCENE_SHOWCASE>,
			.m_Post = PostCommand<CommandCase::SCENE_SHOWCASE>,
		},
		{
			.m_Name = "palette: Scene: Empty replaces the document with an empty graph",
			.m_FrameCount = COMMAND_CASE_FRAMES,
			.m_Pre = PreCommand<CommandCase::SCENE_EMPTY>,
			.m_Post = PostCommand<CommandCase::SCENE_EMPTY>,
		},
		{
			.m_Name = "palette: Scene: Material replaces the document with the copper material",
			.m_FrameCount = COMMAND_CASE_FRAMES,
			.m_Pre = PreCommand<CommandCase::SCENE_MATERIAL>,
			.m_Post = PostCommand<CommandCase::SCENE_MATERIAL>,
		},
		{
			.m_Name = "status bar: a run with no window has no frame rate",
			.m_FrameCount = 2,
			.m_Pre = PreFramesPerSecondChoice,
			.m_Post = PostFramesPerSecondChoice,
		},
	};

	constexpr u32 CASE_COUNT = static_cast<u32>(sizeof(CASES) / sizeof(CASES[0]));
} // namespace editor::self_test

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
		self_test::TestContext context = MakeTestContext(unused, workspace, io);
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

		if (context.m_Nodes.m_Principled == ui::INVALID_INDEX ||
			context.m_Nodes.m_Value == ui::INVALID_INDEX ||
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
			.m_Name = self_test::CASES[test.m_CaseIndex].m_Name,
			.m_Frame = test.m_FrameInTest,
			.m_FrameCount = self_test::CASES[test.m_CaseIndex].m_FrameCount,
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

		self_test::TestContext context = MakeTestContext(test, workspace, io);
		self_test::CASES[test.m_CaseIndex].m_Pre(context, test.m_FrameInTest);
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
		const self_test::SelfTestCase& current = self_test::CASES[test.m_CaseIndex];

		if (test.m_FrameInTest < current.m_FrameCount)
		{
			return;
		}

		self_test::TestContext context = MakeTestContext(test, workspace, ImGui::GetIO());
		const bool isPassed = current.m_Post(context);
		std::printf("  [%s] %s\n", isPassed ? "PASS" : "FAIL", current.m_Name);
		(isPassed ? test.m_PassedCount : test.m_FailedCount) += 1;
		++test.m_CaseIndex;
		test.m_FrameInTest = 0;

		if (test.m_CaseIndex >= self_test::CASE_COUNT)
		{
			RestoreSelfTestClipboard(test);
			test.m_IsDone = true;
			workspace.m_Probe = nullptr;
			std::printf("selftest: %u passed, %u failed\n", test.m_PassedCount, test.m_FailedCount);
		}
	}
} // namespace editor
