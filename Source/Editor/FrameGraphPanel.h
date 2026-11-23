// Source/Editor/FrameGraphPanel.h
// The "Frame Graph" dock panel: the renderer's frame-graph plan (render::FrameGraphDebugView, plain data from
// Source/Render/FrameGraph) drawn with the node canvas. Passes are nodes (culled ones are bypassed, merged ones sit in a
// frame named after the compiled render pass), written textures are output sockets, sampled textures input sockets, links
// connect a writer to its readers. Under the canvas a table lists every texture: size, format, bytes, lifetime in render
// passes, pool slot and the transients sharing it; the header line shows the attachment traffic.
//
// USAGE: `editor::FrameGraphPanel panel; editor::SetFrameGraph(panel, view);` whenever the plan changed, then
// `editor::DrawFrameGraphPanel(panel);` once per frame between NewFrame and Render. `MakeDemoFrameGraph()` builds a
// representative frame (shadow map, forward with a merged overlay, bloom, tonemap, a culled debug pass, a readback) for
// builds without a GPU.
#pragma once

#include <deque>
#include <string>
#include <vector>

#include "Render/FrameGraph/FrameGraph.h"
#include "Ui/Canvas.h"

namespace editor
{
struct FrameGraphPanel
{
    render::FrameGraphDebugView m_View;
    ui::CanvasState m_Canvas;
    ui::CanvasEvents m_Events;
    ui::CanvasOptions m_Options;
    bool m_IsLive = false;  // the plan comes from the running renderer, not the demo

    // Canvas rows built from m_View (names must stay at stable addresses: deque).
    std::vector<ui::NodeRow> m_Nodes;
    std::vector<ui::SocketRow> m_Sockets;
    std::vector<ui::LinkRow> m_Links;
    std::vector<ui::FrameRow> m_Frames;
    std::deque<std::string> m_Names;
};

// Replaces the plan and rebuilds the canvas rows; the view is fitted again.
void SetFrameGraph(FrameGraphPanel& panel, const render::FrameGraphDebugView& view, bool isLive);
void DrawFrameGraphPanel(FrameGraphPanel& panel);
// A representative frame compiled with the real planner (no GPU needed).
render::FrameGraphDebugView MakeDemoFrameGraph();
}  // namespace editor
