// source/editor/stress_panel.h
// "Renderer Stress" dock panel: the renderer's stress scene (many instances on a lattice, orbiting camera) culled live on
// the CPU (render::PrepareDrawStream): the stats overlay shows instances, visible, draws and the CPU split
// (cull / sort / stream), a short history plots the CPU time, and a top-down view of the lattice marks the instances the
// camera sees. Nothing here needs a GPU; the panel only works while its tab is visible.
#pragma once

#include <memory>

#include <core/BasicTypes.h>
#include <render/cull.h>
#include <render/stress.h>

namespace editor
{
constexpr u32 STRESS_HISTORY = 120;

struct StressPanel
{
    // choices
    i32 m_CountIndex = 1;  // into STRESS_COUNTS
    bool m_Animate = true;  // orbit the camera
    bool m_Running = true;
    i32 m_View = 0;  // 0 = top-down map, 1 = the renderer's 3D picture
    bool m_ToViewport = false;  // show the 3D picture (with the statistics overlay) in the Viewport panel

    // The 3D picture: the panel asks for it (m_WantPicture), the host renders it (stress_gpu.h) and stores the texture.
    bool m_WantPicture = false;
    u64 m_Texture = 0;  // ImTextureID, 0 = none
    u32 m_TextureWidth = 0;
    u32 m_TextureHeight = 0;
    char m_OverlayText[320] = {};  // the statistics, also copied into the Viewport slot

    // built lazily when the panel is visible
    u32 m_BuiltCount = 0;
    render::StressScene m_Scene;
    render::FrameScratch m_Scratch;
    render::DrawStream m_Stream;
    render::FrameStats m_Stats;

    // timeline
    f32 m_Orbit = 0.0f;
    u32 m_Frame = 0;
    f32 m_History[STRESS_HISTORY] = {};  // CPU ms per frame
    u32 m_HistoryNext = 0;
    f32 m_BuildMs = 0.0f;  // time to build the scene
};

void DrawStressPanel(StressPanel& panel);
void DestroyStressPanel(StressPanel& panel);
}  // namespace editor
