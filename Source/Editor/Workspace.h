// Source/Editor/Workspace.h
// The PrismLab editor workspace: docking layout (Library left, Graph centre, Inspector right, Preview and Log bottom),
// menu and status bars, add-node search popup, command palette, canvas event handling against an IDocument.

#pragma once

#include <cstddef>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "App/EngineContext.h"
#include "Core/BasicTypes.h"
#include "Editor/Document.h"
#include "Editor/FileHandling.h"
#include "Editor/FrameGraphPanel.h"
#include "Editor/ModelViewerPanel.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/OutlinerPanel.h"
#include "Editor/PerformancePanel.h"
#include "Editor/SceneRecovery.h"
#include "Editor/Shortcuts.h"
#include "Editor/StressPanel.h"
#include "Editor/Tour.h"
#include "Editor/ViewportSlot.h"
#include "Platform/ConsoleWindow.h"
#include "Platform/FileStamp.h"
#include "UI/Canvas.h"
#include "UI/FingerScroll.h"
#include "UI/Inspector.h"
#include "UI/WidgetTable.h"
#include "Undo/HistoryRows.h"

namespace editor
{
	enum class LogLevel : u8
	{
		INFO,
		OK,
		WARN,
		ERR,
	};

	struct LogLine
	{
		LogLevel m_Level = LogLevel::INFO;
		std::string m_Text;
	};

	// Lines the log keeps; the oldest line is overwritten by the next one.
	constexpr std::size_t LOG_CAPACITY = 400;

	// Fixed-capacity ring of log lines, oldest first: push_back is O(1) with no element shifting once full.
	// Read-only access by position, back() and range-for, like a vector.
	class LogRing
	{
	public:
		class const_iterator
		{
		public:
			using iterator_category = std::forward_iterator_tag;
			using value_type = LogLine;
			using difference_type = std::ptrdiff_t;
			using pointer = const LogLine*;
			using reference = const LogLine&;

			const_iterator() = default;

			const_iterator(const LogRing* ring, std::size_t position)
				: m_Ring(ring)
				, m_Position(position)
			{
			}

			reference operator*() const
			{
				return (*m_Ring)[m_Position];
			}

			pointer operator->() const
			{
				return &(*m_Ring)[m_Position];
			}

			const_iterator& operator++()
			{
				++m_Position;

				return *this;
			}

			const_iterator operator++(int)
			{
				const_iterator before = *this;
				++m_Position;

				return before;
			}

			bool operator==(const const_iterator& other) const
			{
				return m_Position == other.m_Position;
			}

		private:
			const LogRing* m_Ring = nullptr;
			std::size_t m_Position = 0;
		};

		std::size_t size() const
		{
			return m_Lines.size();
		}

		bool empty() const
		{
			return m_Lines.empty();
		}

		// Index must be less than size(); entries are ordered oldest first.
		const LogLine& operator[](std::size_t index) const
		{
			return m_Lines[(m_Oldest + index) % LOG_CAPACITY];
		}

		// The ring must not be empty.
		const LogLine& back() const
		{
			return (*this)[m_Lines.size() - 1];
		}

		const_iterator begin() const
		{
			return { this, 0 };
		}

		const_iterator end() const
		{
			return { this, m_Lines.size() };
		}

		void push_back(LogLine line)
		{
			if (m_Lines.size() < LOG_CAPACITY)
			{
				m_Lines.push_back(std::move(line));

				return;
			}

			m_Lines[m_Oldest] = std::move(line);
			m_Oldest = (m_Oldest + 1) % LOG_CAPACITY;
		}

		void clear()
		{
			m_Lines.clear();
			m_Oldest = 0;
		}

	private:
		std::vector<LogLine> m_Lines; // grows to LOG_CAPACITY, then is overwritten in place
		// index in m_Lines of the oldest line (always 0 until the ring is full)
		std::size_t m_Oldest = 0;
	};

	// Start-up choices from the command line (screenshots and checks drive the editor without input).
	struct WorkspaceOptions
	{
		// falls back to "material" when the build has no material catalogue
		const char* m_Scene = "pbr";
		// panels and popups to open on the first frames, comma separated (the names are listed in AppOptions.h)
		const char* m_OpenPanel = "";
		const char* m_SelectNodes = ""; // comma separated node indices to select on the first frame
		// frame the view at this zoom (around m_FocusNode, or the middle of the graph)
		bool m_HasZoom = false;
		f32 m_Zoom = 1.0f;
		i32 m_FocusNode = -1;
		// rebuild the default dock layout even if imgui.ini has one
		bool m_ShouldResetLayout = false;
		// folder of the bundled tours (<exe folder>/Tours/), for Help > Tours
		const char* m_TourFolder = "";
		// folder of the bundled MaterialX examples (<exe folder>/Examples/), for File > Bundled Examples
		const char* m_ExampleFolder = "Examples/";
		const char* m_TourPath = ""; // start this tour on the first frames (screenshots, demos)
		i32 m_TourStepCount = 0; // with m_TourPath: press Next this many times at start
		// import this MaterialX file on the first frame (screenshots, recordings)
		const char* m_ImportPath = "";
		// open this editor document on the first frame
		const char* m_DocumentPath = "";
		// The command line drives the run: nothing asks, so nothing waits for an answer.
		bool m_IsScripted = false;
		// No window: nobody could answer a file dialog, so a File menu request is dropped.
		bool m_IsWithoutWindow = false;
		// --tour-play: the tour takes its next step by itself; cleared once the user takes the window over
		bool m_IsTourAutoPlayed = false;
		// --perf-hud: the Performance HUD from the first frame
		bool m_ShouldShowPerformanceHUD = false;
		// A small screen: a graph opens with all its nodes in view, however small.
		bool m_ShouldShowWholeGraph = false;
	};

	// What the File menu asked the window host to do (it opens the file dialog and clears the request).
	enum class FileRequest : u8
	{
		NONE,
		IMPORT_MATERIALX,
		EXPORT_MATERIALX,
		OPEN_DOCUMENT,
		SAVE_DOCUMENT,
	};

	// A request that throws the open document away (a quit also the Outliner scene). With unsaved changes it waits for
	// an answer (popup).
	enum class DiscardAction : u8
	{
		NONE,
		QUIT,
		NEW_SCENE,
		OPEN_DOCUMENT,
		OPEN_RECENT_DOCUMENT,
		IMPORT_MATERIALX, // asks for the file next
		IMPORT_MATERIALX_FILE, // the target is the file
	};

	enum class DiscardAnswer : u8
	{
		SAVE,
		DISCARD,
		CANCEL,
	};

	// What to do with a Save over a file that another program changed (popup).
	enum class OverwriteAnswer : u8
	{
		OVERWRITE,
		SAVE_AS,
		CANCEL,
	};

	// A reset button the Inspector drew. The "Reset all inputs" button has no socket.
	struct ResetButtonRect
	{
		u32 m_Socket = ui::INVALID_INDEX;
		ui::Rect m_Rect;
	};

	// Where widgets were drawn, for a caller that clicks them without seeing the screen (the selftest). Filled only
	// while Workspace::m_Probe points at it.
	struct WidgetProbe
	{
		std::vector<ResetButtonRect> m_ResetButtonRects; // the Inspector's, of the last frame
		ui::Rect m_ContextResetRect; // "Reset to default" item of the open canvas context menu
		ui::Rect m_ModelFolderRect;
		ui::Rect m_ViewMenuRect;
		ui::Rect m_EditMenuRect;
		ui::Rect m_NodeMenuRect;
		ui::Rect m_CommandMenuItemRect;
		const char* m_CommandMenuItemLabel = nullptr;
		ui::Rect m_ViewGridRect;
		ui::Rect m_ViewMinimapRect;
		ui::Rect m_ViewOverlaysRect;
		ui::Rect m_ViewTooltipsRect;
		ui::Rect m_ContextAddRect;
		ui::Rect m_ContextItemRect;
		const char* m_ContextItemLabel = nullptr;
		u32 m_InspectorSocket = ui::INVALID_INDEX;
		u32 m_InspectorComponent = 0;
		ui::Rect m_InspectorSocketRect;
	};

	// Vectors the panels refill every frame; they keep their capacity, so a warm frame allocates nothing.
	struct PanelScratch
	{
		std::vector<u32> m_SelectedNodes;
		// The node the Inspector showed last frame, ui::NodeRow::m_Key in the document of that serial; 0: none.
		u32 m_InspectedNodeKey = 0;
		u32 m_InspectedDocumentSerial = 0;
		std::vector<u8> m_LinkedInputs;
		std::vector<u32> m_ResettableInputs;
		// What m_LinkedInputs and m_ResettableInputs were computed for: they are reused while the document (serial), its
		// revision and the selected node stay the same, so a frame with a selected node does not walk every link.
		bool m_HasResettableInputs = false;
		u32 m_ResettableDocumentSerial = 0;
		const IDocument* m_ResettableDocument = nullptr;
		u32 m_ResettableRevision = 0;
		u32 m_ResettableNode = 0;
		std::vector<u32> m_SocketsToReset;
		ui::FieldEdits m_FieldEdits;
	};

	// Workspace::m_QuitRetryFrame while no quit waits.
	inline constexpr i32 NO_QUIT_RETRY = -1;

	struct Workspace
	{
		std::unique_ptr<IDocument> m_Document;
		// ReplaceDocument adds one: tells documents apart, which revisions do not
		u32 m_DocumentSerial = 0;
		// the file Save writes without asking; empty until a save or an open names one
		std::string m_DocumentPath;
		// what that file held when this editor last read or wrote it: Save asks before it replaces anything else
		platform::FileStamp m_DocumentStamp;
		// Save found such a change by another program: the "File changed" popup asks
		bool m_IsOverwriteQuestionOpen = false;
		// opened or saved, newest first (FileHandling.h); a user setting
		std::vector<std::string> m_RecentFiles;
		// AUTOSAVE_OFF: none; a user setting
		u32 m_AutosaveIntervalSeconds = DEFAULT_AUTOSAVE_INTERVAL_SECONDS;
		// Edit > Preferences. Power-save: the frame limiter and the idle redraw gate rest an idle editor; the host reads it every
		// frame. A user setting.
		bool m_IsIdlePowerSaveEnabled = true;
		// set by the host each frame: the idle rest is throttling this frame (the Performance HUD and panel say so)
		bool m_IsIdleThrottled = false;
		// the UI scale the user chose (Edit > Preferences); 0 = automatic (the display's). The host applies it between frames. A user setting.
		f32 m_UIScaleSetting = 0.0f;
		u32 m_UIScaleChoiceCount = 0; // rises with every choice: the setting stays when the saved scale is chosen again
		bool m_IsPreferencesOpen = false;
		bool m_ShowTooltips = true; // every tooltip of the editor (View > Tooltips); a user setting
		AutosaveState m_Autosave; // writes nothing until EnableAutosave names a folder
		// The same of the Outliner scene (SceneRecovery.h). The folder, the session, the records and the offers of both are
		// in m_Autosave.
		AutosaveState m_SceneAutosave;
		SceneToRecover m_SceneToRecover;
		ui::CanvasState m_Canvas;
		ui::CanvasEvents m_Events;
		ui::CanvasOptions m_CanvasOptions;
		WorkspaceOptions m_Options;
		// the application's job system and reflection registry (not owned)
		app::EngineContext m_Engine;
		NodeSettingsInspector m_NodeSettingsInspector; // bound to m_Engine.m_Registry at start-up

		PanelScratch m_Scratch;

		LogRing m_Log;
		bool m_ShouldScrollLogToEnd = true;

		char m_LibraryFilter[64] = "";

		bool m_ShouldResetLayout = true;
		bool m_IsStartupApplied = false;
		// what the command line or a driving tour asked for and did not get; a scripted run fails on it
		std::string m_StartupFailure;
		std::string m_PendingScene;
		// an allowed recent file, opened at the start of the next frame
		std::string m_PendingOpenPath;
		std::string m_PendingImportPath; // a MaterialX file to open, as m_PendingOpenPath

		// the request the "Unsaved changes" popup asks about
		DiscardAction m_PendingDiscard = DiscardAction::NONE;
		// the scene of a pending NEW_SCENE, the file of OPEN_RECENT_DOCUMENT
		std::string m_PendingDiscardTarget;
		// "Save" was chosen: the request runs once the document is saved
		bool m_IsDiscardWaitingForSave = false;
		// document revision when the last request was allowed to run
		u32 m_DiscardAllowedRevision = 0;
		// m_DocumentSerial of that moment: another document may reach the same revision
		u32 m_DiscardAllowedSerial = 0;

		// add-node search popup
		bool m_IsSearchOpen = false;
		bool m_WasSearchJustOpened = false;
		char m_SearchQuery[64] = "";
		i32 m_SearchIndex = 0;
		ui::Vec2 m_SearchWorldPosition;
		// socket a dragged link started at, NONE for a plain add
		u32 m_SearchFromSocket = ui::INVALID_INDEX;
		u32 m_SearchRevision = 0; // of the document when the search popup was opened

		// command palette
		bool m_IsPaletteOpen = false;
		bool m_WasPaletteJustOpened = false;
		char m_PaletteQuery[64] = "";
		i32 m_PaletteIndex = 0;

		bool m_IsShortcutsWindowOpen = false; // Shortcuts.h

		bool m_IsContextMenuOpen = false;
		u32 m_ContextMenuNode = ui::INVALID_INDEX;
		// input whose value field the menu was opened on
		u32 m_ContextMenuSocket = ui::INVALID_INDEX;
		u32 m_ContextMenuComponent = 0; // and which field of a vector input
		// document revision m_ContextMenuNode and m_ContextMenuSocket belong to
		u32 m_ContextMenuRevision = 0;
		ui::Vec2 m_ContextMenuWorldPosition;
		WidgetProbe* m_Probe = nullptr; // not owned; null: widget rectangles are not recorded
		// The named controls of the last frame (UI/WidgetTable.h): recorded while a tour plays or m_Probe is set, for the tour's
		// virtual pointer and the tests. The panels hold a pointer to it.
		ui::WidgetTable m_Widgets;

		// world point at the middle of the canvas, where library clicks add nodes
		ui::Vec2 m_GraphCenterWorld;
		ViewportSlot m_Viewport; // see ViewportSlot.h
		StressPanel m_StressPanel; // the renderer stress scene culled live
		// glTF + PBR + IBL viewer controls; the picture comes from the renderer (ModelViewerGPU.h)
		ModelViewerPanel m_ModelViewerPanel;
		// the editor scene as a tree: select, rename, reparent, undo, save / load
		OutlinerPanel m_OutlinerPanel;
		// the renderer's frame graph plan (demo until a live renderer feeds it)
		FrameGraphPanel m_FrameGraphPanel;
		// live frame numbers the host measures (PerformancePanel.h), shown as a tab and as the corner HUD
		PerformancePanel m_PerformancePanel;
		ui::FingerScroll m_FingerScroll;
		// the History panel's rows, built again when the shown history changes
		undo::HistoryLayout m_HistoryLayout;
		TourRun m_Tour; // the guided tour being played (Tour.h); m_Status IDLE when none
		// plays the pointer commands of the shown tour step (TourPointer.cpp); advanced by TourPointerBeforeFrame
		TourPointer m_TourPointer;
		// a READY tour gets its fresh document at the start of the next frame
		bool m_IsTourStartPending = false;
		// "Save first" was chosen: the tour starts once the document is saved
		bool m_IsTourWaitingForSave = false;
		bool m_ShouldOpenTourQuestion = false; // open the save / discard / cancel popup this frame
		ui::Vec2 m_TourWindowCorner{}; // where the Tour window was put last; it is the user's to move until this changes
		// while waiting for the save: the id of the undo-tree state to be saved
		u32 m_TourSaveState = NO_TOUR_INDEX;
		// the step whose highlighted panel was brought to the front
		u32 m_TourFocusedStep = NO_TOUR_INDEX;
		u64 m_LastCompileVersion = 0;
		u32 m_LastErrorCount = 0;
		bool m_IsQuitRequested = false;
		// a quit that waits for a text field to hand over its text: the ImGui frame at whose end it is asked about again
		i32 m_QuitRetryFrame = NO_QUIT_RETRY;
		// View > Toggle system console: the host reads the console at start and applies a request
		platform::SystemConsole m_SystemConsole;
		bool m_IsSystemConsoleToggleRequested = false;
		FileRequest m_FileRequest = FileRequest::NONE;
		FileRequest m_DialogRequest = FileRequest::NONE; // the last request that TakeFileRequest gave to the host
		u32 m_DialogDocumentSerial = 0; // m_DocumentSerial of that moment
		f32 m_FramesPerSecond = 0.0f;
		// Off in a run with no window (a screenshot, a frame recording, a self test): its rate says nothing about the
		// editor on a screen, and a picture must not change from run to run.
		bool m_ShouldShowFramesPerSecond = true;
		u64 m_FrameIndex = 0;
		// the tab bar of the dock that holds the Log, as it was in the last frame
		f32 m_LogTabBarWidth = 0.0f;
		i32 m_LogTabCount = 0;
		// retained popup hit lists so open search / command palette avoid per-frame vector allocations
		std::vector<u32> m_SearchHits;
		std::vector<u32> m_PaletteHits;
	};

	// `engine` must outlive the workspace; its registry must be finalized with the editor module registered.
	void InitializeWorkspace(Workspace& workspace, const WorkspaceOptions& options, const app::EngineContext& engine);

	// How many frames a run draws until its last one shows everything `options` asked for (without the time a model or a
	// shader needs to load).
	u32 StartupFrameCount(const WorkspaceOptions& options);

	// Submits every panel for one ImGui frame. `framesPerSecond` is shown in the status bar.
	void DrawWorkspace(Workspace& workspace, f32 framesPerSecond);

	// Cancel a touch drag before its synthesized release reaches either canvas.
	void RequestWorkspaceDragCancel(Workspace& workspace);

	// True while something in a visible panel moves by itself: the Model Viewer's turntable, the running stress scene, a drag
	// that pans its canvas while the mouse rests at the edge.
	bool IsWorkspaceAnimating(const Workspace& workspace);

	// Whether the user could see this frame differ from the one before: the frame limiter rests longer when nothing does.
	bool HasVisibleChange(const Workspace& workspace, bool hasInputEvent);

	// False (and the open document stays) when no scene has that name.
	bool LoadScene(Workspace& workspace, const char* name);

	// Puts `document` in place of the open one and drops everything that refers to the old one by index (selection,
	// drag, popups, a begun tour, a save or export that still waits for its dialog, the file path of Save). Every path
	// that opens a document goes through here.
	void ReplaceDocument(Workspace& workspace, std::unique_ptr<IDocument> document);

	// The renderer's slot in the Viewport panel (ViewportSlot.h).
	inline ViewportSlot& GetViewport(Workspace& workspace)
	{
		return workspace.m_Viewport;
	}

	// Uses printf formatting; the formatted line is truncated to 255 bytes.
	void LogToWorkspace(Workspace& workspace, LogLevel level, const char* format, ...);

	// Applies the move a canvas gesture reports (m_MovedNodes, m_MovedFrames, m_NodeInsert). A node dropped on a link
	// moves and goes into it in one undo step. A refused insert writes a warning to the log and is an ordinary move,
	// unless the document has moved the node already: it is never moved twice.
	void ApplyNodeMove(Workspace& workspace, const ui::CanvasEvents& events);

	// Applies the links a canvas gesture reports (m_AddedLinks), each against a fresh view of the document. A link whose
	// socket is gone is refused with a warning; a link the document refuses is logged the same way; a made link is logged
	// with its socket types.
	void ApplyAddedLinks(Workspace& workspace, const ui::CanvasEvents& events);

	// Makes `node` the active (previewed) node of the open document and logs it. A node number the document does not have is
	// dropped: nothing changes, no undo step is recorded and nothing is logged. Public for the tests.
	void ApplyNewActiveNode(Workspace& workspace, u32 node);

	// The Inspector's per-frame lists for `node`, in the workspace's reused scratch: which inputs are linked
	// (m_LinkedInputs), which can be reset (m_ResettableInputs). The lists of the last call are kept while the document
	// (its serial and address), its revision and the node stay the same; any change of the four computes them again. Also
	// empties m_SocketsToReset. `node` must be a node of `view`. Public for the tests.
	void RefreshResettableInputs
	(
		const IDocument& document,
		u32 documentSerial,
		const ui::GraphView& view,
		u32 node,
		PanelScratch& scratch
	);

	// The commands of the command palette as shortcut rows: area and action are the two halves of the name "Area: Action",
	// the keys are "" for a command without a shortcut.
	std::vector<ShortcutRow> CommandShortcutRows();

	// Every binding the "Keyboard shortcuts" window lists: the commands that have a shortcut and GestureShortcutRows,
	// the rows of one area together.
	std::vector<ShortcutRow> KeyboardShortcutRows();

	// A menu item that shows `path` as it is written, "##" included. Returns whether it was chosen in this frame.
	bool DrawPathMenuItem(const char* path);

	// True when "Delete selection" has something to remove: a selected node or a selected frame.
	bool CanDeleteSelection(const Workspace& workspace);

	// False once the document changed under the open canvas context menu; the menu then closes.
	bool IsContextMenuCurrent(const Workspace& workspace);

	// Every quit, new scene, open and import goes through here.
	//
	// Result:
	//   - When nothing is lost or the run is scripted, it runs the request and returns true.
	//     It sets m_IsQuitRequested, m_PendingScene, m_PendingOpenPath or m_FileRequest.
	//   - Else it keeps the request pending, changes nothing and returns false.
	//   - A quit first ends the text field that has the keyboard and returns false.
	//     It is decided after the next frame, when the typed text has arrived.
	//
	// `target`:
	//   - The scene name of NEW_SCENE and the file of OPEN_RECENT_DOCUMENT.
	//   - The other requests do not read it.
	bool RequestDiscard(Workspace& workspace, DiscardAction action, const char* target);

	// The run ends with the next frame, or a text field still hands over its text before that is decided.
	bool IsQuitUnderWay(const Workspace& workspace);

	// What the back key of a phone does: closes the top popup, else an open tool window (the node
	// search, the command palette, the shortcuts, the Preferences), else asks to quit.
	void GoBack(Workspace& workspace);

	// A --tour-play tour that still has something to play and that nobody has taken over.
	bool IsTourDriving(const Workspace& workspace);

	// The command line or a driving tour runs the editor: nothing asks and nothing is autosaved.
	bool IsUnattendedRun(const Workspace& workspace);

	// The popup's buttons. SAVE keeps the request pending: for a quit it writes an unsaved Outliner scene to its path, and
	// it saves an unsaved document as SaveOpenDocument does: to its file, else through the host's save dialog (not for a
	// document that cannot be saved). DISCARD runs the request, CANCEL drops it.
	void AnswerDiscardQuestion(Workspace& workspace, DiscardAnswer answer);

	// Runs a request that waits for a save once nothing it would lose is unsaved. Called every frame.
	void FinishDiscardAfterSave(Workspace& workspace);

	// For the path chosen in an open or import dialog: false (and the question comes back) when the document got
	// unsaved changes after the request was allowed, or another document with unsaved changes replaced it, because the
	// dialog does not block the editor on every platform. Also false while the editor asks whether to quit.
	bool IsReplacementStillAllowed(Workspace& workspace, DiscardAction action);

	// The request the host opens a file dialog for now, taken from m_FileRequest. NONE while a dialog is open or its
	// answer is unread (`isDialogBusy`): the request then waits, unless that dialog is the one it asks for.
	FileRequest TakeFileRequest(Workspace& workspace, bool isDialogBusy);

	// For the path chosen in a save or export dialog: false (with a warning in the log) when another document replaced
	// the one that was open when the dialog was shown. `documentSerial` is m_DocumentSerial of that moment.
	bool IsSaveStillAllowed(Workspace& workspace, u32 documentSerial);

	// Reads a tour file and starts it: asks to save first when the open document has unsaved changes (popup), then opens a
	// fresh document of the tour's scene. False when the file cannot be read (reason in the log).
	bool StartTourFromPath(Workspace& workspace, const char* path);

	// True when every whitespace-separated token of `query` is in `name`, ignoring case ("perf hud" finds "View: Toggle Performance
	// HUD"); an empty query matches everything. The command palette's match.
	bool MatchesCommandQuery(const char* name, const char* query);

	// True when `query` is all of `name`, or all of it after its group ("performance" for "View: Performance"), ignoring
	// case. The command palette lists such a command first.
	bool IsWholeCommandName(const char* name, const char* query);

	// The path of the bundled example file `fileName`: <m_ExampleFolder><fileName> (the folder ends in a slash).
	std::string BundledExamplePath(const Workspace& workspace, const char* fileName);

	// The bundled tour "Node editor basics" (<m_TourFolder>/NodeEditorBasics.tour.json).
	bool StartDefaultTour(Workspace& workspace);

	// Starts the bundled tour `fileStem` (Tour.h BUNDLED_TOURS) from the tour folder, like StartTourFromPath.
	bool StartBundledTour(Workspace& workspace, const char* fileStem);

	// "Save first" on the tour question: saves the document as SaveOpenDocument does; the tour then waits for that save.
	void SaveBeforeTour(Workspace& workspace);

	// Runs a tour that waits for a save once the document is saved. When undo, redo or a history jump brought the
	// document to a state saved earlier instead, the tour is dropped: starting it would replace the document, and with it
	// the changes that can still be redone. Called every frame.
	void FinishTourAfterSave(Workspace& workspace);
} // namespace editor
