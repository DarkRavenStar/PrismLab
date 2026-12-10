// Source/Editor/StressPanel.h
// "Renderer Stress" dock panel: the renderer's stress scene (many instances on a lattice, orbiting camera) culled live on
// the CPU (render::PrepareDrawStream): the stats overlay shows instances, visible, draws and the CPU split
// (cull / sort / stream), a short history plots the CPU time, and a top-down view of the lattice marks the instances the
// camera sees. Nothing here needs a GPU; the panel only works while its tab is visible.

#pragma once

#include <memory>

#include "Core/BasicTypes.h"
#include "Render/Cull.h"
#include "Render/RenderSystems.h"
#include "Render/StressScene.h"

namespace editor
{
	inline constexpr u32 STRESS_HISTORY_LENGTH = 120;

	// The extent of the lattice in x / z, which the top-down map fits into its area.
	struct StressMapBounds
	{
		f32 m_MinX = 0.0f;
		f32 m_MaxX = 0.0f;
		f32 m_MinZ = 0.0f;
		f32 m_MaxZ = 0.0f;
	};

	struct StressPanel
	{
		// the application's job system (the workspace sets it); the panel does nothing without
		render::RenderContext m_Context;
		// choices
		i32 m_InstanceCountIndex = 1; // into STRESS_INSTANCE_COUNTS
		bool m_IsOrbiting = true; // orbit the camera
		bool m_IsRunning = true;
		i32 m_DisplayMode = 0; // 0 = top-down map, 1 = the renderer's 3D picture
		// show the 3D picture (with the statistics overlay) in the Viewport panel
		bool m_ShowsInViewport = false;

		// The 3D picture: the panel asks for it (m_WantsPicture), the host renders it (StressGpu.h) and stores the texture.
		bool m_WantsPicture = false;
		u64 m_TextureId = 0; // ImTextureID, 0 = none
		u32 m_TextureWidth = 0;
		u32 m_TextureHeight = 0;
		char m_OverlayText[320] = {}; // the statistics, also copied into the Viewport slot

		// built lazily when the panel is visible
		u32 m_BuiltInstanceCount = 0;
		render::StressScene m_Scene;
		// of m_Scene, measured when it is built: its instances do not move afterwards
		StressMapBounds m_MapBounds;
		render::FrameScratch m_Scratch;
		render::DrawList m_DrawStream;
		render::FrameStats m_Stats;

		// timeline
		f32 m_OrbitAngle = 0.0f;
		u32 m_FrameCount = 0;
		f32 m_History[STRESS_HISTORY_LENGTH] = {}; // CPU ms per frame
		u32 m_HistoryWriteIndex = 0;
		f32 m_BuildMs = 0.0f; // time to build the scene
	};

	void DrawStressPanel(StressPanel& panel);

	// Replaces the scene with one of the chosen instance count and clears the timing history (the draw does it when needed).
	void RebuildStressScene(StressPanel& panel);

	void DestroyStressPanel(StressPanel& panel);
} // namespace editor
