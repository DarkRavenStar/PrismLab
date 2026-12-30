// Source/Render/Tests/RendererGPUTest.cpp
// The renderer's uploads, barriers and pictures, per backend:
//
// Barriers:
//   - The frame graph knows the particle buffers, so the forward pass's draw reads them behind a planned barrier.
//   - It knows the GPU culler's buffers too, the draw count included.
//
// Uploads and pictures:
//   - A renderer handed the tables of another scene uploads them, although their versions equal the old ones.
//   - A normal map's scale stretches x and y of the direction the map stores, and leaves its z alone (model viewer).
//   - A resized model viewer and material preview draw pictures of the new, non-square size.
//   - The model viewer draws repeated meshes as instanced batches, with no per-draw uniform push.
//     The picture is the same as with one draw per instance.
//   - A camera-only frame uploads no transforms.
//
// Zero readback:
//   - A device adopts the SDL "gpu" renderer's SDL_GPUDevice.
//   - That renderer shows the model viewer's colour target with no readback (WrapSDLGPUTexture), also after a resize.
//   - The device leaves the renderer's GPU device alive.
//   - Then a benchmark of readback + upload against zero readback ("zero-readback benchmark:" lines).
//   - Skipped (not failed) where SDL has no "gpu" renderer.
//
// Synchronisation validation:
//   - A CTest entry on native Vulkan runs with it and PRISMLAB_PLANNED_BARRIERS=1.
//   - There the renderer's two parts also have to run without a validation message.
//
//   PrismLabRenderRendererGPUTests [--backend direct3d12|sdlgpu-vulkan|vulkan]     exit 0 = pass, 1 = fail, 77 = skipped

#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <vector>

#include "SDL3/SDL.h"

#include "GPUTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Render/Device.h"
#include "Render/FrameGraph/FrameGraphExecutor.h"
#include "Render/IBL.h"
#include "Render/MaterialPreview.h"
#include "Render/ModelViewer.h"
#include "Render/ParticleSystem.h"
#include "Render/Renderer.h"
#include "Render/StressScene.h"
#include "Render/Tangents.h"
#include "Render/UI/SDLTextureUpload.h"
#include "Render/Vulkan/VulkanDevice.h"

namespace rg = render;

// 1 where the build has to make the shader blobs (Tests/CMakeLists.txt).
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr bool ARE_SHADER_BLOBS_REQUIRED = PRISMLAB_HAS_SHADER_BLOBS != 0;
	// CTest SKIP_RETURN_CODE (GPUTestSupport.h)
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED;
	constexpr u32 TEST_WORKER_COUNT = 2; // workers of the test's own job system
	constexpr u32 TARGET_SIZE = 96;
	constexpr size_t TARGET_BYTES = size_t{ TARGET_SIZE } * TARGET_SIZE * 4; // RGBA8
	// channel levels two pictures may differ by and still count as the same pixel
	constexpr u32 PICTURE_THRESHOLD = 2;
	u32 g_FailureCount = 0;
	bool g_HasSkippedSection = false;

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	// For a section that found no shader blob: a failed check where the build has to make them, else a skipped section,
	// which the exit code reports.
	void ReportMissingShaderBlobs()
	{
		if constexpr (ARE_SHADER_BLOBS_REQUIRED)
		{
			Check(false, "shader blobs of this build");
		}
		else
		{
			std::printf("  skipped: shader blobs not built here (they need DXC)\n");
			g_HasSkippedSection = true;
		}
	}

	// For a section whose viewer, particles or preview could not be created: the blobs are probed apart from the creation, so
	// a creation that fails with the blobs loaded is a failed check (a pipeline or driver regression) and never a skip.
	void ReportCreationFailure(rg::Device& device, const char* shaderDirectory)
	{
		rg::ShaderBlobs blobs;
		const bool hasBlobs = rg::LoadShaderBlobs(shaderDirectory, rg::UsesSPIRVShaders(device), blobs);

		if (hasBlobs)
		{
			Check(false, "creation failed although the shader blobs load");

			return;
		}

		ReportMissingShaderBlobs();
	}

	// True when the renderer exists; else the section is reported and the caller returns.
	bool CreateTestRenderer(rg::Renderer& renderer, rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		rg::ShaderBlobs blobs;

		if (!rg::LoadShaderBlobs(shaderDirectory, rg::UsesSPIRVShaders(device), blobs))
		{
			ReportMissingShaderBlobs();

			return false;
		}

		if (!rg::CreateRenderer(renderer, device, TARGET_SIZE, TARGET_SIZE, blobs, { .m_Jobs = &jobSystem }))
		{
			Check(false, "renderer created");

			return false;
		}

		return true;
	}

	// ------------------------------------------------------------------------------------------------ particles
	// The graph's transition of `buffer` before the compiled pass that holds the pass called `passName`; null when there is
	// none, or the graph does not know the buffer.
	const rg::FrameGraphTransition* FindBufferTransition
	(
		const rg::FrameGraph& graph,
		const char* passName,
		rg::BufferHandle buffer
	)
	{
		for (const rg::FrameGraphCompiledPass& compiledPass : graph.m_CompiledPasses)
		{
			bool holdsPass = false;

			for (const u32 passIndex : rg::GetRows(graph.m_CompiledDeclaredPasses, compiledPass.m_DeclaredPasses))
			{
				holdsPass = holdsPass || std::strcmp(graph.m_Passes[passIndex].m_Name, passName) == 0;
			}

			if (!holdsPass)
			{
				continue;
			}

			for (u32 row = 0; row < compiledPass.m_TransitionCount; ++row)
			{
				const rg::FrameGraphTransition& transition = graph.m_Transitions[compiledPass.m_FirstTransition + row];

				if (transition.m_IsBuffer &&
					graph.m_Buffers[transition.m_Resource].m_ExternalHandle == rg::PackBufferHandle(buffer))
				{
					return &transition;
				}
			}
		}

		return nullptr;
	}

	// True when the forward pass waits for a compute pass's write of `buffer` before the stage that reads it.
	bool IsDrawBehindCompute(const rg::FrameGraph& graph, rg::BufferHandle buffer, rg::PipelineStageFlags readingStage)
	{
		const rg::FrameGraphTransition* const transition = FindBufferTransition(graph, "Forward", buffer);

		return transition != nullptr &&
			rg::HasFlag(transition->m_Before.m_Access, rg::AccessFlags::SHADER_STORAGE_WRITE) &&
			rg::HasFlag(transition->m_After.m_Stages, readingStage);
	}

	void CheckParticleBarriers(rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Particles in the frame graph\n");
		constexpr u32 PARTICLE_CAPACITY = 4096;
		constexpr u32 FRAME_COUNT = 3; // the clear, then steps that spawn particles
		constexpr u32 STRESS_INSTANCE_COUNT = 64;
		rg::Renderer renderer;

		if (!CreateTestRenderer(renderer, device, shaderDirectory, jobSystem))
		{
			return;
		}

		rg::ParticleSystem particles;

		if (!rg::CreateParticles(particles, device, { .m_Capacity = PARTICLE_CAPACITY }, shaderDirectory))
		{
			ReportCreationFailure(device, shaderDirectory);
			rg::DestroyRenderer(renderer);

			return;
		}

		renderer.m_Particles = &particles;
		renderer.m_CullMode = rg::CullMode::CPU;
		rg::StressScene scene;
		rg::CreateStressScene(scene, { .m_InstanceCount = STRESS_INSTANCE_COUNT }, 1.0f);
		const rg::CullView cullView =
			rg::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, rg::PassType::FORWARD);

		rg::ViewParameters view;
		view.m_ViewProjection = scene.m_ViewProjection;
		view.m_CameraPosition = scene.m_CameraPosition;

		for (u32 frame = 0; frame < FRAME_COUNT; ++frame)
		{
			rg::FrameStats stats;
			Check
			(
				rg::RenderScene(renderer, scene.m_Meshes, scene.m_Materials, scene.m_Instances, cullView, view, stats, nullptr),
				"a frame with particles renders"
			);
		}

		const rg::FrameGraph& graph = renderer.m_FrameGraph;
		Check
		(
			IsDrawBehindCompute(graph, particles.m_DrawArguments, rg::PipelineStageFlags::DRAW_INDIRECT),
			"the draw arguments are read behind the simulation's write"
		);

		Check
		(
			IsDrawBehindCompute(graph, particles.m_LiveIndices, rg::PipelineStageFlags::VERTEX_SHADER),
			"the live list is read behind the simulation's write"
		);

		Check
		(
			IsDrawBehindCompute(graph, particles.m_Particles, rg::PipelineStageFlags::VERTEX_SHADER),
			"the particles are read behind the simulation's write"
		);

		Check(rg::ParticleLiveCount(particles) > 0, "particles are alive");
		renderer.m_Particles = nullptr;
		rg::DestroyParticles(particles);
		rg::DestroyStressScene(scene);
		rg::DestroyRenderer(renderer);
	}

	// The forward pass of a frame culled on the GPU reads three buffers the culling wrote: rows, arguments and the draw count.
	void CheckCulledDrawBarriers(rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Draws of the GPU culler in the frame graph\n");
		constexpr u32 STRESS_INSTANCE_COUNT = 64;
		rg::Renderer renderer;

		if (!CreateTestRenderer(renderer, device, shaderDirectory, jobSystem))
		{
			return;
		}

		if (!rg::EnableGPUCulling(renderer, shaderDirectory))
		{
			ReportCreationFailure(device, shaderDirectory);
			rg::DestroyRenderer(renderer);

			return;
		}

		renderer.m_CullMode = rg::CullMode::GPU;
		rg::StressScene scene;
		rg::CreateStressScene(scene, { .m_InstanceCount = STRESS_INSTANCE_COUNT }, 1.0f);
		const rg::CullView cullView =
			rg::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, rg::PassType::FORWARD);

		rg::ViewParameters view;
		view.m_ViewProjection = scene.m_ViewProjection;
		view.m_CameraPosition = scene.m_CameraPosition;
		rg::FrameStats stats;
		Check
		(
			rg::RenderScene(renderer, scene.m_Meshes, scene.m_Materials, scene.m_Instances, cullView, view, stats, nullptr),
			"a frame culled on the GPU renders"
		);

		const rg::FrameGraph& graph = renderer.m_FrameGraph;
		const rg::GPUCullOutputs& outputs = renderer.m_GpuCuller.m_Outputs[0];
		Check
		(
			IsDrawBehindCompute(graph, outputs.m_DrawArguments, rg::PipelineStageFlags::DRAW_INDIRECT),
			"the draw arguments are read behind the culling's write"
		);

		Check
		(
			IsDrawBehindCompute(graph, outputs.m_VisibleRows, rg::PipelineStageFlags::VERTEX_INPUT),
			"the visible rows are read behind the culling's write"
		);

		Check
		(
			IsDrawBehindCompute(graph, outputs.m_State, rg::PipelineStageFlags::DRAW_INDIRECT),
			"the draw count is read behind the culling's write"
		);

		rg::DestroyStressScene(scene);
		rg::DestroyRenderer(renderer);
	}

	// ------------------------------------------------------------------------------------------------ tables of two scenes
	// One instance of one mesh with one material at the origin.
	struct SingleScene
	{
		rg::MeshTable m_Meshes;
		rg::MaterialTable m_Materials;
		rg::InstanceTable m_Instances;
	};

	void CreateSingleScene(SingleScene& scene, rg::MeshShape shape, const rg::MaterialRecord& material)
	{
		scene.m_Meshes = rg::CreateMeshTable();
		scene.m_Materials = rg::CreateMaterialTable();
		const rg::MeshHandle mesh = rg::AddMesh(scene.m_Meshes, rg::MakeMesh(shape));
		const rg::MaterialHandle materialHandle = rg::AddMaterial(scene.m_Materials, material);
		rg::AddInstance
		(
			scene.m_Instances,
			scene.m_Meshes,
			{
				.m_Mesh = mesh,
				.m_Material = materialHandle,
				.m_WorldFromLocal = core::MakeAffine
				(
					{
						.x = 0.0f,
						.y = 0.0f,
						.z = 0.0f,
					},
					0.5f,
					1.0f
				),
			}
		);
	}

	void DestroySingleScene(SingleScene& scene)
	{
		rg::DestroyMeshTable(scene.m_Meshes);
		rg::DestroyMaterialTable(scene.m_Materials);
		scene = SingleScene{};
	}

	bool RenderSingleScene(rg::Renderer& renderer, SingleScene& scene, std::vector<u8>& pixels)
	{
		constexpr f32 FIELD_OF_VIEW = 0.9f; // radians
		constexpr f32 FAR_DISTANCE = 100.0f;
		const core::Vec3 eye =
		{
			.x = 0.0f,
			.y = 1.0f,
			.z = 2.5f,
		};

		rg::ViewParameters view;
		view.m_ViewProjection = core::Multiply
		(
			core::Perspective(FIELD_OF_VIEW, 1.0f, 0.1f, FAR_DISTANCE),
			core::LookAt
			(
				eye,
				{
					.x = 0.0f,
					.y = 0.0f,
					.z = 0.0f,
				},
				{
					.x = 0.0f,
					.y = 1.0f,
					.z = 0.0f,
				}
			)
		);

		view.m_CameraPosition = eye;
		const rg::CullView cullView = rg::MakeCullView(view.m_ViewProjection, eye, FAR_DISTANCE, rg::PassType::FORWARD);

		rg::FrameStats stats;

		return rg::RenderScene
		(
			renderer,
			scene.m_Meshes,
			scene.m_Materials,
			scene.m_Instances,
			cullView,
			view,
			stats,
			&pixels
		) &&
			pixels.size() == TARGET_BYTES;
	}

	// A renderer that drew the first scene draws the second as a renderer that never saw another one does.
	void CheckTablesOfAnotherScene
	(
		rg::Device& device,
		const char* shaderDirectory,
		jobs::JobSystem& jobSystem,
		rg::CullMode cullMode
	)
	{
		std::printf("Tables of another scene, %s culling\n", cullMode == rg::CullMode::GPU ? "GPU" : "CPU");

		rg::Renderer reused;

		if (!CreateTestRenderer(reused, device, shaderDirectory, jobSystem))
		{
			return;
		}

		rg::Renderer fresh;

		if (!CreateTestRenderer(fresh, device, shaderDirectory, jobSystem))
		{
			rg::DestroyRenderer(reused);

			return;
		}

		if (cullMode == rg::CullMode::GPU &&
			(!rg::EnableGPUCulling(reused, shaderDirectory) || !rg::EnableGPUCulling(fresh, shaderDirectory)))
		{
			ReportMissingShaderBlobs();
			rg::DestroyRenderer(fresh);
			rg::DestroyRenderer(reused);

			return;
		}

		reused.m_CullMode = cullMode;
		fresh.m_CullMode = cullMode;
		SingleScene first;
		SingleScene second;
		const rg::MaterialRecord red =
		{
			.m_BaseColor = { 0.9f, 0.1f, 0.1f },
		};

		const rg::MaterialRecord green =
		{
			.m_BaseColor = { 0.1f, 0.9f, 0.1f },
		};

		CreateSingleScene(first, rg::MeshShape::CUBE, red);
		CreateSingleScene(second, rg::MeshShape::SPHERE, green);
		Check
		(
			first.m_Meshes.m_GeometryVersion == second.m_Meshes.m_GeometryVersion &&
			first.m_Materials.m_Version == second.m_Materials.m_Version,
			"the two scenes' tables have equal versions"
		);

		std::vector<u8> firstPixels;
		std::vector<u8> secondPixels;
		std::vector<u8> freshPixels;
		Check(RenderSingleScene(reused, first, firstPixels), "the first scene renders");
		Check(RenderSingleScene(reused, second, secondPixels), "the second scene renders after the first");

		Check(RenderSingleScene(fresh, second, freshPixels), "the second scene renders in a new renderer");

		Check
		(
			rg::gputest::ComparePictures(firstPixels, freshPixels, PICTURE_THRESHOLD).m_BadFraction > 0.01,
			"the two scenes look different"
		);

		Check
		(
			rg::gputest::ComparePictures(secondPixels, freshPixels, PICTURE_THRESHOLD).m_BadFraction == 0.0,
			"the reused renderer draws the second scene's mesh and material"
		);

		DestroySingleScene(second);
		DestroySingleScene(first);
		rg::DestroyRenderer(fresh);
		rg::DestroyRenderer(reused);
	}

	// ------------------------------------------------------------------------------------------------ a refused submit
	// Native Vulkan only: the driver refuses the first frame of a renderer, with the device still there. The uploads of that
	// frame never ran, so the next one has to queue them again.
	void CheckTablesAfterARefusedSubmit
	(
		rg::Device& device,
		const char* shaderDirectory,
		jobs::JobSystem& jobSystem,
		rg::CullMode cullMode
	)
	{
		std::printf("Tables after a refused submit, %s culling\n", cullMode == rg::CullMode::GPU ? "GPU" : "CPU");

		if (device.m_Vulkan == nullptr)
		{
			std::printf("  not native Vulkan: nothing to check\n");

			return;
		}

		rg::Renderer renderer;

		if (!CreateTestRenderer(renderer, device, shaderDirectory, jobSystem))
		{
			return;
		}

		if (cullMode == rg::CullMode::GPU && !rg::EnableGPUCulling(renderer, shaderDirectory))
		{
			ReportMissingShaderBlobs();
			rg::DestroyRenderer(renderer);

			return;
		}

		renderer.m_CullMode = cullMode;
		SingleScene scene;
		CreateSingleScene
		(
			scene,
			rg::MeshShape::CUBE,
			{
				.m_BaseColor = { 0.9f, 0.1f, 0.1f },
			}
		);

		std::vector<u8> refused;
		std::vector<u8> next;
		std::vector<u8> uploadedAgain;
		device.m_Vulkan->m_Faults.m_ShouldFailGraphicsSubmit = true;
		Check(!RenderSingleScene(renderer, scene, refused), "a frame that is not submitted is reported");
		Check(RenderSingleScene(renderer, scene, next), "the next frame renders");

		// new versions of every table: this frame has all the rows, whatever the one before it did
		renderer.m_GeometryVersion = rg::NO_GEOMETRY_VERSION;
		renderer.m_MaterialVersion = rg::NO_MATERIAL_VERSION;
		renderer.m_AreInstancesStale = true;
		renderer.m_IsGpuCullerStale = true;
		renderer.m_GpuCuller.m_MeshTableId = 0;
		Check(RenderSingleScene(renderer, scene, uploadedAgain), "a frame that uploads everything renders");
		Check
		(
			rg::gputest::ComparePictures(next, uploadedAgain, PICTURE_THRESHOLD).m_BadFraction == 0.0,
			"the frame after the refused one has every table row"
		);

		DestroySingleScene(scene);
		rg::DestroyRenderer(renderer);
	}

	// Native Vulkan only: the same for the instance rows of the model viewer. `raised` are transforms the viewer has not drawn
	// yet, `raisedPicture` is what they look like.
	void CheckInstancesAfterARefusedSubmit
	(
		rg::Device& device,
		rg::ModelViewer& viewer,
		const std::vector<core::Affine>& raised,
		const std::vector<u8>& raisedPicture
	)
	{
		if (device.m_Vulkan == nullptr)
		{
			return;
		}

		rg::ViewerSetInstanceTransforms(viewer, raised, {});
		std::vector<u8> pixels;
		device.m_Vulkan->m_Faults.m_ShouldFailGraphicsSubmit = true;
		Check(!rg::ViewerRender(viewer, {}, &pixels), "a viewer frame that is not submitted is reported");
		Check(rg::ViewerRender(viewer, {}, &pixels), "the viewer's next frame renders");
		Check
		(
			rg::gputest::ComparePictures(raisedPicture, pixels, PICTURE_THRESHOLD).m_BadFraction == 0.0,
			"the frame after the refused one shows the moved instances"
		);
	}

	// ------------------------------------------------------------------------------------------------ normal map scale
	// A sphere whose normal map is one texel everywhere: red `normalRed`, green the middle value, so the direction leans
	// along the tangent alone.
	rg::ModelAsset MakeTiltedSphereModel(u8 normalRed, f32 normalScale, jobs::JobSystem* tangentJobs)
	{
		constexpr u32 IMAGE_SIZE = 4;
		rg::ModelAsset model;
		model.m_Name = "tilted normal";
		model.m_Primitives.push_back({ .m_Mesh = rg::MakeMesh(rg::MeshShape::SPHERE, 4), .m_Material = 0 });
		rg::ModelImage image;
		image.m_Width = IMAGE_SIZE;
		image.m_Height = IMAGE_SIZE;
		image.m_IsSrgb = false;

		for (u32 texel = 0; texel < IMAGE_SIZE * IMAGE_SIZE; ++texel)
		{
			image.m_Rgba.insert(image.m_Rgba.end(), { normalRed, 128, 255, 255 });
		}

		model.m_Images.push_back(image);
		rg::ModelMaterial material;
		material.m_Name = "tilted";
		material.m_Metallic = 0.0f;
		material.m_Roughness = 0.8f;
		material.m_NormalScale = normalScale;
		material.m_NormalTexture.m_Image = 0;
		model.m_Materials.push_back(material);
		model.m_Instances.push_back
		(
			{
				.m_Primitive = 0,
				.m_WorldFromLocal = core::MakeAffine
				(
					{
						.x = 0.0f,
						.y = 0.0f,
						.z = 0.0f,
					},
					0.0f,
					1.0f
				),
			}
		);

		if (tangentJobs != nullptr)
		{
			rg::GenerateModelTangents(model, tangentJobs);
		}

		rg::ComputeModelBounds(model);

		return model;
	}

	// A small baked sky: enough lighting for the viewer's pictures, quick to build.
	rg::BakedIBL MakeSmallEnvironment()
	{
		rg::EnvironmentCube cube;
		rg::RenderSkyToCube({}, 64, cube);
		rg::BakedIBL ibl;
		rg::BuildIBL
		(
			cube,
			{
				.m_SpecularSize = 32,
				.m_SpecularMipCount = 4,
				.m_SpecularSampleCount = 32,
				.m_LutSize = 32,
				.m_BrdfLutSampleCount = 32,
			},
			ibl
		);

		return ibl;
	}

	bool RenderModel(rg::ModelViewer& viewer, const rg::ModelAsset& model, jobs::JobSystem& jobSystem, std::vector<u8>& pixels)
	{
		return rg::ViewerSetModel(viewer, model, &jobSystem) &&
			rg::ViewerRender(viewer, {}, &pixels) &&
			pixels.size() == TARGET_BYTES;
	}

	void CheckNormalScale(rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Normal map scale\n");
		rg::ModelViewer viewer;

		if (!rg::CreateModelViewer(viewer, device, TARGET_SIZE, TARGET_SIZE, shaderDirectory))
		{
			ReportCreationFailure(device, shaderDirectory);

			return;
		}

		viewer.m_IsTextureCompressionEnabled = false;
		const rg::BakedIBL ibl = MakeSmallEnvironment();
		rg::ShadowSettings shadow;
		shadow.m_IsEnabled = false;
		Check(rg::ViewerSetEnvironment(viewer, ibl) && rg::ViewerSetShadowSettings(viewer, shadow), "viewer prepared");

		rg::ViewerClearLights(viewer);
		rg::ViewerAddLight
		(
			viewer,
			rg::MakeDirectionalLight
			(
				{
					.x = -1.0f,
					.y = -0.3f,
					.z = -0.4f,
				},
				3.0f,
				false
			)
		);

		// Red 185 stores x = 0.451 and z = 0.893: scaled by 2, atan(0.902 / 0.893) = 45.3 degrees. Red 218 stores x = 0.710
		// and z = 0.704: at scale 1, 45.2 degrees. A z rebuilt after the scale would tilt the first by 64 degrees.
		constexpr u8 HALF_TILT_RED = 185;
		constexpr u8 FULL_TILT_RED = 218;
		// Red 255 lies in the surface: z is 0, and at scale 0 nothing is left of the direction.
		constexpr u8 IN_PLANE_RED = 255;
		constexpr f64 SAME_PICTURE_BAD_FRACTION = 0.005;
		constexpr f64 OTHER_PICTURE_BAD_FRACTION = 0.05;

		for (const bool hasTangents : { false, true })
		{
			std::printf("  frame from %s\n", hasTangents ? "vertex tangents" : "screen-space derivatives");

			jobs::JobSystem* const tangentJobs = hasTangents ? &jobSystem : nullptr;
			std::vector<u8> scaled;
			std::vector<u8> unscaled;
			std::vector<u8> flat;
			std::vector<u8> flatInPlane;
			Check
			(
				RenderModel(viewer, MakeTiltedSphereModel(HALF_TILT_RED, 2.0f, tangentJobs), jobSystem, scaled) &&
				RenderModel(viewer, MakeTiltedSphereModel(FULL_TILT_RED, 1.0f, tangentJobs), jobSystem, unscaled) &&
				RenderModel(viewer, MakeTiltedSphereModel(FULL_TILT_RED, 0.0f, tangentJobs), jobSystem, flat) &&
				RenderModel(viewer, MakeTiltedSphereModel(IN_PLANE_RED, 0.0f, tangentJobs), jobSystem, flatInPlane),
				"the four spheres render"
			);

			Check
			(
				rg::gputest::ComparePictures(flatInPlane, flat, PICTURE_THRESHOLD).m_BadFraction <= SAME_PICTURE_BAD_FRACTION,
				"at scale 0 every map gives the surface itself"
			);

			Check
			(
				rg::gputest::ComparePictures(unscaled, flat, PICTURE_THRESHOLD).m_BadFraction > OTHER_PICTURE_BAD_FRACTION,
				"the tilt shows in the picture"
			);

			Check
			(
				rg::gputest::ComparePictures(scaled, unscaled, PICTURE_THRESHOLD).m_BadFraction <= SAME_PICTURE_BAD_FRACTION,
				"a half tilt at scale 2 looks like a full tilt at scale 1"
			);
		}

		rg::DestroyModelViewer(viewer);
	}

	// The same scene with a primitive of its own for every instance: no two draws can share a batch, so the viewer draws one
	// instance per draw call.
	rg::ModelAsset WithPrimitivePerInstance(const rg::ModelAsset& source)
	{
		rg::ModelAsset model = source;
		model.m_Primitives.clear();

		for (rg::ModelInstance& instance : model.m_Instances)
		{
			const u32 primitive = static_cast<u32>(model.m_Primitives.size());
			model.m_Primitives.push_back(source.m_Primitives[instance.m_Primitive]);
			instance.m_Primitive = primitive;
		}

		return model;
	}

	void CheckInstancedViewer(rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Model viewer instancing\n");
		rg::ModelViewer viewer;

		if (!rg::CreateModelViewer(viewer, device, TARGET_SIZE, TARGET_SIZE, shaderDirectory))
		{
			ReportCreationFailure(device, shaderDirectory);

			return;
		}

		// A 5 x 5 material grid (one sphere mesh, a material per sphere) repeated to four copies of every sphere.
		constexpr u32 GRID_SIDE = 5;
		constexpr u32 GRID_MATERIALS = GRID_SIDE * GRID_SIDE;
		constexpr u32 COPIES = 4;
		constexpr u32 INSTANCES = GRID_MATERIALS * COPIES;
		constexpr u64 VIEW_CONSTANT_BYTES = 128; // ViewConstantsVertex of Shaders/PBR.hlsl
		constexpr u64 INSTANCE_ROW_BYTES = 96; // a DrawConstantsVertex row of the instance buffer
		constexpr f64 OTHER_PICTURE_BAD_FRACTION = 0.05;
		constexpr f32 ORBIT_YAW = 0.4f; // radians: a second view of the same scene
		viewer.m_IsTextureCompressionEnabled = false;
		// every instance draws the full sphere, so the batch counts below are exact
		viewer.m_UsesLods = false;
		const rg::BakedIBL ibl = MakeSmallEnvironment();
		rg::ShadowSettings shadow;
		shadow.m_IsEnabled = true;
		Check(rg::ViewerSetEnvironment(viewer, ibl) && rg::ViewerSetShadowSettings(viewer, shadow), "viewer prepared");

		rg::ViewerClearLights(viewer);
		rg::ViewerAddLight
		(
			viewer,
			rg::MakeDirectionalLight
			(
				{
					.x = -0.4f,
					.y = -1.0f,
					.z = -0.3f,
				},
				3.0f,
				true
			)
		);

		rg::ModelAsset grid = rg::MakeMaterialGridModel(GRID_SIDE, GRID_SIDE);
		rg::RepeatModelInstances(grid, INSTANCES);
		std::vector<u8> instanced;

		if (!RenderModel(viewer, grid, jobSystem, instanced))
		{
			Check(false, "the repeated grid renders");
			rg::DestroyModelViewer(viewer);

			return;
		}

		// Without batching: a draw per shadow caster, a draw per instance and the background.
		const u32 uninstancedDrawCalls = 1 + INSTANCES + INSTANCES;
		const rg::ViewerDrawLists& lists = viewer.m_DrawLists;
		const rg::ViewerFrameCost cost = viewer.m_FrameCost;
		std::printf
		(
			"  %u draw calls (%u without instancing), %u shadow, %u opaque, %u blend batches\n",
			cost.m_DrawCalls,
			uninstancedDrawCalls,
			static_cast<u32>(lists.m_ShadowBatches.size()),
			static_cast<u32>(lists.m_OpaqueBatches.size()),
			static_cast<u32>(lists.m_BlendBatches.size())
		);

		Check(lists.m_ShadowBatches.size() == 1, "every sphere casts its shadow in one batch, whatever its material");

		Check
		(
			lists.m_ShadowBatches.size() == 1 &&
			lists.m_ShadowBatches[0].m_InstanceCount == INSTANCES,
			"the shadow batch holds every instance"
		);

		Check(lists.m_OpaqueBatches.size() == GRID_MATERIALS, "one opaque batch per material");
		Check(lists.m_BlendBatches.empty(), "nothing blended");
		Check
		(
			cost.m_DrawCalls == 1 + lists.m_ShadowBatches.size() + lists.m_OpaqueBatches.size() + lists.m_BlendBatches.size(),
			"one draw call per batch and one for the background"
		);

		Check(cost.m_DrawCalls == 1 + 1 + GRID_MATERIALS, "27 draw calls for 100 spheres with shadows");

		Check(cost.m_DrawCalls * COPIES < uninstancedDrawCalls, "fewer than a quarter of the uninstanced draw calls");

		// Every sphere is drawn once into the shadow map and once into the picture; the background and each post pass are one
		// triangle.
		const u64 sphereTriangles = lists.m_ShadowBatches.empty() ? 0 : lists.m_ShadowBatches[0].m_IndexCount / 3;
		Check
		(
			sphereTriangles != 0 && cost.m_TrianglesSubmitted == 2 * INSTANCES * sphereTriangles + 1 + cost.m_PostPasses,
			"the frame's cost counts the triangles of every instance"
		);

		Check
		(
			cost.m_VertexUniformBytes == 2 * VIEW_CONSTANT_BYTES,
			"vertex uniforms: the light's and the camera's view only, no per-draw push"
		);

		// The same scene drawn one instance per draw call gives the same picture.
		std::vector<u8> separate;
		Check(RenderModel(viewer, WithPrimitivePerInstance(grid), jobSystem, separate), "the unbatched scene renders");

		Check(viewer.m_DrawLists.m_OpaqueBatches.size() == INSTANCES, "and has a batch per instance");

		const rg::gputest::PictureDifference sameScene = rg::gputest::ComparePictures(instanced, separate, PICTURE_THRESHOLD);

		std::printf
		(
			"  instanced against one draw per instance: %.6f bad, max difference %u\n",
			sameScene.m_BadFraction,
			sameScene.m_MaxDifference
		);

		Check(sameScene.m_BadFraction == 0.0, "instanced batches draw the same pixels");

		// Back to the batched scene: hiding every instance re-uploads the transforms and empties the picture; showing them
		// again gives the first picture back.
		std::vector<u8> rendered;
		Check
		(
			RenderModel(viewer, grid, jobSystem, rendered) &&
			rg::gputest::ComparePictures(instanced, rendered, PICTURE_THRESHOLD).m_BadFraction == 0.0,
			"the batched scene again"
		);

		std::vector<core::Affine> worlds;

		for (const rg::ModelInstance& instance : grid.m_Instances)
		{
			worlds.push_back(instance.m_WorldFromLocal);
		}

		const std::vector<u8> hidden(INSTANCES, 0);
		rg::ViewerSetInstanceTransforms(viewer, worlds, hidden);
		std::vector<u8> empty;
		Check(rg::ViewerRender(viewer, {}, &empty), "renders with every instance hidden");
		Check
		(
			rg::gputest::ComparePictures(instanced, empty, PICTURE_THRESHOLD).m_BadFraction > OTHER_PICTURE_BAD_FRACTION,
			"hidden instances leave the picture"
		);

		// Every sphere one unit up: the transforms reach the GPU.
		std::vector<core::Affine> raised = worlds;

		for (core::Affine& world : raised)
		{
			world.m_Values[7] += 1.0f;
		}

		rg::ViewerSetInstanceTransforms(viewer, raised, {});
		std::vector<u8> moved;
		Check(rg::ViewerRender(viewer, {}, &moved), "renders the moved instances");
		Check
		(
			rg::gputest::ComparePictures(instanced, moved, PICTURE_THRESHOLD).m_BadFraction > OTHER_PICTURE_BAD_FRACTION,
			"moved instances move in the picture"
		);

		rg::ViewerSetInstanceTransforms(viewer, worlds, {});
		Check(rg::ViewerRender(viewer, {}, &rendered), "renders the instances back in place");
		Check
		(
			rg::gputest::ComparePictures(instanced, rendered, PICTURE_THRESHOLD).m_BadFraction == 0.0,
			"the first picture comes back"
		);

		CheckInstancesAfterARefusedSubmit(device, viewer, raised, moved);

		// A frame that only moves the camera uploads the instance indices and no transform.
		rg::ViewerCamera orbit;
		orbit.m_Yaw += ORBIT_YAW;
		Check(rg::ViewerRender(viewer, orbit, &rendered), "renders an orbit frame");
		const u64 indexBytes = viewer.m_DrawLists.m_InstanceIndices.size() * sizeof(u32);
		Check(!viewer.m_IsInstanceBufferDirty, "the instance buffer is current");
		Check
		(
			device.m_BytesUploadedThisFrame == indexBytes &&
			indexBytes < INSTANCES * INSTANCE_ROW_BYTES,
			"the orbit frame uploads the instance indices only"
		);

		Check(viewer.m_FrameCost.m_BytesUploaded == indexBytes, "the orbit frame's cost holds the uploaded bytes");

		rg::DestroyModelViewer(viewer);
	}

	// RGBA8 of the given size with a lit shape in it: some pixel is not black and differs from the corner's background.
	bool IsDrawnPicture(const std::vector<u8>& pixels, u32 width, u32 height)
	{
		if (pixels.size() != size_t{ width } * height * 4)
		{
			return false;
		}

		for (size_t pixel = 0; pixel < pixels.size(); pixel += 4)
		{
			const bool isBlack = pixels[pixel] == 0 && pixels[pixel + 1] == 0 && pixels[pixel + 2] == 0;

			if (!isBlack && std::memcmp(&pixels[pixel], pixels.data(), 3) != 0)
			{
				return true;
			}
		}

		return false;
	}

	struct PictureSize
	{
		u32 m_Width = 0;
		u32 m_Height = 0;
	};

	constexpr PictureSize RESIZED_PICTURES[] =
	{
		{ .m_Width = 320, .m_Height = 192 },
		{ .m_Width = 640, .m_Height = 480 },
	};

	// A black, unlit sphere that only emits `emission` (linear light, times the strength): a light source far above 1.
	rg::ModelAsset MakeEmitterModel(f32 emission)
	{
		rg::ModelAsset model;
		model.m_Name = "emitter";
		model.m_Primitives.push_back({ .m_Mesh = rg::MakeMesh(rg::MeshShape::SPHERE, 4), .m_Material = 0 });
		rg::ModelMaterial material;
		material.m_Name = "emitter";
		material.m_BaseColor[0] = material.m_BaseColor[1] = material.m_BaseColor[2] = 0.0f;
		material.m_Metallic = 0.0f;
		material.m_Roughness = 1.0f;
		material.m_Emissive[0] = material.m_Emissive[1] = material.m_Emissive[2] = 1.0f;
		material.m_EmissiveStrength = emission;
		model.m_Materials.push_back(material);
		model.m_Instances.push_back
		(
			{
				.m_Primitive = 0,
				.m_WorldFromLocal = core::MakeAffine
				(
					{
						.x = 0.0f,
						.y = 0.0f,
						.z = 0.0f,
					},
					0.0f,
					1.0f
				),
			}
		);

		rg::ComputeModelBounds(model);

		return model;
	}

	// A nearly black environment, so the only light in the picture is the emitter's.
	rg::BakedIBL MakeDarkEnvironment()
	{
		rg::SkyDesc dark;

		for (u32 channel = 0; channel < 3; ++channel)
		{
			dark.m_Zenith[channel] = dark.m_Horizon[channel] = dark.m_Ground[channel] = 0.01f;
			dark.m_SunRadiance[channel] = 0.0f;
		}

		rg::EnvironmentCube cube;
		rg::RenderSkyToCube(dark, 16, cube);
		rg::BakedIBL ibl;
		rg::BuildIBL
		(
			cube,
			{
				.m_SpecularSize = 16,
				.m_SpecularMipCount = 3,
				.m_SpecularSampleCount = 16,
				.m_LutSize = 16,
				.m_BrdfLutSampleCount = 16,
			},
			ibl
		);

		return ibl;
	}

	// Mean of the red channel over the pixels whose distance from the picture centre lies in [inner, outer) (pixels).
	f64 MeanRedInRing(const std::vector<u8>& pixels, u32 size, f32 inner, f32 outer)
	{
		f64 sum = 0.0;
		u32 count = 0;
		const f32 centre = static_cast<f32>(size) * 0.5f;

		for (u32 y = 0; y < size; ++y)
		{
			for (u32 x = 0; x < size; ++x)
			{
				const f32 distance = std::hypot(static_cast<f32>(x) + 0.5f - centre, static_cast<f32>(y) + 0.5f - centre);

				if (distance >= inner && distance < outer)
				{
					sum += pixels[(static_cast<size_t>(y) * size + x) * 4];
					++count;
				}
			}
		}

		return count != 0 ? sum / count : 0.0;
	}

	// HDR scene colour and bloom (Post.hlsl): the forward passes keep light above 1 in an RGBA16F target, so a brighter emitter
	// spreads more light around itself, and with bloom off the glow is gone while the rest of the picture is the same.
	void CheckHDRBloom(rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Model viewer HDR bloom\n");
		constexpr u32 SIZE = 128;
		constexpr f32 DISTANCE_SCALE = 3.0f; // the sphere covers about a third of the picture
		constexpr f32 EMITTER_RADIUS = 20.0f; // pixels, from the picture at this size and distance
		constexpr f32 RING_INNER = EMITTER_RADIUS + 6.0f;
		constexpr f32 RING_OUTER = EMITTER_RADIUS + 14.0f;
		constexpr f32 CORNER_INNER = 80.0f; // the corners of the picture
		constexpr f64 MIN_GLOW_LEVELS = 3.0; // mean 8-bit levels the glow must add in the ring
		constexpr f32 DIM_EMISSION = 8.0f;
		constexpr f32 BRIGHT_EMISSION = 80.0f;
		constexpr f32 DAYLIGHT_SCALE = 100.0f; // the same scene in brighter units, as with a sun of 100000 lux
		constexpr f64 MAX_UNIT_LEVELS = 1.0; // mean 8-bit levels that half floats may differ between the two units
		rg::ModelViewer viewer;

		if (!rg::CreateModelViewer(viewer, device, SIZE, SIZE, shaderDirectory))
		{
			ReportCreationFailure(device, shaderDirectory);

			return;
		}

		viewer.m_IsTextureCompressionEnabled = false;
		rg::ShadowSettings shadow;
		shadow.m_IsEnabled = false;
		Check
		(
			rg::ViewerSetEnvironment(viewer, MakeDarkEnvironment()) &&
			rg::ViewerSetShadowSettings(viewer, shadow),
			"viewer prepared"
		);

		rg::ViewerClearLights(viewer);
		rg::ViewerCamera view;
		view.m_DistanceScale = DISTANCE_SCALE;
		std::vector<u8> sharp[2];
		std::vector<u8> glowing[2];
		const f32 emissions[2] = { DIM_EMISSION, BRIGHT_EMISSION };

		for (u32 i = 0; i < 2; ++i)
		{
			rg::ViewerBloomSettings bloom;
			bloom.m_IsEnabled = false;
			rg::ViewerSetBloom(viewer, bloom);
			Check
			(
				rg::ViewerSetModel(viewer, MakeEmitterModel(emissions[i]), &jobSystem) &&
				rg::ViewerRender(viewer, view, &sharp[i]) &&
				sharp[i].size() == size_t{ SIZE } * SIZE * 4,
				"renders with bloom off"
			);

			Check(viewer.m_FrameCost.m_PostPasses == 1, "bloom off: the composite is the only post pass");

			bloom.m_IsEnabled = true;
			rg::ViewerSetBloom(viewer, bloom);
			Check(rg::ViewerRender(viewer, view, &glowing[i]), "renders with bloom on");
			const u32 levels = rg::ViewerBloomLevelCount(SIZE, SIZE, bloom.m_LevelCount);
			Check
			(
				levels >= 3 && viewer.m_FrameCost.m_PostPasses == 2 * levels,
				"bloom on: a bright pass, a down and an up pass per level, the composite"
			);
		}

		const f64 dimRingOff = MeanRedInRing(sharp[0], SIZE, RING_INNER, RING_OUTER);
		const f64 dimRingOn = MeanRedInRing(glowing[0], SIZE, RING_INNER, RING_OUTER);
		const f64 brightRingOff = MeanRedInRing(sharp[1], SIZE, RING_INNER, RING_OUTER);
		const f64 brightRingOn = MeanRedInRing(glowing[1], SIZE, RING_INNER, RING_OUTER);
		std::printf
		(
			"  ring mean red: dim %.2f off, %.2f on; bright %.2f off, %.2f on (8-bit levels)\n",
			dimRingOff,
			dimRingOn,
			brightRingOff,
			brightRingOn
		);

		Check(brightRingOn > brightRingOff + MIN_GLOW_LEVELS, "bloom adds a glow around the emitter");

		Check
		(
			brightRingOn > dimRingOn + MIN_GLOW_LEVELS,
			"a brighter emitter glows more: the scene colour is above 1, not clamped"
		);

		Check
		(
			MeanRedInRing(glowing[1], SIZE, CORNER_INNER, 1000.0f) + MIN_GLOW_LEVELS < brightRingOn,
			"the glow fades with the distance from the emitter"
		);

		const size_t centre = (size_t{ SIZE / 2 } * SIZE + SIZE / 2) * 4;
		Check(sharp[1][centre] > 240 && glowing[1][centre] > 240, "the emitter itself reaches white");

		// The same settings give the same picture, and a changed setting is part of the picture hash.
		std::vector<u8> again;
		Check(rg::ViewerRender(viewer, view, &again) && again == glowing[1], "bloom renders the same picture again");

		const u64 hashOn = rg::HashViewerPicture(viewer, view);
		rg::ViewerBloomSettings softer = viewer.m_Bloom;
		softer.m_Intensity *= 0.5f;
		rg::ViewerSetBloom(viewer, softer);
		Check(rg::HashViewerPicture(viewer, view) != hashOn, "the picture hash follows the bloom settings");

		// More light and as much less exposure is the same picture, and it glows as much.
		softer.m_Intensity = rg::ViewerBloomSettings{}.m_Intensity;
		rg::ViewerSetBloom(viewer, softer);
		rg::ViewerCamera darkExposure = view;
		darkExposure.m_Exposure = view.m_Exposure / DAYLIGHT_SCALE;
		std::vector<u8> daylight;
		Check
		(
			rg::ViewerSetModel(viewer, MakeEmitterModel(BRIGHT_EMISSION * DAYLIGHT_SCALE), &jobSystem) &&
			rg::ViewerRender(viewer, darkExposure, &daylight) &&
			daylight.size() == size_t{ SIZE } * SIZE * 4,
			"renders bright light at a low exposure"
		);

		const f64 daylightRing = MeanRedInRing(daylight, SIZE, RING_INNER, RING_OUTER);
		std::printf("  ring mean red at a low exposure: %.2f (8-bit levels)\n", daylightRing);
		Check(std::fabs(daylightRing - brightRingOn) <= MAX_UNIT_LEVELS, "bloom does not fade at a low exposure");

		Check(viewer.m_ColorTarget.m_Index != 0 && rg::ViewerRender(viewer, view, nullptr), "renders without a readback");

		rg::DestroyModelViewer(viewer);
	}

	// The packed HDR target (ModelViewer.h VIEWER_PACKED_HDR_FORMAT, the tile-GPU choice): the bloom scene of CheckHDRBloom drawn
	// into RG11B10F looks like the RGBA16F picture after tone mapping (its 5 to 6 mantissa bits cost at most a few 8-bit levels),
	// and the light above 1 still blooms. Skipped where the device cannot blend into the format.
	void CheckPackedHDRTarget(rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Model viewer packed HDR target\n");

		if (!device.m_Capabilities.m_SupportsRg11b10fColor)
		{
			std::printf("  skipped: the device cannot blend into RG11B10F\n");
			g_HasSkippedSection = true;

			return;
		}

		constexpr u32 SIZE = 128;
		constexpr f32 DISTANCE_SCALE = 3.0f; // as CheckHDRBloom: the sphere covers about a third of the picture
		constexpr f32 EMITTER_RADIUS = 20.0f;
		constexpr f32 RING_INNER = EMITTER_RADIUS + 6.0f;
		constexpr f32 RING_OUTER = EMITTER_RADIUS + 14.0f;
		constexpr f64 MIN_GLOW_LEVELS = 3.0;
		constexpr f32 BRIGHT_EMISSION = 80.0f;
		// The packed format's rounding after exposure, bloom and tone mapping, in 8-bit levels. Measured on a
		// desktop GPU (Vulkan, Direct3D 12 and SDL GPU alike): bloom off identical; bloom on mean 1.262, worst 6, 3.08 % of the
		// pixels over 4 levels, the rounding of the bloom chain's levels adding up in the halo. The bounds keep headroom over
		// that and fail on a wrong format or a broken chain (a lost halo is tens of levels).
		constexpr f64 MAX_MEAN_LEVELS = 2.0;
		constexpr u32 MAX_WORST_LEVELS = 8;
		constexpr u32 PACKED_THRESHOLD = 4; // levels a pixel may differ by and still count as the same
		constexpr f64 MAX_BAD_FRACTION = 0.05;
		const rg::ViewerHDRFormat requests[2] = { rg::ViewerHDRFormat::RGBA16F, rg::ViewerHDRFormat::RG11B10F };
		const rg::TextureFormat expected[2] = { rg::VIEWER_HDR_FORMAT, rg::VIEWER_PACKED_HDR_FORMAT };
		std::vector<u8> sharp[2];
		std::vector<u8> glowing[2];

		for (u32 i = 0; i < 2; ++i)
		{
			rg::ModelViewer viewer;

			if (!rg::CreateModelViewer(viewer, device, SIZE, SIZE, shaderDirectory, core::HeapAllocator(), requests[i]))
			{
				ReportCreationFailure(device, shaderDirectory);

				return;
			}

			Check(viewer.m_HdrFormat == expected[i], "the viewer draws into the format asked for");
			viewer.m_IsTextureCompressionEnabled = false;
			rg::ShadowSettings shadow;
			shadow.m_IsEnabled = false;
			rg::ViewerCamera view;
			view.m_DistanceScale = DISTANCE_SCALE;
			rg::ViewerBloomSettings bloom;
			bloom.m_IsEnabled = false;
			rg::ViewerSetBloom(viewer, bloom);
			Check
			(
				rg::ViewerSetEnvironment(viewer, MakeDarkEnvironment()) &&
				rg::ViewerSetShadowSettings(viewer, shadow),
				"viewer prepared"
			);

			rg::ViewerClearLights(viewer);
			Check
			(
				rg::ViewerSetModel(viewer, MakeEmitterModel(BRIGHT_EMISSION), &jobSystem) &&
				rg::ViewerRender(viewer, view, &sharp[i]) &&
				sharp[i].size() == size_t{ SIZE } * SIZE * 4,
				"renders with bloom off"
			);

			bloom.m_IsEnabled = true;
			rg::ViewerSetBloom(viewer, bloom);
			Check(rg::ViewerRender(viewer, view, &glowing[i]), "renders with bloom on");
			rg::DestroyModelViewer(viewer);
		}

		if (sharp[1].size() != sharp[0].size() || glowing[1].size() != glowing[0].size())
		{
			return;
		}

		for (u32 b = 0; b < 2; ++b)
		{
			const std::vector<u8>& wide = b == 0 ? sharp[0] : glowing[0];
			const std::vector<u8>& packed = b == 0 ? sharp[1] : glowing[1];
			const rg::gputest::PictureDifference difference = rg::gputest::ComparePictures(wide, packed, PACKED_THRESHOLD);
			std::printf
			(
				"  bloom %s, RG11B10F against RGBA16F: mean %.3f, worst %u, %.4f %% over %u levels\n",
				b == 0 ? "off" : "on",
				difference.m_Mean,
				difference.m_MaxDifference,
				difference.m_BadFraction * 100.0,
				PACKED_THRESHOLD
			);

			Check
			(
				difference.m_Mean <= MAX_MEAN_LEVELS &&
				difference.m_MaxDifference <= MAX_WORST_LEVELS &&
				difference.m_BadFraction <= MAX_BAD_FRACTION,
				"the packed target gives the same picture within its rounding"
			);
		}

		const f64 ringOff = MeanRedInRing(sharp[1], SIZE, RING_INNER, RING_OUTER);
		const f64 ringOn = MeanRedInRing(glowing[1], SIZE, RING_INNER, RING_OUTER);
		Check(ringOn > ringOff + MIN_GLOW_LEVELS, "light above 1 in the packed target still blooms");
	}

	void CheckResizedViewer(rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Model viewer resize\n");
		rg::ModelViewer viewer;

		if (!rg::CreateModelViewer(viewer, device, TARGET_SIZE, TARGET_SIZE, shaderDirectory))
		{
			ReportCreationFailure(device, shaderDirectory);

			return;
		}

		viewer.m_IsTextureCompressionEnabled = false;
		std::vector<u8> pixels;
		Check
		(
			rg::ViewerSetEnvironment(viewer, MakeSmallEnvironment()) &&
			rg::ViewerSetModel(viewer, rg::MakeMaterialGridModel(3, 3), &jobSystem) &&
			rg::ViewerRender(viewer, {}, &pixels),
			"viewer renders before the resize"
		);

		for (const PictureSize size : RESIZED_PICTURES)
		{
			const u64 oldHash = rg::HashViewerPicture(viewer, {});
			Check
			(
				rg::ResizeModelViewer(viewer, size.m_Width, size.m_Height) &&
				viewer.m_Width == size.m_Width &&
				viewer.m_Height == size.m_Height,
				"the viewer takes the new size"
			);

			Check(rg::HashViewerPicture(viewer, {}) != oldHash, "the picture hash changes with the size");

			Check
			(
				rg::ViewerRender(viewer, {}, &pixels) &&
				IsDrawnPicture(pixels, size.m_Width, size.m_Height),
				"and renders a picture of that size"
			);
		}

		const u64 hash = rg::HashViewerPicture(viewer, {});
		Check
		(
			rg::ResizeModelViewer(viewer, viewer.m_Width, viewer.m_Height) &&
			rg::HashViewerPicture(viewer, {}) == hash,
			"the same size changes nothing"
		);

		Check(!rg::ResizeModelViewer(viewer, 0, TARGET_SIZE) && rg::HashViewerPicture(viewer, {}) == hash, "zero is refused");

		rg::DestroyModelViewer(viewer);
	}

	void CheckResizedMaterialPreview(rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Material preview resize\n");
		rg::ShaderBlobs blobs;
		rg::MaterialPreview preview;

		if (!rg::LoadShaderBlobs(shaderDirectory, rg::UsesSPIRVShaders(device), blobs) ||
			!rg::CreateMaterialPreview(preview, device, blobs, TARGET_SIZE, { .m_Jobs = &jobSystem }))
		{
			ReportCreationFailure(device, shaderDirectory);

			return;
		}

		std::vector<u8> pixels;
		Check(rg::RenderPreview(preview, pixels), "preview renders before the resize");

		for (const PictureSize size : RESIZED_PICTURES)
		{
			Check
			(
				rg::ResizeMaterialPreview(preview, size.m_Width, size.m_Height) &&
				preview.m_Renderer.m_Width == size.m_Width &&
				preview.m_Renderer.m_Height == size.m_Height,
				"the preview takes the new size"
			);

			Check
			(
				rg::RenderPreview(preview, pixels) &&
				IsDrawnPicture(pixels, size.m_Width, size.m_Height),
				"and renders a picture of that size"
			);
		}

		rg::DestroyMaterialPreview(preview);
	}

	// ------------------------------------------------------------------------------------------------ zero readback
	constexpr const char* GPU_RENDERER_NAME = "gpu"; // SDL's SDL_GPU renderer
	// the hidden window and the renderer's backbuffer: every picture fits
	constexpr int ZERO_READBACK_WINDOW_SIZE = 1024;
	constexpr PictureSize ZERO_READBACK_PICTURE = { .m_Width = 512, .m_Height = 512 };
	constexpr PictureSize ZERO_READBACK_RESIZED = { .m_Width = 640, .m_Height = 384 };
	constexpr PictureSize ZERO_READBACK_BENCHMARK_SIZES[] =
	{
		{ .m_Width = 512, .m_Height = 512 },
		{ .m_Width = 1024, .m_Height = 1024 },
	};
	constexpr u32 ZERO_READBACK_GRID_SIDE = 5; // the 5 x 5 material grid
	// not timed: first-use pipeline and allocation work
	constexpr u32 BENCHMARK_WARMUP_FRAME_COUNT = 2;
	constexpr u32 BENCHMARK_FRAME_COUNT = 20;
	// radians per frame, so that every frame draws a new view
	constexpr f32 BENCHMARK_YAW_STEP = 0.05f;
	// pixels the shown picture may differ in from the read-back one
	constexpr f64 SHOWN_PICTURE_BAD_FRACTION = 0.01;
	constexpr f64 MILLISECONDS_PER_SECOND = 1000.0;

	// The textures a displayed frame uses: the wrapper of the zero-readback path, the copy of the readback path.
	struct DisplayTextures
	{
		SDL_Texture* m_Wrapped = nullptr;
		SDL_Texture* m_Uploaded = nullptr;
		std::vector<u8> m_Pixels;
	};

	void DestroyWrapper(SDL_Texture*& wrapped)
	{
		if (wrapped != nullptr)
		{
			SDL_DestroyTexture(wrapped);
			wrapped = nullptr;
		}
	}

	void DestroyDisplayTextures(DisplayTextures& textures)
	{
		DestroyWrapper(textures.m_Wrapped);
		DestroyWrapper(textures.m_Uploaded); // the same call: an SDL_Texture either way
		textures = DisplayTextures{};
	}

	// Wraps the viewer's colour target for `renderer`: true when the last ViewerRender's picture can be drawn with no copy.
	bool WrapViewerTarget(SDL_Renderer* renderer, const rg::ModelViewer& viewer, SDL_Texture*& wrapped)
	{
		return rg::WrapSDLGPUTexture
		(
			renderer,
			wrapped,
			rg::GetNativeSDLGPUTexture(*viewer.m_Device, viewer.m_ColorTarget),
			viewer.m_Width,
			viewer.m_Height
		);
	}

	// `texture` drawn by `renderer` at its own size in the top-left corner, then read back from the renderer into `rgba`
	// (width x height x 4, top row first). Only the test reads back: the editor's zero-readback path never does.
	bool ReadDisplayedPicture(SDL_Renderer* renderer, SDL_Texture* texture, u32 width, u32 height, std::vector<u8>& rgba)
	{
		const SDL_FRect destination =
		{
			0.0f,
			0.0f,
			static_cast<float>(width),
			static_cast<float>(height),
		};

		SDL_SetRenderDrawColor(renderer, 0, 0, 0, SDL_ALPHA_OPAQUE);

		if (!SDL_RenderClear(renderer) ||
			!SDL_RenderTexture(renderer, texture, nullptr, &destination))
		{
			return false;
		}

		const SDL_Rect area = { 0, 0, static_cast<int>(width), static_cast<int>(height) };
		SDL_Surface* read = SDL_RenderReadPixels(renderer, &area);

		if (read == nullptr)
		{
			return false;
		}

		SDL_Surface* converted = SDL_ConvertSurface(read, SDL_PIXELFORMAT_RGBA32);
		SDL_DestroySurface(read);

		if (converted == nullptr)
		{
			return false;
		}

		const size_t rowBytes = size_t{ width } * 4;
		rgba.resize(rowBytes * height);

		for (u32 row = 0; row < height; ++row)
		{
			const u8* const source = static_cast<const u8*>(converted->pixels) + size_t{ row } * converted->pitch;
			std::memcpy(rgba.data() + row * rowBytes, source, rowBytes);
		}

		SDL_DestroySurface(converted);

		return true;
	}

	// Mean milliseconds of one displayed frame of `viewer`: render, hand the picture to the renderer (readback + upload, or
	// zero readback + wrap), draw it, and wait until the GPU is done, so both paths are timed to the same point. Over
	// BENCHMARK_FRAME_COUNT frames after BENCHMARK_WARMUP_FRAME_COUNT; negative when a frame failed.
	f64 MeasureDisplayFrames
	(
		rg::ModelViewer& viewer,
		SDL_Renderer* renderer,
		SDL_GPUDevice* gpuDevice,
		bool isZeroReadback,
		DisplayTextures& textures
	)
	{
		u64 start = 0;

		for (u32 frame = 0; frame < BENCHMARK_WARMUP_FRAME_COUNT + BENCHMARK_FRAME_COUNT; ++frame)
		{
			if (frame == BENCHMARK_WARMUP_FRAME_COUNT)
			{
				start = SDL_GetPerformanceCounter();
			}

			rg::ViewerCamera view;
			view.m_Yaw = static_cast<f32>(frame) * BENCHMARK_YAW_STEP;
			bool isHandedOver = rg::ViewerRender(viewer, view, isZeroReadback ? nullptr : &textures.m_Pixels);

			if (isHandedOver && isZeroReadback)
			{
				isHandedOver = WrapViewerTarget(renderer, viewer, textures.m_Wrapped);
			}
			else if (isHandedOver)
			{
				isHandedOver = rg::UploadRGBAToSDLTexture
				(
					renderer,
					textures.m_Uploaded,
					textures.m_Pixels.data(),
					viewer.m_Width,
					viewer.m_Height
				);
			}

			SDL_Texture* const shown = isZeroReadback ? textures.m_Wrapped : textures.m_Uploaded;
			const bool isDrawn = isHandedOver &&
				SDL_RenderClear(renderer) &&
				SDL_RenderTexture(renderer, shown, nullptr, nullptr) &&
				SDL_FlushRenderer(renderer) &&
				SDL_WaitForGPUIdle(gpuDevice);

			if (!isDrawn)
			{
				return -1.0;
			}
		}

		const u64 ticks = SDL_GetPerformanceCounter() - start;

		return static_cast<f64>(ticks) * MILLISECONDS_PER_SECOND / static_cast<f64>(SDL_GetPerformanceFrequency()) /
			BENCHMARK_FRAME_COUNT;
	}

	// Times both display paths at every benchmark size and prints one "zero-readback benchmark:" line per size.
	void BenchmarkZeroReadback(rg::ModelViewer& viewer, SDL_Renderer* renderer, SDL_GPUDevice* gpuDevice)
	{
		DisplayTextures textures;

		for (const PictureSize size : ZERO_READBACK_BENCHMARK_SIZES)
		{
			DestroyWrapper(textures.m_Wrapped); // it shows the colour target the resize releases

			if (!rg::ResizeModelViewer(viewer, size.m_Width, size.m_Height))
			{
				Check(false, "the viewer takes the benchmark size");
				continue;
			}

			const f64 readbackMs = MeasureDisplayFrames(viewer, renderer, gpuDevice, false, textures);

			const f64 zeroReadbackMs = MeasureDisplayFrames(viewer, renderer, gpuDevice, true, textures);

			Check(readbackMs >= 0.0 && zeroReadbackMs >= 0.0, "both display paths draw every benchmark frame");

			std::printf
			(
				"  zero-readback benchmark: %ux%u, %u frames: readback + UploadRGBAToSDLTexture %.3f ms/frame, "
				"zero-readback + WrapSDLGPUTexture %.3f ms/frame (%.2fx, %.3f ms saved per frame)\n",
				size.m_Width,
				size.m_Height,
				BENCHMARK_FRAME_COUNT,
				readbackMs,
				zeroReadbackMs,
				zeroReadbackMs > 0.0 ? readbackMs / zeroReadbackMs : 0.0,
				readbackMs - zeroReadbackMs
			);
		}

		DestroyDisplayTextures(textures);
	}

	// The zero-readback path of the editor (ModelViewerGPU.cpp) on a device that adopted the "gpu" renderer's SDL_GPUDevice.
	// Has its own hidden window, renderer and device, so it does not depend on the --backend of the run.
	void CheckZeroReadbackDisplay(const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Zero-readback display (SDL gpu renderer)\n");

		if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
		{
			std::printf("  skipped: no video subsystem (%s)\n", SDL_GetError());
			g_HasSkippedSection = true;

			return;
		}

		SDL_Window* window =
			SDL_CreateWindow("prismlab zero readback", ZERO_READBACK_WINDOW_SIZE, ZERO_READBACK_WINDOW_SIZE, SDL_WINDOW_HIDDEN);

		SDL_Renderer* renderer = window != nullptr ? SDL_CreateRenderer(window, GPU_RENDERER_NAME) : nullptr;
		SDL_GPUDevice* const gpuDevice = rg::GetSDLRendererGPUDevice(renderer);
		rg::Device device;
		rg::ModelViewer viewer;
		bool hasViewer = false;
		DisplayTextures textures;

		if (gpuDevice == nullptr)
		{
			std::printf("  skipped: no SDL gpu renderer here (%s)\n", SDL_GetError());
			g_HasSkippedSection = true;
		}
		else if (!rg::CreateDevice(device, { .m_ExternalSDLGPUDevice = gpuDevice }))
		{
			Check(false, "the device adopts the renderer's GPU device");
		}
		else if (!rg::CreateModelViewer
		(
			viewer,
			device,
			ZERO_READBACK_PICTURE.m_Width,
			ZERO_READBACK_PICTURE.m_Height,
			shaderDirectory
		))
		{
			ReportCreationFailure(device, shaderDirectory);
			rg::DestroyDevice(device);
		}
		else
		{
			hasViewer = true;
			Check
			(
				rg::GetNativeSDLGPUDevice(device) == gpuDevice && !device.m_OwnsNativeDevice,
				"the device adopts the renderer's GPU device without owning it"
			);

			viewer.m_IsTextureCompressionEnabled = false;
			const rg::ModelAsset grid = rg::MakeMaterialGridModel(ZERO_READBACK_GRID_SIDE, ZERO_READBACK_GRID_SIDE);

			Check
			(
				rg::ViewerSetEnvironment(viewer, MakeSmallEnvironment()) && // the procedural sky
				rg::ViewerSetModel(viewer, grid, &jobSystem),
				"viewer prepared with the material grid and the sky"
			);

			Check
			(
				rg::ViewerRender(viewer, {}, nullptr) &&
				WrapViewerTarget(renderer, viewer, textures.m_Wrapped),
				"renders with no readback and wraps its colour target"
			);

			SDL_Texture* const firstWrapper = textures.m_Wrapped;
			Check
			(
				WrapViewerTarget(renderer, viewer, textures.m_Wrapped) &&
				textures.m_Wrapped == firstWrapper,
				"wrapping the same target again keeps the wrapper"
			);

			std::vector<u8> shown;
			Check
			(
				textures.m_Wrapped != nullptr &&
				ReadDisplayedPicture(renderer, textures.m_Wrapped, viewer.m_Width, viewer.m_Height, shown) &&
				IsDrawnPicture(shown, viewer.m_Width, viewer.m_Height),
				"the renderer draws the wrapped picture"
			);

			std::vector<u8> readBack;
			Check
			(
				rg::ViewerRender(viewer, {}, &readBack) &&
				rg::gputest::ComparePictures(readBack, shown, PICTURE_THRESHOLD).m_BadFraction <=
					SHOWN_PICTURE_BAD_FRACTION,
				"and it is the picture the readback path gives"
			);

			// the wrapper goes before the colour target the resize releases
			DestroyWrapper(textures.m_Wrapped);

			Check
			(
				rg::ResizeModelViewer(viewer, ZERO_READBACK_RESIZED.m_Width, ZERO_READBACK_RESIZED.m_Height) &&
				rg::ViewerRender(viewer, {}, nullptr) &&
				WrapViewerTarget(renderer, viewer, textures.m_Wrapped) &&
				ReadDisplayedPicture(renderer, textures.m_Wrapped, viewer.m_Width, viewer.m_Height, shown) &&
				IsDrawnPicture(shown, ZERO_READBACK_RESIZED.m_Width, ZERO_READBACK_RESIZED.m_Height),
				"after a resize the new target is wrapped and drawn"
			);

			DestroyDisplayTextures(textures);
			BenchmarkZeroReadback(viewer, renderer, gpuDevice);
		}

		if (hasViewer)
		{
			rg::DestroyModelViewer(viewer);
			rg::DestroyDevice(device);
			SDL_SetRenderDrawColor(renderer, 0, 0, 0, SDL_ALPHA_OPAQUE);
			const SDL_Rect pixel = { 0, 0, 1, 1 };
			SDL_Surface* afterwards = SDL_RenderClear(renderer) ? SDL_RenderReadPixels(renderer, &pixel) : nullptr;
			Check
			(
				afterwards != nullptr && rg::GetSDLRendererGPUDevice(renderer) == gpuDevice,
				"the renderer's GPU device outlives the device that adopted it"
			);

			if (afterwards != nullptr)
			{
				SDL_DestroySurface(afterwards);
			}
		}

		if (renderer != nullptr)
		{
			SDL_DestroyRenderer(renderer);
		}

		if (window != nullptr)
		{
			SDL_DestroyWindow(window);
		}

		SDL_QuitSubSystem(SDL_INIT_VIDEO);
	}
} // namespace

// A program that only makes a device, as the render tool does, reads no events: SDL's own handlers would take Ctrl+C and
// a request to end, and nothing would act on them.
static void CheckStopSignalsStayWithTheProgram()
{
	for (const int number : { SIGINT, SIGTERM })
	{
		const auto handler = std::signal(number, SIG_DFL);
		const bool isDefault = handler == SIG_DFL;
		Check(isDefault, number == SIGINT ? "Ctrl+C still ends the program" : "a request to end still ends the program");

		if (!isDefault)
		{
			std::signal(number, handler);
		}
	}
}

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	render::gputest::CommonOptions options;

	for (int i = 1; i < argc; ++i)
	{
		render::gputest::ParseCommonOption(argc, argv, i, options);
	}

	// A shell can start a program in the background with SIGINT ignored.
	std::signal(SIGINT, SIG_DFL);
	std::signal(SIGTERM, SIG_DFL);
	rg::Device device;

	if (!render::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}

	CheckStopSignalsStayWithTheProgram();
	std::printf("Renderer tables and barriers on %s\n", rg::GetBackendName(device));
	char shaderDirectory[512];
	rg::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
	{
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		CheckParticleBarriers(device, shaderDirectory, jobSystem);
		CheckCulledDrawBarriers(device, shaderDirectory, jobSystem);
		CheckTablesOfAnotherScene(device, shaderDirectory, jobSystem, rg::CullMode::CPU);
		CheckTablesOfAnotherScene(device, shaderDirectory, jobSystem, rg::CullMode::GPU);
		CheckTablesAfterARefusedSubmit(device, shaderDirectory, jobSystem, rg::CullMode::CPU);
		CheckTablesAfterARefusedSubmit(device, shaderDirectory, jobSystem, rg::CullMode::GPU);
		Check(rg::gputest::HasNoValidationMessages(device), "no validation messages from the renderer");
		CheckNormalScale(device, shaderDirectory, jobSystem);
		CheckInstancedViewer(device, shaderDirectory, jobSystem);
		CheckResizedViewer(device, shaderDirectory, jobSystem);
		CheckHDRBloom(device, shaderDirectory, jobSystem);
		CheckPackedHDRTarget(device, shaderDirectory, jobSystem);
		CheckResizedMaterialPreview(device, shaderDirectory, jobSystem);
		Check(rg::gputest::HasNoValidationMessages(device), "no validation messages from the model viewer");

		CheckZeroReadbackDisplay(shaderDirectory, jobSystem);
	}

	rg::DestroyDevice(device);
	const int exitCode = render::gputest::FinishTest(g_FailureCount);

	if (exitCode == 0 && g_HasSkippedSection)
	{
		std::printf("SKIP: at least one section did not run\n");

		return EXIT_SKIPPED;
	}

	return exitCode;
}
