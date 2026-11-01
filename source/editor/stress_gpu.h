// source/editor/stress_gpu.h
// The 3D picture of the renderer stress scene: a GPU device and renderer of its own draw the panel's scene (the lattice the
// Renderer Stress panel culls on the CPU) from the same orbiting camera into an RGBA image, and the image is copied to an
// SDL_Texture that ImGui draws, either inside the Renderer Stress panel or in the Viewport slot.
//
// The picture is always made by the renderer's DOD path (render::RenderScene culls and draws the instance table itself); the
// entity store toggle of the panel changes the CPU numbers it shows, not this picture. Without a GPU (headless runs with no driver, no
// compiled shaders) UpdateStressGpu returns nullptr and the panel keeps the top-down map.
//
// USAGE (main.cpp, once per frame, after DrawWorkspace): `if (workspace.m_Stress.m_WantPicture)` call UpdateStressGpu with the
// panel and the SDL_Renderer, then store the texture in the panel (m_Texture) or in the Viewport slot; DestroyStressGpu at exit.
#pragma once

#include <vector>

#include <core/types.h>
#include <editor/stress_panel.h>
#include <render/device.h>
#include <render/renderer.h>

struct SDL_Renderer;
struct SDL_Texture;

namespace editor
{
constexpr u32 STRESS_PICTURE_WIDTH = 640;
constexpr u32 STRESS_PICTURE_HEIGHT = 360;  // 16:9, the aspect the panel's camera is built for

struct StressGpu
{
    bool m_Tried = false;  // creation was attempted (a failure is not retried every frame)
    bool m_Ready = false;
    render::Device m_Device;
    render::ShaderBlobs m_Blobs;
    render::Renderer m_Renderer;
    u32 m_RendererForCount = 0;  // the instance count the renderer's GPU tables were built for
    SDL_Texture* m_Texture = nullptr;
    std::vector<u8> m_Pixels;
    render::FrameStats m_Stats;  // the renderer's own numbers for the last picture (draws, GPU time)
    u32 m_Pictures = 0;
};

// Renders one picture of `panel`'s scene and returns the texture (nullptr without a GPU, or while the panel has no scene).
SDL_Texture* UpdateStressGpu(StressGpu& gpu, SDL_Renderer* renderer, StressPanel& panel);
void DestroyStressGpu(StressGpu& gpu);
}  // namespace editor
