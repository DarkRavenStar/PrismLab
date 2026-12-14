// Source/Editor/EditorGpu.h
// The editor's one GPU device and one shader service, shared by the panels that draw with the GPU: the Model Viewer picture
// (ModelViewerGpu.h), the renderer stress picture (StressGPU.h) and the material preview of the Viewport (render::EditorPreview,
// through UpdateEditorPreviewGpu). Each part is created when the first panel asks for it, so a run that shows none of those
// panels creates no device, and the device is tried once: after a failure every panel keeps its fallback.
// Each panel records its own frames (render::BeginFrame / EndFrame) on the shared device, one after another on the main thread.
//
// USAGE (main.cpp): set m_Context and call AttachEditorGpuRenderer before the first panel update; at exit destroy every panel's
// GPU state first, then call DestroyEditorGpu, which destroys the shader service and then the device (before the SDL_Renderer).
//
// Zero readback: with SDL's "gpu" renderer the device adopts that renderer's SDL_GPUDevice, so the panels hand their colour
// targets straight to ImGui (render::WrapSdlGpuTexture). Any other renderer keeps a device of its own and the readback path.

#pragma once

#include <string>

#include "Core/BasicTypes.h"
#include "Material/ShaderService.h"
#include "Render/Device.h"
#include "Render/EditorPreview.h"
#include "Render/RenderSystems.h"
#include "Render/Renderer.h"

struct SDL_GPUDevice;
struct SDL_Renderer;
struct SDL_Texture;

namespace editor
{
	struct EditorGpu
	{
		// set by the application before the first panel update (its job system)
		render::RenderContext m_Context;
		// The SDL renderer's own GPU device when it is the "gpu" renderer (AttachEditorGpuRenderer), adopted by m_Device on
		// creation; nullptr = m_Device creates (and owns) a device of its own. Not owned.
		SDL_GPUDevice* m_ExternalSdlGpuDevice = nullptr;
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
	// for it (nothing is created here). The renderer must outlive the EditorGpu (DestroyEditorGpu first).
	void AttachEditorGpuRenderer(EditorGpu& gpu, SDL_Renderer* renderer);

	// Creates the device on the first call; false when it could not be created.
	bool EnsureEditorGpu(EditorGpu& gpu);

	// Reads the fixed shaders on the first call; false without a device or when they cannot be read.
	bool EnsureEditorShaderBlobs(EditorGpu& gpu);

	// The shader service, created on the first call.
	material::ShaderService& EnsureEditorShaderService(EditorGpu& gpu);

	// render::UpdateEditorPreview with `preview` on the shared device and shader service: the first call creates it on them.
	// A preview that cannot compile (no DXC) asks for no device. `error` is set to the preview's own compile error text (no copy;
	// valid until the next call).
	SDL_Texture* UpdateEditorPreviewGpu
	(
		EditorGpu& gpu,
		render::EditorPreview& preview,
		SDL_Renderer* renderer,
		const render::EditorPreviewInput& input,
		render::MaterialProgramState& state,
		const std::string*& error
	);

	// The shader service, then the device. Destroy every panel's GPU state before this.
	void DestroyEditorGpu(EditorGpu& gpu);
} // namespace editor
