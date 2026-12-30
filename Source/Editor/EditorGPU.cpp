// Source/Editor/EditorGPU.cpp
// The shared device, fixed shaders and shader service, each created the first time a panel asks.

#include "Editor/EditorGPU.h"

#include <cstdio>

#include "SDL3/SDL_filesystem.h"

#include "Core/Log.h"
#include "Render/GPUCuller.h"
#include "Render/ShaderBlobs.h" // IWYU pragma: keep, used on Android and OpenHarmony/HarmonyOS
#include "Render/UI/SDLTextureUpload.h"

namespace
{
	const char* CullModeName(render::CullMode mode)
	{
		switch (mode)
		{
			case render::CullMode::GPU: return "gpu";
			case render::CullMode::AUTO: return "auto";
			default: return "cpu";
		}
	}

	// The editor's culling path, once: --cull cpu and gpu as asked; auto (the default) follows the device's probe, as
	// PrismLabRender's --cull auto does (render::ChooseCullMode).
	void ChooseEditorCullMode(editor::EditorGPU& gpu, const char* shaderDirectory)
	{
		gpu.m_HasChosenCullMode = true;
		// only auto reads the probe; cpu and gpu do not run it
		render::GPUCullingProbe probe = { .m_Reason = "not probed" };

		if (std::strcmp(gpu.m_CullRequest, editor::AUTO_CULL_REQUEST) == 0)
		{
			probe = render::ProbeGPUCulling(gpu.m_Device, shaderDirectory);
		}

		gpu.m_CullMode = render::ChooseCullMode(gpu.m_CullRequest, probe);
		const char* const modeName = CullModeName(gpu.m_CullMode);
		CORE_LOG_INFO("editor culling: %s (--cull %s; probe: %s)", modeName, gpu.m_CullRequest, probe.m_Reason);
	}
} // namespace

namespace editor
{
	void AttachEditorGPURenderer(EditorGPU& gpu, SDL_Renderer* renderer)
	{
		gpu.m_ExternalSDLGPUDevice = render::GetSDLRendererGPUDevice(renderer);
	}

	void AttachEditorGPUWindow(EditorGPU& gpu, SDL_Window* window)
	{
		gpu.m_PresentationWindow = window;
		gpu.m_ExternalSDLGPUDevice = nullptr;
	}

	bool EnsureEditorGPU(EditorGPU& gpu)
	{
		if (!gpu.m_HasTriedCreate)
		{
			gpu.m_HasTriedCreate = true;
			++gpu.m_DeviceCreateCount;
			render::DeviceDesc desc;
			desc.m_ExternalSDLGPUDevice = gpu.m_ExternalSDLGPUDevice;
			desc.m_Backend = gpu.m_BackendRequest;

			if (gpu.m_PresentationWindow != nullptr)
			{
				desc.m_Backend = "vulkan";
				desc.m_PresentationWindow = gpu.m_PresentationWindow;
			}

			gpu.m_IsReady = render::CreateDevice(gpu.m_Device, desc);

			if (!gpu.m_IsReady && gpu.m_ExternalSDLGPUDevice != nullptr)
			{
				// Adopting the renderer's device failed: the editor tries a device of its own and reads the panels back.
				CORE_LOG_INFO("editor gpu: the SDL renderer's GPU device was not adopted; using a device of its own");

				gpu.m_ExternalSDLGPUDevice = nullptr;
				++gpu.m_DeviceCreateCount;
				gpu.m_IsReady = render::CreateDevice(gpu.m_Device, {});
			}
		}

		return gpu.m_IsReady;
	}

	bool EnsureEditorShaderBlobs(EditorGPU& gpu)
	{
		if (!EnsureEditorGPU(gpu))
		{
			return false;
		}

		if (!gpu.m_HasTriedShaderBlobs)
		{
			gpu.m_HasTriedShaderBlobs = true;
			char shaderDirectory[512];
			render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
			gpu.m_HasShaderBlobs =
				render::LoadShaderBlobs(shaderDirectory, render::UsesSPIRVShaders(gpu.m_Device), gpu.m_ShaderBlobs);
		}

		return gpu.m_HasShaderBlobs;
	}

	material::ShaderService& EnsureEditorShaderService(EditorGPU& gpu)
	{
		if (gpu.m_ShaderService == nullptr)
		{
			const char* programFolder = SDL_GetBasePath(); // null when the platform has none

			gpu.m_ShaderService = material::ShaderServiceCreate
			(
				{
					.m_DxilFolder = material::FindDxilFolder(),
					.m_PackagedCompilerFolder = programFolder != nullptr ? programFolder : "",
				},
				gpu.m_Context.m_Jobs
			);
#if defined(__ANDROID__) || defined(__OHOS__)
			material::SetPackagedShaderReader(*gpu.m_ShaderService, render::ReadPackagedPreviewShader);
#endif
		}

		return *gpu.m_ShaderService;
	}

	void ConfigureEditorRendererCulling(EditorGPU& gpu, render::Renderer& renderer, RendererSceneSize sceneSize)
	{
		char shaderDirectory[512];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);

		if (!gpu.m_HasChosenCullMode)
		{
			ChooseEditorCullMode(gpu, shaderDirectory);
		}

		++gpu.m_RendererCount;
		renderer.m_CullMode = gpu.m_CullMode;
		// The probe's "GPU at every size" (mobile) was measured at 10,000 instances: a renderer of a few instances keeps AUTO's
		// crossover under --cull auto. A forced --cull gpu stays GPU.
		const bool isAutoRequest = std::strcmp(gpu.m_CullRequest, AUTO_CULL_REQUEST) == 0;
		const bool isFewInstances = sceneSize == RendererSceneSize::FEW_INSTANCES;

		if (isAutoRequest && isFewInstances && renderer.m_CullMode == render::CullMode::GPU)
		{
			renderer.m_CullMode = render::CullMode::AUTO;
		}

		if (renderer.m_CullMode == render::CullMode::CPU)
		{
			return;
		}

		// The GPU path draws from indirect arguments: a device without indirect draw cannot run it, whatever --cull says.
		if (!gpu.m_Device.m_Capabilities.m_SupportsIndirectDraw)
		{
			renderer.m_CullMode = render::CullMode::CPU;

			if (!gpu.m_IsIndirectDrawMissing)
			{
				CORE_LOG_WARNING("editor culling: the device has no indirect draw; using the CPU path");
			}

			gpu.m_IsIndirectDrawMissing = true;

			return;
		}

		if (render::EnableGPUCulling(renderer, shaderDirectory))
		{
			++gpu.m_GpuCullerCount;

			return;
		}

		// Possibly a passing shortage (memory, descriptors): this renderer takes the CPU path, a later one tries again.
		renderer.m_CullMode = render::CullMode::CPU;
		++gpu.m_GpuCullerFailureCount;

		if (gpu.m_GpuCullerFailureCount == 1)
		{
			CORE_LOG_WARNING("editor culling: GPU culler not created (shaders: %s); CPU path", shaderDirectory);
		}
	}

	void NoteEditorRendererFrame(EditorGPU& gpu, const render::Renderer& renderer)
	{
		if (renderer.m_DidLastFrameUseGpuCulling)
		{
			++gpu.m_GpuCulledFrameCount;
		}
		else
		{
			++gpu.m_CpuCulledFrameCount;
		}
	}

	void FormatEditorCulling(const EditorGPU& gpu, char* text, u32 capacity)
	{
		if (!gpu.m_HasChosenCullMode)
		{
			std::snprintf(text, capacity, "%s (no renderer yet)", gpu.m_CullRequest);

			return;
		}

		if (gpu.m_IsIndirectDrawMissing)
		{
			std::snprintf(text, capacity, "cpu (no indirect draw)");

			return;
		}

		if (gpu.m_CullMode == render::CullMode::AUTO)
		{
			std::snprintf(text, capacity, "auto (gpu from %u rows)", render::GPU_CULL_MIN_INSTANCES);

			return;
		}

		std::snprintf(text, capacity, "%s", CullModeName(gpu.m_CullMode));
	}

	SDL_Texture* UpdateEditorPreviewGPU
	(
		EditorGPU& gpu,
		render::EditorPreview& preview,
		SDL_Renderer* renderer,
		const render::EditorPreviewInput& input,
		render::MaterialProgramState& state,
		const std::string*& error
	)
	{
		bool shouldCreatePreview = !preview.m_HasTriedCreate;

		if (shouldCreatePreview)
		{
			shouldCreatePreview = render::BeginEditorPreviewCreate(preview);
		}

		if (shouldCreatePreview)
		{
			shouldCreatePreview = EnsureEditorShaderBlobs(gpu);
		}

		if (shouldCreatePreview)
		{
			shouldCreatePreview = render::CreateEditorPreview
			(
				preview,
				gpu.m_Device,
				gpu.m_ShaderBlobs,
				EnsureEditorShaderService(gpu),
				gpu.m_Context
			);
		}

		if (shouldCreatePreview)
		{
			ConfigureEditorRendererCulling(gpu, preview.m_Preview.m_Renderer, RendererSceneSize::FEW_INSTANCES);
		}

		const u32 renderCountBefore = preview.m_RenderCount;
		SDL_Texture* texture = render::UpdateEditorPreview(preview, renderer, input);

		if (preview.m_RenderCount != renderCountBefore)
		{
			NoteEditorRendererFrame(gpu, preview.m_Preview.m_Renderer);
		}

		state = preview.m_Program.m_Compile.m_State;
		error = &preview.m_Program.m_Compile.m_Error;

		return texture;
	}

	void DestroyEditorGPU(EditorGPU& gpu)
	{
		if (gpu.m_ShaderService != nullptr)
		{
			material::ShaderServiceDestroy(gpu.m_ShaderService);
		}

		if (gpu.m_IsReady)
		{
			render::DestroyDevice(gpu.m_Device);
		}

		gpu = EditorGPU{};
	}
} // namespace editor
