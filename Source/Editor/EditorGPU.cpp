// Source/Editor/EditorGPU.cpp
// The shared device, fixed shaders and shader service, each created the first time a panel asks.
#include "Editor/EditorGPU.h"

#include "Core/Log.h"
#include "Render/ShaderBlobs.h"
#include "Render/UI/SdlTextureUpload.h"

namespace editor
{
	void AttachEditorGPURenderer(EditorGPU& gpu, SDL_Renderer* renderer)
	{
		gpu.m_ExternalSdlGpuDevice = render::GetSdlRendererGPUDevice(renderer);
	}

	void AttachEditorGPUWindow(EditorGPU& gpu, SDL_Window* window)
	{
		gpu.m_PresentationWindow = window;
		gpu.m_ExternalSdlGpuDevice = nullptr;
	}

	bool EnsureEditorGPU(EditorGPU& gpu)
	{
		if (!gpu.m_HasTriedCreate)
		{
			gpu.m_HasTriedCreate = true;
			++gpu.m_DeviceCreateCount;
			render::DeviceDesc desc;
			desc.m_ExternalSdlGpuDevice = gpu.m_ExternalSdlGpuDevice;

			if (gpu.m_PresentationWindow != nullptr)
			{
				desc.m_Backend = "vulkan";
				desc.m_PresentationWindow = gpu.m_PresentationWindow;
			}

			gpu.m_IsReady = render::CreateDevice(gpu.m_Device, desc);

			if (!gpu.m_IsReady && gpu.m_ExternalSdlGpuDevice != nullptr)
			{
				// The renderer's device cannot take the shaders: a device of its own, and the panels read back as before.
				CORE_LOG_INFO
				(
					"editor gpu: the SDL renderer's GPU device was not adopted; using a device of its own"
				);

				gpu.m_ExternalSdlGpuDevice = nullptr;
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
			gpu.m_HasShaderBlobs = render::LoadShaderBlobs
			(
				shaderDirectory,
				render::UsesSpirvShaders(gpu.m_Device),
				gpu.m_ShaderBlobs
			);
		}

		return gpu.m_HasShaderBlobs;
	}

	material::ShaderService& EnsureEditorShaderService(EditorGPU& gpu)
	{
		if (gpu.m_ShaderService == nullptr)
		{
			gpu.m_ShaderService = material::ShaderServiceCreate
			(
				{ .m_DxilFolder = material::FindDxilFolder() },
				gpu.m_Context.m_Jobs
			);
#if defined(__ANDROID__) || defined(__OHOS__)
			material::SetPackagedShaderReader
			(
				*gpu.m_ShaderService,
				render::ReadPackagedPreviewShader
			);
#endif
		}

		return *gpu.m_ShaderService;
	}

	SDL_Texture* UpdateEditorPreviewGPU(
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
			render::CreateEditorPreview
			(
				preview,
				gpu.m_Device,
				gpu.m_ShaderBlobs,
				EnsureEditorShaderService(gpu),
				gpu.m_Context
			);
		}

		SDL_Texture* texture = render::UpdateEditorPreview(preview, renderer, input);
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
