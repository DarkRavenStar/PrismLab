// Source/Editor/Tour.h
// Guided tours: a tour is a JSON file of steps (reflected TourFile, read by Source/Reflect), played on a fresh document.
// Each step has a text, an optional command that edits the document (add a node, connect, set a typed value, undo, ...), an
// optional highlight (a panel or a node the overlay outlines and brings to the front) and an optional panel setup (a panel
// opened in a given mode, the same names as --app.open-panel). Next applies the step's command as an ordinary undoable
// edit; Back returns to the state the step started from (a jump in the undo tree), so a tour is undo and redo with
// captions, and whatever the user does between steps stays in the history as a branch.
// Plain structs (the file, the run) and free functions over IDocument; no tour object, no virtuals.
// The overlay that draws the text and the highlight is in Workspace.cpp; this file needs no window, so the tests run it.
//
// USAGE:
//   editor::TourFile file;
//   editor::ReadTourFile(registry, "Tours/node_editor_basics.tour.json", file, &error);
//   editor::TourRun run;
//   if (editor::StartTour(run, file, document->IsModified()) == editor::TourStatus::NEEDS_SAVE_DECISION) { ask; }
//   editor::BeginTour(run, *freshDocument);        // after the caller made a fresh document of file.m_Scene
//   editor::TourNext(run, *freshDocument);  editor::TourBack(run, *freshDocument);
// Who calls it: Workspace.cpp (Help > Tours menu, the overlay), main.cpp (--app.tour-path), the tests.
// Panel setups are view state, not document edits: they are applied when a step is shown (by Next or Back) and are not undone.
// Writing a tour: Docs/WRITING_TOURS.md.

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"

namespace reflect
{
	struct Registry;
} // namespace reflect

namespace editor
{
	class IDocument;

	inline constexpr u32 TOUR_FILE_VERSION = 1;
	inline constexpr const char* TOUR_FILE_EXTENSION = ".tour.json";
	inline constexpr u32 NO_TOUR_INDEX = 0xffffffffu;

	// What a step does to the document when Next reaches it. Node numbers count the nodes the tour added, from 0.
	META_ENUM()
	enum class TourCommand : u8
	{
		NONE, // text only
		ADD_NODE, // m_NodeType at m_Position
		CONNECT, // output m_Output of node m_Node to input m_Input of node m_ToNode
		SET_VALUE, // input m_Input of node m_Node to a value of type m_ValueType (m_Value or m_Vector)
		MOVE_NODE, // node m_Node by m_Position
		SET_ACTIVE, // make node m_Node the active node (its settings show in the Inspector)
		UNDO, // one undo step
		REDO, // one redo step (down the branch undone last)
		JUMP_TO_STEP, // back to the state right after tour step m_TourStep (another branch of the undo tree)
	};

	// The type of the value SET_VALUE writes; it must be the type of the input.
	META_ENUM()
	enum class TourValueType : u8
	{
		FLOAT, // m_Value
		INT, // m_Value, a whole number
		BOOL, // m_Value, 0 or 1
		VECTOR2, // m_Vector[0], m_Vector[1]; one undo step per component
		VECTOR3, // m_Vector[0..2]; one undo step per component
		COLOR3, // m_Vector as r, g, b (alpha kept); one undo step
	};

	// A panel a step can highlight (m_Highlight) and bring to the front: its name in a tour and its dock window's title.
	struct TourPanelTarget
	{
		const char* m_Name;
		const char* m_WindowName;
		// brought to the front when the step is shown (a docked tab may be hidden behind another)
		bool m_IsFocused;
	};

	inline constexpr TourPanelTarget TOUR_PANEL_TARGETS[] =
	{
		{
			.m_Name = "library",
			.m_WindowName = "Library",
			.m_IsFocused = true,
		},
		{
			.m_Name = "inspector",
			.m_WindowName = "Inspector",
			.m_IsFocused = true,
		},
		{
			.m_Name = "history",
			.m_WindowName = "History",
			.m_IsFocused = true,
		},
		{
			.m_Name = "canvas",
			.m_WindowName = "Graph",
			.m_IsFocused = false,
		},
		{
			.m_Name = "viewport",
			.m_WindowName = "Viewport",
			.m_IsFocused = true,
		},
		{
			.m_Name = "log",
			.m_WindowName = "Log",
			.m_IsFocused = true,
		},
		{
			.m_Name = "outliner",
			.m_WindowName = "Outliner",
			.m_IsFocused = true,
		},
		{
			.m_Name = "model_viewer",
			.m_WindowName = "Model Viewer",
			.m_IsFocused = true,
		},
		{
			.m_Name = "frame_graph",
			.m_WindowName = "Frame Graph",
			.m_IsFocused = true,
		},
		{
			.m_Name = "stress",
			.m_WindowName = "Renderer Stress",
			.m_IsFocused = true,
		},
		{
			.m_Name = "menu",
			.m_WindowName = "##MainMenuBar",
			.m_IsFocused = false,
		}, // the main menu bar's ImGui window
	};

	// The panel setups a step can ask for (TourStep::m_OpenPanel), the same as --app.open-panel: "framegraph", "history",
	// "model-viewer" (the model's own materials), "model-viewer-graph" (the open material graph on the model), "stress"
	// (the top-down map), "stress-3d" (the renderer's picture in the panel), "stress-viewport" (and in the Viewport).
	inline constexpr const char* TOUR_PANEL_SETUPS[] =
	{
		"framegraph",
		"history",
		"model-viewer",
		"model-viewer-graph",
		"stress",
		"stress-3d",
		"stress-viewport",
	};

	// The tours of Help > Tours: the file name without TOUR_FILE_EXTENSION, in the tour folder, and the menu text.
	struct BundledTour
	{
		const char* m_FileStem;
		const char* m_MenuName;
	};

	inline constexpr BundledTour BUNDLED_TOURS[] =
	{
		{ .m_FileStem = "node_editor_basics", .m_MenuName = "Node editor basics" },
		{ .m_FileStem = "brushed_copper_pbr", .m_MenuName = "Brushed copper PBR material" },
		{ .m_FileStem = "clearcoat_carpaint_pbr",
			.m_MenuName = "Clearcoat car paint PBR material" },
		{ .m_FileStem = "emissive_energy_core_pbr",
			.m_MenuName = "Emissive energy core PBR material" },
		{ .m_FileStem = "matte_ceramic_pbr", .m_MenuName = "Matte ceramic PBR material" },
		{ .m_FileStem = "procedural_anodized_metal_pbr",
			.m_MenuName = "Procedural anodized metal PBR material" },
		{ .m_FileStem = "model_viewer_and_outliner",
			.m_MenuName = "Model Viewer, Outliner and lights" },
		{ .m_FileStem = "stress_and_frame_graph", .m_MenuName = "Renderer stress and Frame Graph" },
		{ .m_FileStem = "complete_feature_showcase", .m_MenuName = "Complete Feature Showcase" },
		{ .m_FileStem = "all_features", .m_MenuName = "Editor graph features" },
	};

	META_STRUCT(tour)

	struct TourStep
	{
		std::string m_Title;
		std::string m_Text;
		TourCommand m_Command = TourCommand::NONE;
		std::string m_NodeType; // ADD_NODE: catalogue name, e.g. "Principled BSDF"
		f32 m_Position[2] = { 0.0f, 0.0f }; // ADD_NODE: canvas position; MOVE_NODE: offset
		i32 m_Node = -1; // tour node number
		std::string m_Output; // CONNECT: output socket name of m_Node
		i32 m_ToNode = -1; // CONNECT: tour node number of the input side
		std::string m_Input; // CONNECT, SET_VALUE: input socket name
		TourValueType m_ValueType = TourValueType::FLOAT; // SET_VALUE
		f32 m_Value = 0.0f; // SET_VALUE of a FLOAT, INT or BOOL
		f32 m_Vector[3] = { 0.0f, 0.0f, 0.0f }; // SET_VALUE of a VECTOR2, VECTOR3 or COLOR3
		i32 m_TourStep = -1; // JUMP_TO_STEP: index of the tour step whose result to return to
		// What the overlay outlines: a TOUR_PANEL_TARGETS name or "node:N" (tour node number); empty = nothing.
		std::string m_Highlight;
		// A TOUR_PANEL_SETUPS name, applied when the step is shown; empty = none.
		std::string m_OpenPanel;
	};

	META_STRUCT(tour)

	struct TourFile
	{
		u32 m_Version = TOUR_FILE_VERSION;
		std::string m_Name;
		std::string m_Description;
		std::string m_Scene = "empty"; // demo scene the fresh document is made from (MakeScene)
		std::vector<TourStep> m_Steps;
	};

	enum class TourStatus : u8
	{
		IDLE, // no tour
		NEEDS_SAVE_DECISION, // the open document has unsaved changes: the caller asks save / discard / cancel first
		READY, // the caller makes a fresh document of m_File.m_Scene and calls BeginTour
		RUNNING,
		FINISHED, // Next applied the last step
	};

	// The state of one tour being played. Plain data: the overlay reads it, the tests check it.
	struct TourRun
	{
		TourFile m_File;
		TourStatus m_Status = TourStatus::IDLE;
		// the step whose text is on screen (applied); NO_TOUR_INDEX = the introduction
		u32 m_ShownStep = NO_TOUR_INDEX;
		// Undo-tree states are held by id (undo::UndoStep::m_Id): pruning renumbers the steps.
		std::vector<u32> m_StateBefore; // per tour step: the id of the state before Next applied it
		// per tour step: the id of the state after it (NO_TOUR_INDEX until applied)
		std::vector<u32> m_StateAfter;
		// Per tour node: the key of the node the tour added (ui::NodeRow::m_Key), 0 until added. View indices are not
		// kept: they move or name another node after an undo or a delete (TourNodeViewIndex looks the node up).
		std::vector<u32> m_NodeKeys;
		u32 m_ExpectedState = 0; // the id of the undo-tree state the tour left the document in
		std::string m_Error; // why the last Next failed (unknown node type, socket name, ...)
		// While the save question is asked over a run that was playing: the tour asked for, and the state to go back to on
		// cancel (IDLE: no run was playing).
		TourFile m_PendingFile;
		TourStatus m_InterruptedStatus = TourStatus::IDLE;
	};

	// Reads and checks a tour file (version, command arguments). False with `error` set when it cannot be used.
	bool ReadTourText(const reflect::Registry& registry, std::string_view text, TourFile& file, std::string* error);

	// False on read or validation failure; error may be null.
	bool ReadTourFile(const reflect::Registry& registry, const char* path, TourFile& file, std::string* error);

	// Returns an empty string when TourFile reflection is unavailable.
	std::string WriteTourText(const reflect::Registry& registry, const TourFile& file);

	// First call of a tour: NEEDS_SAVE_DECISION when `isDocumentModified`, else READY. The run holds a copy of `file`.
	// A run that is playing is replaced only when the new tour is READY: until then it is kept.
	TourStatus StartTour(TourRun& run, const TourFile& file, bool isDocumentModified);

	// The save question answered: true (saved or discarded) makes the new tour READY. False (cancel) drops it and goes
	// back to the run that was playing, or to IDLE when there was none.
	TourStatus AnswerSaveDecision(TourRun& run, bool shouldStart);

	// The caller made a fresh document for the tour: the run starts on its current state, showing the introduction.
	void BeginTour(TourRun& run, IDocument& document);

	// Applies the next step's command and shows its text. False (with m_Error) when the command could not be applied; the
	// document is then as before. FINISHED after the last step.
	bool TourNext(TourRun& run, IDocument& document);

	// Returns to the state the shown step started from and shows the previous step. False at the introduction.
	bool TourBack(TourRun& run, IDocument& document);

	// The user edited the document between steps: its state is not the one the tour left. Next would apply the step to a
	// document the step does not expect, so the overlay offers ReturnToTour first (the user's edits stay as a branch).
	bool IsTourOffPath(const TourRun& run, const IDocument& document);

	// False with run.m_Error set if the expected history state is gone or the jump fails.
	bool ReturnToTour(TourRun& run, IDocument& document);

	void StopTour(TourRun& run);

	// Index in the document view of tour node `node`; NO_TOUR_INDEX when the document does not hold it (not added yet,
	// undone, deleted).
	u32 TourNodeViewIndex(const TourRun& run, const IDocument& document, i32 node);

	// The step on screen, or null at the introduction.
	const TourStep* ShownTourStep(const TourRun& run);

	// The panel target called `name`, or null.
	const TourPanelTarget* FindTourPanelTarget(std::string_view name);

	// True for a name in TOUR_PANEL_SETUPS.
	bool IsTourPanelSetup(std::string_view name);
} // namespace editor
