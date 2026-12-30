// Source/Render/EditorPreview.cpp
// The editor's material preview: compiled program + SDL_Texture, updated from the document's published result, on the caller's
// device and shader service or on its own.

#include "EditorPreview.h"

#include "SDL3/SDL.h"

#include "Material/ShaderService.h"
#include "Render/ShaderBlobs.h" // IWYU pragma: keep, used on Android and OpenHarmony/HarmonyOS
#include "UI/SDLTextureUpload.h"

namespace
{

	// the editor has one preview material; new versions supersede each other
	constexpr u64 PREVIEW_MATERIAL_KEY = 1;

	// A device, the fixed shaders and a shader service of the preview's own, then the preview on them.
	void CreateStandaloneEditorPreview(render::EditorPreview& preview)
	{
		const bool canCreate = BeginEditorPreviewCreate(preview);

		if (!canCreate)
		{
			return;
		}

		const bool hasDevice = CreateDevice(preview.m_OwnDevice, {});

		if (!hasDevice)
		{
			return;
		}

		char shaderDirectory[512];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);

		if (!LoadShaderBlobs(shaderDirectory, UsesSPIRVShaders(preview.m_OwnDevice), preview.m_OwnBlobs))
		{
			DestroyDevice(preview.m_OwnDevice);

			return;
		}

		const char* programFolder = SDL_GetBasePath(); // null when the platform has none

		material::ShaderService* service = material::ShaderServiceCreate
		(
			{
				.m_DxilFolder = material::FindDxilFolder(),
				.m_PackagedCompilerFolder = programFolder != nullptr ? programFolder : "",
			},
			preview.m_Context.m_Jobs
		);
#if defined(__ANDROID__) || defined(__OHOS__)
		material::SetPackagedShaderReader(*service, render::ReadPackagedPreviewShader);
#endif
		if (!CreateEditorPreview(preview, preview.m_OwnDevice, preview.m_OwnBlobs, *service, preview.m_Context))
		{
			material::ShaderServiceDestroy(service);
			DestroyDevice(preview.m_OwnDevice);

			return;
		}

		preview.m_OwnsGpu = true;
	}

	// Draws the preview and wraps its colour target in an SDL texture (no readback, no upload).
	bool RenderPreviewZeroReadback(render::EditorPreview& preview, SDL_Renderer* renderer, u32 width, u32 height)
	{
		if (!preview.m_UsesZeroReadback && preview.m_Texture != nullptr)
		{
			// a copy from the readback path: replaced by the wrapper
			render::RetireSDLTexture(preview.m_Texture, preview.m_RetiredTexture);
		}

		const bool isRendered = RenderPreview(preview.m_Preview, nullptr);
		bool isShown = false;

		if (isRendered)
		{
			SDL_GPUTexture* const colorTexture =
				GetNativeSDLGPUTexture(*preview.m_Device, preview.m_Preview.m_Renderer.m_ColorTarget);

			isShown = render::WrapSDLGPUTextureDeferringOld
			(
				renderer,
				preview.m_Texture,
				preview.m_RetiredTexture,
				colorTexture,
				width,
				height
			);
		}

		// m_Texture is a wrapper or nothing, also after a failed render
		preview.m_UsesZeroReadback = true;

		return isShown;
	}

	// Draws the preview, reads the pixels back and uploads them to an SDL texture of the preview's own.
	bool RenderPreviewReadback(render::EditorPreview& preview, SDL_Renderer* renderer, u32 width, u32 height)
	{
		if (preview.m_UsesZeroReadback && preview.m_Texture != nullptr)
		{
			// a wrapper: the readback path needs a texture of its own
			render::RetireSDLTexture(preview.m_Texture, preview.m_RetiredTexture);
		}

		const bool isRendered = RenderPreview(preview.m_Preview, &preview.m_Pixels);
		bool isShown = false;

		if (isRendered)
		{
			// after a resize this frame's UI draw data still names the old texture
			isShown = render::UploadRGBAToSDLTextureDeferringOld
			(
				renderer,
				preview.m_Texture,
				preview.m_RetiredTexture,
				preview.m_Pixels.data(),
				width,
				height
			);
		}

		preview.m_UsesZeroReadback = false;

		return isShown;
	}

	// True when the shown texture no longer matches the input, the program or the size.
	bool IsPreviewStale
	(
		const render::EditorPreview& preview,
		const render::EditorPreviewInput& input,
		u32 width,
		u32 height,
		render::GraphicsPipelineHandle litPipeline,
		bool isNativeVulkanUI
	)
	{
		const bool missingPicture = isNativeVulkanUI ? (preview.m_RenderCount == 0) : (preview.m_Texture == nullptr);

		return preview.m_RenderedVersion != input.m_Version ||
			litPipeline != preview.m_RenderedLitPipeline ||
			preview.m_RenderedParameters != preview.m_Program.m_Compile.m_Parameters ||
			preview.m_RenderedYaw != input.m_Yaw ||
			preview.m_RenderedCamera != input.m_Camera ||
			preview.m_RenderedShape != input.m_Shape ||
			preview.m_Width != width ||
			preview.m_Height != height ||
			missingPicture;
	}

	// Remembers what the shown picture was made from, so IsPreviewStale can tell when it no longer matches.
	void RecordRenderedState
	(
		render::EditorPreview& preview,
		const render::EditorPreviewInput& input,
		u32 width,
		u32 height,
		render::GraphicsPipelineHandle litPipeline
	)
	{
		preview.m_Width = width;
		preview.m_Height = height;
		const render::MaterialCompile& compile = preview.m_Program.m_Compile;
		preview.m_RenderedParameters = compile.m_Parameters;
		preview.m_RenderedVersion = input.m_Version;
		preview.m_RenderedYaw = input.m_Yaw;
		preview.m_RenderedCamera = input.m_Camera;
		preview.m_RenderedShape = input.m_Shape;
		preview.m_RenderedLitPipeline = litPipeline;
		++preview.m_RenderCount;
	}

	// Resizes the preview to the tracked panel size. False when the resize waits one frame: this frame's already-recorded UI
	// draw data samples the wrapper over the colour target the resize releases.
	bool ApplyPreviewResize(render::EditorPreview& preview)
	{
		const u32 width = preview.m_SizeTracker.m_CurrentWidth;
		const u32 height = preview.m_SizeTracker.m_CurrentHeight;
		render::AgeRefusedRenderSize(preview.m_RefusedSize, width, height);
		const bool shouldTrySize = render::ShouldTryRenderSize(preview.m_RefusedSize, width, height);
		const u32 rendererWidth = preview.m_Preview.m_Renderer.m_Width;
		const u32 rendererHeight = preview.m_Preview.m_Renderer.m_Height;
		const bool isResizeDue = (width != rendererWidth || height != rendererHeight) && shouldTrySize;

		if (!isResizeDue)
		{
			return true;
		}

		if (preview.m_UsesZeroReadback && preview.m_Texture != nullptr)
		{
			// The wrapper is retired and the target kept: the next update destroys the wrapper, then resizes. The null
			// texture renders again after that.
			render::RetireSDLTexture(preview.m_Texture, preview.m_RetiredTexture);

			return false;
		}

		// A failed resize keeps the old size.
		preview.m_RefusedSize = ResizeMaterialPreview(preview.m_Preview, width, height)
			? render::RefusedRenderSize{}
			: render::RefusedRenderSize{ .m_Width = width, .m_Height = height };

		return true;
	}

	// Draws the picture the fastest way this window allows; false when nothing was drawn.
	bool RenderPreviewPicture
	(
		render::EditorPreview& preview,
		SDL_Renderer* renderer,
		u32 width,
		u32 height,
		bool canZeroReadback
	)
	{
		// the native Vulkan window samples the colour target itself
		if (renderer == nullptr)
		{
			return RenderPreview(preview.m_Preview, nullptr);
		}

		if (canZeroReadback)
		{
			return RenderPreviewZeroReadback(preview, renderer, width, height);
		}

		return RenderPreviewReadback(preview, renderer, width, height);
	}
} // namespace

namespace render
{
	bool BeginEditorPreviewCreate(render::EditorPreview& preview)
	{
		preview.m_HasTriedCreate = true;

		return true;
	}

	bool CreateEditorPreview
	(
		render::EditorPreview& preview,
		Device& device,
		const ShaderBlobs& blobs,
		material::ShaderService& service,
		const RenderContext& context
	)
	{
		preview.m_HasTriedCreate = true;
		preview.m_Context = context;

		// a view the user looks at: multisampled where the device can (the previews of tests and tools stay single sample)
		const bool isCreated = CreateMaterialPreview
		(
			preview.m_Preview,
			device,
			blobs,
			EDITOR_PREVIEW_SIZE,
			preview.m_Context,
			DEFAULT_VIEW_SAMPLE_COUNT
		);

		if (!isCreated)
		{
			return false;
		}

		// the material's lit pipeline is built for the preview's passes
		preview.m_Program.m_SampleCount = preview.m_Preview.m_Renderer.m_SampleCount;
		preview.m_Device = &device;
		preview.m_Service = &service;
		SetPreviewProgram(preview.m_Preview, &preview.m_Program);
		preview.m_IsReady = true;

		return true;
	}

	SDL_Texture* UpdateEditorPreview
	(
		render::EditorPreview& preview,
		SDL_Renderer* renderer,
		const render::EditorPreviewInput& input
	)
	{
		if (!preview.m_HasTriedCreate)
		{
			CreateStandaloneEditorPreview(preview);
		}

		if (!preview.m_IsReady ||
			input.m_Hlsl == nullptr ||
			input.m_Parameters == nullptr ||
			input.m_ParameterPlaces == nullptr)
		{
			return preview.m_Texture; // whatever was last good (nullptr at first)
		}

		const bool isHlslEmpty = input.m_Hlsl->empty();

		if (isHlslEmpty)
		{
			return preview.m_Texture; // no source yet
		}

		// Counted every frame, so a panel size settles even while nothing else changes.
		UpdatePanelRenderSize
		(
			preview.m_SizeTracker,
			input.m_TargetWidth,
			input.m_TargetHeight,
			EDITOR_PREVIEW_SIZE,
			EDITOR_PREVIEW_SIZE
		);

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
			*input.m_ParameterPlaces,
			input.m_AlphaMode
		);

		if (preview.m_Program.m_Compile.m_State == MaterialProgramState::FAILED &&
			preview.m_Texture != nullptr)
		{
			return preview.m_Texture;
		}

		// The lit pipeline handle changes when a compile finished (the new pipelines read the new parameter layout).
		const render::GraphicsPipelineHandle litPipeline = preview.m_Program.m_Pipelines.m_LitPipeline;

		if (core::IsNullHandle(litPipeline))
		{
			return preview.m_Texture; // first compile still running: nothing to draw with yet
		}

		if (input.m_Shape != preview.m_Preview.m_Shape)
		{
			SetPreviewShape(preview.m_Preview, input.m_Shape);
		}

		// The window renderer can draw the preview's colour target itself (same SDL_GPUDevice): no readback, no upload.
		const bool isNativeVulkanUI = renderer == nullptr;
		SDL_GPUDevice* const rendererDevice = isNativeVulkanUI ? nullptr : GetSDLRendererGPUDevice(renderer);

		SDL_GPUDevice* const nativeDevice = GetNativeSDLGPUDevice(*preview.m_Device);
		const bool canZeroReadback = rendererDevice != nullptr && nativeDevice == rendererDevice;
		// The texture the last resize replaced was drawn by the last frame's ImGui render, which is done by now.
		ReleaseRetiredSDLTexture(preview.m_RetiredTexture);

		if (!ApplyPreviewResize(preview))
		{
			return nullptr; // no picture for the frame between
		}

		const u32 width = preview.m_Preview.m_Renderer.m_Width;
		const u32 height = preview.m_Preview.m_Renderer.m_Height;
		const bool changed = IsPreviewStale(preview, input, width, height, litPipeline, isNativeVulkanUI);

		if (!changed)
		{
			return preview.m_Texture;
		}

		SetPreviewYaw(preview.m_Preview, input.m_Yaw);
		SetPreviewCamera(preview.m_Preview, input.m_Camera);
		const bool isShown = RenderPreviewPicture(preview, renderer, width, height, canZeroReadback);

		if (isShown)
		{
			RecordRenderedState(preview, input, width, height, litPipeline);
		}

		return preview.m_Texture;
	}

	void InvalidateEditorPreviewPicture(render::EditorPreview& preview)
	{
		RetireSDLTexture(preview.m_Texture, preview.m_RetiredTexture); // without a texture IsPreviewStale is true
	}

	void DestroyEditorPreview(render::EditorPreview& preview)
	{
		if (preview.m_Texture != nullptr)
		{
			// first: under zero readback it wraps the preview's colour target
			SDL_DestroyTexture(preview.m_Texture);
		}

		ReleaseRetiredSDLTexture(preview.m_RetiredTexture);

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

		preview = render::EditorPreview{};
	}
} // namespace render
