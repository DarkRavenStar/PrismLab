// Source/Editor/StressGpu.h
// The 3D picture of the renderer stress scene: a renderer on the editor's shared GPU device (EditorGpu.h) draws the panel's
// scene (the lattice the Renderer Stress panel culls on the CPU) from the same orbiting camera into an RGBA image, and the
// image is copied to an SDL_Texture that ImGui draws, either inside the Renderer Stress panel or in the Viewport slot.
//
// The picture is made by the renderer (render::RenderScene culls and draws the instance table itself); the panel's CPU
// numbers come from the CPU path. Without a GPU (headless runs with no driver, no
// compiled shaders) UpdateStressGpu returns nullptr and the panel keeps the top-down map.
//
// USAGE (main.cpp, once per frame, after DrawWorkspace): `if (workspace.m_StressPanel.m_WantsPicture)` call UpdateStressGpu with the
// EditorGpu, the panel and the SDL_Renderer, then store the texture in the panel (m_TextureId) or in the Viewport slot;
// DestroyStressGpu at exit, before DestroyEditorGpu.

#pragma once

#include <vector>

#include "Core/BasicTypes.h"
#include "Editor/EditorGpu.h"
#include "Editor/StressPanel.h"
#include "Render/Renderer.h"

struct SDL_Renderer;
struct SDL_Texture;

namespace editor
{
	inline constexpr u32 STRESS_PICTURE_WIDTH = 640;
	// 16:9, the aspect the panel's camera is built for
	inline constexpr u32 STRESS_PICTURE_HEIGHT = 360;

	struct StressGpu
	{
		// creation was attempted (a failure is not retried every frame)
		bool m_HasTriedCreate = false;
		bool m_IsReady = false;
		render::Renderer m_Renderer;
		// the instance count the renderer's GPU tables were built for
		u32 m_RendererInstanceCount = 0;
		SDL_Texture* m_Texture = nullptr;
		std::vector<u8> m_Pixels;
		// the renderer's own numbers for the last picture (draws, GPU time)
		render::FrameStats m_Stats;
		u32 m_PictureCount = 0;
	};

	// Renders one picture of `panel`'s scene and returns the texture (nullptr without a GPU, or while the panel has no scene).
	SDL_Texture* UpdateStressGpu
	(
		StressGpu& gpu,
		EditorGpu& editorGpu,
		SDL_Renderer* renderer,
		StressPanel& panel
	);

	// `editorGpu` must still hold the device the renderer was made on.
	void DestroyStressGpu(StressGpu& gpu, EditorGpu& editorGpu);
} // namespace editor
