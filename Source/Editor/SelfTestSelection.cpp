// Source/Editor/SelfTestSelection.cpp
// Self test cases of the selection: box and click with modifiers, moves of several nodes, and what undo selects.

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>

#include "imgui.h"

#include "Editor/Document.h"
#include "Editor/SelfTestParts.h"
#include "UI/Canvas.h"

namespace
{
	constexpr f32 CANVAS_CORNER_INSET_PIXELS = 12.0f; // the corner click lands this far inside the canvas

	// ------------------------------------------------------------------- selection (the canvas key bindings)
	constexpr u32 SCENE_DETAIL_FRAME = 1; // "Surface detail", around the image and the normal map

	// A left drag with a modifier key held (ImGuiMod_None: no key).
	void ModifiedDrag(editor::self_test::TestContext& context, i32 caseFrame, ImGuiKey modifier, ui::Vec2 from, ui::Vec2 to)
	{
		if (modifier != ImGuiMod_None && (caseFrame == 0 || caseFrame == editor::self_test::DRAG_FRAMES - 1))
		{
			context.m_Io.AddKeyEvent(modifier, caseFrame == 0);
		}

		Drag(context, caseFrame, ImGuiMouseButton_Left, from, to);
	}

	constexpr i32 CLICK_FRAMES = 5;

	// A left click with a modifier key held, over CLICK_FRAMES frames.
	void ModifiedClick(editor::self_test::TestContext& context, i32 caseFrame, ImGuiKey modifier, ui::Vec2 point)
	{
		if (modifier != ImGuiMod_None && (caseFrame == 0 || caseFrame == CLICK_FRAMES - 2))
		{
			context.m_Io.AddKeyEvent(modifier, caseFrame == 0);
		}

		Click(context, caseFrame, ImGuiMouseButton_Left, point);
	}

	// No node and no frame header under the point.
	bool IsEmptyCanvas(const editor::self_test::TestContext& context, ui::Vec2 screen)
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

	// The drag from empty canvas above Mix Color to past the lower right of the Value node and the reroute dot beside it.
	void AimBoxOverMixAndValue(editor::self_test::TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;
		const ui::Rect mixAndValue = ui::RectUnion
		(
			canvas.m_NodeLayouts[context.m_Nodes.m_Mix].m_Rect,
			canvas.m_NodeLayouts[context.m_Nodes.m_Value].m_Rect
		);

		const ui::Rect covered = ui::RectUnion(mixAndValue, canvas.m_NodeLayouts[context.m_Nodes.m_Reroute].m_Rect);

		context.m_Case.m_From = ToScreen(context, { .x = covered.min.x - 20.0f, .y = covered.min.y - 30.0f });

		context.m_Case.m_To = ToScreen(context, { .x = covered.max.x + 5.0f, .y = covered.max.y + 5.0f });
		context.m_Case.m_IsStartRight = IsEmptyCanvas(context, context.m_Case.m_From);
	}

	void BoxOverMixAndValue
	(
		editor::self_test::TestContext& context,
		i32 caseFrame,
		ImGuiKey modifier,
		std::initializer_list<u32> before
	)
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

	bool IsBoxSelected(const editor::self_test::TestContext& context, u32 node)
	{
		return context.m_Workspace.m_Canvas.m_IsNodeSelected[node] != 0;
	}

	// Mix Color and Principled BSDF are dragged by the header of `dragged`, with `before` selected at the press.
	void DragTwoNodes
	(
		editor::self_test::TestContext& context,
		i32 caseFrame,
		ImGuiKey modifier,
		u32 dragged,
		std::initializer_list<u32> before
	)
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

	// A screen point just inside the upper right corner of the canvas, over no node.
	ui::Vec2 CanvasCornerPoint(const editor::self_test::TestContext& context)
	{
		const ui::CanvasState& canvas = context.m_Workspace.m_Canvas;

		const ui::Vec2 inset = { .x = canvas.m_ScreenSize.x - CANVAS_CORNER_INSET_PIXELS, .y = CANVAS_CORNER_INSET_PIXELS };

		return canvas.m_ScreenOrigin + inset;
	}

	// What a failed history case saw: whether the key reached the document, and which nodes ended up selected.
	void ReportHistoryState(const editor::self_test::TestContext& context)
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
} // namespace

namespace editor::self_test
{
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
				button
					? ui::Vec2
					{
						.x = button->m_Rect.min.x - 30.0f,
						.y = ui::RectCenter(button->m_Rect).y,
					}
					: ui::Vec2{};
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

		return context.m_Case.m_IsStartRight &&
			context.m_Case.m_HasSeenPopup &&
			isSelected &&
			restoredValue == context.m_Case.m_Value;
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
} // namespace editor::self_test
