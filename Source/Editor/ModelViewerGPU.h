// Source/Editor/ModelViewerGPU.h
// The picture of the Model Viewer panel.
//
// How it works:
//   - A render::ModelViewer on the editor's shared GPU device (EditorGPU.h) draws the model the panel asks for.
//   - The model is a glTF file, or the material-grid test model.
//   - An image based environment lights it: an .hdr or .exr file, or the procedural sky when none is chosen.
//   - The RGBA image is copied to an SDL_Texture that ImGui draws.
//
// Zero copy:
//   - It applies when the SDL_Renderer is SDL's "gpu" renderer and the editor's device adopted its SDL_GPUDevice (EditorGPU.h).
//   - Then nothing is copied: m_Texture wraps the viewer's colour target.
//
// Without a GPU or compiled shaders UpdateModelViewerGPU returns nullptr and the panel keeps its "no viewer" text.
//
// USAGE (EditorHostPictures.cpp, once per frame, after DrawWorkspace):
//   - `if (workspace.m_ModelViewerPanel.m_WantsPicture)` call UpdateModelViewerGPU.
//   - Pass it the EditorGPU, the panel and the SDL_Renderer, and store the texture in the panel.
//   - At exit call DestroyModelViewerGPU, before DestroyEditorGPU.

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "Editor/ModelLoad.h"
#include "Render/ModelViewer.h"
#include "Render/PanelRenderSize.h"
#include "Scene/ModelScene.h"

struct SDL_Renderer;
struct SDL_Texture;

namespace editor
{
	struct EditorGPU;
	struct MaterialResult;
	struct ModelViewerPanel;
	struct OutlinerPanel;

	// each side of the picture while the panel's size is unknown
	inline constexpr u32 MODEL_VIEWER_PICTURE_SIZE = 512;

	struct ModelViewerGPU
	{
		// creation was attempted (a failure is not retried every frame)
		bool m_HasTriedCreate = false;
		bool m_IsReady = false;
		bool m_IsLoaded = false; // the first model and environment were uploaded
		render::ModelViewer m_Viewer;
		core::Allocator m_Allocator{};
		u64 m_GraphVersion = 0; // MaterialResult::m_Version last submitted to the viewer
		u32 m_GraphDocumentSerial = 0; // ModelViewerPanel::m_MaterialDocumentSerial of that material
		// MaterialResult::m_Parameters last sent, to find value edits
		std::vector<f32> m_GraphParameters;
		SDL_Texture* m_Texture = nullptr;
		// a replaced m_Texture the last frame's ImGui draw data may still show: destroyed at the next update
		SDL_Texture* m_RetiredTexture = nullptr;
		std::vector<u8> m_Pixels; // the readback path's picture (empty under zero readback)
		// m_Texture wraps the viewer's colour target (render::WrapSDLGPUTexture) instead of holding a copy: it must go before
		// that target is replaced (resize) or destroyed.
		bool m_UsesZeroReadback = false;
		// follows the panel's m_PanelWidth / m_PanelHeight
		render::PanelRenderSizeTracker m_SizeTracker;
		render::RefusedRenderSize m_RefusedSize;
		// the size of the picture in m_Texture and m_Pixels
		u32 m_Width = MODEL_VIEWER_PICTURE_SIZE;
		u32 m_Height = MODEL_VIEWER_PICTURE_SIZE;
		// the lights made from the panel's list, replaced every frame
		std::vector<render::LightHandle> m_PanelLights;
		// the request's path the viewer currently holds ("" = the material grid)
		std::string m_LoadedModelPath;
		// the request's model path as the last update saw it: a change is a new choice
		std::string m_ChosenModelPath;
		// the request's m_ModelPickCount as the last update saw it
		u32 m_SeenModelPickCount = 0;
		// the load of m_LoadedModelPath failed: it is not tried again until that model is picked again
		bool m_HasModelLoadFailed = false;
		std::string m_LoadedEnvironmentPath;
		// the request's m_EnvironmentPickCount as the last update saw it
		u32 m_SeenEnvironmentPickCount = 0;
		// the load of m_LoadedEnvironmentPath failed: it is not tried again until it is picked again
		bool m_HasEnvironmentLoadFailed = false;
		// scratch: the scene's world matrix per model instance
		std::vector<core::Affine> m_SceneWorlds;
		std::vector<u8> m_SceneShown;
		u64 m_LastTicks = 0;
		// The picture m_Texture holds: render::HashViewerPicture of the render that made it. While m_HasPicture and the
		// number is the same, nothing is rendered, read back or uploaded.
		u64 m_PictureHash = 0;
		bool m_HasPicture = false;
		u64 m_RenderCount = 0; // pictures rendered and uploaded so far
		// the device's GPU time of the last picture (0 without timestamp queries)
		f32 m_GpuMilliseconds = 0.0f;
		// The background load in flight (ModelLoad.h): jobs write into it, so it stays at one address.
		std::unique_ptr<ModelLoad> m_ModelLoad;
		// compressed textures of background loads are kept here; empty = no cache
		std::string m_TextureCacheDirectory;
	};

	// Renders a picture for `panel`'s request when it would differ from the one the texture holds, and returns the texture
	// (nullptr without a GPU). Load errors go to panel.m_Status.
	// `material` is the open document's compiled material (nullptr when it has none); it is used when the request asks for it.
	// `outliner` (optional) is filled from the loaded model and sends its world matrices and visibility to the viewer.
	SDL_Texture* UpdateModelViewerGPU
	(
		ModelViewerGPU& gpu,
		EditorGPU& editorGpu,
		SDL_Renderer* renderer,
		ModelViewerPanel& panel,
		const MaterialResult* material,
		OutlinerPanel* outliner = nullptr,
		// With jobs, a model file loads in the background and the old picture stays meanwhile; nullptr loads inside this call.
		jobs::JobSystem* loadJobs = nullptr
	);

	// The window renderer lost what its textures held (SDL_EVENT_RENDER_DEVICE_RESET): the next update
	// renders and uploads again, into a new texture. Call it between two frames.
	void InvalidateModelViewerPicture(ModelViewerGPU& gpu);

	// `editorGpu` must still hold the device the viewer was made on.
	// `loadJobs` is the one given to UpdateModelViewerGPU: a load still in flight is canceled and waited for.
	void DestroyModelViewerGPU(ModelViewerGPU& gpu, EditorGPU& editorGpu, jobs::JobSystem* loadJobs = nullptr);
} // namespace editor
