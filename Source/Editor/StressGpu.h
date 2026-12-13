// Source/Editor/StressGpu.h
// The 3D picture of the renderer stress scene: a renderer on the editor's shared GPU device (EditorGpu.h) draws the panel's
// scene (the lattice the Renderer Stress panel culls on the CPU) from the same orbiting camera into an RGBA image, and the
// image is copied to an SDL_Texture that ImGui draws, either inside the Renderer Stress panel or in the Viewport slot.
//
// The picture is made by the renderer (render::RenderScene culls and draws the instance table itself); the panel's CPU
// numbers come from the CPU path. Without a GPU (headless runs with no driver, no
// compiled shaders) UpdateStressGpu returns nullptr and the panel keeps the top-down map.
//
// The picture follows the size it is shown at (StressPictureRequest: the panel's picture area or the Viewport), clamped to
// [STRESS_PICTURE_MIN_SIDE, STRESS_PICTURE_MAX_SIDE] per side and resized only after the panel settles (render::PanelRenderSize
// hysteresis), so a 4K capture shows a 4K picture instead of a stretched 640 x 360 one. The camera takes the picture's aspect.
//
// USAGE (main.cpp, once per frame, after DrawWorkspace): `if (workspace.m_StressPanel.m_WantsPicture)` call UpdateStressGpu with the
// EditorGpu, the panel, the SDL_Renderer and the StressPictureRequest size, then store the texture (m_Width x m_Height) in the
// panel (m_TextureId) or in the Viewport slot; DestroyStressGpu at exit, before DestroyEditorGpu.
// The returned texture stays valid until the next UpdateStressGpu call returns, so ImGui draw data recorded with the last
// frame's texture (DrawWorkspace runs before this) still renders after a resize.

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
	struct StressGpu
	{
		// creation was attempted (a failure is not retried every frame)
		bool m_HasTriedCreate = false;
		bool m_IsReady = false;
		render::Renderer m_Renderer;
		// the instance count the renderer's GPU tables were built for
		u32 m_RendererInstanceCount = 0;
		SDL_Texture* m_Texture = nullptr;
		// the texture a resize replaced: ImGui may still draw it this frame, so it goes at the next update
		SDL_Texture* m_RetiredTexture = nullptr;
		std::vector<u8> m_Pixels;
		// follows StressPictureRequest; the size of the renderer's target, m_Pixels and m_Texture
		render::PanelRenderSizeTracker m_SizeTracker = MakeStressPictureSizeTracker();
		u32 m_Width = STRESS_PICTURE_WIDTH;
		u32 m_Height = STRESS_PICTURE_HEIGHT;
		// a size the renderer could not be resized to: not tried (nor warned about) again until another size is asked for
		render::RefusedRenderSize m_RefusedSize;
		// the renderer's own numbers for the last picture (draws, GPU time)
		render::FrameStats m_Stats;
		u32 m_PictureCount = 0;
	};

	// Renders one picture of `panel`'s scene at the tracked size for `request` (StressPictureRequest; 0 x 0 keeps the current
	// size) and returns the texture, m_Width x m_Height (nullptr without a GPU, or while the panel has no scene).
	SDL_Texture* UpdateStressGpu
	(
		StressGpu& gpu,
		EditorGpu& editorGpu,
		SDL_Renderer* renderer,
		StressPanel& panel,
		StressPictureSize request
	);

	// `editorGpu` must still hold the device the renderer was made on.
	void DestroyStressGpu(StressGpu& gpu, EditorGpu& editorGpu);
} // namespace editor
