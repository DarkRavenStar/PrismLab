// Source/Editor/OutlinerPanel.h
// "Outliner" dock panel: the editor scene (Source/Scene) as a tree. Select (click, ctrl-click), rename (double click or F2),
// reparent (drag a row onto another row, or onto the empty area to make it a root), show / hide, add and delete nodes, undo / redo,
// save / load the scene as JSON. A second section inspects the active node with the generic reflection widgets (scene::NodeRecord).
//
// The panel owns the scene tables and the edit history. The host (ModelViewerGPU) fills the scene from the loaded glTF model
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
#include "Platform/FileStamp.h"
#include "Render/ModelAsset.h"
#include "Scene/Scene.h"
#include "Scene/SceneHistory.h"
#include "UI/Inspector.h"

struct ImGuiPayload;

namespace jobs
{
	struct JobSystem;
}

namespace reflect
{
	struct Registry;
	struct TypeInfo;
} // namespace reflect

namespace ui
{
	struct WidgetTable;
} // namespace ui

namespace editor
{

	inline constexpr u32 OUTLINER_NAME_CAPACITY = 128;
	inline constexpr u32 OUTLINER_PATH_CAPACITY = 260;
	// Width of the visibility checkbox column at the right of a tree row, in pixels before the UI scale.
	inline constexpr f32 OUTLINER_VISIBILITY_COLUMN_WIDTH = 28.0f;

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
		// the ImGuiID the open state is stored under, made from the path of the node
		u32 m_OpenStateId = 0;
		bool m_IsOpen = false; // it has children and they are listed after it
	};

	// matches no version of the scene: not computed yet
	inline constexpr u64 OUTLINER_VERSION_NONE = ~0ull;
	// OutlinerPanel::m_ModelKey of a scene filled from no model yet; no path and not the built-in model's "".
	inline constexpr const char* OUTLINER_MODEL_KEY_NONE = "\x01";

	// The tree as plain lists, kept between frames: the child links of the scene rows and the lines that are open to
	// view. DrawOutlinerPanel rebuilds what is out of date and draws only the lines in view.
	struct OutlinerTree
	{
		std::vector<u32> m_FirstChild; // per scene row, scene::NO_ROW for none
		std::vector<u32> m_NextSibling; // per scene row
		std::vector<OutlinerTreeLine> m_Lines; // top to bottom
		u32 m_FirstRoot = scene::NO_ROW;
		// SceneRuntime::m_StructureVersion of the links
		u64 m_StructureVersion = OUTLINER_VERSION_NONE;
		bool m_AreLinesOutOfDate = true; // a node was opened or closed
		u32 m_LineBuildCount = 0; // how often the lines were listed (tests)
	};

	// A scene file that is the panel's own, and what it held when the panel last loaded or saved it.
	struct OwnSceneFile
	{
		std::string m_Path; // absolute and normalised
		platform::FileStamp m_Stamp;
	};

	struct OutlinerPanel
	{
		// True in the frame the focused Outliner handled an undo or redo key. The workspace reads and clears it, so one key press
		// undoes one document: until a single history orders the scene and graph steps, the focused panel owns the key.
		bool m_IsHistoryKeyConsumed = false;
		// focused with a selection: Delete is the Outliner's, also with the mouse over the canvas
		bool m_TakesDeleteKey = false;
		scene::SceneTables m_Scene;
		scene::SceneHistory m_History;
		// propagation job system, owned by the host; null = the serial path
		jobs::JobSystem* m_Jobs = nullptr;
		// the application's finalized registry (scene file, node inspector); null = none
		const reflect::Registry* m_Registry = nullptr;
		const reflect::TypeInfo* m_NodeRecordType = nullptr; // scene::NodeRecord in that registry
		// the inspector rows of that type, built once (UI/Inspector.h)
		std::vector<ui::InspectorRow> m_NodeRecordRows;
		// retained inspector scratch so drawing the active node reuses string & edit vector capacities
		scene::NodeRecord m_InspectorRecord;
		ui::FieldEdits m_InspectorEdits;

		scene::NodeHandle m_Active; // the node the inspector section shows (the last one clicked)
		scene::NodeHandle m_Inspected; // the node it showed last frame: a value still being typed belongs to it
		scene::NodeHandle m_Renaming;
		char m_RenameBuffer[OUTLINER_NAME_CAPACITY] = {};
		bool m_ShouldFocusRename = false;
		char m_ScenePath[OUTLINER_PATH_CAPACITY] = "scene.json";
		// Where a relative m_ScenePath starts, UTF-8 and ending in a separator: the host sets the app's preferences folder,
		// since an installed app may not be able to write where it starts. "" = the working directory.
		std::string m_SceneFolder;
		std::string m_Status;
		// the scene files this panel loaded or saved for the model it shows
		std::vector<OwnSceneFile> m_OwnSceneFiles;
		bool m_IsSaveConfirmPending = false; // Save would replace another file: the toolbar asks
		// The scene differs from the one last filled, saved or loaded: kept up to date by the editing functions, from
		// the saved step of m_History. Undo back to the saved step clears it.
		bool m_HasUnsavedEdits = false;
		// Load was pressed over unsaved edits: the toolbar asks
		bool m_IsLoadConfirmPending = false;
		// another model would drop unsaved edits: the toolbar offers it
		bool m_IsModelChangeWaiting = false;
		// that offer was taken: the next load may replace the scene. A later edit or a failed load withdraws it.
		bool m_IsModelChangeAllowed = false;
		// What the scene was filled from: "" is the built-in model, otherwise the glTF path.
		std::string m_ModelKey = OUTLINER_MODEL_KEY_NONE;
		// the scene was loaded from a file after the model was chosen: that choice may not replace it. The host clears it
		// when the choice changes.
		bool m_IsModelChoiceOutdated = false;
		// an inspector edit with the button still down: the next change continues the same undo step
		bool m_IsInspectorDragging = false;
		// m_Scene.m_Runtime.m_TransformVersion when the viewer last got the matrices
		u64 m_TransformVersionSent = 0;
		// ModelAsset::m_Instances.size() of the model the scene links to
		u32 m_ModelInstanceCount = 0;
		u64 m_ModelShapeHash = 0;
		OutlinerTree m_Tree;
		scene::NodeHandle m_ContextNode; // the node whose context menu was open last frame
		u32 m_SelectionCount = 0; // selected rows, as of m_SelectionCountVersion
		u64 m_SelectionCountVersion = OUTLINER_VERSION_NONE; // SceneRuntime::m_Version
		u32 m_DrawnRowCount = 0; // rows the tree drew last frame: the ones in view (tests)
		std::vector<OutlinerRowRect> m_RowRects; // the rows drawn last frame, for the selftest
		f32 m_ToolbarButtonCenters[4][2] = {}; // undo, redo, add and delete
		// not owned; set by the workspace: where the panel records its named controls for the tour pointer (UI/WidgetTable.h)
		ui::WidgetTable* m_Widgets = nullptr;
	};

	// Connects the panel to the application's job system and registry (EngineContext) and builds the node inspector rows. The registry may
	// be null (no reflection in this build): the inspector section and the scene file then say so.
	void BindOutliner(OutlinerPanel& panel, const app::EngineContext& engine);

	// Replaces the scene with the nodes of `model` and clears the history and selection. `key` names the model (its path); the call is
	// a no-op when the scene was already filled from the same key, so an edited scene survives the viewer re-reading the same file.
	bool SetOutlinerModel(OutlinerPanel& panel, const render::ModelAsset& model, const std::string& key);

	// Copies the dragged node out of a SCENE_NODE drag payload. False (and `dragged` untouched) when the payload is missing,
	// has no data or is not exactly one NodeHandle, so a payload of the same type name from elsewhere cannot make the copy
	// read past its data.
	[[nodiscard]] bool ReadDraggedNode(const ImGuiPayload* payload, scene::NodeHandle& dragged);

	// The host asks every frame before it loads the model `key`; `isLoadDue` says that it has not tried that key yet.
	// True: load it now. False when no load is due, when a scene was loaded from a file after the choice, and while the
	// load would drop unsaved edits (also ones undone while it waited, which can still be redone): the toolbar then offers
	// "Discard edits and show the model", and one press allows one load.
	bool OutlinerMayTakeModel(OutlinerPanel& panel, std::string_view key, bool isLoadDue);

	// After the GPU lost the model on screen: true when the scene's own model must be loaded again because its edits keep
	// `chosenKey`, the model the viewer asks for, waiting.
	[[nodiscard]] bool OutlinerNeedsItsModel(const OutlinerPanel& panel, std::string_view chosenKey);

	// Once per frame: propagates the transforms (job when m_Jobs is set).
	void UpdateOutliner(OutlinerPanel& panel);

	// Editing operations (the mouse and keyboard paths of the panel call these).
	// Non-additive selection replaces the selection; additive selection toggles the node. Dead handles are ignored.
	void OutlinerSelect(OutlinerPanel& panel, scene::NodeHandle node, bool isAdditive);

	void OutlinerBeginRename(OutlinerPanel& panel, scene::NodeHandle node);

	// applies m_RenameBuffer through the history; false when nothing changed
	bool OutlinerCommitRename(OutlinerPanel& panel);

	scene::SceneResult OutlinerReparent(OutlinerPanel& panel, scene::NodeHandle node, scene::NodeHandle newParent);

	// A successful addition is one undo step and selects the new node; failure returns a handle with generation 0.
	scene::NodeHandle OutlinerAddNode(OutlinerPanel& panel, scene::NodeHandle parent, const std::string& name);

	// destroys the selected subtrees as one undo step
	void OutlinerDeleteSelection(OutlinerPanel& panel);

	bool OutlinerUndo(OutlinerPanel& panel);

	bool OutlinerRedo(OutlinerPanel& panel);

	// The file that Save writes and Load reads: m_ScenePath, a relative one inside m_SceneFolder. An absolute path, a
	// content:// URI and "" stay as typed.
	std::string OutlinerSceneFile(const OutlinerPanel& panel);

	bool OutlinerSave(OutlinerPanel& panel); // OutlinerSceneFile, through reflection, without asking

	// True when the file at OutlinerSceneFile holds something this panel neither loaded nor saved, such as a change another
	// program made to it since: a save would lose that. Reads the file.
	bool OutlinerWouldReplaceForeignFile(const OutlinerPanel& panel);

	// The Save button: saves at once unless that would replace such a file, else only sets m_IsSaveConfirmPending and
	// returns false.
	bool OutlinerRequestSave(OutlinerPanel& panel);

	// replaces the scene and clears the history, without asking
	bool OutlinerLoad(OutlinerPanel& panel);

	// Replaces the scene with the one in the autosave file at `path`, as unsaved edits, and clears the history. The scene
	// file that Save writes stays the one it was. False, with the reason in m_Status, when the file does not open: the
	// scene stays.
	bool OutlinerRecover(OutlinerPanel& panel, const char* path, bool* isMigrated = nullptr);

	// The Load button: loads at once when nothing is unsaved, else only sets m_IsLoadConfirmPending and returns false.
	bool OutlinerRequestLoad(OutlinerPanel& panel);

	// The Outliner window (ImGui). The inspector section and save / load read the reflected scene types.
	void DrawOutlinerPanel(OutlinerPanel& panel);
} // namespace editor
