// Source/Editor/PerformancePanel.h
// The "Performance" dock panel and the corner HUD: live numbers of the editor's own frames, as the host measured them.
// Nothing here estimates: a number the host could not measure (GPU time without timestamps, the heap of a Release build
// that does not track it) is shown as "n/a". The frame time keeps a rolling PERFORMANCE_HISTORY_FRAMES history for its
// percentiles and its sparkline, which marks the 120 FPS and 60 FPS frame budgets.
// USAGE (host, once per frame after ImGui::Render): fill a PerformanceSample from the frame's measurements and the
// PerformanceContext from the device, then PushPerformanceSample(workspace.m_PerformancePanel, sample). DrawWorkspace draws
// the panel and, while m_IsHUDVisible (View > Performance HUD, --perf-hud), the HUD.

#pragma once

#include "Core/BasicTypes.h"
#include "Platform/Thermal.h"
#include "UI/Theme.h"

namespace editor
{
	inline constexpr u32 PERFORMANCE_HISTORY_FRAMES = 120;
	inline constexpr f32 FRAME_BUDGET_120_FPS_MS = 1000.0f / 120.0f; // 8.33 ms
	inline constexpr f32 FRAME_BUDGET_60_FPS_MS = 1000.0f / 60.0f; // 16.67 ms
	inline constexpr f32 NO_GPU_TIME = -1.0f; // PerformanceSample::m_GpuMs without GPU timestamps

	// A frame budget the sparkline marks with a line.
	struct FrameBudgetLine
	{
		f32 m_Milliseconds = 0.0f;
		ui::ColorRole m_Color = ui::ColorRole::TEXT;
		const char* m_Label = "";
	};

	inline constexpr FrameBudgetLine FRAME_BUDGET_LINES[] =
	{
		{
			.m_Milliseconds = FRAME_BUDGET_120_FPS_MS,
			.m_Color = ui::ColorRole::STATUS_OK,
			.m_Label = "8.33 ms (120 FPS)",
		},
		{
			.m_Milliseconds = FRAME_BUDGET_60_FPS_MS,
			.m_Color = ui::ColorRole::STATUS_WARNING,
			.m_Label = "16.67 ms (60 FPS)",
		},
	};

	// What one frame measured. Times in milliseconds, sizes in bytes.
	struct PerformanceSample
	{
		f32 m_FrameMs = 0.0f; // start of the previous frame to the start of this one
		f32 m_CpuMs = 0.0f; // the editor's CPU work: frame start to ImGui::Render
		f32 m_CanvasMs = 0.0f; // the node canvas, part of m_CpuMs
		// GPU timestamps of the renderer's last frame; NO_GPU_TIME when it has none
		f32 m_GpuMs = NO_GPU_TIME;
		u32 m_DrawCount = 0; // UI draw commands, plus the renderer's draws when it drew this frame
		u64 m_TriangleCount = 0;
		// UI vertices and indices sent this frame, plus the renderer's uploads
		u64 m_UploadBytes = 0;
	};

	// Where the frames run. The strings are copied (the panel owns its text).
	struct PerformanceContext
	{
		char m_Device[64] = {}; // GPU adapter name; empty when the backend does not report it
		char m_Backend[48] = {}; // SDL renderer, and the GPU driver behind it when known
		// the editor's culling policy (--cull) and the path each of its renderers took last, empty when not known
		char m_Culling[80] = {};
		u32 m_PixelWidth = 0;
		u32 m_PixelHeight = 0;
		f32 m_UIScale = 1.0f;
		platform::ThermalState m_Thermal;
		bool m_HasPersistentHeap = false; // the editor allocator counts its bytes (Debug builds)
		u64 m_PersistentHeapBytes = 0;
		u64 m_PersistentHeapPeakBytes = 0;
		bool m_HasScratchArena = false;
		u64 m_ScratchPeakBytes = 0; // the main thread's scratch arenas, highest use since start
		u64 m_ScratchReservedBytes = 0; // every scratch arena's reservation
	};

	struct FrameTimePercentiles
	{
		f32 m_P50 = 0.0f;
		f32 m_P95 = 0.0f;
	};

	struct PerformancePanel
	{
		f32 m_FrameMs[PERFORMANCE_HISTORY_FRAMES] = {}; // ring buffer, oldest at m_Next once full
		u32 m_Next = 0;
		u32 m_Count = 0; // samples in m_FrameMs, up to PERFORMANCE_HISTORY_FRAMES
		PerformanceSample m_Last;
		// Counts the pushed samples; the percentiles below are recomputed (one sort of the history) only when it moved since
		// they were made, so the panel and the HUD drawn in the same frame, and every frame without a new sample, sort nothing.
		u64 m_SampleSerial = 0;
		mutable u64 m_PercentilesSerial = ~0ull;
		mutable FrameTimePercentiles m_CachedPercentiles;
		PerformanceContext m_Context;
		bool m_IsHUDVisible = false; // View > Performance HUD, --perf-hud
		bool m_IsHUDShownByFlagOnly = false; // --perf-hud shows it for this run; the settings file keeps its own choice
		// The host says each frame that the idle power-save rest is throttling the frame rate (15 FPS): the HUD and the panel then
		// show "IDLE (power-save)" so a low idle rate is not mistaken for low performance.
		bool m_IsIdleThrottled = false;
		// Top-right corner of the Node Graph canvas in screen pixels, set by the workspace while the canvas is shown: where the HUD
		// first appears (it can be dragged away). Without it the HUD starts in the corner of the main viewport.
		bool m_HasHUDAnchor = false;
		f32 m_HUDAnchorX = 0.0f;
		f32 m_HUDAnchorY = 0.0f;
		// frames the HUD has been drawn: the first few place it every frame, because the dock layout (and so the canvas corner) is still
		// settling then; after them only the user's drag moves it
		u32 m_HUDFrameCount = 0;
	};

	// Retains the latest sample and its frame time, evicting the oldest frame time when the history is full.
	void PushPerformanceSample(PerformancePanel& panel, const PerformanceSample& sample);

	// Nearest-rank percentiles of the frame times in the history; zero while it is empty.
	FrameTimePercentiles ComputeFrameTimePercentiles(const PerformancePanel& panel);

	// Frames per second over the history (frames / their summed time); 0 while it is empty.
	f32 AverageFramesPerSecond(const PerformancePanel& panel);

	// "none", "light", ..., "unknown" (lower case).
	const char* ThermalLevelName(platform::ThermalLevel level);

	// The "Performance" dock window.
	void DrawPerformancePanel(const PerformancePanel& panel);

	// The compact HUD, first placed in the top-right corner of the Node Graph canvas (m_HasHUDAnchor) or of the main viewport (below the
	// menu bar); the user can drag it. Draws nothing while hidden.
	void DrawPerformanceHUD(PerformancePanel& panel);
} // namespace editor
