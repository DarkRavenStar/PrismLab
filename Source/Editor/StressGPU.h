// Source/Editor/StressGPU.h
// The 3D picture of the renderer stress scene.
//
// How it works:
//   - A renderer on the editor's shared GPU device (EditorGPU.h) draws the panel's scene into an RGBA image.
//   - The scene is the lattice the Renderer Stress panel culls on the CPU, seen from the same orbiting camera.
//   - The image is copied to an SDL_Texture that ImGui draws, inside the Renderer Stress panel or in the Viewport slot.
//
// Who computes what:
//   - The picture is made by the renderer: render::RenderScene culls and draws the instance table itself.
//   - The panel's CPU numbers come from the CPU path.
//
// Without a GPU (headless runs with no driver, no compiled shaders):
//   - UpdateStressGPU returns nullptr and the panel keeps the top-down map.
//
// Size:
//   - The picture follows the size it is shown at (StressPictureRequest: the panel's picture area or the Viewport).
//   - It is clamped to [STRESS_PICTURE_MIN_SIDE, STRESS_PICTURE_MAX_SIDE] per side.
//   - It is resized only after the panel settles (render::PanelRenderSize hysteresis).
//
// Effect:
//   - So a 4K capture shows a 4K picture instead of a stretched 640 x 360 one.
//   - The camera takes the picture's aspect.
//
// USAGE (EditorHostPictures.cpp, once per frame, after DrawWorkspace):
//   - `if (workspace.m_StressPanel.m_WantsPicture)` call UpdateStressGPU.
//   - Pass it the EditorGPU, the panel, the SDL_Renderer and the StressPictureRequest size.
//   - Then store the texture (m_Width x m_Height) in the panel (m_TextureId) or in the Viewport slot.
//   - At exit call DestroyStressGPU, before DestroyEditorGPU.
//
// Lifetime:
//   - The returned texture stays valid until the next UpdateStressGPU call returns.
//   - So ImGui draw data recorded with the last frame's texture still renders after a resize.
//   - DrawWorkspace runs before this.

#pragma once

#include <bit>
#include <vector>

#include "Core/BasicTypes.h"
#include "Core/Hash.h"
#include "Editor/StressPanel.h"
#include "Render/ParticleSystem.h"
#include "Render/Renderer.h"

struct SDL_Renderer;
struct SDL_Texture;

namespace editor
{
	struct EditorGPU;

	// Everything the picture of UpdateStressGPU depends on. While none of it changes, the picture on the texture is still
	// right, so the renderer is not run and nothing is read back or uploaded (the readback waits for the GPU's fence). The
	// scene's instances do not move after a build, so StressPanel::m_SceneSerial, which names the build, stands for all of
	// them.
	struct StressPictureKey
	{
		u32 m_SceneSerial = 0;
		u32 m_InstanceCount = 0;
		f32 m_OrbitAngle = 0.0f;
		u32 m_Width = 0;
		u32 m_Height = 0;
		f32 m_CpuLodMaxErrorPixels = 0.0f; // the thermal scale of the host changes them
		f32 m_GpuLodMaxErrorPixels = 0.0f;
		// counts the renderers made: a new one has drawn nothing yet
		u32 m_RendererSerial = 0;
		u32 m_ParticleCount = 0; // 0 = no particles
		u32 m_CullChoice = 0; // editor::StressCullChoice
	};

	// 64-bit hash of every field (bit patterns for the floats), equal for equal keys.
	inline u64 HashStressPicture(const StressPictureKey& key)
	{
		const u32 words[] =
		{
			key.m_SceneSerial,
			key.m_InstanceCount,
			std::bit_cast<u32>(key.m_OrbitAngle),
			key.m_Width,
			key.m_Height,
			std::bit_cast<u32>(key.m_CpuLodMaxErrorPixels),
			std::bit_cast<u32>(key.m_GpuLodMaxErrorPixels),
			key.m_RendererSerial,
			key.m_ParticleCount,
			key.m_CullChoice,
		};

		return core::Fnv1a64Bytes(words, sizeof words);
	}

	struct StressGPU
	{
		// creation was attempted (a failure is not retried every frame)
		bool m_HasTriedCreate = false;
		bool m_IsReady = false;
		render::Renderer m_Renderer;
		// the instance count the renderer's GPU tables were built for
		u32 m_RendererInstanceCount = 0;
		// the culling the editor set up for this renderer: what the panel's Auto goes back to
		render::CullMode m_ConfiguredCullMode = render::CullMode::CPU;
		// the panel's particle fountain (m_Renderer.m_Particles points here while it is drawn), the count and the renderer it
		// was made for
		render::ParticleSystem m_Particles;
		u32 m_ParticleCount = 0;
		u32 m_ParticleRendererSerial = 0;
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
		// The picture m_Texture holds: HashStressPicture of the key it was rendered for. A frame whose key hashes the same renders nothing.
		bool m_HasPicture = false;
		u64 m_PictureHash = 0;
		u32 m_RendererSerial = 0;
		// m_Texture wraps the renderer's colour target (render::WrapSDLGPUTexture) instead of holding a CPU readback copy:
		// it must be retired for one frame before resizing or destroying m_Renderer so ImGui never reads a freed texture.
		bool m_UsesZeroReadback = false;
		// set if WrapSDLGPUTexture fails on this renderer so subsequent frames use the CPU readback fallback directly
		bool m_IsZeroReadbackDisabled = false;
	};

	// True when the picture on the texture is already the one for `key`.
	inline bool IsStressPictureCurrent(const StressGPU& gpu, const StressPictureKey& key)
	{
		if (!gpu.m_HasPicture)
		{
			return false;
		}

		return gpu.m_PictureHash == HashStressPicture(key);
	}

	// Renders one picture of `panel`'s scene at the tracked size for `request` (StressPictureRequest; 0 x 0 keeps the current
	// size) and returns the texture, m_Width x m_Height (nullptr without a GPU, or while the panel has no scene).
	SDL_Texture* UpdateStressGPU
	(
		StressGPU& gpu,
		EditorGPU& editorGpu,
		SDL_Renderer* renderer,
		StressPanel& panel,
		StressPictureSize request
	);

	// InvalidateModelViewerPicture (ModelViewerGPU.h) for the stress picture.
	void InvalidateStressPicture(StressGPU& gpu);

	// `editorGpu` must still hold the device the renderer was made on.
	void DestroyStressGPU(StressGPU& gpu, EditorGPU& editorGpu);
} // namespace editor
