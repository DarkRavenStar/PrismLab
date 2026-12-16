// Source/Editor/EditorGPU.h
// The editor's one GPU device and one shader service, shared by the panels that draw with the GPU: the Model Viewer picture
// (ModelViewerGPU.h), the renderer stress picture (StressGPU.h) and the material preview of the Viewport (render::EditorPreview,
// through UpdateEditorPreviewGPU). Each part is created when the first panel asks for it, so a run that shows none of those
// panels creates no device, and the device is tried once: after a failure every panel keeps its fallback.
// Each panel records its own frames (render::BeginFrame / EndFrame) on the shared device, one after another on the main thread.
//
// USAGE (main.cpp): set m_Context and call AttachEditorGPURenderer before the first panel update; at exit destroy every panel's
// GPU state first, then call DestroyEditorGPU, which destroys the shader service and then the device (before the SDL_Renderer).
//
// Zero readback: with SDL's "gpu" renderer the device adopts that renderer's SDL_GPUDevice, so the panels hand their colour
// targets straight to ImGui (render::WrapSdlGPUTexture). Any other renderer keeps a device of its own and the readback path.

#pragma once

#include <string>

#include "Core/BasicTypes.h"
#include "Material/ShaderService.h"
#include "Render/Device.h"
#include "Render/EditorPreview.h"
#include "Render/RenderSystems.h"
#include "Render/Renderer.h"

struct SDL_Window;
struct SDL_GPUDevice;
struct SDL_Renderer;
struct SDL_Texture;

namespace editor
{
	struct EditorGPU
	{
		// set by the application before the first panel update (its job system)
		render::RenderContext m_Context;
		// The SDL renderer's own GPU device when it is the "gpu" renderer (AttachEditorGPURenderer), adopted by m_Device on
		// creation; nullptr = m_Device creates (and owns) a device of its own. Not owned.
		SDL_GPUDevice* m_ExternalSdlGpuDevice = nullptr;
		// When non-null (AttachEditorGPUWindow), m_Device is created as native Vulkan with presentation enabled for this
		// SDL_WINDOW_VULKAN window. Not owned; must outlive EditorGPU.
		SDL_Window* m_PresentationWindow = nullptr;
		render::Device m_Device;
		// compiles material HLSL on the job system's blocking lane
		material::ShaderService* m_ShaderService = nullptr;
		// the fixed forward shaders, in the format the device takes
		render::ShaderBlobs m_ShaderBlobs;
		u32 m_DeviceCreateCount = 0; // render::CreateDevice calls so far
		bool m_HasTriedCreate = false; // device creation was attempted (a failure is not retried)
		bool m_IsReady = false; // m_Device exists
		bool m_HasTriedShaderBlobs = false;
		bool m_HasShaderBlobs = false;
	};

	// Remembers the GPU device of `renderer` when it is SDL's "gpu" renderer, for the device to adopt when the first panel asks
	// for it (nothing is created here). The renderer must outlive the EditorGPU (DestroyEditorGPU first).
	void AttachEditorGPURenderer(EditorGPU& gpu, SDL_Renderer* renderer);

	// Remembers the SDL_WINDOW_VULKAN window for unified native Vulkan presentation. The window must outlive EditorGPU.
	void AttachEditorGPUWindow(EditorGPU& gpu, SDL_Window* window);

	// Creates the device on the first call; false when it could not be created.
	bool EnsureEditorGPU(EditorGPU& gpu);

	// Reads the fixed shaders on the first call; false without a device or when they cannot be read.
	bool EnsureEditorShaderBlobs(EditorGPU& gpu);

	// The shader service, created on the first call.
	material::ShaderService& EnsureEditorShaderService(EditorGPU& gpu);

	// render::UpdateEditorPreview with `preview` on the shared device and shader service: the first call creates it on them.
	// A preview that cannot compile (no DXC) asks for no device. `error` is set to the preview's own compile error text (no copy;
	// valid until the next call).
	SDL_Texture* UpdateEditorPreviewGPU
	(
		EditorGPU& gpu,
		render::EditorPreview& preview,
		SDL_Renderer* renderer,
		const render::EditorPreviewInput& input,
		render::MaterialProgramState& state,
		const std::string*& error
	);

	// The shader service, then the device. Destroy every panel's GPU state before this.
	void DestroyEditorGPU(EditorGPU& gpu);
} // namespace editor
