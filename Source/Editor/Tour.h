// Source/Editor/Tour.h
// Guided tours: a tour is a JSON file of steps (reflected TourFile, read by Source/Reflect), played on a fresh document.
//
// Each step has:
//   - A text.
//   - An optional command that edits the document (add a node, connect, set a typed value, undo, ...).
//   - An optional highlight (a panel or a node the overlay outlines and brings to the front).
//   - An optional panel setup (a panel opened in a given mode, the same names as --app.open-panel).
//
// Next and Back:
//   - Next applies the step's command as an ordinary undoable edit.
//   - Back returns to the state the step started from (a jump in the undo tree).
//   - What the user does between steps stays in the history as a branch.
//
// Code:
//   - Plain structs (the file, the run) and free functions over IDocument.
//   - The overlay that draws the text and the highlight is in TourOverlay.cpp.
//   - This file needs no window, so the tests run it.
//
// Pointer commands (MOVE_POINTER .. RUN_COMMAND):
//   - They change nothing when Next applies them.
//   - While their step is shown, the tour's virtual pointer moves to a named widget (WidgetTable.h).
//   - That pointer is TourPointer, in TourPointer.cpp.
//   - It feeds Dear ImGui the clicks, drags and keys a user would make.
//
// Input safety:
//   - The tour's virtual pointer feeds the editor's own ImGui input queue, never the operating system's.
//
// USAGE:
//   editor::TourFile file;
//   editor::ReadTourFile(registry, "Tours/NodeEditorBasics.tour.json", file, &error);
//   editor::TourRun run;
//
//   if (editor::StartTour(run, file, document->IsModified()) == editor::TourStatus::NEEDS_SAVE_DECISION) { ask; }
//   editor::BeginTour(run, *freshDocument);        // after the caller made a fresh document of file.m_Scene
//   editor::TourNext(run, *freshDocument);  editor::TourBack(run, *freshDocument);
//
// Who calls it:
//   - WorkspaceMenus.cpp (Help > Tours menu) and TourOverlay.cpp (the overlay).
//   - EditorHostFrameLoop.cpp (--app.tour-path) and the tests.
//
// Panel setups are view state, not document edits.
// They are applied when a step is shown (by Next or Back) and are not undone.
//
// Writing a tour: Docs/WRITING_TOURS.md.

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"
#include "UI/CanvasMath.h"

struct ImGuiIO;

namespace reflect
{
	struct Registry;
} // namespace reflect

namespace editor
{
	class IDocument;
	struct Workspace;

	// 2: the pointer commands and their fields
	inline constexpr u32 TOUR_FILE_VERSION = 2;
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
		// The pointer commands: played by the virtual pointer while the step is shown, on the widget named m_Target (a target
		// path "A > B > C" clicks A and B first: menus and submenus).
		MOVE_POINTER, // glide to m_Target
		CLICK, // glide to m_Target and click m_Button (with m_Modifiers held)
		DOUBLE_CLICK, // glide to m_Target and click twice
		DRAG, // glide to m_Target, hold m_Button, glide to m_DragTarget (or by m_DragOffset), release
		TYPE_TEXT, // click m_Target when one is named, then type m_TypedText into the field that has the keyboard
		PRESS_KEY, // click m_Target when one is named, then press m_Key (with m_Modifiers held) for m_HoldFrames
		WHEEL, // glide to m_Target and turn the wheel by m_Wheel notches (a touchpad pinch reaches ImGui the same way)
		RUN_COMMAND, // the command palette: Ctrl+P, type m_TypedText (a command name), Enter
	};

	// The mouse button a pointer command presses.
	META_ENUM()
	enum class TourMouseButton : u8
	{
		LEFT,
		RIGHT,
		MIDDLE,
	};

	// The modifier keys of TourStep::m_Modifiers ("Ctrl", "Shift", "Alt", joined by '+'), as bits.
	inline constexpr u32 TOUR_MODIFIER_CTRL = 1u << 0;
	inline constexpr u32 TOUR_MODIFIER_SHIFT = 1u << 1;
	inline constexpr u32 TOUR_MODIFIER_ALT = 1u << 2;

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
		{ .m_FileStem = "NodeEditorBasics", .m_MenuName = "Node editor basics" },
		{ .m_FileStem = "BrushedCopperPBR", .m_MenuName = "Brushed copper PBR material" },
		{
			.m_FileStem = "GlossyCarPaintPBR",
			.m_MenuName = "Glossy car paint PBR material",
		},
		{
			.m_FileStem = "EmissiveEnergyCorePBR",
			.m_MenuName = "Emissive energy core PBR material",
		},
		{ .m_FileStem = "MatteCeramicPBR", .m_MenuName = "Matte ceramic PBR material" },
		{
			.m_FileStem = "ProceduralAnodizedMetalPBR",
			.m_MenuName = "Procedural anodized metal PBR material",
		},
		{
			.m_FileStem = "ModelViewerAndOutliner",
			.m_MenuName = "Model Viewer, Outliner and lights",
		},
		{ .m_FileStem = "StressAndFrameGraph", .m_MenuName = "Renderer stress and Frame Graph" },
		{ .m_FileStem = "CompleteFeatureShowcase", .m_MenuName = "Complete Feature Showcase" },
		{ .m_FileStem = "AllFeatures", .m_MenuName = "Editor graph features" },
	};

	META_STRUCT(tour)

	struct TourStep
	{
		std::string m_Title{};
		std::string m_Text{};
		TourCommand m_Command = TourCommand::NONE;
		std::string m_NodeType{}; // ADD_NODE: catalogue name, e.g. "Principled BSDF"
		f32 m_Position[2] = { 0.0f, 0.0f }; // ADD_NODE: canvas position; MOVE_NODE: offset
		i32 m_Node = -1; // tour node number
		std::string m_Output{}; // CONNECT: output socket name of m_Node
		i32 m_ToNode = -1; // CONNECT: tour node number of the input side
		std::string m_Input{}; // CONNECT, SET_VALUE: input socket name
		TourValueType m_ValueType = TourValueType::FLOAT; // SET_VALUE
		f32 m_Value = 0.0f; // SET_VALUE of a FLOAT, INT or BOOL
		f32 m_Vector[3] = { 0.0f, 0.0f, 0.0f }; // SET_VALUE of a VECTOR2, VECTOR3 or COLOR3
		i32 m_TourStep = -1; // JUMP_TO_STEP: index of the tour step whose result to return to
		// What the overlay outlines: a TOUR_PANEL_TARGETS name or "node:N" (tour node number); empty = nothing.
		std::string m_Highlight{};
		// A TOUR_PANEL_SETUPS name, applied when the step is shown; empty = none.
		std::string m_OpenPanel{};
		// Pointer commands: the widget the pointer goes to. Optional for TYPE_TEXT and PRESS_KEY.
		//
		// Its name in the widget table, for example:
		//   - "ModelViewerPanel/SliderFloat/Exposure"
		//   - "Workspace/BeginMenu/View"
		//   - "OutlinerPanel/TreeNodeEx/(dynamic)"
		//
		// Or a generic target:
		//   - "node:N", "socket:N:name", "value:N:name", "frame:N", "canvas:centre"
		//   - "panel:<TOUR_PANEL_TARGETS name>", "window:<window title>", "close:<window title>"
		std::string m_Target{};
		std::string m_DragTarget{}; // DRAG: the widget the drag ends on; empty = m_DragOffset from the start
		// DRAG without m_DragTarget: how far the pointer moves while the button is held, in pixels at UI scale 1
		f32 m_DragOffset[2] = { 0.0f, 0.0f };
		std::string m_TypedText{}; // TYPE_TEXT: UTF-8 text, one character per few frames
		// PRESS_KEY: the key pressed. CLICK, DOUBLE_CLICK, DRAG, WHEEL: a key held down during the action ("Space" for
		// Space+drag); empty = none.
		std::string m_Key{};
		std::string m_Modifiers{}; // held during the action: "Ctrl", "Shift", "Alt" or joined: "Ctrl+Shift"
		TourMouseButton m_Button = TourMouseButton::LEFT; // CLICK, DOUBLE_CLICK, DRAG
		u32 m_HoldFrames = 0; // CLICK, PRESS_KEY: frames the button or key stays down; DRAG: held at its end (0 = one frame)
		f32 m_Wheel[2] = { 0.0f, 0.0f }; // WHEEL: notches across and up (positive is up, like ImGuiIO::AddMouseWheelEvent)
		// pointer commands: frames the pointer stands still after the command, before the step counts as played
		u32 m_Pause = 0;
		// Pointer commands: a widget that should be on screen after the command; when it is not, a line goes to the Log
		// and the tour goes on. Empty = no check.
		std::string m_Expect{};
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
		// Counts the times a step was shown (Next or Back): the virtual pointer starts a step's pointer command when it
		// changes, so going back and forward again plays a command that edited nothing (it opened a menu, say) again. The edits
		// of one that did are in m_StateAfter (AcceptTourPointerEdits), and it does not make them twice.
		u32 m_ShowSerial = 0;
	};

	// One input action of the virtual pointer; a pointer command becomes a short list of them (TourPointer.cpp).
	enum class TourPointerOp : u8
	{
		FIND, // wait until widget m_Segment of the target path is drawn on screen (a menu opening, a scroll, a panel)
		GLIDE, // move to widget m_Segment of the target path, eased, at TOUR_POINTER_SPEED
		GLIDE_DRAG, // move to the drag's end (m_DragTarget, or the start plus m_DragOffset)
		KEYS_DOWN, // press m_Modifiers and m_Key
		KEYS_UP, // release them
		BUTTON_DOWN, // press m_Button
		BUTTON_UP, // release it; a click ring starts here
		WHEEL, // turn the wheel by the step's m_Wheel notches
		TYPE, // type m_Text, a character every few frames
		WAIT, // stand still for m_Frames frames
		EXPECT, // log a line when the step's m_Expect widget is not on screen
	};

	struct TourPointerAction
	{
		TourPointerOp m_Op = TourPointerOp::WAIT;
		u8 m_Segment = 0; // FIND, GLIDE: which widget of the target path
		i8 m_Button = 0; // BUTTON_DOWN, BUTTON_UP: ImGuiMouseButton
		u32 m_Modifiers = 0; // KEYS_DOWN: TOUR_MODIFIER_* bits
		i32 m_Key = 0; // KEYS_DOWN: ImGuiKey; 0 = modifiers only
		u32 m_Frames = 0; // WAIT
		const char* m_Text = nullptr; // TYPE: UTF-8, owned by the tour step
	};

	// Actions one pointer step can hold: a target path of TOUR_TARGET_PATH_CAPACITY widgets and the command's own.
	inline constexpr u32 TOUR_POINTER_ACTION_CAPACITY = 48;
	// Widgets of one target path ("Workspace/BeginMenu/File > Workspace/BeginMenu/Open recent > ...").
	inline constexpr u32 TOUR_TARGET_PATH_CAPACITY = 6;
	// Separates the widgets of a target path: each but the last is clicked in turn, then the command acts on the last.
	inline constexpr std::string_view TOUR_TARGET_PATH_SEPARATOR = " > ";

	// The tour's virtual pointer: plain state advanced once per frame by TourPointerBeforeFrame, before ImGui::NewFrame.
	// Positions are screen pixels. Whatever it holds (a button, keys) is released when the shown step changes (Next, Back, a
	// jump) or the tour ends.
	struct TourPointer
	{
		u32 m_ShowSerial = 0; // TourRun::m_ShowSerial of the step being played
		u32 m_Step = NO_TOUR_INDEX; // the tour step being played
		TourPointerAction m_Actions[TOUR_POINTER_ACTION_CAPACITY];
		u32 m_ActionCount = 0;
		u32 m_ActionIndex = 0; // the action being played; m_ActionCount = the step has played (or failed)
		u32 m_ActionFrame = 0; // frames spent in the action
		u32 m_GlideFrameCount = 0; // frames of the current glide
		ui::Vec2 m_From; // start of the current glide
		ui::Vec2 m_Position; // where the pointer is
		ui::Vec2 m_DragStart; // where the button went down, for m_DragOffset
		bool m_HasPosition = false; // false until the first glide: nothing is drawn
		i32 m_HeldButton = -1; // the ImGuiMouseButton held down; -1 = none
		u32 m_HeldModifiers = 0; // TOUR_MODIFIER_* bits held down
		i32 m_HeldKey = 0; // the ImGuiKey held down; 0 = none
		u32 m_TypedBytes = 0; // bytes of the TYPE text typed so far
		u32 m_FlashFrames = 0; // frames left of the ring drawn where the last click landed
		ui::Vec2 m_FlashPosition;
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

	// The tour node number N of the highlight target "node:N"; -1 for every other target.
	i32 HighlightedTourNode(const std::string& highlight);

	// Fills `nodes` with the document view indices of the nodes the step on screen is about: the one it adds or names, the
	// input side of its link and the one it outlines. A node may be there twice; one the document does not hold is left out.
	void FindShownStepNodes(const TourRun& run, const IDocument& document, std::vector<u32>& nodes);

	// The panel target called `name`, or null.
	const TourPanelTarget* FindTourPanelTarget(std::string_view name);

	// True for a name in TOUR_PANEL_SETUPS.
	bool IsTourPanelSetup(std::string_view name);

	// True for the pointer commands (MOVE_POINTER .. RUN_COMMAND).
	bool IsTourPointerCommand(TourCommand command);

	// The pointer command of the shown step played to its end: the edits it made to the document are the tour's own, so
	// the overlay does not offer to return to the tour, and the state after the step holds them.
	void AcceptTourPointerEdits(TourRun& run, const IDocument& document);

	// True when the shown step's pointer command has edited the document: its edits come back with the step's state.
	bool HasTourPointerEdited(const TourRun& run);

	// TourPointer.cpp. Advances the pointer of `workspace` by one frame and queues its input on `io`. Call after the
	// platform backend's NewFrame (which may queue the real mouse) and before ImGui::NewFrame. Touches nothing while no
	// tour plays and the pointer holds nothing.
	void TourPointerBeforeFrame(Workspace& workspace, ImGuiIO& io);

	// Draws the arrow and the click ring on the foreground draw list; nothing before the first glide.
	void DrawTourPointer(const TourPointer& pointer);

	// True while the shown step has no pointer command, or its command has played (or failed).
	bool IsTourPointerIdle(const TourPointer& pointer, const TourRun& run);

	// True for a Dear ImGui key name ("F1", "Enter", "Escape", "Space", "A", ...).
	bool IsTourKeyName(std::string_view name);

	// The TOUR_MODIFIER_* bits of "Ctrl", "Shift", "Alt" joined by '+'; false for another word. Empty is 0.
	[[nodiscard]] bool ParseTourModifiers(std::string_view text, u32& modifiers);
} // namespace editor
