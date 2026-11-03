// source/render/ui/StatsPanel.h
// ImGui stats panel for the renderer: instances, visibility, draw calls, state changes, uploads and the CPU timing split
// (cull / sort / stream), with a short frame-time history. The editor shows it as a dock tab; it only reads FrameStats.
#pragma once

#include <render/Cull.h>
#include <render/Device.h>

namespace render
{
constexpr u32 STATS_HISTORY_FRAMES = 120;

// Rolling CPU-time history for the plot.
struct StatsHistory
{
    f32 m_CpuMs[STATS_HISTORY_FRAMES] = {};
    u32 m_Next = 0;
};

void PushStats(StatsHistory& history, const FrameStats& stats);

// The panel's contents (no Begin/End: the host picks the window). `caps` may be null.
void DrawStatsContents(const FrameStats& stats, const Capabilities* capabilities, const StatsHistory* history);
// A floating window around DrawStatsContents.
void DrawStatsWindow
(
    const char* title,
    bool* isOpen,
    const FrameStats& stats,
    const Capabilities* caps,
    const StatsHistory* history
);
}  // namespace render
