// Source/Editor/StressGPU.cpp
// GPU picture of the stress scene: renderer created on first use on the shared device, one RenderScene per call, readback into
// an SDL texture.

#include "Editor/StressGPU.h"

#include "SDL3/SDL.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Editor/EditorGPU.h"
#include "Render/Cull.h"
#include "Render/UI/SDLTextureUpload.h"

namespace
{
	constexpr f32 STRESS_LATTICE_SPACING = 2.0f; // lattice spacing the panel builds its scene with

	bool CreateStressGPU(editor::StressGPU& gpu, editor::EditorGPU& editorGpu)
	{
		gpu.m_HasTriedCreate = true;

		if (!editor::EnsureEditorGPU(editorGpu))
		{
			CORE_LOG_INFO("stress picture: no GPU device, the panel keeps the top-down map");

			return false;
		}

		if (!editor::EnsureEditorShaderBlobs(editorGpu))
		{
			char shaderDirectory[512];
			render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
			CORE_LOG_INFO("stress picture: shaders not found in %s", shaderDirectory);

			return false;
		}

		gpu.m_IsReady = true;

		return true;
	}

	// Moves `gpu.m_Texture` into `gpu.m_RetiredTexture` so the current frame's already-recorded ImGui draw data can
	// still present it; the next UpdateStressGPU destroys `m_RetiredTexture` before mutating the backing target.
	void DeferRetireTexture(editor::StressGPU& gpu)
	{
		if (gpu.m_Texture != nullptr)
		{
			render::RetireSDLTexture(gpu.m_Texture, gpu.m_RetiredTexture);
			gpu.m_HasPicture = false;
		}
	}

	// True when a pending resize or renderer recreation would destroy what this frame's already-recorded UI draw data samples:
	// the zero-readback SDL wrapper, or (native Vulkan, no SDL_Renderer) the colour target the panel published last frame.
	bool ShouldDeferForPublishedPicture(const editor::StressGPU& gpu, u32 requestedInstanceCount, bool isNativeVulkan)
	{
		const bool hasZeroReadbackWrapper = gpu.m_UsesZeroReadback && gpu.m_Texture != nullptr;
		const bool hasNativePicture = isNativeVulkan && gpu.m_HasPicture;

		if (!hasZeroReadbackWrapper && !hasNativePicture)
		{
			return false;
		}

		const u32 width = gpu.m_SizeTracker.m_CurrentWidth;
		const u32 height = gpu.m_SizeTracker.m_CurrentHeight;
		const bool shouldTrySize = render::ShouldTryRenderSize(gpu.m_RefusedSize, width, height);
		const bool isSizeChanged = width != gpu.m_Width || height != gpu.m_Height;
		const bool needsResize = width != 0 && height != 0 && isSizeChanged && shouldTrySize;

		const bool needsRecreate = gpu.m_RendererInstanceCount != requestedInstanceCount;

		return needsResize || needsRecreate;
	}

	// The renderer keeps GPU copies of the mesh, material and instance tables; a new scene needs a new renderer.
	bool RecreateRenderer(editor::StressGPU& gpu, editor::EditorGPU& editorGpu, u32 instanceCount)
	{
		// AUTO's hysteresis follows the scene across the new renderer: a scene that drops from above the crossover to between the
		// two lines stays on the GPU path (ShouldAutoUseGPUCulling).
		const bool didLastFrameUseGpuCulling = gpu.m_Renderer.m_DidLastFrameUseGpuCulling;

		if (gpu.m_RendererInstanceCount != 0)
		{
			render::DestroyRenderer(gpu.m_Renderer);
			gpu.m_Renderer = render::Renderer{};
			gpu.m_RendererInstanceCount = 0;
		}

		if (!render::CreateRenderer
			(
				gpu.m_Renderer,
				editorGpu.m_Device,
				gpu.m_Width,
				gpu.m_Height,
				editorGpu.m_ShaderBlobs,
				editorGpu.m_Context,
				render::DEFAULT_VIEW_SAMPLE_COUNT // a view the user looks at; the device may give fewer
			))
		{
			return false;
		}

		// the editor's culling path (EditorGPU.h): the 50,000 and 100,000 instance scenes pass the GPU-driven crossover
		editor::ConfigureEditorRendererCulling(editorGpu, gpu.m_Renderer, editor::RendererSceneSize::MANY_INSTANCES);
		gpu.m_Renderer.m_DidLastFrameUseGpuCulling = didLastFrameUseGpuCulling;
		gpu.m_ConfiguredCullMode = gpu.m_Renderer.m_CullMode;
		gpu.m_RendererInstanceCount = instanceCount;
		++gpu.m_RendererSerial;
		gpu.m_HasPicture = false; // the new renderer has drawn nothing

		return true;
	}

	// Takes the tracked size: the renderer's colour target follows it (a renderer made later is made at it). A target that
	// cannot be made at the new size keeps the old one.
	void ResizeStressPicture(editor::StressGPU& gpu)
	{
		const u32 width = gpu.m_SizeTracker.m_CurrentWidth;
		const u32 height = gpu.m_SizeTracker.m_CurrentHeight;

		const bool shouldTrySize = render::ShouldTryRenderSize(gpu.m_RefusedSize, width, height);
		const bool isSizeUnchanged = width == gpu.m_Width && height == gpu.m_Height;

		if (width == 0 || height == 0 || isSizeUnchanged || !shouldTrySize)
		{
			return;
		}

		if (gpu.m_RendererInstanceCount != 0)
		{
			const bool isResized = render::ResizeRenderer(gpu.m_Renderer, width, height);

			if (!isResized)
			{
				gpu.m_RefusedSize = { .m_Width = width, .m_Height = height };
				CORE_LOG_WARNING
				(
					"stress picture: cannot resize to %u x %u, keeping %u x %u",
					width,
					height,
					gpu.m_Width,
					gpu.m_Height
				);

				return;
			}
		}

		gpu.m_RefusedSize = {};
		gpu.m_HasPicture = false; // the target changed
		CORE_LOG_INFO("stress picture: %u x %u pixels", width, height);
		gpu.m_Width = width;
		gpu.m_Height = height;
	}

	// What the picture for the panel's present state depends on.
	editor::StressPictureKey MakeStressPictureKey(const editor::StressGPU& gpu, const editor::StressPanel& panel)
	{
		return
		{
			.m_SceneSerial = panel.m_SceneSerial,
			.m_InstanceCount = panel.m_BuiltInstanceCount,
			.m_OrbitAngle = panel.m_OrbitAngle,
			.m_Width = gpu.m_Width,
			.m_Height = gpu.m_Height,
			.m_CpuLodMaxErrorPixels = gpu.m_Renderer.m_CpuLodMaxErrorPixels,
			.m_GpuLodMaxErrorPixels = gpu.m_Renderer.m_GpuCuller.m_LodMaxErrorPixels,
			.m_RendererSerial = gpu.m_RendererSerial,
			.m_ParticleCount = gpu.m_ParticleCount,
			.m_CullChoice = static_cast<u32>(panel.m_CullChoice),
		};
	}

	// The panel's culling choice on the present renderer. GPU falls back to the CPU path where the device has no indirect
	// draw or the culler cannot be made, and on a software rasteriser whose culler --cull gpu did not already make.
	void ApplyStressCullChoice(editor::StressGPU& gpu, editor::EditorGPU& editorGpu, editor::StressCullChoice choice)
	{
		render::Renderer& renderer = gpu.m_Renderer;

		if (choice == editor::StressCullChoice::AUTO)
		{
			renderer.m_CullMode = gpu.m_ConfiguredCullMode;

			return;
		}

		renderer.m_CullMode = render::CullMode::CPU;

		if (choice == editor::StressCullChoice::CPU || !editorGpu.m_Device.m_Capabilities.m_SupportsIndirectDraw)
		{
			return;
		}

		if (!renderer.m_IsGpuCullingReady)
		{
			// as render::ProbeGPUCulling: building the culling pipelines can hang on a software rasteriser
			if (editorGpu.m_Device.m_Capabilities.m_DeviceType == render::DeviceType::CPU)
			{
				return;
			}

			char shaderDirectory[512];
			render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
			render::EnableGPUCulling(renderer, shaderDirectory);
		}

		if (renderer.m_IsGpuCullingReady)
		{
			renderer.m_CullMode = render::CullMode::GPU;
		}
	}

	void DestroyStressParticles(editor::StressGPU& gpu)
	{
		gpu.m_Renderer.m_Particles = nullptr;

		if (gpu.m_ParticleCount != 0)
		{
			render::DestroyParticles(gpu.m_Particles);
		}

		gpu.m_Particles = render::ParticleSystem{};
		gpu.m_ParticleCount = 0;
	}

	// Makes, remakes or destroys the fountain so that it matches the panel's choice and the present renderer. A failed
	// creation is not retried until the choice or the renderer changes.
	void UpdateStressParticles(editor::StressGPU& gpu, editor::EditorGPU& editorGpu, const editor::StressPanel& panel)
	{
		const u32 wanted = panel.m_AreParticlesShown ? editor::STRESS_PARTICLE_COUNTS[panel.m_ParticleCountIndex] : 0u;
		const bool isForThisRenderer = wanted == 0 || gpu.m_ParticleRendererSerial == gpu.m_RendererSerial;

		if (wanted == gpu.m_ParticleCount && isForThisRenderer)
		{
			return;
		}

		DestroyStressParticles(gpu);
		gpu.m_HasPicture = false;

		if (wanted == 0)
		{
			return;
		}

		gpu.m_ParticleCount = wanted;
		gpu.m_ParticleRendererSerial = gpu.m_RendererSerial;
		char shaderDirectory[512];
		render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
		const render::ParticleDesc desc =
			render::MakeStressParticleDesc(panel.m_BuiltInstanceCount, STRESS_LATTICE_SPACING, wanted);

		if (!render::CreateParticles(gpu.m_Particles, editorGpu.m_Device, desc, shaderDirectory, gpu.m_Renderer.m_SampleCount))
		{
			CORE_LOG_WARNING("stress picture: could not create the particles (shader folder: %s)", shaderDirectory);

			return;
		}

		gpu.m_Renderer.m_Particles = &gpu.m_Particles;
	}

	// Returns true when the zero-readback path succeeded (or rendered nothing to fall back from); false when wrapping
	// failed and the caller should fall back to CPU readback + upload.
	bool RenderStressPictureZeroReadback(
		editor::StressGPU& gpu,
		editor::EditorGPU& editorGpu,
		editor::StressPanel& panel,
		SDL_Renderer* renderer,
		const render::CullView& cullView,
		const render::ViewParameters& viewParameters,
		const editor::StressPictureKey& pictureKey
	)
	{
		if (!gpu.m_UsesZeroReadback && gpu.m_Texture != nullptr)
		{
			DeferRetireTexture(gpu);
		}

		const bool drawn = render::RenderScene
		(
			gpu.m_Renderer,
			panel.m_Scene.m_Meshes,
			panel.m_Scene.m_Materials,
			panel.m_Scene.m_Instances,
			cullView,
			viewParameters,
			gpu.m_Stats,
			nullptr
		);

		if (!drawn)
		{
			gpu.m_UsesZeroReadback = true;

			return true;
		}

		if (render::WrapSDLGPUTexture
			(
				renderer,
				gpu.m_Texture,
				render::GetNativeSDLGPUTexture(editorGpu.m_Device, gpu.m_Renderer.m_ColorTarget),
				gpu.m_Width,
				gpu.m_Height
			))
		{
			++gpu.m_PictureCount;
			gpu.m_HasPicture = true;
			gpu.m_PictureHash = editor::HashStressPicture(pictureKey);
			gpu.m_UsesZeroReadback = true;

			return true;
		}

		CORE_LOG_WARNING("stress picture: texture wrap failed (%s), falling back to CPU readback", SDL_GetError());

		gpu.m_IsZeroReadbackDisabled = true;

		return false;
	}

	// One RenderScene of the panel's scene from its orbiting camera, wrapped zero-readback on a shared SDL_GPUDevice
	// or read back and uploaded when devices differ; remembers the key it drew for (gpu.m_PictureHash) on success.
	void RenderStressPicture(
		editor::StressGPU& gpu,
		editor::EditorGPU& editorGpu,
		editor::StressPanel& panel,
		SDL_Renderer* renderer,
		const editor::StressPictureKey& pictureKey,
		bool canZeroReadback
	)
	{
		const f32 aspect = static_cast<f32>(gpu.m_Width) / static_cast<f32>(gpu.m_Height);
		const render::StressCameraState camera =
			render::MakeStressCamera(panel.m_BuiltInstanceCount, STRESS_LATTICE_SPACING, aspect, panel.m_OrbitAngle);

		const render::CullView cullView =
			render::MakeCullView(camera.m_ViewProjection, camera.m_Position, camera.m_FarDistance, render::PassType::FORWARD);

		render::ViewParameters viewParameters;
		viewParameters.m_ViewProjection = camera.m_ViewProjection;
		viewParameters.m_CameraPosition = camera.m_Position;
		render::ComputeCameraAxes(camera.m_Position, {}, viewParameters.m_CameraRight, viewParameters.m_CameraUp);

		const bool mayTryZeroReadback = canZeroReadback && !gpu.m_IsZeroReadbackDisabled;

		if (mayTryZeroReadback)
		{
			const bool isDrawn =
				RenderStressPictureZeroReadback(gpu, editorGpu, panel, renderer, cullView, viewParameters, pictureKey);

			if (isDrawn)
			{
				return;
			}
		}

		if (gpu.m_UsesZeroReadback && gpu.m_Texture != nullptr)
		{
			DeferRetireTexture(gpu);
		}

		// Unified native Vulkan UI (renderer == nullptr): render straight into m_ColorTarget with zero CPU readback.
		std::vector<u8>* const readbackTarget = renderer != nullptr ? &gpu.m_Pixels : nullptr;
		const bool drawn = render::RenderScene
		(
			gpu.m_Renderer,
			panel.m_Scene.m_Meshes,
			panel.m_Scene.m_Materials,
			panel.m_Scene.m_Instances,
			cullView,
			viewParameters,
			gpu.m_Stats,
			readbackTarget
		);

		if (drawn)
		{
			if (renderer == nullptr)
			{
				++gpu.m_PictureCount;
				gpu.m_HasPicture = true;
				gpu.m_PictureHash = editor::HashStressPicture(pictureKey);
			}
			else if (render::UploadRGBAToSDLTextureDeferringOld
					 (
						 renderer,
						 gpu.m_Texture,
						 gpu.m_RetiredTexture,
						 gpu.m_Pixels.data(),
						 gpu.m_Width,
						 gpu.m_Height
					 ))
			{
				++gpu.m_PictureCount;
				gpu.m_HasPicture = true;
				gpu.m_PictureHash = editor::HashStressPicture(pictureKey);
			}
			else
			{
				CORE_LOG_WARNING("stress picture: texture upload failed: %s", SDL_GetError());
			}
		}

		gpu.m_UsesZeroReadback = false;
	}
} // namespace

namespace editor
{
	SDL_Texture* UpdateStressGPU(
		StressGPU& gpu,
		EditorGPU& editorGpu,
		SDL_Renderer* renderer,
		StressPanel& panel,
		StressPictureSize request
	)
	{
		// Every call, so that a new size settles even while nothing else changes.
		render::UpdatePanelRenderSize
		(
			gpu.m_SizeTracker,
			request.m_Width,
			request.m_Height,
			STRESS_PICTURE_WIDTH,
			STRESS_PICTURE_HEIGHT
		);

		render::AgeRefusedRenderSize(gpu.m_RefusedSize, gpu.m_SizeTracker.m_CurrentWidth, gpu.m_SizeTracker.m_CurrentHeight);

		// The texture the last resize replaced was drawn by the last frame's ImGui render, which is done by now.
		render::ReleaseRetiredSDLTexture(gpu.m_RetiredTexture);

		if (!gpu.m_HasTriedCreate)
		{
			CreateStressGPU(gpu, editorGpu);
		}

		if (!gpu.m_IsReady || panel.m_BuiltInstanceCount == 0)
		{
			return gpu.m_Texture;
		}

		// If a zero-readback wrapper is live (or, native Vulkan, a published colour target), this frame's already-recorded ImGui
		// draw data may still reference it: retire it for one frame (keeping the backing colour target alive) and perform the
		// resize/recreate next frame.
		if (ShouldDeferForPublishedPicture(gpu, panel.m_BuiltInstanceCount, renderer == nullptr))
		{
			DeferRetireTexture(gpu);
			gpu.m_HasPicture = false; // native Vulkan: the host publishes no texture this frame, so none is sampled by the next

			return nullptr;
		}

		// before a renderer is (re)made, so that a new one starts at the tracked size
		ResizeStressPicture(gpu);

		if (gpu.m_RendererInstanceCount != panel.m_BuiltInstanceCount)
		{
			const bool isRecreated = RecreateRenderer(gpu, editorGpu, panel.m_BuiltInstanceCount);

			if (!isRecreated)
			{
				gpu.m_IsReady = false; // creation failed once, do not retry every frame

				return gpu.m_Texture;
			}
		}

		ApplyStressCullChoice(gpu, editorGpu, panel.m_CullChoice);
		UpdateStressParticles(gpu, editorGpu, panel);
		const StressPictureKey pictureKey = MakeStressPictureKey(gpu, panel);

		// Only a stopped panel (Run off) keeps an unchanged picture: no render, no fence-wait readback, no re-upload. While Run is
		// on every frame renders, so a fixed-camera benchmark (Orbit off) still measures real frames.
		bool isPictureKept = false;

		if (!panel.m_IsRunning)
		{
			isPictureKept = IsStressPictureCurrent(gpu, pictureKey);
		}

		if (isPictureKept)
		{
			++gpu.m_SkippedPictureCount;

			return gpu.m_Texture;
		}

		SDL_GPUDevice* const rendererDevice = render::GetSDLRendererGPUDevice(renderer);
		const bool hasRendererDevice = renderer != nullptr && rendererDevice != nullptr;
		bool canZeroReadback = false;

		if (hasRendererDevice)
		{
			canZeroReadback = render::GetNativeSDLGPUDevice(editorGpu.m_Device) == rendererDevice;
		}

		const u32 pictureCountBefore = gpu.m_PictureCount;
		RenderStressPicture(gpu, editorGpu, panel, renderer, pictureKey, canZeroReadback);

		if (gpu.m_PictureCount != pictureCountBefore)
		{
			NoteEditorRendererFrame(editorGpu, gpu.m_Renderer);
		}

		return gpu.m_Texture;
	}

	void InvalidateStressPicture(StressGPU& gpu)
	{
		DeferRetireTexture(gpu);
	}

	void DestroyStressGPU(StressGPU& gpu, EditorGPU& editorGpu)
	{
		MARK_UNUSED(editorGpu); // only asserted: unused without asserts

		if (gpu.m_Texture != nullptr)
		{
			SDL_DestroyTexture(gpu.m_Texture);
		}

		render::ReleaseRetiredSDLTexture(gpu.m_RetiredTexture);

		DestroyStressParticles(gpu);

		if (gpu.m_RendererInstanceCount != 0)
		{
			CORE_ASSERT(editorGpu.m_IsReady); // the renderer's objects live on the shared device
			render::DestroyRenderer(gpu.m_Renderer);
		}

		gpu = StressGPU{};
	}
} // namespace editor
