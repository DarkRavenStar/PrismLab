// Source/Render/UI/StatsPanel.h
// ImGui stats panel for the renderer: instances, visibility, draw calls, state changes, uploads and the CPU timing split
// (cull / sort / stream), with a short frame-time history. The editor shows it as a dock tab; it only reads FrameStats.

#pragma once

#include <vector>

#include "Render/Cull.h"
#include "Render/Device.h"
#include "UI/Inspector.h"

namespace reflect
{
	struct Registry;
	struct TypeInfo;
} // namespace reflect

namespace render
{
	inline constexpr u32 STATS_HISTORY_FRAMES = 120;

	// Rolling CPU-time history for the plot.
	struct StatsHistory
	{
		f32 m_CpuMs[STATS_HISTORY_FRAMES] = {};
		u32 m_Next = 0;
	};

	// Stores the CPU frame time, overwriting the oldest entry of the fixed-size history.
	void PushStats(StatsHistory& history, const FrameStats& stats);

	// The inspector rows of render::FrameStats, built from the application's registry (the type is tagged `stats`, so every row
	// is read-only). With bound rows the panel lists FrameStats through ui::DrawInspector: a new field shows up with no panel code.
	// Without them (a build with no reflection) the panel falls back to the hand-written text.
	struct StatsRows
	{
		const reflect::TypeInfo* m_Type = nullptr;
		std::vector<ui::InspectorRow> m_Rows;
	};

	// False when the registry has no render::FrameStats (or the build has no reflection).
	bool BindStatsRows(StatsRows& rows, const reflect::Registry& registry);

	// The panel's contents (no Begin/End: the host picks the window). `caps` may be null.
	void DrawStatsContents
	(
		const FrameStats& stats,
		const Capabilities* capabilities,
		const StatsHistory* history,
		const StatsRows* rows = nullptr
	);

	// A floating window around DrawStatsContents.
	void DrawStatsWindow
	(
		const char* title,
		bool* isOpen,
		const FrameStats& stats,
		const Capabilities* caps,
		const StatsHistory* history,
		const StatsRows* rows = nullptr
	);
} // namespace render
