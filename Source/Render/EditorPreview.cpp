// Source/Render/EditorPreview.cpp
// The editor's material preview: compiled program + SDL_Texture, updated from the document's published result, on the caller's
// device and shader service or on its own.
#include "EditorPreview.h"

#include "SDL3/SDL.h"

#include "Core/Log.h"
#include "Material/ShaderService.h"
#include "Render/ShaderBlobs.h"
#include "Ui/SdlTextureUpload.h"

namespace render
{
	namespace
	{
		constexpr u64 PREVIEW_MATERIAL_KEY =
			1; // the editor has one preview material; new versions supersede each other

		// A device, the fixed shaders and a shader service of the preview's own, then the preview on them.
		void CreateStandaloneEditorPreview(EditorPreview& preview)
		{
			if (!BeginEditorPreviewCreate(preview) || !CreateDevice(preview.m_OwnDevice, {}))
			{
				return;
			}
			char shaderDirectory[512];
			DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
			if (!LoadShaderBlobs(shaderDirectory, UsesSpirvShaders(preview.m_OwnDevice), preview.m_OwnBlobs))
			{
				DestroyDevice(preview.m_OwnDevice);
				return;
			}
			material::ShaderService* service =
				material::ShaderServiceCreate({ .m_DxilFolder = material::FindDxilFolder() }, preview.m_Context.m_Jobs);
#if defined(__ANDROID__) || defined(__OHOS__)
			material::SetPackagedShaderReader(*service, ReadPackagedPreviewShader);
#endif
			if (!CreateEditorPreview(preview, preview.m_OwnDevice, preview.m_OwnBlobs, *service, preview.m_Context))
			{
				material::ShaderServiceDestroy(service);
				DestroyDevice(preview.m_OwnDevice);
				return;
			}
			preview.m_OwnsGpu = true;
		}
	} // namespace

	bool BeginEditorPreviewCreate(EditorPreview& preview)
	{
		preview.m_HasTriedCreate = true;
		return true;
	}

	bool CreateEditorPreview(
		EditorPreview& preview,
		Device& device,
		const ShaderBlobs& blobs,
		material::ShaderService& service,
		const RenderContext& context
	)
	{
		preview.m_HasTriedCreate = true;
		preview.m_Context = context;
		if (!CreateMaterialPreview(preview.m_Preview, device, blobs, EDITOR_PREVIEW_SIZE, preview.m_Context))
		{
			return false;
		}
		preview.m_Device = &device;
		preview.m_Service = &service;
		SetPreviewProgram(preview.m_Preview, &preview.m_Program);
		preview.m_IsReady = true;
		return true;
	}

	SDL_Texture* UpdateEditorPreview(EditorPreview& preview, SDL_Renderer* renderer, const EditorPreviewInput& input)
	{
		if (!preview.m_HasTriedCreate)
		{
			CreateStandaloneEditorPreview(preview);
		}
		if (!preview.m_IsReady || input.m_Hlsl == nullptr || input.m_Parameters == nullptr ||
			input.m_ParameterPlaces == nullptr || input.m_Hlsl->empty())
		{
			return preview.m_Texture; // whatever was last good (nullptr at first)
		}
		SyncMaterial
		(
			preview.m_Program,
			preview.m_Feed,
			*preview.m_Device,
			*preview.m_Service,
			PREVIEW_MATERIAL_KEY,
			input.m_Version,
			*input.m_Hlsl,
			*input.m_Parameters,
			*input.m_ParameterPlaces
		);
		if (preview.m_Program.m_Compile.m_State == MaterialProgramState::FAILED && preview.m_Texture != nullptr)
		{
			return preview.m_Texture;
		}
		if (core::IsNullHandle(preview.m_Program.m_Pipelines.m_LitPipeline))
		{
			return preview.m_Texture; // first compile still running: nothing to draw with yet
		}
		if (input.m_Shape != preview.m_Preview.m_Shape)
		{
			SetPreviewShape(preview.m_Preview, input.m_Shape);
		}
		// The pipeline stamp changes when a compile finished (the new pipelines read the new parameter layout).
		const u32 stamp = preview.m_Program.m_Pipelines.m_LitPipeline.m_Index * 4096u +
			preview.m_Program.m_Pipelines.m_LitPipeline.m_Generation;
		const bool changed = preview.m_RenderedVersion != input.m_Version || stamp != preview.m_RenderedPipelineStamp ||
			preview.m_RenderedParameters != preview.m_Program.m_Compile.m_Parameters ||
			preview.m_RenderedYaw != input.m_Yaw || preview.m_RenderedCamera != input.m_Camera ||
			preview.m_RenderedShape != input.m_Shape || preview.m_Texture == nullptr;
		if (!changed)
		{
			return preview.m_Texture;
		}
		SetPreviewYaw(preview.m_Preview, input.m_Yaw);
		SetPreviewCamera(preview.m_Preview, input.m_Camera);
		if (RenderPreview(preview.m_Preview, preview.m_Pixels) &&
			UploadRgbaToSdlTexture
			(
				renderer,
				preview.m_Texture,
				preview.m_Pixels.data(),
				EDITOR_PREVIEW_SIZE,
				EDITOR_PREVIEW_SIZE
			))
		{
			preview.m_RenderedParameters = preview.m_Program.m_Compile.m_Parameters;
			preview.m_RenderedVersion = input.m_Version;
			preview.m_RenderedYaw = input.m_Yaw;
			preview.m_RenderedCamera = input.m_Camera;
			preview.m_RenderedShape = input.m_Shape;
			preview.m_RenderedPipelineStamp = stamp;
			++preview.m_RenderCount;
		}
		return preview.m_Texture;
	}

	void DestroyEditorPreview(EditorPreview& preview)
	{
		if (preview.m_Texture != nullptr)
		{
			SDL_DestroyTexture(preview.m_Texture);
		}
		if (preview.m_IsReady)
		{
			DestroyMaterial(preview.m_Program);
			DestroyMaterialPreview(preview.m_Preview);
			if (preview.m_OwnsGpu)
			{
				material::ShaderServiceDestroy(preview.m_Service);
				DestroyDevice(preview.m_OwnDevice);
			}
		}
		preview = EditorPreview{};
	}
} // namespace render
