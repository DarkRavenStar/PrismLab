// Source/Editor/Workspace.h
// The PrismLab editor workspace: docking layout (Library left, Graph centre, Inspector right, Preview and Log bottom),
// menu and status bars, add-node search popup, command palette, canvas event handling against an IDocument.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "App/EngineContext.h"
#include "Core/BasicTypes.h"
#include "Editor/Document.h"
#include "Editor/FrameGraphPanel.h"
#include "Editor/ModelViewerPanel.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/OutlinerPanel.h"
#ifdef PRISMLAB_WITH_ENTITIES
#include "Editor/SchedulePanel.h"
#endif
#include "Editor/StressPanel.h"
#include "Editor/Tour.h"
#include "Editor/ViewportSlot.h"
#include "Ui/Canvas.h"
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

	// Start-up choices from the command line (screenshots and checks drive the editor without input).
	struct WorkspaceOptions
	{
		const char* m_Scene = "pbr";  // falls back to "material" when the build has no material catalogue
		const char* m_OpenPanel = "";        // "palette" or "search": open that popup on the first frames
		const char* m_SelectNodes = "";      // comma separated node indices to select on the first frame
		bool m_HasZoom = false;        // frame the view at this zoom (around m_FocusNode, or the middle of the graph)
		f32 m_Zoom = 1.0f;
		i32 m_FocusNode = -1;
		bool m_ShouldResetLayout = false;     // rebuild the default dock layout even if imgui.ini has one
		const char* m_SceneBackend = "";      // "dod" or "entities" (scene::SceneBackend); empty = the build's default
		const char* m_TourFolder = "";        // folder of the bundled tours (<exe folder>/tours/), for Help > Tours
		const char* m_TourPath = "";          // start this tour on the first frames (screenshots, demos)
		i32 m_TourStepCount = 0;              // with m_TourPath: press Next this many times at start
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

	struct Workspace
	{
		std::unique_ptr<IDocument> m_Document;
		ui::CanvasState m_Canvas;
		ui::CanvasEvents m_Events;
		ui::CanvasOptions m_CanvasOptions;
		WorkspaceOptions m_Options;
		app::EngineContext m_Engine;  // the application's job system and reflection registry (not owned)
		NodeSettingsInspector m_NodeSettingsInspector;  // bound to m_Engine.m_Registry at start-up

		std::vector<LogLine> m_Log;
		bool m_ShouldScrollLogToEnd = true;

		char m_LibraryFilter[64] = "";

		bool m_ShouldResetLayout = true;
		bool m_IsStartupApplied = false;
		std::string m_PendingScene;

    // add-node search popup
		bool m_IsSearchOpen = false;
		bool m_WasSearchJustOpened = false;
		char m_SearchQuery[64] = "";
		i32 m_SearchIndex = 0;
		ui::Vec2 m_SearchWorldPosition;
		u32 m_SearchFromSocket = ui::INVALID_INDEX;  // socket a dragged link started at, NONE for a plain add

    // command palette
		bool m_IsPaletteOpen = false;
		bool m_WasPaletteJustOpened = false;
		char m_PaletteQuery[64] = "";
		i32 m_PaletteIndex = 0;

		bool m_IsContextMenuOpen = false;
		u32 m_ContextMenuNode = ui::INVALID_INDEX;
		ui::Vec2 m_ContextMenuWorldPosition;

		ui::Vec2 m_GraphCenterWorld;  // world point at the middle of the canvas, where library clicks add nodes
		ViewportSlot m_Viewport;  // see ViewportSlot.h
		StressPanel m_StressPanel;  // the renderer stress scene culled live
		ModelViewerPanel
			m_ModelViewerPanel; // glTF + PBR + IBL viewer controls; the picture comes from the renderer when it lands
		OutlinerPanel m_OutlinerPanel; // the editor scene as a tree: select, rename, reparent, undo, save / load
#ifdef PRISMLAB_WITH_ENTITIES
		SchedulePanel
			m_SchedulePanel; // the entity store schedule of the scene backend: systems, access, timeline, frame history
#endif
		FrameGraphPanel m_FrameGraphPanel; // the renderer's frame graph plan (demo until a live renderer feeds it)
		undo::HistoryLayout m_HistoryLayout; // the History panel's rows, built again when the shown history changes
		TourRun m_Tour; // the guided tour being played (Tour.h); m_Status IDLE when none
		bool m_IsTourStartPending = false; // a READY tour gets its fresh document at the start of the next frame
		bool m_IsTourWaitingForSave = false; // "Save first" was chosen: the tour starts once the document is saved
		bool m_ShouldOpenTourQuestion = false; // open the save / discard / cancel popup this frame
		u32 m_TourFocusedStep = NO_TOUR_INDEX; // the step whose highlighted panel was brought to the front
		u64 m_LastCompileVersion = 0;
		u32 m_LastErrorCount = 0;
		bool m_IsQuitRequested = false;
		FileRequest m_FileRequest = FileRequest::NONE;
		f32 m_FramesPerSecond = 0.0f;
		u64 m_FrameIndex = 0;
	};

	// `engine` must outlive the workspace; its registry must be finalized with the editor module registered.
	void InitializeWorkspace(Workspace& workspace, const WorkspaceOptions& options, const app::EngineContext& engine);
	// Submits every panel for one ImGui frame. `framesPerSecond` is shown in the status bar.
	void DrawWorkspace(Workspace& workspace, f32 framesPerSecond);
	// False (and the open document stays) when no scene has that name.
	bool LoadScene(Workspace& workspace, const char* name);
	// Puts `document` in place of the open one and drops everything that refers to the old one by index (selection,
	// drag, popups, a begun tour). Every path that opens a document goes through here.
	void ReplaceDocument(Workspace& workspace, std::unique_ptr<IDocument> document);
	// The renderer's slot in the Viewport panel (ViewportSlot.h).
	inline ViewportSlot& GetViewport(Workspace& workspace)
	{
		return workspace.m_Viewport;
	}
	void LogToWorkspace(Workspace& workspace, LogLevel level, const char* format, ...);

	// Reads a tour file and starts it: asks to save first when the open document has unsaved changes (popup), then opens a
	// fresh document of the tour's scene. False when the file cannot be read (reason in the log).
	bool StartTourFromPath(Workspace& workspace, const char* path);
	// The bundled tour "Node editor basics" (<m_TourFolder>/node_editor_basics.tour.json).
	bool StartDefaultTour(Workspace& workspace);
} // namespace editor
