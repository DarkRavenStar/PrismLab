// Source/Editor/StressGpu.cpp
// GPU picture of the stress scene: renderer created on first use on the shared device, one RenderScene per call, readback into
// an SDL texture.
#include "Editor/StressGpu.h"

#include "SDL3/SDL.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Render/Cull.h"
#include "Render/UI/SdlTextureUpload.h"

namespace
{
	using namespace editor;

	constexpr f32 STRESS_LATTICE_SPACING = 2.0f; // lattice spacing the panel builds its scene with

	bool CreateStressGpu(StressGpu& gpu, EditorGpu& editorGpu)
	{
		gpu.m_HasTriedCreate = true;

		if (!EnsureEditorGpu(editorGpu))
		{
			CORE_LOG_INFO("stress picture: no GPU device, the panel keeps the top-down map");

			return false;
		}

		if (!EnsureEditorShaderBlobs(editorGpu))
		{
			char shaderDirectory[512];
			render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
			CORE_LOG_INFO("stress picture: shaders not found in %s", shaderDirectory);

			return false;
		}

		gpu.m_IsReady = true;

		return true;
	}

	// The renderer keeps GPU copies of the mesh, material and instance tables; a new scene needs a new renderer.
	bool RecreateRenderer(StressGpu& gpu, EditorGpu& editorGpu, u32 instanceCount)
	{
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
				STRESS_PICTURE_WIDTH,
				STRESS_PICTURE_HEIGHT,
				editorGpu.m_ShaderBlobs,
				editorGpu.m_Context
			))
		{
			return false;
		}

		gpu.m_RendererInstanceCount = instanceCount;

		return true;
	}
} // namespace

namespace editor
{
	SDL_Texture* UpdateStressGpu(
		StressGpu& gpu,
		EditorGpu& editorGpu,
		SDL_Renderer* renderer,
		StressPanel& panel
	)
	{
		if (!gpu.m_HasTriedCreate)
		{
			CreateStressGpu(gpu, editorGpu);
		}

		if (!gpu.m_IsReady || panel.m_BuiltInstanceCount == 0)
		{
			return gpu.m_Texture;
		}

		if (gpu.m_RendererInstanceCount != panel.m_BuiltInstanceCount &&
			!RecreateRenderer(gpu, editorGpu, panel.m_BuiltInstanceCount))
		{
			gpu.m_IsReady = false; // creation failed once, do not retry every frame

			return gpu.m_Texture;
		}

		const f32 aspect =
			static_cast<f32>(STRESS_PICTURE_WIDTH) / static_cast<f32>(STRESS_PICTURE_HEIGHT);

		const render::StressCameraState camera = render::MakeStressCamera
		(
			panel.m_BuiltInstanceCount,
			STRESS_LATTICE_SPACING,
			aspect,
			panel.m_OrbitAngle
		);

		const render::CullView cullView = render::MakeCullView
		(
			camera.m_ViewProjection,
			camera.m_Position,
			camera.m_FarDistance,
			render::PassType::FORWARD
		);

		render::ViewParameters viewParameters;
		viewParameters.m_ViewProjection = camera.m_ViewProjection;
		viewParameters.m_CameraPosition = camera.m_Position;
		const bool drawn = render::RenderScene
		(
			gpu.m_Renderer,
			panel.m_Scene.m_Meshes,
			panel.m_Scene.m_Materials,
			panel.m_Scene.m_Instances,
			cullView,
			viewParameters,
			gpu.m_Stats,
			&gpu.m_Pixels
		);

		if (drawn)
		{
			if (render::UploadRgbaToSdlTexture
				(
					renderer,
					gpu.m_Texture,
					gpu.m_Pixels.data(),
					STRESS_PICTURE_WIDTH,
					STRESS_PICTURE_HEIGHT
				))
			{
				++gpu.m_PictureCount;
			}
			else
			{
				CORE_LOG_WARNING("stress picture: texture upload failed: %s", SDL_GetError());
			}
		}

		return gpu.m_Texture;
	}

	void DestroyStressGpu(StressGpu& gpu, EditorGpu& editorGpu)
	{
		MARK_UNUSED(editorGpu); // only asserted: unused without asserts

		if (gpu.m_Texture != nullptr)
		{
			SDL_DestroyTexture(gpu.m_Texture);
		}

		if (gpu.m_RendererInstanceCount != 0)
		{
			CORE_ASSERT(editorGpu.m_IsReady); // the renderer's objects live on the shared device
			render::DestroyRenderer(gpu.m_Renderer);
		}

		gpu = StressGpu{};
	}
} // namespace editor
