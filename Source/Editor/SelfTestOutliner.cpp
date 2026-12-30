// Source/Editor/SelfTestOutliner.cpp
// Self test cases of the Outliner: tree, visibility, toolbar, selection, rename, reparent, undo and redo.

#include <cstddef>
#include <cstring>
#include <string>

#include "imgui.h"

#include "Editor/Document.h"
#include "Editor/SelfTestParts.h"
#include "Reflect/Registry.h"
#include "Scene/SceneJSON.h"
#include "UI/Canvas.h"
#include "UI/Theme.h"

namespace
{
	using OutlinerToolbarCase = editor::self_test::OutlinerToolbarCase;

	// ------------------------------------------------------------------------------------------------ outliner
	const editor::OutlinerRowRect* FindOutlinerRow(const editor::self_test::TestContext& context, scene::NodeHandle node)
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
	bool OutlinerRowPoint(const editor::self_test::TestContext& context, scene::NodeHandle node, ui::Vec2& point)
	{
		const editor::OutlinerRowRect* rect = FindOutlinerRow(context, node);

		if (rect == nullptr)
		{
			return false;
		}

		// The indent and the tree arrow grow with the UI scale: an unscaled offset lands on the arrow at scale 2.
		point =
		{
			.x = rect->m_MinX + ui::Scaled(60.0f),
			.y = (rect->m_MinY + rect->m_MaxY) * 0.5f,
		};

		return true;
	}

	// The visibility checkbox of a row; false (and `point` untouched) when the row is not drawn.
	bool OutlinerVisibilityPoint(const editor::self_test::TestContext& context, scene::NodeHandle node, ui::Vec2& point)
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

	// The first frame of a toolbar case: the arm is selected, and the undo and redo cases start with it hidden.
	template <OutlinerToolbarCase CASE>
	void SetUpOutlinerToolbarCase(editor::self_test::TestContext& context)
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
} // namespace

namespace editor::self_test
{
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
		const scene::NodeHandle expected[] =
		{
			nodes.m_Rig,
			nodes.m_Arm,
			nodes.m_Hand,
			nodes.m_Leg,
			nodes.m_Prop,
		};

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

		switch (CASE)
		{
			case OutlinerToolbarCase::UNDO:
			case OutlinerToolbarCase::REDO:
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

			case OutlinerToolbarCase::ADD:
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

			default:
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

		return before.m_SceneUndoCount > 0 &&
			sceneUndoCount == before.m_SceneUndoCount - 1 &&
			before.m_UndoLabel == undoLabel &&
			before.m_CanRedo == canRedo &&
			before.m_Revision == revision;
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
		context.m_Case.m_IsRoundTripEqual = !text.empty() &&
			result.m_IsValid &&
			scene::NodeCount(loaded) == nodeCount &&
			scene::SceneChecksum(loaded) == checksum;
	}

	bool PostOutlinerJSON(TestContext& context)
	{
		return context.m_Case.m_IsRoundTripEqual;
	}

	// The case table in SelfTest.cpp uses these.
	template void PreOutlinerToolbar<OutlinerToolbarCase::UNDO>(TestContext& context, i32 caseFrame);
	template void PreOutlinerToolbar<OutlinerToolbarCase::REDO>(TestContext& context, i32 caseFrame);
	template void PreOutlinerToolbar<OutlinerToolbarCase::ADD>(TestContext& context, i32 caseFrame);
	template void PreOutlinerToolbar<OutlinerToolbarCase::DELETE_NODE>(TestContext& context, i32 caseFrame);
	template bool PostOutlinerToolbar<OutlinerToolbarCase::UNDO>(TestContext& context);
	template bool PostOutlinerToolbar<OutlinerToolbarCase::REDO>(TestContext& context);
	template bool PostOutlinerToolbar<OutlinerToolbarCase::ADD>(TestContext& context);
	template bool PostOutlinerToolbar<OutlinerToolbarCase::DELETE_NODE>(TestContext& context);
	template void PreOutlinerRedoKey<false>(TestContext& context, i32 caseFrame);
	template void PreOutlinerRedoKey<true>(TestContext& context, i32 caseFrame);
} // namespace editor::self_test
