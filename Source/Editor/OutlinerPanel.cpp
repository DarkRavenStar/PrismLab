// Source/Editor/OutlinerPanel.cpp
// The Outliner window and the editing functions behind it. Free functions over the public OutlinerPanel.

#include "Editor/OutlinerPanel.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <utility>

#include "imgui.h"

#include "Core/Hash.h"
#include "Editor/NodeSettingsInspector.h"
#include "Jobs/JobSystem.h"
#include "Platform/ContentURI.h"
#include "Platform/FilePath.h"
#include "Reflect/Registry.h"
#include "Scene/ModelScene.h"
#include "Scene/SceneJSON.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/WidgetTable.h"
#include "Undo/UndoHistory.h"

namespace
{
	// frame heights reserved under the tree for the inspector block
	constexpr f32 INSPECTOR_ROWS = 7.0f;
	constexpr f32 MIN_TREE_ROWS = 8.0f; // text lines the tree keeps even in a short window
	constexpr const char* DRAG_PAYLOAD_TYPE = "SCENE_NODE";
	// The tree item of a row; the renamed row has its own. Both keep the open state under OutlinerTreeLine::m_OpenStateId.
	constexpr const char* NODE_ROW_LABEL = "##node";
	constexpr const char* RENAME_ROW_LABEL = "##rename";
	constexpr f32 ROOT_DROP_MIN_HEIGHT = 24.0f;

	// The visibility column width at the UI scale (UI/Theme.h).
	f32 VisibilityColumnWidth()
	{
		return ui::Scaled(editor::OUTLINER_VISIBILITY_COLUMN_WIDTH);
	}

	// The child links of the rows (first child / next sibling): two arrays, O(rows), rebuilt when the scene rows changed.
	void BuildTreeLinks(editor::OutlinerTree& tree, const scene::SceneTables& sceneTables)
	{
		const u32 rowCount = static_cast<u32>(sceneTables.m_Parents.size());
		tree.m_FirstChild.assign(rowCount, scene::NO_ROW);
		tree.m_NextSibling.assign(rowCount, scene::NO_ROW);
		tree.m_FirstRoot = scene::NO_ROW;

		for (u32 row = rowCount; row-- > 0;) // backwards, so siblings come out in row order
		{
			const u32 parent = sceneTables.m_Parents[row];
			u32& head = parent == scene::NO_ROW ? tree.m_FirstRoot : tree.m_FirstChild[parent];
			tree.m_NextSibling[row] = head;
			head = row;
		}
	}

	// Whether the node in `row` is above the node that is being renamed: it has to be open for the name field to be drawn.
	[[nodiscard]] bool HoldsRenamedNode(editor::OutlinerPanel& panel, u32 row)
	{
		scene::SceneTables& sceneTables = panel.m_Scene;
		u32 above = scene::RowOf(sceneTables, panel.m_Renaming);

		while (above != scene::NO_ROW)
		{
			above = sceneTables.m_Parents[above];

			if (above == row)
			{
				return true;
			}
		}

		return false;
	}

	void ListTreeLines(editor::OutlinerPanel& panel)
	{
		editor::OutlinerTree& tree = panel.m_Tree;
		const scene::SceneTables& sceneTables = panel.m_Scene;
		ImGuiStorage& openStates = *ImGui::GetStateStorage();
		tree.m_Lines.clear();
		u32 depth = 0;
		u32 row = tree.m_FirstRoot;

		while (row != scene::NO_ROW)
		{
			const scene::NodeHandle node = scene::HandleAt(sceneTables, row);
			ImGui::PushID(static_cast<int>(node.m_Index));
			const ImGuiID openStateId = ImGui::GetID(NODE_ROW_LABEL);
			// The lines are listed top to bottom by a depth-first walk that does not enter closed nodes. A node is open
			// unless the user closed it. The ImGui id stack follows the path of each node (its index, then NODE_ROW_LABEL,
			// also while it is renamed), so an open state is stored under the id of that path: a node that moves to another
			// parent starts open again.
			const bool hasChildren = tree.m_FirstChild[row] != scene::NO_ROW;
			bool isOpenStateSet = openStates.GetInt(openStateId, 1) != 0;

			const bool holdsRenamedNode = HoldsRenamedNode(panel, row);

			if (!isOpenStateSet && holdsRenamedNode)
			{
				openStates.SetInt(openStateId, 1);
				isOpenStateSet = true;
			}

			const bool isOpen = hasChildren && isOpenStateSet;
			tree.m_Lines.push_back
			(
				{
					.m_Row = row,
					.m_Depth = depth,
					.m_OpenStateId = openStateId,
					.m_IsOpen = isOpen,
				}
			);

			if (isOpen)
			{
				ImGui::PushID(NODE_ROW_LABEL);
				row = tree.m_FirstChild[row];
				++depth;
				continue;
			}

			ImGui::PopID();

			// Back up past every last child, closing the two ids of each ancestor that is left.
			while (tree.m_NextSibling[row] == scene::NO_ROW && sceneTables.m_Parents[row] != scene::NO_ROW)
			{
				row = sceneTables.m_Parents[row];
				--depth;
				ImGui::PopID();
				ImGui::PopID();
			}

			row = tree.m_NextSibling[row];
		}

		tree.m_AreLinesOutOfDate = false;
		++tree.m_LineBuildCount;
	}

	// Brings the kept tree up to date: the links when the scene rows changed, the lines then and also when a node was
	// opened or closed. A frame without any of these costs two comparisons.
	void UpdateTree(editor::OutlinerPanel& panel)
	{
		editor::OutlinerTree& tree = panel.m_Tree;
		scene::NodeCount(panel.m_Scene); // flushes: the links are built from the current rows
		const u64 structureVersion = panel.m_Scene.m_Runtime.m_StructureVersion;

		if (tree.m_StructureVersion != structureVersion)
		{
			BuildTreeLinks(tree, panel.m_Scene);
			tree.m_StructureVersion = structureVersion;
			tree.m_AreLinesOutOfDate = true;
		}

		if (tree.m_AreLinesOutOfDate)
		{
			ListTreeLines(panel);
		}
	}

	void SetStatus(editor::OutlinerPanel& panel, const char* text)
	{
		panel.m_Status = text;
	}

	std::filesystem::path PathOfText(const char* text) // UTF-8
	{
		return std::filesystem::path(reinterpret_cast<const char8_t*>(text));
	}

	std::filesystem::path ScenePathOf(const editor::OutlinerPanel& panel)
	{
		return PathOfText(editor::OutlinerSceneFile(panel).c_str());
	}

	// The scene path as one comparable text: absolute and normalised, so "scene.json", "./scene.json" and the same file
	// reached by another spelling are one entry. A path that cannot be resolved stays as typed.
	std::string ComparableScenePath(const editor::OutlinerPanel& panel)
	{
		std::error_code error;
		const std::filesystem::path full = std::filesystem::absolute(ScenePathOf(panel), error);

		if (error)
		{
			return editor::OutlinerSceneFile(panel);
		}

		const std::filesystem::path resolved = std::filesystem::weakly_canonical(full, error);

		return platform::MakePathText(error ? full.lexically_normal() : resolved);
	}

	// What this panel last loaded from or saved to the scene file; not known when it did neither.
	platform::FileStamp OwnSceneStamp(const editor::OutlinerPanel& panel)
	{
		const std::string path = ComparableScenePath(panel);

		for (const editor::OwnSceneFile& file : panel.m_OwnSceneFiles)
		{
			if (file.m_Path == path)
			{
				return file.m_Stamp;
			}
		}

		return {};
	}

	void RememberOwnSceneFile(editor::OutlinerPanel& panel, const platform::FileStamp& stamp)
	{
		const std::string path = ComparableScenePath(panel);
		std::erase_if
		(
			panel.m_OwnSceneFiles,
			[&path](const editor::OwnSceneFile& file) { return file.m_Path == path; }
		);

		panel.m_OwnSceneFiles.push_back
		(
			{
				.m_Path = path,
				.m_Stamp = stamp,
			}
		);
	}

	// m_HasUnsavedEdits after an edit, an undo or a redo.
	void RefreshUnsavedState(editor::OutlinerPanel& panel)
	{
		panel.m_HasUnsavedEdits = undo::IsModified(panel.m_History.m_Undo);
		// A press on "Discard edits and show the model" covers the edits made before it, not this one.
		panel.m_IsModelChangeAllowed = false;
	}

	// Edits a new model would drop: unsaved ones, and while a model waits also the ones undone, which Redo brings back.
	bool HasEditsToKeep(const editor::OutlinerPanel& panel)
	{
		const bool isUndoneWhileWaiting = panel.m_IsModelChangeWaiting && scene::CanRedo(panel.m_History);

		return panel.m_HasUnsavedEdits || isUndoneWhileWaiting;
	}

	// Marks the scene as it is now as equal to the model or the file: nothing is unsaved.
	void MarkSceneSaved(editor::OutlinerPanel& panel)
	{
		undo::MarkSaved(panel.m_History.m_Undo);
		RefreshUnsavedState(panel);
	}

	// The links to the imported model are shown, not edited: the panel writes back the local transform and the
	// visibility only.
	void ShowImportLinksReadOnly(std::vector<ui::InspectorRow>& rows)
	{
		for (ui::InspectorRow& row : rows)
		{
			if (row.m_FieldPath == "m_ModelInstance" || row.m_FieldPath == "m_SourceNode")
			{
				row.m_IsReadOnly = true;
			}
		}
	}

	// The name a scene file keeps of the model it was made with: the file name, so a moved model is still the same one.
	std::string ModelNameOfKey(const std::string& key)
	{
		if (key == editor::OUTLINER_MODEL_KEY_NONE)
		{
			return "";
		}

		return key.empty() ? std::string("the built-in model") : platform::MakePathText(PathOfText(key.c_str()).filename());
	}

	// What the rows of a scene file count by number: the nodes with names and parents, and each instance's node and mesh.
	u64 ModelShapeHash(const render::ModelAsset& model)
	{
		u64 hash = core::Fnv1a64Number(model.m_Nodes.size(), core::FNV1A_64_OFFSET_BASIS);

		for (const render::ModelNode& node : model.m_Nodes)
		{
			hash = core::Fnv1a64(node.m_Name, hash);
			hash = core::Fnv1a64Number(node.m_Parent, hash);
		}

		hash = core::Fnv1a64Number(model.m_Instances.size(), hash);

		for (const render::ModelInstance& instance : model.m_Instances)
		{
			hash = core::Fnv1a64Number(instance.m_Node, hash);
			hash = core::Fnv1a64Number(instance.m_Primitive, hash);
		}

		return hash;
	}

	constexpr const char* CHANGED_MODEL_NOTE = " (the model has changed since this scene was saved)";

	// After a load: the scene's hash becomes that of the model on screen. True when the file was saved with another shape.
	bool TakeShownModelShape(editor::OutlinerPanel& panel)
	{
		const u64 savedShape = std::exchange(panel.m_Scene.m_ModelShapeHash, panel.m_ModelShapeHash);
		const bool areShapesKnown = savedShape != 0 && panel.m_ModelShapeHash != 0;

		return areShapesKnown && savedShape != panel.m_ModelShapeHash;
	}

	const char* ResultText(scene::SceneResult result)
	{
		switch (result)
		{
			case scene::SceneResult::OK: return "";
			case scene::SceneResult::STALE_HANDLE: return "reparent: the node no longer exists";
			case scene::SceneResult::SELF_PARENT: return "reparent: a node cannot be its own parent";
			case scene::SceneResult::CYCLE: return "reparent: the new parent is inside the node's own subtree";
			case scene::SceneResult::TOO_DEEP: return "reparent: the hierarchy would get too deep";
		}

		return "";
	}

	// False once an edit has moved the scene rows after the tree was listed: its row numbers are stale until the next frame.
	bool IsTreeCurrent(const editor::OutlinerPanel& panel)
	{
		return panel.m_Tree.m_StructureVersion == panel.m_Scene.m_Runtime.m_StructureVersion;
	}

	bool DrawRenamingRow(editor::OutlinerPanel& panel, const editor::OutlinerTreeLine& line, ImGuiTreeNodeFlags flags)
	{
		ImGui::SetNextItemStorageID(line.m_OpenStateId);
		const bool isOpen = ImGui::TreeNodeEx(RENAME_ROW_LABEL, flags, "%s", "");
		ImGui::SameLine();

		if (panel.m_ShouldFocusRename)
		{
			ImGui::SetKeyboardFocusHere();
			panel.m_ShouldFocusRename = false;
		}

		const bool isDone = ImGui::InputText
		(
			"##name",
			panel.m_RenameBuffer,
			sizeof(panel.m_RenameBuffer),
			ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll
		);

		ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/InputText/##name");

		if (isDone)
		{
			editor::OutlinerCommitRename(panel);
		}
		else if (ImGui::IsItemDeactivated())
		{
			panel.m_Renaming = {}; // clicked away or Escape: keep the old name
		}

		ui::ItemTooltip("New name of the node: Enter keeps it; clicking away or Escape keeps the old name.");

		return isOpen;
	}

	// When the row's name would reach the checkbox column at the right, clips the row in front of it and returns true (the
	// caller pops the clip rect). Other rows are left alone: every clip change splits the draw list.
	bool ClipRowBeforeToggle(const char* name)
	{
		const ImVec2 windowPos = ImGui::GetWindowPos();
		const f32 rowRight = windowPos.x + ImGui::GetWindowWidth() - VisibilityColumnWidth() - ImGui::GetStyle().ScrollbarSize -
			ImGui::GetStyle().ItemSpacing.x;
		const f32 nameRight = ImGui::GetCursorScreenPos().x + ImGui::GetTreeNodeToLabelSpacing() + ImGui::CalcTextSize(name).x;

		if (nameRight <= rowRight)
		{
			return false;
		}

		ImGui::PushClipRect(ImVec2(windowPos.x, windowPos.y), ImVec2(rowRight, windowPos.y + ImGui::GetWindowHeight()), true);

		return true;
	}

	bool DrawNamedRow
	(
		editor::OutlinerPanel& panel,
		const editor::OutlinerTreeLine& line,
		scene::NodeHandle node,
		ImGuiTreeNodeFlags flags
	)
	{
		scene::SceneTables& sceneTables = panel.m_Scene;
		const u32 row = line.m_Row;
		const bool isHidden = sceneTables.m_Runtime.m_IsShown[row] == 0;

		if (isHidden)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		}

		const bool isTreeCurrent = IsTreeCurrent(panel);
		bool hasNameUnderToggle = false;

		if (isTreeCurrent)
		{
			hasNameUnderToggle = ClipRowBeforeToggle(sceneTables.m_Names[row].c_str());
		}

		ImGui::SetNextItemStorageID(line.m_OpenStateId);
		// One line only: the clipper takes the height of the first row for every row, and a file may hold any name.
		const char* const name = sceneTables.m_Names[row].c_str();
		const int firstLineLength = static_cast<int>(std::strcspn(name, "\r\n"));
		const char* const moreLinesHint = name[firstLineLength] == '\0' ? "" : " ...";
		const bool isOpen = ImGui::TreeNodeEx(NODE_ROW_LABEL, flags, "%.*s%s", firstLineLength, name, moreLinesHint);

		if (hasNameUnderToggle)
		{
			ImGui::PopClipRect();
		}

		if (isHidden)
		{
			ImGui::PopStyleColor();
		}

		const bool isLeftClicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);

		const bool isSelectRequested = isLeftClicked && !ImGui::IsItemToggledOpen();

		if (isSelectRequested)
		{
			editor::OutlinerSelect(panel, node, ImGui::GetIO().KeyCtrl);
		}

		const bool isHovered = ImGui::IsItemHovered();
		const bool isDoubleClicked = isHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
		// two quick clicks on the arrow open and close the node
		const bool isRenameRequested = isDoubleClicked && !ImGui::IsItemToggledOpen();

		if (isRenameRequested)
		{
			editor::OutlinerBeginRename(panel, node);
		}

		ui::ItemTooltip("Click selects, Ctrl+click adds or removes, double-click renames. Drag onto a node to make it a child; "
						"right-click for more.");

		return isOpen;
	}

	// The row whose menu opens becomes the active one, so that the keys beside the menu's items mean it too. A row of the
	// selection keeps the others selected.
	void ActivateMenuRow(editor::OutlinerPanel& panel, scene::NodeHandle node)
	{
		const bool isSelected = scene::IsSelected(panel.m_Scene, node);

		if (isSelected)
		{
			panel.m_Active = node;
		}
		else
		{
			editor::OutlinerSelect(panel, node, false);
		}
	}

	void DrawRowContextMenu(editor::OutlinerPanel& panel, const editor::OutlinerTreeLine& line, scene::NodeHandle node)
	{
		scene::SceneTables& sceneTables = panel.m_Scene;
		const u32 row = line.m_Row;

		if (!IsTreeCurrent(panel))
		{
			return;
		}

		// The generation is part of the name: a node of another model can take this slot while the menu is open.
		char popupName[32];
		std::snprintf(popupName, sizeof popupName, "##context%u", node.m_Generation);
		const bool isPopupOpen = ImGui::BeginPopupContextItem(popupName);

		if (isPopupOpen)
		{
			panel.m_ContextNode = node;

			if (ImGui::IsWindowAppearing())
			{
				ActivateMenuRow(panel, node);
			}

			if (ImGui::MenuItem("Add child"))
			{
				editor::OutlinerAddNode(panel, node, "New node");
			}

			ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/MenuItem/Add child");
			ui::ItemTooltip("Add a node named New node under this one.");

			if (ImGui::MenuItem("Rename", "F2"))
			{
				editor::OutlinerBeginRename(panel, node);
			}

			ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/MenuItem/Rename");
			ui::ItemTooltip("Type a new name for this node (F2).");

			if (ImGui::MenuItem("Make root", nullptr, false, sceneTables.m_Parents[row] != scene::NO_ROW))
			{
				editor::OutlinerReparent(panel, node, {});
			}

			ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/MenuItem/Make root");
			ui::ItemTooltip("Detach this node from its parent, so it becomes a top-level node.");

			if (ImGui::MenuItem("Delete", "Del"))
			{
				editor::OutlinerDeleteSelection(panel);
			}

			ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/MenuItem/Delete");
			ui::ItemTooltip("Delete the selected nodes and everything under them (Del); Undo brings them back.");

			ImGui::EndPopup();
		}
	}

	// Call between BeginDragDropTarget and EndDragDropTarget; true when a node was dropped.
	bool AcceptDraggedNode(scene::NodeHandle& dragged)
	{
		return editor::ReadDraggedNode(ImGui::AcceptDragDropPayload(DRAG_PAYLOAD_TYPE), dragged);
	}

	void DrawRowDragDrop(editor::OutlinerPanel& panel, const editor::OutlinerTreeLine& line, scene::NodeHandle node)
	{
		scene::SceneTables& sceneTables = panel.m_Scene;
		const u32 row = line.m_Row;

		const bool isTreeCurrentForSource = IsTreeCurrent(panel);
		bool isDragSource = isTreeCurrentForSource;

		if (isDragSource)
		{
			isDragSource = ImGui::BeginDragDropSource();
		}

		if (isDragSource)
		{
			ImGui::SetDragDropPayload(DRAG_PAYLOAD_TYPE, &node, sizeof(node));
			ImGui::TextUnformatted(sceneTables.m_Names[row].c_str());
			ImGui::EndDragDropSource();
		}

		const bool isTreeCurrentForTarget = IsTreeCurrent(panel);
		bool isDragTarget = isTreeCurrentForTarget;

		if (isDragTarget)
		{
			isDragTarget = ImGui::BeginDragDropTarget();
		}

		if (isDragTarget)
		{
			scene::NodeHandle dragged;

			// OutlinerReparent already shows the result in the status line.
			if (AcceptDraggedNode(dragged))
			{
				editor::OutlinerReparent(panel, dragged, node);
			}

			ImGui::EndDragDropTarget();
		}
	}

	void DrawRowVisibilityToggle(editor::OutlinerPanel& panel, const editor::OutlinerTreeLine& line, scene::NodeHandle node)
	{
		scene::SceneTables& sceneTables = panel.m_Scene;
		const u32 row = line.m_Row;

		// The visibility toggle at the right edge of the row.
		if (IsTreeCurrent(panel))
		{
			ImGui::SameLine(ImGui::GetWindowWidth() - VisibilityColumnWidth() - ImGui::GetStyle().ScrollbarSize);

			bool isVisible = sceneTables.m_IsVisible[row] != 0;

			if (ImGui::Checkbox("##visible", &isVisible))
			{
				scene::EditSetVisible(sceneTables, panel.m_History, node, isVisible);
				RefreshUnsavedState(panel);
			}

			ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Checkbox/##visible");
			const ImVec2 min = ImGui::GetItemRectMin();
			const ImVec2 max = ImGui::GetItemRectMax();
			panel.m_RowRects.back().m_VisibilityX = (min.x + max.x) * 0.5f;
			panel.m_RowRects.back().m_VisibilityY = (min.y + max.y) * 0.5f;
			ui::ItemTooltip("Show or hide this node and everything under it; Outliner Undo takes it back.");
		}
	}

	void DrawRow(editor::OutlinerPanel& panel, const editor::OutlinerTreeLine& line)
	{
		scene::SceneTables& sceneTables = panel.m_Scene;
		const u32 row = line.m_Row;
		const scene::NodeHandle node = scene::HandleAt(sceneTables, row);
		const bool hasChildren = panel.m_Tree.m_FirstChild[row] != scene::NO_ROW;
		const f32 indent = ImGui::GetStyle().IndentSpacing * static_cast<f32>(line.m_Depth);

		if (line.m_Depth > 0) // Indent(0) would mean one default step
		{
			ImGui::Indent(indent);
		}
		ImGui::PushID(static_cast<int>(node.m_Index));
		// The lines are a flat list, so no tree scope is pushed; the open state stays under the id of the node's path.
		ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth |
			ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_NoTreePushOnOpen;
		flags |= hasChildren ? 0 : ImGuiTreeNodeFlags_Leaf;
		flags |= sceneTables.m_Runtime.m_IsSelected[row] ? ImGuiTreeNodeFlags_Selected : 0;
		const bool isRenaming = panel.m_Renaming == node;
		ImGui::AlignTextToFramePadding(); // the name stands level with the checkbox and the name field, which are frames
		const ImVec2 rowCursor = ImGui::GetCursorScreenPos();
		// The visibility checkbox (and the name field) drawn over the row take their own clicks. The item call, not only
		// the tree node flag, so that IsItemClicked below answers false for a click on the checkbox.
		ImGui::SetNextItemAllowOverlap();

		const bool isOpen = isRenaming
			? DrawRenamingRow(panel, line, flags)
			: DrawNamedRow(panel, line, node, flags);

		ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/TreeNodeEx/(dynamic)");
		ui::RecordWidgetFormat(panel.m_Widgets, "OutlinerPanel/TreeNodeEx/%s", sceneTables.m_Names[row].c_str());

		if (hasChildren && isOpen != line.m_IsOpen)
		{
			panel.m_Tree.m_AreLinesOutOfDate = true; // opened or closed: listed again next frame
		}

		// Where the row is on screen: the cursor before the row and the width of the window's content area.
		panel.m_RowRects.push_back
		(
			{
				.m_Node = node,
				.m_MinX = rowCursor.x,
				.m_MinY = rowCursor.y,
				.m_MaxX = ImGui::GetItemRectMax().x,
				.m_MaxY = rowCursor.y + ImGui::GetFrameHeight(),
			}
		);

		DrawRowContextMenu(panel, line, node);
		DrawRowDragDrop(panel, line, node);
		DrawRowVisibilityToggle(panel, line, node);

		ImGui::PopID();

		if (line.m_Depth > 0)
		{
			ImGui::Unindent(indent);
		}
	}

	void IncludeNodeLine(editor::OutlinerPanel& panel, scene::NodeHandle node, ImGuiListClipper& clipper)
	{
		const u32 row = scene::RowOf(panel.m_Scene, node);

		if (row == scene::NO_ROW)
		{
			return;
		}

		for (size_t line = 0; line < panel.m_Tree.m_Lines.size(); ++line)
		{
			if (panel.m_Tree.m_Lines[line].m_Row == row)
			{
				clipper.IncludeItemByIndex(static_cast<int>(line));

				return;
			}
		}
	}

	// Draws the lines `first` up to (not including) `last` while the tree is current.
	void DrawLineRange(editor::OutlinerPanel& panel, int first, int last)
	{
		for (int line = first; line < last; ++line)
		{
			const bool isTreeCurrent = IsTreeCurrent(panel);

			if (isTreeCurrent)
			{
				DrawRow(panel, panel.m_Tree.m_Lines[static_cast<size_t>(line)]);
			}
		}
	}

	// Draws the lines in view. The renamed node, a dragged one and the one whose context menu is open are submitted
	// wherever they are, because ImGui drops the text field, the drag preview or the menu of an item that is not.
	void DrawTreeRows(editor::OutlinerPanel& panel)
	{
		UpdateTree(panel);
		scene::NodeHandle dragged;

		const ImGuiPayload* const activePayload = ImGui::GetDragDropPayload();

		const bool isNodeDrag = activePayload != nullptr;

		if (isNodeDrag)
		{
			// ReadDraggedNode leaves `dragged` null when the payload is not a node handle; the type check keeps other drags out.
			const bool isNodePayload = activePayload->IsDataType(DRAG_PAYLOAD_TYPE);

			if (isNodePayload)
			{
				MARK_UNUSED(editor::ReadDraggedNode(activePayload, dragged));
			}
		}

		const scene::NodeHandle heldNodes[] = { panel.m_Renaming, dragged, panel.m_ContextNode };
		panel.m_ContextNode = {}; // set again by the row whose menu is still open
		ImGuiListClipper clipper;
		const editor::OutlinerTree& tree = panel.m_Tree;
		clipper.Begin(static_cast<int>(tree.m_Lines.size()));

		for (const scene::NodeHandle node : heldNodes)
		{
			IncludeNodeLine(panel, node, clipper);
		}

		while (clipper.Step())
		{
			DrawLineRange(panel, clipper.DisplayStart, clipper.DisplayEnd);
		}
	}

	// Keeps the next button on the row of the last one when it fits there; in a narrow dock it starts a new row.
	void SameLineIfButtonFits(const char* label)
	{
		const ImGuiStyle& style = ImGui::GetStyle();
		// The cursor already stands at the start of the next row, so this is the right edge of the window's content.
		const f32 rightEdge = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
		const f32 buttonWidth = ImGui::CalcTextSize(label, nullptr, true).x + style.FramePadding.x * 2.0f;

		if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + buttonWidth <= rightEdge)
		{
			ImGui::SameLine();
		}
	}

	void RecordToolbarButtonCenter(editor::OutlinerPanel& panel, u32 index)
	{
		panel.m_ToolbarButtonCenters[index][0] = (ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f;
		panel.m_ToolbarButtonCenters[index][1] = (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f;
	}

	void DrawHistoryButtons(editor::OutlinerPanel& panel)
	{
		ImGui::BeginDisabled(!scene::CanUndo(panel.m_History));

		if (ImGui::Button("Undo"))
		{
			editor::OutlinerUndo(panel);
		}

		ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Button/Undo");
		RecordToolbarButtonCenter(panel, 0);
		ImGui::EndDisabled();
		ui::ItemTooltip("Take back the last Outliner edit (Ctrl+Z while the Outliner has the focus).");

		SameLineIfButtonFits("Redo");
		ImGui::BeginDisabled(!scene::CanRedo(panel.m_History));

		if (ImGui::Button("Redo"))
		{
			editor::OutlinerRedo(panel);
		}

		ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Button/Redo");
		RecordToolbarButtonCenter(panel, 1);
		ImGui::EndDisabled();
		ui::ItemTooltip("Apply the undone Outliner edit again (Ctrl+Shift+Z or Ctrl+Y while the Outliner has the focus).");
	}

	void DrawAddDeleteButtons(editor::OutlinerPanel& panel)
	{
		SameLineIfButtonFits("Add");

		if (ImGui::Button("Add"))
		{
			std::vector<scene::NodeHandle> selection;
			scene::CollectSelection(panel.m_Scene, selection);
			editor::OutlinerAddNode(panel, selection.empty() ? scene::NodeHandle{} : selection.front(), "New node");
		}

		ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Button/Add");
		RecordToolbarButtonCenter(panel, 2);
		ui::ItemTooltip("Add a node named New node under the first selected node, or at the top level.");

		SameLineIfButtonFits("Delete");

		if (ImGui::Button("Delete"))
		{
			editor::OutlinerDeleteSelection(panel);
		}

		ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Button/Delete");
		RecordToolbarButtonCenter(panel, 3);
		ui::ItemTooltip("Delete the selected nodes and everything under them (Del); Undo brings them back.");
	}

	void DrawSaveLoadButtons(editor::OutlinerPanel& panel)
	{
		SameLineIfButtonFits("Save");

		if (ImGui::Button("Save"))
		{
			editor::OutlinerRequestSave(panel);
		}

		ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Button/Save");
		ui::ItemTooltip
		(
			"Write the scene to the file named below; asks before replacing content this panel did not load or write."
		);

		SameLineIfButtonFits(panel.m_IsLoadConfirmPending ? "Discard and load" : "Load");

		if (!panel.m_IsLoadConfirmPending)
		{
			if (ImGui::Button("Load"))
			{
				editor::OutlinerRequestLoad(panel);
			}

			ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Button/Load");
			ui::ItemTooltip("Read the scene from the file named below; asks first if there are unsaved edits. This clears the "
							"Outliner undo history.");
		}
		else
		{
			const bool isPressed = ImGui::Button("Discard and load");
			const bool isDoubleClickEnding = ui::IsDoubleClickEnding();

			if (isPressed && !isDoubleClickEnding)
			{
				panel.m_IsLoadConfirmPending = false;
				editor::OutlinerLoad(panel);
			}

			ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Button/Discard and load");
			ui::ItemTooltip("Load the file and lose the unsaved edits.");
			SameLineIfButtonFits("Cancel");

			if (ImGui::Button("Cancel"))
			{
				panel.m_IsLoadConfirmPending = false;
			}

			ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Button/Cancel");
			ui::ItemTooltip("Keep the current scene and do not load.");
		}
	}

	void DrawToolbar(editor::OutlinerPanel& panel)
	{
		DrawHistoryButtons(panel);
		DrawAddDeleteButtons(panel);
		DrawSaveLoadButtons(panel);

		// On a line of its own: the narrow dock would cut it off beside the other buttons.
		if (panel.m_IsModelChangeWaiting)
		{
			if (ImGui::Button("Discard edits and show the model"))
			{
				panel.m_IsModelChangeAllowed = true;
			}

			ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Button/Discard edits and show the model");
			ui::ItemTooltip("Replace the unsaved scene with the nodes of the newly chosen model.");
		}

		if (panel.m_IsSaveConfirmPending)
		{
			if (ImGui::Button("Replace file"))
			{
				editor::OutlinerSave(panel);
			}

			ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Button/Replace file");
			ui::ItemTooltip("Overwrite the file named below with this scene.");
			SameLineIfButtonFits("Cancel##save");

			if (ImGui::Button("Cancel##save"))
			{
				panel.m_IsSaveConfirmPending = false;
			}

			ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/Button/Cancel##save");
			ui::ItemTooltip("Leave the file as it is and do not save.");
		}

		ImGui::SetNextItemWidth(-1.0f);

		if (ImGui::InputText("##path", panel.m_ScenePath, sizeof(panel.m_ScenePath)))
		{
			// the question was about the path before this change
			panel.m_IsSaveConfirmPending = false;
		}

		ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/InputText/##path");
		ui::ItemTooltip("File that Save writes and Load reads; a relative path starts in the app's own folder, shown under it."
		);

		const std::string sceneFile = editor::OutlinerSceneFile(panel);

		if (sceneFile != panel.m_ScenePath)
		{
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextDisabled("%s", sceneFile.c_str());
			ImGui::PopTextWrapPos();
		}
	}

	void HandleShortcuts(editor::OutlinerPanel& panel)
	{
		const bool isFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
		const ImGuiIO& io = ImGui::GetIO();
		panel.m_TakesDeleteKey = isFocused && scene::SelectionCount(panel.m_Scene) > 0;

		if (!isFocused || io.WantTextInput)
		{
			return;
		}

		// With Alt it is another shortcut (the workspace's earlier / later), and AltGr arrives as Ctrl and Alt.
		const bool isHistoryChord = io.KeyCtrl && !io.KeyAlt;
		const bool isPlainKey = !io.KeyCtrl && !io.KeyAlt;
		const bool isZPressed = ImGui::IsKeyPressed(ImGuiKey_Z, false);
		const bool isYPressed = ImGui::IsKeyPressed(ImGuiKey_Y, false);
		const bool isDeletePressed = ImGui::IsKeyPressed(ImGuiKey_Delete, false);
		const bool isXPressed = ImGui::IsKeyPressed(ImGuiKey_X, false); // the graph's other delete key

		if (isHistoryChord && isZPressed)
		{
			panel.m_IsHistoryKeyConsumed = true;

			if (io.KeyShift)
			{
				editor::OutlinerRedo(panel);
			}
			else
			{
				editor::OutlinerUndo(panel);
			}
		}
		else if (isHistoryChord && isYPressed)
		{
			panel.m_IsHistoryKeyConsumed = true;
			editor::OutlinerRedo(panel);
		}
		else if (ImGui::IsKeyPressed(ImGuiKey_F2, false))
		{
			editor::OutlinerBeginRename(panel, panel.m_Active);
		}

		// While a name is being typed no key deletes: the field takes the keyboard only a frame or two after it was asked for.
		else if (isPlainKey && (isDeletePressed || isXPressed))
		{
			const bool isNaming = scene::RowOf(panel.m_Scene, panel.m_Renaming) != scene::NO_ROW;

			if (!isNaming)
			{
				editor::OutlinerDeleteSelection(panel);
			}
		}
	}

	// The inspector section: scene::NodeRecord of the active node through the generic reflection widgets. Each change becomes a history
	// step; consecutive changes of the same widget (a drag) share one.
	void DrawNodeInspector(editor::OutlinerPanel& panel)
	{
		scene::NodeRecord& record = panel.m_InspectorRecord;
		const reflect::TypeInfo* type = panel.m_NodeRecordType;

		bool isRecordFound = false;

		const bool isTextUnapplied = ui::HasUnappliedText();
		const bool isInspectedAlive = scene::IsAlive(panel.m_Scene, panel.m_Inspected);
		const scene::NodeHandle node = isTextUnapplied && isInspectedAlive ? panel.m_Inspected : panel.m_Active;
		panel.m_Inspected = node;

		if (type != nullptr)
		{
			isRecordFound = scene::FindNodeRecord(panel.m_Scene, node, record);
		}

		if (!isRecordFound)
		{
			ImGui::TextDisabled("Select a node to inspect it.");
			panel.m_IsInspectorDragging = false;

			return;
		}

		const bool wasVisible = record.m_IsVisible;
		ui::FieldEdits& edits = panel.m_InspectorEdits;
		ui::ClearFieldEdits(edits);
		edits.m_Widgets = panel.m_Widgets;
		ui::DrawInspector(panel.m_NodeRecordRows, &record, type->m_Id, edits);

		for (const ui::FieldEdit& edit : ui::EditsOf(edits))
		{
			ui::ApplyFieldEdit(&record, edit, true);
		}

		const bool isChanged = edits.m_Count > 0;
		const bool isButtonDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
		const bool isHeld = isButtonDown || ui::IsValueHeldByKeyboard();
		// The text was typed into the previous field and is applied only now that another control is taken: it is a step of
		// its own.
		const bool isTyped = isTextUnapplied || ui::IsControlJustTaken();

		if (isChanged)
		{
			const bool isContinuation = panel.m_IsInspectorDragging && isHeld && !isTyped;
			// one component of the quaternion edited alone would scale the object, and a reload would give another shape
			scene::RepairRotation(record.m_Local.m_Rotation);
			scene::EditSetLocal(panel.m_Scene, panel.m_History, node, record.m_Local, isContinuation);

			if (record.m_IsVisible != wasVisible)
			{
				scene::EditSetVisible(panel.m_Scene, panel.m_History, node, record.m_IsVisible);
			}

			RefreshUnsavedState(panel);
		}

		if (panel.m_IsInspectorDragging && !isHeld)
		{
			const undo::DomainBinding bindings[] =
			{
				{ .m_Domain = &scene::SCENE_CHANGES, .m_Context = &panel.m_Scene },
			};

			undo::DropUnchangedStep(panel.m_History.m_Undo, bindings);
			undo::EndCoalescing(panel.m_History.m_Undo);
			RefreshUnsavedState(panel);
		}

		// A frame without a change does not end a drag: the mouse may rest while the button stays down.
		const bool isDragChange = isChanged && !isTyped;
		panel.m_IsInspectorDragging = isHeld && (isDragChange || panel.m_IsInspectorDragging);
	}

	// The empty area below the tree: drop a row here to make it a root.
	void DrawRootDropArea(editor::OutlinerPanel& panel)
	{
		const f32 rest = std::max(ui::Scaled(ROOT_DROP_MIN_HEIGHT), ImGui::GetContentRegionAvail().y);

		ImGui::InvisibleButton("##root-drop", ImVec2(-1.0f, rest));
		ui::RecordWidget(panel.m_Widgets, "OutlinerPanel/InvisibleButton/##root-drop");
		ui::ItemTooltip("Drop a node here to detach it from its parent and make it a root.");

		if (!ImGui::BeginDragDropTarget())
		{
			return;
		}

		scene::NodeHandle dragged;

		if (AcceptDraggedNode(dragged))
		{
			editor::OutlinerReparent(panel, dragged, {});
		}

		ImGui::EndDragDropTarget();
	}
} // namespace

namespace editor
{
	bool ReadDraggedNode(const ImGuiPayload* payload, scene::NodeHandle& dragged)
	{
		if (payload == nullptr)
		{
			return false;
		}

		const bool isRightSize = payload->DataSize == static_cast<int>(sizeof(scene::NodeHandle));
		const bool hasData = payload->Data != nullptr;

		if (!isRightSize || !hasData)
		{
			return false;
		}

		std::memcpy(&dragged, payload->Data, sizeof(dragged));

		return true;
	}

	void BindOutliner(OutlinerPanel& panel, const app::EngineContext& engine)
	{
		panel.m_Jobs = engine.m_Jobs;
		panel.m_Registry = engine.m_Registry;
		panel.m_NodeRecordType = nullptr;
		panel.m_NodeRecordRows.clear();

		if (engine.m_Registry != nullptr)
		{
			panel.m_NodeRecordType = scene::NodeRecordType(*engine.m_Registry);

			if (panel.m_NodeRecordType != nullptr)
			{
				ui::BuildInspectorRows(*panel.m_NodeRecordType, panel.m_NodeRecordRows);
				ShowImportLinksReadOnly(panel.m_NodeRecordRows);
			}
		}
	}

	bool SetOutlinerModel(OutlinerPanel& panel, const render::ModelAsset& model, const std::string& key)
	{
		// The file may hold other parts than when the scene was filled from it: the scene keeps the shape it was made from,
		// and the next Load compares the two.
		panel.m_ModelShapeHash = ModelShapeHash(model);

		if (panel.m_ModelKey == key)
		{
			return false;
		}

		scene::ClearScene(panel.m_Scene);
		scene::ClearHistory(panel.m_Scene, panel.m_History);
		panel.m_Scene.m_ModelName = ModelNameOfKey(key);
		std::vector<scene::NodeHandle> importedNodes;
		scene::FillSceneFromModel(panel.m_Scene, model, &importedNodes);
		const bool isImportComplete = std::all_of
		(
			importedNodes.begin(),
			importedNodes.end(),
			[](scene::NodeHandle node)
			{
				return node.m_Generation != 0;
			}
		);

		panel.m_Active = {};
		panel.m_Renaming = {};
		panel.m_ModelKey = key;
		// those files hold another model's scene: Save asks before replacing one
		panel.m_OwnSceneFiles.clear();

		panel.m_ModelInstanceCount = static_cast<u32>(model.m_Instances.size());
		panel.m_Scene.m_ModelShapeHash = panel.m_ModelShapeHash;
		panel.m_TransformVersionSent = 0;
		MarkSceneSaved(panel);
		panel.m_IsLoadConfirmPending = false;
		panel.m_IsSaveConfirmPending = false;
		panel.m_IsModelChangeWaiting = false;
		panel.m_IsModelChangeAllowed = false;
		panel.m_Status = isImportComplete
			? "scene from " + (key.empty() ? std::string("the built-in model") : key)
			: "model hierarchy exceeds the scene depth limit";

		return true;
	}

	bool OutlinerMayTakeModel(OutlinerPanel& panel, std::string_view key, bool isLoadDue)
	{
		// Loading the model the scene was filled from keeps the scene (SetOutlinerModel), so no edits are lost.
		const bool isNewModel = isLoadDue && key != panel.m_ModelKey;
		// a scene loaded after the choice stays; before the first model there is nothing else to show
		const bool isAfterSceneLoad = panel.m_IsModelChoiceOutdated && panel.m_ModelKey != OUTLINER_MODEL_KEY_NONE;
		const bool isOutdated = isNewModel && isAfterSceneLoad;
		const bool isHeld = isNewModel && !isOutdated && HasEditsToKeep(panel) && !panel.m_IsModelChangeAllowed;
		panel.m_IsModelChangeWaiting = isHeld;
		panel.m_IsModelChangeAllowed = false;

		return isLoadDue && !isHeld && !isOutdated;
	}

	bool OutlinerNeedsItsModel(const OutlinerPanel& panel, std::string_view chosenKey)
	{
		const bool hasModel = panel.m_ModelKey != OUTLINER_MODEL_KEY_NONE;
		const bool isOtherModel = panel.m_ModelKey != chosenKey;

		const bool hasEdits = HasEditsToKeep(panel);

		return hasModel && isOtherModel && hasEdits && !panel.m_IsModelChangeAllowed;
	}

	void UpdateOutliner(OutlinerPanel& panel)
	{
		if (panel.m_Jobs != nullptr)
		{
			scene::UpdateTransforms(panel.m_Scene, *panel.m_Jobs);
		}
		else
		{
			scene::UpdateTransformsSerial(panel.m_Scene);
		}
	}

	void OutlinerSelect(OutlinerPanel& panel, scene::NodeHandle node, bool isAdditive)
	{
		if (!scene::IsAlive(panel.m_Scene, node))
		{
			return;
		}

		if (!isAdditive)
		{
			scene::ClearSelection(panel.m_Scene);
			scene::SetSelected(panel.m_Scene, node, true);
		}
		else
		{
			scene::SetSelected(panel.m_Scene, node, !scene::IsSelected(panel.m_Scene, node));
		}

		panel.m_Active = node;
	}

	void OutlinerBeginRename(OutlinerPanel& panel, scene::NodeHandle node)
	{
		scene::NodeRecord record;

		if (!scene::FindNodeRecord(panel.m_Scene, node, record))
		{
			return;
		}

		if (record.m_Name.size() >= sizeof(panel.m_RenameBuffer))
		{
			panel.m_Renaming = {};
			SetStatus(panel, "Name is too long to rename here.");

			return;
		}

		std::snprintf(panel.m_RenameBuffer, sizeof(panel.m_RenameBuffer), "%s", record.m_Name.c_str());

		panel.m_Renaming = node;
		panel.m_ShouldFocusRename = true;
		panel.m_Tree.m_AreLinesOutOfDate = true; // lists the lines again, which opens what hides the node
	}

	bool OutlinerCommitRename(OutlinerPanel& panel)
	{
		const scene::NodeHandle node = panel.m_Renaming;
		panel.m_Renaming = {};
		const bool isRenamed = scene::EditRename(panel.m_Scene, panel.m_History, node, panel.m_RenameBuffer);

		RefreshUnsavedState(panel);

		return isRenamed;
	}

	scene::SceneResult OutlinerReparent(OutlinerPanel& panel, scene::NodeHandle node, scene::NodeHandle newParent)
	{
		const scene::SceneResult result = scene::EditReparent(panel.m_Scene, panel.m_History, node, newParent);

		SetStatus(panel, ResultText(result));
		RefreshUnsavedState(panel);

		return result;
	}

	scene::NodeHandle OutlinerAddNode(OutlinerPanel& panel, scene::NodeHandle parent, const std::string& name)
	{
		const scene::NodeDesc desc = { .m_Parent = parent, .m_Name = name };
		const scene::NodeHandle node = scene::EditCreateNode(panel.m_Scene, panel.m_History, desc);

		if (node.m_Generation != 0)
		{
			OutlinerSelect(panel, node, false);
			RefreshUnsavedState(panel);
		}

		return node;
	}

	void OutlinerDeleteSelection(OutlinerPanel& panel)
	{
		std::vector<scene::NodeHandle> selection;
		scene::CollectSelection(panel.m_Scene, selection);

		// One batch: a selected node inside another selected subtree goes with it, and the rows are flushed once.
		if (!scene::EditDestroyNodes(panel.m_Scene, panel.m_History, selection))
		{
			return;
		}

		panel.m_Active = {};
		panel.m_Renaming = {};
		RefreshUnsavedState(panel);
	}

	bool OutlinerUndo(OutlinerPanel& panel)
	{
		const bool isUndone = scene::UndoEdit(panel.m_Scene, panel.m_History);
		RefreshUnsavedState(panel);

		return isUndone;
	}

	bool OutlinerRedo(OutlinerPanel& panel)
	{
		const bool isRedone = scene::RedoEdit(panel.m_Scene, panel.m_History);
		RefreshUnsavedState(panel);

		return isRedone;
	}

	std::string OutlinerSceneFile(const OutlinerPanel& panel)
	{
		const bool hasNoFolder = panel.m_SceneFolder.empty() || panel.m_ScenePath[0] == '\0';

		const bool isContentURI = platform::IsContentURI(panel.m_ScenePath);

		if (hasNoFolder || isContentURI)
		{
			return panel.m_ScenePath;
		}

		// operator/ keeps a path that is absolute as it is
		return platform::MakePathText(PathOfText(panel.m_SceneFolder.c_str()) / PathOfText(panel.m_ScenePath));
	}

	bool OutlinerSave(OutlinerPanel& panel)
	{
		if (panel.m_ScenePath[0] == '\0')
		{
			panel.m_Status = "save: type a file name for the scene in the Outliner first";

			return false;
		}

		std::string error;
		platform::FileStamp stamp;

		bool isSaved = false;

		if (panel.m_Registry != nullptr)
		{
			const std::string sceneFile = OutlinerSceneFile(panel);
			isSaved = scene::SaveSceneFile(panel.m_Scene, *panel.m_Registry, sceneFile.c_str(), &error, &stamp);
		}

		if (!isSaved)
		{
			panel.m_Status = "save: " + error;

			return false;
		}

		RememberOwnSceneFile(panel, stamp);
		MarkSceneSaved(panel);
		panel.m_IsLoadConfirmPending = false;
		panel.m_IsSaveConfirmPending = false;
		panel.m_IsModelChangeWaiting = false;
		panel.m_IsModelChangeAllowed = false;
		// The full path: a relative one without a scene folder lands in the working directory, wherever that is.
		std::string savedFile = OutlinerSceneFile(panel);

		if (!platform::IsContentURI(savedFile.c_str()))
		{
			std::error_code pathError;
			const std::filesystem::path fullPath = std::filesystem::absolute(ScenePathOf(panel), pathError);
			savedFile = pathError ? savedFile : platform::MakePathText(fullPath);
		}

		panel.m_Status = "saved " + savedFile;

		return true;
	}

	bool OutlinerWouldReplaceForeignFile(const OutlinerPanel& panel)
	{
		const platform::FileStamp own = OwnSceneStamp(panel);
		const std::string sceneFile = OutlinerSceneFile(panel);
		// std::filesystem cannot look at a content:// URI: only reading it tells whether something is there
		const bool isContentURI = platform::IsContentURI(sceneFile.c_str());

		if (own.m_IsKnown || isContentURI)
		{
			return platform::HasFileChanged(sceneFile.c_str(), own);
		}

		// a path that cannot be looked at counts as free: the save then reports why it fails
		std::error_code ignored;
		const bool fileExists = std::filesystem::exists(platform::MakeFilePath(sceneFile), ignored);

		return fileExists;
	}

	bool OutlinerRequestSave(OutlinerPanel& panel)
	{
		if (OutlinerWouldReplaceForeignFile(panel))
		{
			panel.m_IsSaveConfirmPending = true;
			panel.m_IsLoadConfirmPending = false; // one question at a time

			return false;
		}

		return OutlinerSave(panel);
	}

	bool OutlinerLoad(OutlinerPanel& panel)
	{
		if (panel.m_ScenePath[0] == '\0')
		{
			panel.m_Status = "load: type a file name for the scene in the Outliner first";

			return false;
		}

		std::string error;
		platform::FileStamp stamp;

		bool isLoaded = false;

		if (panel.m_Registry != nullptr)
		{
			const std::string sceneFile = OutlinerSceneFile(panel);
			isLoaded = scene::LoadSceneFile(panel.m_Scene, *panel.m_Registry, sceneFile.c_str(), &error, &stamp);
		}

		if (!isLoaded)
		{
			panel.m_Status = "load: " + error;

			return false;
		}

		scene::ClearHistory(panel.m_Scene, panel.m_History);
		panel.m_Active = {};
		panel.m_Renaming = {};
		RememberOwnSceneFile(panel, stamp);
		MarkSceneSaved(panel);
		panel.m_IsLoadConfirmPending = false;
		panel.m_IsSaveConfirmPending = false;
		panel.m_IsModelChangeWaiting = false;
		panel.m_IsModelChangeAllowed = false;
		panel.m_IsModelChoiceOutdated = true;
		panel.m_Status = "loaded " + OutlinerSceneFile(panel);

		if (!error.empty())
		{
			panel.m_Status += " (" + error + ")";
		}

		// The loaded nodes link to model instances by index; the renderer keeps the model it has.
		const std::string shownModel = ModelNameOfKey(panel.m_ModelKey);
		const std::string savedModel = std::exchange(panel.m_Scene.m_ModelName, shownModel);
		const bool areModelsKnown = !savedModel.empty() && !shownModel.empty();
		const bool isShapeChanged = TakeShownModelShape(panel);

		if (areModelsKnown && savedModel != shownModel)
		{
			panel.m_Status += " (saved with another model: " + savedModel + ")";
		}
		else if (isShapeChanged)
		{
			panel.m_Status += CHANGED_MODEL_NOTE;
		}

		return true;
	}

	bool OutlinerRecover(OutlinerPanel& panel, const char* path, bool* isMigrated)
	{
		std::string error;
		const bool isLoaded =
			panel.m_Registry != nullptr && scene::LoadSceneFile(panel.m_Scene, *panel.m_Registry, path, &error);

		if (!isLoaded)
		{
			panel.m_Status = "recover: " + error;

			return false;
		}

		// after a good load the loader has a message only for a file of another layout
		if (isMigrated != nullptr)
		{
			*isMigrated = !error.empty();
		}

		scene::ClearHistory(panel.m_Scene, panel.m_History);
		panel.m_Active = {};
		panel.m_Renaming = {};
		panel.m_Scene.m_ModelName = ModelNameOfKey(panel.m_ModelKey);
		panel.m_History.m_Undo.m_Saved = undo::NO_STEP; // no file holds this state
		RefreshUnsavedState(panel);
		panel.m_IsLoadConfirmPending = false;
		panel.m_IsSaveConfirmPending = false;
		panel.m_Status = "recovered the unsaved edits of the last session";

		if (TakeShownModelShape(panel))
		{
			panel.m_Status += CHANGED_MODEL_NOTE;
		}

		return true;
	}

	bool OutlinerRequestLoad(OutlinerPanel& panel)
	{
		if (panel.m_HasUnsavedEdits)
		{
			panel.m_IsLoadConfirmPending = true;
			panel.m_IsSaveConfirmPending = false; // one question at a time

			return false;
		}

		return OutlinerLoad(panel);
	}

	void DrawOutlinerPanel(OutlinerPanel& panel)
	{
		if (!ImGui::Begin("Outliner"))
		{
			panel.m_TakesDeleteKey = false;
			ImGui::End();

			return;
		}

		HandleShortcuts(panel);
		DrawToolbar(panel);
		const u32 nodeCount = scene::NodeCount(panel.m_Scene); // flushes

		// Counting the selected rows is O(rows): only after an edit (every selection change counts as one).
		const u64 sceneVersion = panel.m_Scene.m_Runtime.m_Version;

		if (panel.m_SelectionCountVersion != sceneVersion)
		{
			panel.m_SelectionCount = scene::SelectionCount(panel.m_Scene);
			panel.m_SelectionCountVersion = sceneVersion;
		}

		ImGui::TextDisabled("%u nodes, %u selected", nodeCount, panel.m_SelectionCount);

		if (!panel.m_Status.empty())
		{
			// it can name a file: wrapped, not cut at the edge of a narrow dock
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextDisabled("%s", panel.m_Status.c_str());
			ImGui::PopTextWrapPos();
		}

		// The tree gets what the inspector below it leaves, but never less than MIN_TREE_ROWS rows: in a short dock the window scrolls
		// instead of squeezing the tree to nothing.
		const f32 inspectorHeight = ImGui::GetFrameHeightWithSpacing() * INSPECTOR_ROWS;
		const f32 treeHeight =
			std::max(ImGui::GetContentRegionAvail().y - inspectorHeight, ImGui::GetTextLineHeightWithSpacing() * MIN_TREE_ROWS);

		if (ImGui::BeginChild("##tree", ImVec2(0.0f, treeHeight), ImGuiChildFlags_Borders))
		{
			panel.m_RowRects.clear();
			DrawTreeRows(panel);
			panel.m_DrawnRowCount = static_cast<u32>(panel.m_RowRects.size());
			DrawRootDropArea(panel);
		}

		ImGui::EndChild();
		DrawNodeInspector(panel);
		ImGui::End();
	}
} // namespace editor
