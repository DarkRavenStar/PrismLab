// Source/Editor/EditorGPU.h
// The editor's one GPU device and one shader service, shared by the panels that draw with the GPU.
//
// Who shares them:
//   - The Model Viewer picture (ModelViewerGPU.h).
//   - The renderer stress picture (StressGPU.h).
//   - The material preview of the Viewport (render::EditorPreview, through UpdateEditorPreviewGPU).
//
// Lifetime and threads:
//   - Each part is created when the first panel asks for it, so a run that shows none of those panels creates no device.
//   - The device is tried once: after a failure every panel keeps its fallback.
//   - Each panel records its own frames (render::BeginFrame / EndFrame) on the shared device.
//   - They record one after another on the main thread.
//
// USAGE (EditorHostFrameLoop.cpp):
//   - Set m_Context and call AttachEditorGPURenderer before the first panel update.
//   - At exit destroy every panel's GPU state first, then call DestroyEditorGPU.
//   - DestroyEditorGPU destroys the shader service and then the device (before the SDL_Renderer).
//
// Zero readback:
//   - With SDL's "gpu" renderer the device adopts that renderer's SDL_GPUDevice.
//   - So the panels hand their colour targets straight to ImGui (render::WrapSDLGPUTexture).
//   - Any other renderer keeps a device of its own and the readback path.
//
// Culling:
//   - Every render::Renderer the editor makes (the stress picture, the material preview) takes the same path.
//   - It is chosen once at the first of them like PrismLabRender's --cull (ConfigureEditorRendererCulling).
//
// Automatic choice:
//   - `auto` probes the device and lets render::ChooseCullMode decide.
//   - That is GPU-driven culling from GPU_CULL_MIN_INSTANCES on desktop, and at any size on mobile.
//   - On mobile the one-instance material preview still keeps AUTO's crossover.
//
// Forced paths and fallback:
//   - `cpu` and `gpu` force one path.
//   - A device without indirect draw, or a GPU culler that cannot be created, leaves that renderer on the CPU path.
//   - That is logged once, and a later renderer tries again.
//
// Also:
//   - Each drawn frame counts the path it took (NoteEditorRendererFrame).
//   - Occlusion stays off.

#pragma once

#include <cstring>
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
	// The --cull values (render::ChooseCullMode reads the same words).
	inline constexpr const char* CPU_CULL_REQUEST = "cpu";
	inline constexpr const char* GPU_CULL_REQUEST = "gpu";
	inline constexpr const char* AUTO_CULL_REQUEST = "auto"; // the default

	// How many instances a renderer draws: under --cull auto on a device where the probe picks the GPU path at every size
	// (mobile, measured at 10,000 instances on one Mali GPU), a renderer of a few instances keeps AUTO's crossover, so it stays on
	// the CPU path.
	enum class RendererSceneSize : u8
	{
		FEW_INSTANCES, // the material preview: one instance
		MANY_INSTANCES, // the stress picture: 1,000 to 400,000 instances
	};

	// True for "cpu", "gpu" and "auto".
	inline bool IsCullRequest(const char* request)
	{
		if (request == nullptr)
		{
			return false;
		}

		const bool isCpuRequest = std::strcmp(request, CPU_CULL_REQUEST) == 0;
		const bool isGpuRequest = std::strcmp(request, GPU_CULL_REQUEST) == 0;
		const bool isAutoRequest = std::strcmp(request, AUTO_CULL_REQUEST) == 0;

		return isCpuRequest || isGpuRequest || isAutoRequest;
	}

	struct EditorGPU
	{
		// set by the application before the first panel update (its job system)
		render::RenderContext m_Context;
		// --cull: CPU_CULL_REQUEST, GPU_CULL_REQUEST or AUTO_CULL_REQUEST; set by the application before the first panel update.
		// Not owned.
		const char* m_CullRequest = AUTO_CULL_REQUEST;
		// The path every editor renderer takes, chosen at the first one (ConfigureEditorRendererCulling).
		bool m_HasChosenCullMode = false;
		render::CullMode m_CullMode = render::CullMode::CPU;
		// the device has no indirect draw: the GPU path cannot run, every renderer takes the CPU path (a missing capability)
		bool m_IsIndirectDrawMissing = false;
		// GPU cullers that could not be created on a device with indirect draw (an unexpected failure; the first is logged)
		u32 m_GpuCullerFailureCount = 0;
		u32 m_RendererCount = 0; // renderers given their culling path so far
		u32 m_GpuCullerCount = 0; // of them, the ones that got a GPU culler
		// frames the editor's renderers drew, by the path each took (Renderer::m_DidLastFrameUseGpuCulling)
		u32 m_GpuCulledFrameCount = 0;
		u32 m_CpuCulledFrameCount = 0;
		// The SDL renderer's own GPU device when it is the "gpu" renderer (AttachEditorGPURenderer), adopted by m_Device on
		// creation; nullptr = m_Device creates (and owns) a device of its own. Not owned.
		SDL_GPUDevice* m_ExternalSDLGPUDevice = nullptr;
		// When non-null (AttachEditorGPUWindow), m_Device is created as native Vulkan with presentation enabled for this
		// SDL_WINDOW_VULKAN window. Not owned; must outlive EditorGPU.
		SDL_Window* m_PresentationWindow = nullptr;
		// render::DeviceDesc::m_Backend for the device this creates (nullptr = the renderer's own choice). A name the renderer
		// does not know makes CreateDevice fail on every machine, which is how a test reaches the failed-creation path. Ignored
		// while m_PresentationWindow is set (native Vulkan is required then). Not owned.
		const char* m_BackendRequest = nullptr;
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

	// Gives `renderer`, just created on gpu.m_Device, the editor's culling path: the first call chooses it (m_CullRequest; auto
	// probes the device, render::ProbeGPUCulling), then GPU or AUTO create the renderer's GPU culler (render::EnableGPUCulling).
	// Without indirect draw, or when the culler cannot be created, the renderer takes the CPU path.
	void ConfigureEditorRendererCulling(EditorGPU& gpu, render::Renderer& renderer, RendererSceneSize sceneSize);

	// Counts a frame `renderer` has just drawn by the path it took. Call once per drawn frame.
	void NoteEditorRendererFrame(EditorGPU& gpu, const render::Renderer& renderer);

	// The editor's culling policy for the Performance panel, e.g. "auto (gpu from 30000 rows)", into `text`; the path each
	// renderer took last is the renderer's (Renderer::m_DidLastFrameUseGpuCulling).
	void FormatEditorCulling(const EditorGPU& gpu, char* text, u32 capacity);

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
