// source/editor/workspace.h
// The PrismLab editor workspace: docking layout (Library left, Graph centre, Inspector right, Preview and Log bottom),
// menu and status bars, add-node search popup, command palette, canvas event handling against an IDocument.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include <core/types.h>
#include <editor/document.h>
#include <editor/frame_graph_panel.h>
#include <editor/model_viewer_panel.h>
#include <editor/stress_panel.h>
#include <editor/viewport.h>
#include <ui/canvas.h>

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
    const char* m_Open = "";        // "palette" or "search": open that popup on the first frames
    const char* m_Select = "";      // comma separated node indices to select on the first frame
    bool m_HaveZoom = false;        // frame the view at this zoom (around m_Focus, or the middle of the graph)
    f32 m_Zoom = 1.0f;
    i32 m_Focus = -1;
    bool m_ResetLayout = false;     // rebuild the default dock layout even if imgui.ini has one
};

struct Workspace
{
    std::unique_ptr<IDocument> m_Doc;
    ui::CanvasState m_Canvas;
    ui::CanvasEvents m_Events;
    ui::CanvasOptions m_CanvasOptions;
    WorkspaceOptions m_Options;

    std::vector<LogLine> m_Log;
    bool m_LogScrollToEnd = true;

    char m_LibraryFilter[64] = "";

    bool m_ResetLayout = true;
    bool m_StartupApplied = false;
    std::string m_PendingScene;

    // add-node search popup
    bool m_SearchOpen = false;
    bool m_SearchJustOpened = false;
    char m_SearchQuery[64] = "";
    i32 m_SearchIndex = 0;
    ui::Vec2 m_SearchWorld;
    u32 m_SearchFromSocket = ui::NONE;  // socket a dragged link started at, NONE for a plain add

    // command palette
    bool m_PaletteOpen = false;
    bool m_PaletteJustOpened = false;
    char m_PaletteQuery[64] = "";
    i32 m_PaletteIndex = 0;

    bool m_ContextOpen = false;
    u32 m_ContextNode = ui::NONE;
    ui::Vec2 m_ContextWorld;

    ui::Vec2 m_GraphCentreWorld;  // world point at the middle of the canvas, where library clicks add nodes
    ViewportSlot m_Viewport;  // see viewport.h
    StressPanel m_Stress;  // the renderer stress scene culled live, DOD against entity store
    ModelViewerPanel
        m_ModelViewer;  // glTF + PBR + IBL viewer controls; the picture comes from the renderer when it lands
    FrameGraphPanel m_FrameGraph;  // the renderer's frame graph plan (demo until a live renderer feeds it)
    u64 m_LastCompileVersion = 0;
    u32 m_LastErrorCount = 0;
    bool m_QuitRequested = false;
    f32 m_FramesPerSecond = 0.0f;
    u64 m_FrameIndex = 0;
};

void InitWorkspace(Workspace& workspace, const WorkspaceOptions& options);
    // Submits every panel for one ImGui frame. `framesPerSecond` is shown in the status bar.
void DrawWorkspace(Workspace& workspace, f32 framesPerSecond);
void LoadScene(Workspace& workspace, const char* name);
    // The renderer's slot in the Viewport panel (viewport.h).
inline ViewportSlot& GetViewport(Workspace& workspace)
{
    return workspace.m_Viewport;
}
void WorkspaceLog(Workspace& workspace, LogLevel level, const char* format, ...);
}  // namespace editor
