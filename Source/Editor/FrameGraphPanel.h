// Source/Editor/FrameGraphPanel.h
// The "Frame Graph" dock panel: the renderer's frame-graph plan drawn with the node canvas.
//
// The plan is render::FrameGraphDebugView, plain data from Source/Render/FrameGraph.
//
// What the canvas shows:
//   - Passes are nodes: culled ones are bypassed, merged ones sit in a frame named after the compiled render pass.
//   - Written textures are output sockets, sampled textures input sockets.
//   - Links connect a writer to its readers.
//
// Under and above the canvas:
//   - A table under it lists every texture: size, format, bytes, lifetime in render passes, pool slot.
//   - The table also lists the transients sharing that slot.
//   - The header line shows the attachment traffic.
//
// USAGE:
//   - `editor::FrameGraphPanel panel; editor::SetFrameGraph(panel, view);` whenever the plan changed.
//   - A running renderer calls `editor::RefreshLiveFrameGraph(panel, graph)` as often as it likes.
//   - Then `editor::DrawFrameGraphPanel(panel);` once per frame between NewFrame and Render.
//
// Without a GPU:
//   - `MakeDemoFrameGraph()` builds a representative frame.
//   - It has a shadow map, forward with a merged overlay, bloom, tonemap, a culled debug pass and a readback.

#pragma once

#include <string>
#include <vector>

#include "Core/StringID.h"
#include "Render/FrameGraph/FrameGraph.h"
#include "UI/Canvas.h"

namespace ui
{
	struct WidgetTable;
} // namespace ui

namespace editor
{

	// The formatted text of one row of the texture table.
	struct FrameGraphTextureText
	{
		std::string m_Bytes;
		std::string m_SharesSlotWith; // the names joined by ", "
	};

	struct FrameGraphPanel
	{
		render::FrameGraphDebugView m_View;
		ui::CanvasState m_Canvas;
		ui::CanvasEvents m_Events;
		ui::CanvasOptions m_Options;
		bool m_IsLive = false; // the plan comes from the running renderer, not the demo
		u64 m_LivePlanHash = 0; // render::HashFrameGraphPlan of the live plan shown, 0 = not known

		// Text formatted from m_View when it is set, so a drawn frame formats and joins nothing.
		std::string m_SummaryText; // the counts and sizes of the header line
		// m_TextureTexts[i] belongs to m_View.m_Textures[i]
		std::vector<FrameGraphTextureText> m_TextureTexts;
		// m_BufferSizeTexts[i] belongs to m_View.m_Buffers[i]
		std::vector<std::string> m_BufferSizeTexts;

		// Canvas rows built from m_View. Their names point into m_Names, whose interned text stays at stable addresses and is
		// stored once however many sockets show it.
		std::vector<ui::NodeRow> m_Nodes;
		std::vector<ui::SocketRow> m_Sockets;
		std::vector<ui::LinkRow> m_Links;
		std::vector<ui::FrameRow> m_Frames;
		core::StringTable m_Names;
		// monotonic revision incremented by SetFrameGraph so CanvasState::LayoutCache never serves stale plans
		u32 m_GraphRevision = 1;
		// not owned; set by the workspace: where the panel records its named controls for the tour pointer (UI/WidgetTable.h)
		ui::WidgetTable* m_Widgets = nullptr;
	};

	// Replaces the plan and rebuilds the canvas rows and texts; the view is fitted again.
	void SetFrameGraph(FrameGraphPanel& panel, const render::FrameGraphDebugView& view, bool isLive);

	// Shows the compiled plan of a running renderer. Builds nothing when that plan is the live one already shown, or when
	// `graph` has no pass. True when the panel was rebuilt.
	bool RefreshLiveFrameGraph(FrameGraphPanel& panel, const render::FrameGraph& graph);

	// Opens its own ImGui window; call between NewFrame and Render.
	void DrawFrameGraphPanel(FrameGraphPanel& panel);

	// A representative frame compiled with the real planner (no GPU needed).
	render::FrameGraphDebugView MakeDemoFrameGraph();
} // namespace editor
