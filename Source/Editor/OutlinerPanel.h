// Source/Editor/OutlinerPanel.h
// "Outliner" dock panel: the editor scene (Source/Scene) as a tree. Select (click, ctrl-click), rename (double click or F2),
// reparent (drag a row onto another row, or onto the empty area to make it a root), show / hide, add and delete nodes, undo / redo,
// save / load the scene as JSON. A second section inspects the active node with the generic reflection widgets (scene::NodeRecord).
//
// The panel owns the scene tables and the edit history. The host (ModelViewerGpu) fills the scene from the loaded glTF model
// (SetOutlinerModel), advances it once per frame (UpdateOutliner) and sends the world matrices to the model viewer.
//
// Interaction is written as plain functions over OutlinerPanel so the headless selftest (SelfTest.cpp) can drive the same code the
// mouse reaches: OutlinerSelect, OutlinerBeginRename / OutlinerCommitRename, OutlinerReparent, OutlinerDeleteSelection, OutlinerUndo.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "App/EngineContext.h"
#include "Core/BasicTypes.h"
#include "Render/ModelAsset.h"
#include "Scene/Scene.h"
#include "Scene/SceneHistory.h"
#include "Ui/Inspector.h"

namespace jobs
{
	struct JobSystem;
}

namespace reflect
{
	struct Registry;
	struct TypeInfo;
} // namespace reflect

namespace editor
{
	constexpr u32 OUTLINER_NAME_CAPACITY = 128;
	constexpr u32 OUTLINER_PATH_CAPACITY = 260;

	// Where a tree row was drawn last frame (screen pixels); the selftest clicks and drags these.
	struct OutlinerRowRect
	{
		scene::NodeHandle m_Node;
		f32 m_MinX = 0.0f;
		f32 m_MinY = 0.0f;
		f32 m_MaxX = 0.0f;
		f32 m_MaxY = 0.0f;
		f32 m_VisibilityX = 0.0f;
		f32 m_VisibilityY = 0.0f;
	};

	// One line of the tree: a scene row at its depth.
	struct OutlinerTreeLine
	{
		u32 m_Row = scene::NO_ROW;
		u32 m_Depth = 0;
		u32 m_OpenStateId = 0; // the ImGuiID the open state is stored under, made from the path of the node
		bool m_IsOpen = false; // it has children and they are listed after it
	};

	constexpr u64 OUTLINER_VERSION_NONE = ~0ull; // matches no version of the scene: not computed yet
	// OutlinerPanel::m_ModelKey of a scene filled from no model yet; no path and not the built-in model's "".
	constexpr const char* OUTLINER_MODEL_KEY_NONE = "\x01";

	// The tree as plain lists, kept between frames: the child links of the scene rows and the lines that are open to
	// view. DrawOutlinerPanel rebuilds what is out of date and draws only the lines in view.
	struct OutlinerTree
	{
		std::vector<u32> m_FirstChild; // per scene row, scene::NO_ROW for none
		std::vector<u32> m_NextSibling; // per scene row
		std::vector<OutlinerTreeLine> m_Lines; // top to bottom
		u32 m_FirstRoot = scene::NO_ROW;
		u64 m_StructureVersion = OUTLINER_VERSION_NONE; // SceneRuntime::m_StructureVersion of the links
		scene::NodeHandle m_Renaming; // the lines were listed while this node was renamed
		bool m_AreLinesOutOfDate = true; // a node was opened or closed
		u32 m_LineBuildCount = 0; // how often the lines were listed (tests)
	};

	struct OutlinerPanel
	{
		// True in the frame the focused Outliner handled an undo or redo key. The workspace reads and clears it, so one key press
		// undoes one document: until a single history orders the scene and graph steps, the focused panel owns the key.
		bool m_IsHistoryKeyConsumed = false;
		scene::SceneTables m_Scene;
		scene::SceneHistory m_History;
		jobs::JobSystem* m_Jobs = nullptr; // propagation job system, owned by the host; null = the serial path
		const reflect::Registry* m_Registry =
			nullptr; // the application's finalized registry (scene file, node inspector); null = none
		const reflect::TypeInfo* m_NodeRecordType = nullptr; // scene::NodeRecord in that registry
		std::vector<ui::InspectorRow> m_NodeRecordRows; // the inspector rows of that type, built once (Ui/Inspector.h)

		scene::NodeHandle m_Active; // the node the inspector section shows (the last one clicked)
		scene::NodeHandle m_Renaming;
		char m_RenameBuffer[OUTLINER_NAME_CAPACITY] = {};
		bool m_ShouldFocusRename = false;
		char m_ScenePath[OUTLINER_PATH_CAPACITY] = "scene.json";
		std::string m_Status;
		std::vector<std::string> m_OwnScenePaths; // the scene files this panel loaded or saved for the model it shows
		bool m_IsSaveConfirmPending = false; // Save would replace another file: the toolbar asks
		// The scene differs from the one last filled, saved or loaded: kept up to date by the editing functions, from
		// the saved step of m_History and from m_HasEditsOutsideHistory. Undo back to the saved step clears it.
		bool m_HasUnsavedEdits = false;
		bool m_HasEditsOutsideHistory = false; // unsaved edits no history step holds: nodes added or deleted
		bool m_IsLoadConfirmPending = false; // Load was pressed over unsaved edits: the toolbar asks
		bool m_IsModelChangeWaiting = false; // another model would drop unsaved edits: the toolbar offers it
		bool m_IsModelChangeAllowed = false; // that offer was taken: the next load may replace the scene
		// What the scene was filled from: "" is the built-in model, otherwise the glTF path.
		std::string m_ModelKey = OUTLINER_MODEL_KEY_NONE;
		// an inspector edit with the button still down: the next change continues the same undo step
		bool m_IsInspectorDragging = false;
		u64 m_TransformVersionSent = 0; // m_Scene.m_Runtime.m_TransformVersion when the viewer last got the matrices
		u32 m_ModelInstanceCount = 0; // ModelAsset::m_Instances.size() of the model the scene links to
		OutlinerTree m_Tree;
		scene::NodeHandle m_ContextNode; // the node whose context menu was open last frame
		u32 m_SelectionCount = 0; // selected rows, as of m_SelectionCountVersion
		u64 m_SelectionCountVersion = OUTLINER_VERSION_NONE; // SceneRuntime::m_Version
		u32 m_DrawnRowCount = 0; // rows the tree drew last frame: the ones in view (tests)
		std::vector<OutlinerRowRect> m_RowRects; // the rows drawn last frame, for the selftest
		f32 m_ToolbarButtonCenters[4][2] = {}; // undo, redo, add and delete
	};

	// Connects the panel to the application's job system and registry (EngineContext) and builds the node inspector rows. The registry may
	// be null (no reflection in this build): the inspector section and the scene file then say so.
	void BindOutliner(OutlinerPanel& panel, const app::EngineContext& engine);

	// Replaces the scene with the nodes of `model` and clears the history and selection. `key` names the model (its path); the call is
	// a no-op when the scene was already filled from the same key, so an edited scene survives the viewer re-reading the same file.
	bool SetOutlinerModel(OutlinerPanel& panel, const render::ModelAsset& model, const std::string& key);

	// The host asks every frame before it loads the model `key`; `isLoadDue` says that it has not tried that key yet.
	// True: load it now. False when no load is due, and while the load would drop unsaved edits: the toolbar then
	// offers "Discard edits and show the model", and one press allows one load.
	bool OutlinerMayTakeModel(OutlinerPanel& panel, std::string_view key, bool isLoadDue);

	// Once per frame: propagates the transforms (job when m_Jobs is set).
	void UpdateOutliner(OutlinerPanel& panel);

	// Editing operations (the mouse and keyboard paths of the panel call these).
	void OutlinerSelect(OutlinerPanel& panel, scene::NodeHandle node, bool isAdditive);
	void OutlinerBeginRename(OutlinerPanel& panel, scene::NodeHandle node);
	bool OutlinerCommitRename(OutlinerPanel& panel
	); // applies m_RenameBuffer through the history; false when nothing changed
	scene::SceneResult OutlinerReparent(OutlinerPanel& panel, scene::NodeHandle node, scene::NodeHandle newParent);
	scene::NodeHandle OutlinerAddNode(OutlinerPanel& panel, scene::NodeHandle parent, const std::string& name);
	void OutlinerDeleteSelection(OutlinerPanel& panel
	); // destroys the selected subtrees; the history is cleared (handles die)
	bool OutlinerUndo(OutlinerPanel& panel);
	bool OutlinerRedo(OutlinerPanel& panel);
	bool OutlinerSave(OutlinerPanel& panel); // m_ScenePath, through reflection, without asking
	// True when a file is at m_ScenePath that this panel neither loaded nor saved: a save would lose its content.
	bool OutlinerWouldReplaceForeignFile(const OutlinerPanel& panel);
	// The Save button: saves at once unless that would replace such a file, else only sets m_IsSaveConfirmPending and
	// returns false.
	bool OutlinerRequestSave(OutlinerPanel& panel);
	bool OutlinerLoad(OutlinerPanel& panel); // replaces the scene and clears the history, without asking
	// The Load button: loads at once when nothing is unsaved, else only sets m_IsLoadConfirmPending and returns false.
	bool OutlinerRequestLoad(OutlinerPanel& panel);

	// The Outliner window (ImGui). The inspector section and save / load read the reflected scene types.
	void DrawOutlinerPanel(OutlinerPanel& panel);
} // namespace editor
