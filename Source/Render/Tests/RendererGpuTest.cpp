// Source/Render/Tests/RendererGpuTest.cpp
// What a frame of the renderer owes its GPU copies and its barriers, per backend:
//   - the frame graph knows the particle buffers, so the forward pass's draw reads them behind a planned barrier;
//   - a renderer handed the tables of another scene uploads them, although their versions equal the old ones;
//   - a normal map's scale stretches x and y of the direction the map stores, and leaves its z alone (model viewer).
// With PRISMLAB_PLANNED_BARRIERS=1 and synchronisation validation (a CTest entry on native Vulkan) the renderer's two parts
// also have to run without a validation message.
//   prismlab_render_renderer_gpu_tests [--backend direct3d12|sdlgpu-vulkan|vulkan]     exit 0 = pass, 1 = fail, 77 = skipped
#include <cstdio>
#include <cstring>
#include <vector>

#include "GpuTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Render/Device.h"
#include "Render/FrameGraph/FrameGraphExecutor.h"
#include "Render/Ibl.h"
#include "Render/ModelViewer.h"
#include "Render/ParticleSystem.h"
#include "Render/Renderer.h"
#include "Render/StressScene.h"
#include "Render/Tangents.h"

using namespace render;

// 1 where the build has to make the shader blobs (Tests/CMakeLists.txt).
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr bool ARE_SHADER_BLOBS_REQUIRED = PRISMLAB_HAS_SHADER_BLOBS != 0;
	constexpr int EXIT_SKIPPED = render::gputest::EXIT_SKIPPED; // CTest SKIP_RETURN_CODE (GpuTestSupport.h)
	constexpr u32 TEST_WORKER_COUNT = 2; // workers of the test's own job system
	constexpr u32 TARGET_SIZE = 96;
	constexpr size_t TARGET_BYTES = size_t{ TARGET_SIZE } * TARGET_SIZE * 4; // RGBA8
	constexpr u32 PICTURE_THRESHOLD = 2; // channel levels two pictures may differ by and still count as the same pixel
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

	// True when the renderer exists; else the section is reported and the caller returns.
	bool CreateTestRenderer(Renderer& renderer, Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		ShaderBlobs blobs;
		if (!LoadShaderBlobs(shaderDirectory, UsesSpirvShaders(device), blobs))
		{
			ReportMissingShaderBlobs();
			return false;
		}

		if (!CreateRenderer(renderer, device, TARGET_SIZE, TARGET_SIZE, blobs, { .m_Jobs = &jobSystem }))
		{
			Check(false, "renderer created");
			return false;
		}

		return true;
	}

	// ------------------------------------------------------------------------------------------------ particles
	// The graph's transition of `buffer` before the compiled pass that holds the pass called `passName`; null when there is
	// none, or the graph does not know the buffer.
	const FrameGraphTransition* FindBufferTransition(const FrameGraph& graph, const char* passName, BufferHandle buffer)
	{
		for (const FrameGraphCompiledPass& compiledPass : graph.m_CompiledPasses)
		{
			bool holdsPass = false;
			for (const u32 passIndex : GetRows(graph.m_CompiledDeclaredPasses, compiledPass.m_DeclaredPasses))
			{
				holdsPass = holdsPass || std::strcmp(graph.m_Passes[passIndex].m_Name, passName) == 0;
			}

			if (!holdsPass)
			{
				continue;
			}

			for (u32 row = 0; row < compiledPass.m_TransitionCount; ++row)
			{
				const FrameGraphTransition& transition = graph.m_Transitions[compiledPass.m_FirstTransition + row];
				if (transition.m_IsBuffer &&
					graph.m_Buffers[transition.m_Resource].m_ExternalHandle == PackBufferHandle(buffer))
				{
					return &transition;
				}
			}
		}

		return nullptr;
	}

	// True when the forward pass waits for the simulation's write of `buffer` before the stage that reads it.
	bool IsDrawBehindSimulation(const FrameGraph& graph, BufferHandle buffer, PipelineStageFlags readingStage)
	{
		const FrameGraphTransition* const transition = FindBufferTransition(graph, "Forward", buffer);
		return transition != nullptr && HasFlag(transition->m_Before.m_Access, AccessFlags::SHADER_STORAGE_WRITE) &&
			HasFlag(transition->m_After.m_Stages, readingStage);
	}

	void CheckParticleBarriers(Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Particles in the frame graph\n");
		constexpr u32 PARTICLE_CAPACITY = 4096;
		constexpr u32 FRAME_COUNT = 3; // the clear, then steps that spawn particles
		constexpr u32 STRESS_INSTANCE_COUNT = 64;
		Renderer renderer;
		if (!CreateTestRenderer(renderer, device, shaderDirectory, jobSystem))
		{
			return;
		}

		ParticleSystem particles;
		if (!CreateParticles(particles, device, { .m_Capacity = PARTICLE_CAPACITY }, shaderDirectory))
		{
			ReportMissingShaderBlobs();
			DestroyRenderer(renderer);
			return;
		}

		renderer.m_Particles = &particles;
		renderer.m_CullMode = CullMode::CPU;
		StressScene scene;
		CreateStressScene(scene, { .m_InstanceCount = STRESS_INSTANCE_COUNT }, 1.0f);
		const CullView cullView =
			MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, PassType::FORWARD);
		ViewParameters view;
		view.m_ViewProjection = scene.m_ViewProjection;
		view.m_CameraPosition = scene.m_CameraPosition;
		for (u32 frame = 0; frame < FRAME_COUNT; ++frame)
		{
			FrameStats stats;
			Check
			(
				RenderScene(renderer, scene.m_Meshes, scene.m_Materials, scene.m_Instances, cullView, view, stats, nullptr),
				"a frame with particles renders"
			);
		}

		const FrameGraph& graph = renderer.m_FrameGraph;
		Check
		(
			IsDrawBehindSimulation(graph, particles.m_DrawArguments, PipelineStageFlags::DRAW_INDIRECT),
			"the draw arguments are read behind the simulation's write"
		);
		Check
		(
			IsDrawBehindSimulation(graph, particles.m_LiveIndices, PipelineStageFlags::VERTEX_SHADER),
			"the live list is read behind the simulation's write"
		);
		Check
		(
			IsDrawBehindSimulation(graph, particles.m_Particles, PipelineStageFlags::VERTEX_SHADER),
			"the particles are read behind the simulation's write"
		);
		Check(ParticleLiveCount(particles) > 0, "particles are alive");
		renderer.m_Particles = nullptr;
		DestroyParticles(particles);
		DestroyStressScene(scene);
		DestroyRenderer(renderer);
	}

	// ------------------------------------------------------------------------------------------------ tables of two scenes
	// One instance of one mesh with one material at the origin.
	struct SingleScene
	{
		MeshTable m_Meshes;
		MaterialTable m_Materials;
		InstanceTable m_Instances;
	};

	void CreateSingleScene(SingleScene& scene, MeshShape shape, const MaterialRecord& material)
	{
		scene.m_Meshes = CreateMeshTable();
		scene.m_Materials = CreateMaterialTable();
		const MeshHandle mesh = AddMesh(scene.m_Meshes, MakeMesh(shape));
		const MaterialHandle materialHandle = AddMaterial(scene.m_Materials, material);
		AddInstance
		(
			scene.m_Instances,
			scene.m_Meshes,
			{
				.m_Mesh = mesh,
				.m_Material = materialHandle,
				.m_WorldFromLocal = core::MakeAffine({ 0.0f, 0.0f, 0.0f }, 0.5f, 1.0f),
			}
		);
	}

	void DestroySingleScene(SingleScene& scene)
	{
		DestroyMeshTable(scene.m_Meshes);
		DestroyMaterialTable(scene.m_Materials);
		scene = SingleScene{};
	}

	bool RenderSingleScene(Renderer& renderer, SingleScene& scene, std::vector<u8>& pixels)
	{
		constexpr f32 FIELD_OF_VIEW = 0.9f; // radians
		constexpr f32 FAR_DISTANCE = 100.0f;
		const core::Vec3 eye = { 0.0f, 1.0f, 2.5f };
		ViewParameters view;
		view.m_ViewProjection = core::Multiply
		(
			core::Perspective(FIELD_OF_VIEW, 1.0f, 0.1f, FAR_DISTANCE),
			core::LookAt(eye, { 0.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f })
		);
		view.m_CameraPosition = eye;
		const CullView cullView = MakeCullView(view.m_ViewProjection, eye, FAR_DISTANCE, PassType::FORWARD);
		FrameStats stats;
		return RenderScene
		(
			renderer,
			scene.m_Meshes,
			scene.m_Materials,
			scene.m_Instances,
			cullView,
			view,
			stats,
			&pixels
		) && pixels.size() == TARGET_BYTES;
	}

	// A renderer that drew the first scene draws the second as a renderer that never saw another one does.
	void CheckTablesOfAnotherScene
	(
		Device& device,
		const char* shaderDirectory,
		jobs::JobSystem& jobSystem,
		CullMode cullMode
	)
	{
		std::printf("Tables of another scene, %s culling\n", cullMode == CullMode::GPU ? "GPU" : "CPU");
		Renderer reused;
		if (!CreateTestRenderer(reused, device, shaderDirectory, jobSystem))
		{
			return;
		}

		Renderer fresh;
		if (!CreateTestRenderer(fresh, device, shaderDirectory, jobSystem))
		{
			DestroyRenderer(reused);
			return;
		}

		if (cullMode == CullMode::GPU &&
			(!EnableGpuCulling(reused, shaderDirectory) || !EnableGpuCulling(fresh, shaderDirectory)))
		{
			ReportMissingShaderBlobs();
			DestroyRenderer(fresh);
			DestroyRenderer(reused);
			return;
		}

		reused.m_CullMode = cullMode;
		fresh.m_CullMode = cullMode;
		SingleScene first;
		SingleScene second;
		const MaterialRecord red =
		{
			.m_BaseColor = { 0.9f, 0.1f, 0.1f },
		};
		const MaterialRecord green =
		{
			.m_BaseColor = { 0.1f, 0.9f, 0.1f },
		};
		CreateSingleScene(first, MeshShape::CUBE, red);
		CreateSingleScene(second, MeshShape::SPHERE, green);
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
			gputest::ComparePictures(firstPixels, freshPixels, PICTURE_THRESHOLD).m_BadFraction > 0.01,
			"the two scenes look different"
		);
		Check
		(
			gputest::ComparePictures(secondPixels, freshPixels, PICTURE_THRESHOLD).m_BadFraction == 0.0,
			"the reused renderer draws the second scene's mesh and material"
		);
		DestroySingleScene(second);
		DestroySingleScene(first);
		DestroyRenderer(fresh);
		DestroyRenderer(reused);
	}

	// ------------------------------------------------------------------------------------------------ normal map scale
	// A sphere whose normal map is one texel everywhere: red `normalRed`, green the middle value, so the direction leans
	// along the tangent alone.
	ModelAsset MakeTiltedSphereModel(u8 normalRed, f32 normalScale, jobs::JobSystem* tangentJobs)
	{
		constexpr u32 IMAGE_SIZE = 4;
		ModelAsset model;
		model.m_Name = "tilted normal";
		model.m_Primitives.push_back({ .m_Mesh = MakeMesh(MeshShape::SPHERE, 4), .m_Material = 0 });
		ModelImage image;
		image.m_Width = IMAGE_SIZE;
		image.m_Height = IMAGE_SIZE;
		image.m_IsSrgb = false;
		for (u32 texel = 0; texel < IMAGE_SIZE * IMAGE_SIZE; ++texel)
		{
			image.m_Rgba.insert(image.m_Rgba.end(), { normalRed, 128, 255, 255 });
		}

		model.m_Images.push_back(image);
		ModelMaterial material;
		material.m_Name = "tilted";
		material.m_Metallic = 0.0f;
		material.m_Roughness = 0.8f;
		material.m_NormalScale = normalScale;
		material.m_NormalTexture.m_Image = 0;
		model.m_Materials.push_back(material);
		model.m_Instances.push_back
		(
			{ .m_Primitive = 0, .m_WorldFromLocal = core::MakeAffine({ 0.0f, 0.0f, 0.0f }, 0.0f, 1.0f) }
		);
		if (tangentJobs != nullptr)
		{
			GenerateModelTangents(model, tangentJobs);
		}

		ComputeModelBounds(model);
		return model;
	}

	bool RenderModel(ModelViewer& viewer, const ModelAsset& model, jobs::JobSystem& jobSystem, std::vector<u8>& pixels)
	{
		return ViewerSetModel(viewer, model, &jobSystem) && ViewerRender(viewer, {}, &pixels) &&
			pixels.size() == TARGET_BYTES;
	}

	void CheckNormalScale(Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("Normal map scale\n");
		ModelViewer viewer;
		if (!CreateModelViewer(viewer, device, TARGET_SIZE, TARGET_SIZE, shaderDirectory))
		{
			ReportMissingShaderBlobs();
			return;
		}

		viewer.m_IsTextureCompressionEnabled = false;
		EnvironmentCube cube;
		RenderSkyToCube({}, 64, cube);
		BakedIbl ibl;
		BuildIbl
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
		ShadowSettings shadow;
		shadow.m_IsEnabled = false;
		Check(ViewerSetEnvironment(viewer, ibl) && ViewerSetShadowSettings(viewer, shadow), "viewer prepared");
		ViewerClearLights(viewer);
		ViewerAddLight(viewer, MakeDirectionalLight({ -1.0f, -0.3f, -0.4f }, 3.0f, false));
		// Red 185 stores x = 0.451 and z = 0.893: scaled by 2, atan(0.902 / 0.893) = 45.3 degrees. Red 218 stores x = 0.710
		// and z = 0.704: at scale 1, 45.2 degrees. A z rebuilt after the scale would tilt the first by 64 degrees.
		constexpr u8 HALF_TILT_RED = 185;
		constexpr u8 FULL_TILT_RED = 218;
		constexpr f64 SAME_PICTURE_BAD_FRACTION = 0.005;
		constexpr f64 OTHER_PICTURE_BAD_FRACTION = 0.05;
		for (const bool hasTangents : { false, true })
		{
			std::printf("  frame from %s\n", hasTangents ? "vertex tangents" : "screen-space derivatives");
			jobs::JobSystem* const tangentJobs = hasTangents ? &jobSystem : nullptr;
			std::vector<u8> scaled;
			std::vector<u8> unscaled;
			std::vector<u8> flat;
			Check
			(
				RenderModel(viewer, MakeTiltedSphereModel(HALF_TILT_RED, 2.0f, tangentJobs), jobSystem, scaled) &&
					RenderModel(viewer, MakeTiltedSphereModel(FULL_TILT_RED, 1.0f, tangentJobs), jobSystem, unscaled) &&
					RenderModel(viewer, MakeTiltedSphereModel(FULL_TILT_RED, 0.0f, tangentJobs), jobSystem, flat),
				"the three spheres render"
			);
			Check
			(
				gputest::ComparePictures(unscaled, flat, PICTURE_THRESHOLD).m_BadFraction > OTHER_PICTURE_BAD_FRACTION,
				"the tilt shows in the picture"
			);
			Check
			(
				gputest::ComparePictures(scaled, unscaled, PICTURE_THRESHOLD).m_BadFraction <=
					SAME_PICTURE_BAD_FRACTION,
				"a half tilt at scale 2 looks like a full tilt at scale 1"
			);
		}

		DestroyModelViewer(viewer);
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	render::gputest::CommonOptions options;
	for (int i = 1; i < argc; ++i)
	{
		render::gputest::ParseCommonOption(argc, argv, i, options);
	}

	Device device;
	if (!render::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}

	std::printf("Renderer tables and barriers on %s\n", GetBackendName(device));
	char shaderDirectory[512];
	DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
	{
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		CheckParticleBarriers(device, shaderDirectory, jobSystem);
		CheckTablesOfAnotherScene(device, shaderDirectory, jobSystem, CullMode::CPU);
		CheckTablesOfAnotherScene(device, shaderDirectory, jobSystem, CullMode::GPU);
		Check(GetValidationMessageCount(device) == 0, "no validation messages from the renderer");
		CheckNormalScale(device, shaderDirectory, jobSystem);
	}

	DestroyDevice(device);
	const int exitCode = render::gputest::FinishTest(g_FailureCount);
	if (exitCode == 0 && g_HasSkippedSection)
	{
		std::printf("SKIP: at least one section did not run\n");
		return EXIT_SKIPPED;
	}

	return exitCode;
}
