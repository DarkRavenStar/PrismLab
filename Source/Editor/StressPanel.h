// Source/Editor/StressPanel.h
// "Renderer Stress" dock panel: the renderer's stress scene culled live on the CPU (render::PrepareDrawStreamSystem).
//
// The scene: many instances on a lattice, orbiting camera.
//
// It shows:
//   - A stats overlay: instances, visible, draws and the CPU split (cull / sort / stream).
//   - A short history that plots the CPU time.
//   - A top-down view of the lattice that marks the instances the camera sees.
//
// Nothing here needs a GPU. The panel only works while its tab is visible.

#pragma once

#include <memory>

#include "Core/BasicTypes.h"
#include "Render/Cull.h"
#include "Render/PanelRenderSize.h"
#include "Render/RenderSystems.h"
#include "Render/StressScene.h"

namespace ui
{
	struct WidgetTable;
} // namespace ui

namespace editor
{

	inline constexpr u32 STRESS_HISTORY_LENGTH = 120;
	inline constexpr f32 STRESS_LATTICE_SPACING = 2.0f; // world units between two instances of the panel's scene

	// The extent of the lattice and of the camera's circle in x / z, which the top-down map fits into its area.
	struct StressMapBounds
	{
		f32 m_MinX = 0.0f;
		f32 m_MaxX = 0.0f;
		f32 m_MinZ = 0.0f;
		f32 m_MaxZ = 0.0f;
	};

	inline constexpr u32 STRESS_PARTICLE_COUNTS[] = { 5000, 20000, 100000 };

	// Who culls the instances of the 3D picture. AUTO is the editor's own choice (--cull).
	enum class StressCullChoice : u8
	{
		AUTO,
		CPU,
		GPU,
	};

	struct StressPanel
	{
		// the application's job system (the workspace sets it); the panel does nothing without
		render::RenderContext m_Context;
		// choices
		i32 m_InstanceCountIndex = 1; // into STRESS_INSTANCE_COUNTS
		StressCullChoice m_CullChoice = StressCullChoice::AUTO;
		// a fountain of GPU particles in the middle of the 3D picture's lattice
		bool m_AreParticlesShown = false;
		i32 m_ParticleCountIndex = 1; // into STRESS_PARTICLE_COUNTS
		bool m_IsOrbiting = true;
		// > 0: the time one frame stands for, so that the pictures of a scripted run are the same every time
		f32 m_FixedFrameSeconds = 0.0f;
		bool m_IsRunning = true;
		i32 m_DisplayMode = 0; // 0 = top-down map, 1 = the renderer's 3D picture
		// show the 3D picture (with the statistics overlay) in the Viewport panel
		bool m_ShowsInViewport = false;

		bool m_IsVisible = false; // the panel's window was open in the last frame: with Run on, something in it moves
		// The 3D picture: the panel asks for it (m_WantsPicture), the host renders it (StressGPU.h) and stores the texture.
		bool m_WantsPicture = false;
		u64 m_TextureId = 0; // ImTextureID, 0 = none
		u32 m_TextureWidth = 0;
		u32 m_TextureHeight = 0;
		// The panel's picture area in pixels (DisplayFramebufferScale applied) while it shows the 3D picture; 0 otherwise.
		u32 m_PictureAreaWidth = 0;
		u32 m_PictureAreaHeight = 0;
		char m_OverlayText[320] = {}; // the statistics of m_ShownStats, also copied into the Viewport slot

		// built lazily when the panel is visible
		u32 m_BuiltInstanceCount = 0;
		// counts the scene builds: the host's picture (StressGPU.h) is drawn again when it moves
		u32 m_SceneSerial = 0;
		render::StressScene m_Scene;
		// of m_Scene, measured when it is built: its instances do not move afterwards
		StressMapBounds m_MapBounds;
		render::FrameScratch m_Scratch;
		render::DrawList m_DrawStream;
		// True while m_DrawStream is not the cull of the current camera and scene: the 3D picture replaced the CPU cull. The Map
		// needs the rows, so the first frame without the picture culls once more even while Run is off.
		bool m_IsDrawStreamStale = true;
		render::FrameStats m_Stats;
		// The frame of m_Stats that the texts show. While Run is on they change every READOUT_INTERVAL_SECONDS
		// (PerformancePanel.h), so they can be read; the plot shows every frame.
		render::FrameStats m_ShownStats;
		f64 m_ShownStatsSeconds = 0.0; // ImGui time of m_ShownStats
		u32 m_ShownSceneSerial = 0; // m_SceneSerial of m_ShownStats; 0 = nothing shown yet
		bool m_IsShownFromPicture = false; // m_ShownStats are the renderer's (m_PictureStats)
		// The renderer's own numbers for the 3D picture, copied by EditorHostPictures.cpp after each picture. While the panel
		// shows that picture (IsStressPictureShown) they replace the CPU cull below, which would repeat the renderer's work.
		render::FrameStats m_PictureStats;

		// timeline
		f32 m_OrbitAngle = 0.0f;
		u32 m_FrameCount = 0;
		f32 m_History[STRESS_HISTORY_LENGTH] = {}; // CPU ms per frame
		u32 m_HistoryWriteIndex = 0; // next slot of m_History, always below STRESS_HISTORY_LENGTH (it wraps, never counts up)
		f32 m_BuildMs = 0.0f; // time to build the scene
		// not owned; set by the workspace: where the panel records its named controls for the tour pointer (UI/WidgetTable.h)
		ui::WidgetTable* m_Widgets = nullptr;
	};

	void DrawStressPanel(StressPanel& panel);

	// True when this panel shows the renderer's 3D picture (3D mode and a texture): its numbers come from the renderer
	// (m_PictureStats) and the panel's own cull / sort / stream of the instances is skipped.
	inline bool IsStressPictureShown(const StressPanel& panel)
	{
		return panel.m_DisplayMode == 1 && panel.m_TextureId != 0;
	}

	// A picture size in pixels; 0 x 0 = unknown.
	struct StressPictureSize
	{
		u32 m_Width = 0;
		u32 m_Height = 0;
	};

	// The 3D picture's size while its area is not known yet: 16:9, the aspect the panel's map is built for.
	inline constexpr u32 STRESS_PICTURE_WIDTH = 640;
	inline constexpr u32 STRESS_PICTURE_HEIGHT = 360;
	// Pixels per side: a 3840 x 2160 (4K UHD) Viewport is rendered 1:1; larger areas are scaled up from this.
	inline constexpr u32 STRESS_PICTURE_MAX_SIDE = 3840;
	inline constexpr u32 STRESS_PICTURE_MIN_SIDE = render::PANEL_RENDER_MIN_SIZE;

	// A size tracker set up for the 3D picture (StressGPU.h): its range, with the shared hysteresis and settle frames.
	inline render::PanelRenderSizeTracker MakeStressPictureSizeTracker()
	{
		render::PanelRenderSizeTracker tracker;
		tracker.m_MinSize = STRESS_PICTURE_MIN_SIDE;
		tracker.m_MaxSize = STRESS_PICTURE_MAX_SIDE;

		return tracker;
	}

	// The size the 3D picture should be rendered at so that it is shown 1:1: the larger (by area) of the panel's picture area
	// in 3D mode and the Viewport panel's area (`viewportWidth` x `viewportHeight`, ViewportSlot::m_PanelWidth / Height) when
	// the picture is shown there too. 0 x 0 when neither shows it or their size is not known yet.
	StressPictureSize StressPictureRequest(const StressPanel& panel, u32 viewportWidth, u32 viewportHeight);

	// Replaces the scene with one of the chosen instance count and clears the timing history (the draw does it when needed).
	void RebuildStressScene(StressPanel& panel);

	void DestroyStressPanel(StressPanel& panel);
} // namespace editor
