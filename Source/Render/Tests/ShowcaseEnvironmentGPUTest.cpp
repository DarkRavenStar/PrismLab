// Source/Render/Tests/ShowcaseEnvironmentGPUTest.cpp
// The model showcase lit by an environment (Renderer.h SetRendererEnvironment), per backend, with the debug layers on:
//   - the environment draws a backdrop where no instance is and lights the instances;
//   - GPU culling with Hi-Z occlusion stays on: it keeps the same instances as without the environment, and its picture
//     matches the CPU path's;
//   - the packed record switch and the yaw, exposure and backdrop peak settings do what Renderer.h says;
//   - detaching the environment gives back the picture from before it was attached, pixel for pixel.
// The native Vulkan validation messages are counted here. The SDL GPU backends report through the layer's own output and
// SDL's log, which the CTest entries fail on (Tests/CMakeLists.txt).
// prismlab_render_showcase_environment_gpu_tests [--backend direct3d12|sdlgpu-vulkan|vulkan] 0 = pass, 1 = fail, 77 =
// skipped

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "GPUTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Render/Device.h"
#include "Render/IBL.h"
#include "Render/ModelShowcase.h"
#include "Render/ModelViewer.h"
#include "Render/Renderer.h"

namespace rg = render;

// 1 where the build has to make the shader blobs (Tests/CMakeLists.txt).
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr u32 TEST_WORKER_COUNT = 2;
	constexpr u32 WIDTH = 320;
	constexpr u32 HEIGHT = 180;
	constexpr size_t PICTURE_BYTES = size_t{ WIDTH } * HEIGHT * 4;
	constexpr u32 INSTANCE_COUNT = 1500;
	// channel levels two pictures may differ by and still count as the same pixel
	constexpr u32 PICTURE_THRESHOLD = 2;
	constexpr f64 SAME_PICTURE_BAD_FRACTION = 0.001;
	constexpr f64 OTHER_PICTURE_BAD_FRACTION = 0.05;
	// frames before a picture is taken: occlusion culling draws from the last frame's history
	constexpr u32 SETTLE_FRAME_COUNT = 3;
	u32 g_FailureCount = 0;

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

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

	bool Render(rg::Renderer& renderer, rg::StressScene& scene, rg::FrameStats& stats, std::vector<u8>& pixels)
	{
		const rg::CullView cullView =
			rg::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, rg::PassType::FORWARD);

		rg::ViewParameters view;
		view.m_ViewProjection = scene.m_ViewProjection;
		view.m_CameraPosition = scene.m_CameraPosition;
		bool ok = true;

		for (u32 frame = 0; frame < SETTLE_FRAME_COUNT && ok; ++frame)
		{
			ok = rg::RenderScene
			(
				renderer,
				scene.m_Meshes,
				scene.m_Materials,
				scene.m_Instances,
				cullView,
				view,
				stats,
				frame + 1 == SETTLE_FRAME_COUNT ? &pixels : nullptr
			);
		}

		return ok && pixels.size() == PICTURE_BYTES;
	}

	f64 MeanBrightness(const std::vector<u8>& pixels)
	{
		f64 sum = 0.0;

		for (size_t p = 0; p + 3 < pixels.size(); p += 4)
		{
			sum += pixels[p] + pixels[p + 1] + pixels[p + 2];
		}

		return pixels.empty() ? 0.0 : sum / (static_cast<f64>(pixels.size() / 4) * 3.0);
	}

	bool IsSame(const std::vector<u8>& a, const std::vector<u8>& b)
	{
		return rg::gputest::ComparePictures(a, b, PICTURE_THRESHOLD).m_BadFraction <= SAME_PICTURE_BAD_FRACTION;
	}

	bool IsOther(const std::vector<u8>& a, const std::vector<u8>& b)
	{
		return rg::gputest::ComparePictures(a, b, PICTURE_THRESHOLD).m_BadFraction > OTHER_PICTURE_BAD_FRACTION;
	}

	void CheckShowcase(rg::Renderer& renderer, rg::StressScene& scene, const char* shaderDirectory)
	{
		rg::FrameStats plainStats;
		std::vector<u8> plain;
		Check(Render(renderer, scene, plainStats, plain), "renders without an environment");
		Check(!rg::HasRendererEnvironment(renderer), "no environment by default");

		Check(rg::SetRendererEnvironment(renderer, MakeSmallEnvironment(), shaderDirectory), "the environment attaches");

		rg::FrameStats stats;
		std::vector<u8> lit;
		Check(Render(renderer, scene, stats, lit), "renders with the environment");
		std::printf
		(
			"  GPU culling with occlusion: %u of %u visible, %u occluded, %u draws\n",
			stats.m_InstancesVisible,
			stats.m_InstancesTotal,
			stats.m_InstancesOccluded,
			stats.m_DrawCalls
		);

		Check(IsOther(plain, lit), "the lit picture differs");
		Check
		(
			stats.m_InstancesVisible > 0 &&
				stats.m_InstancesVisible == plainStats.m_InstancesVisible &&
				stats.m_InstancesOccluded == plainStats.m_InstancesOccluded &&
				stats.m_DrawCalls == plainStats.m_DrawCalls,
			"culling and draws are the same with and without it"
		);

		const f32 savedLodError = renderer.m_GpuCuller.m_LodMaxErrorPixels;
		renderer.m_GpuCuller.m_LodMaxErrorPixels = 0.0f;
		rg::FrameStats fullDetailGpuStats;
		std::vector<u8> fullDetailGpuLit;
		Check(Render(renderer, scene, fullDetailGpuStats, fullDetailGpuLit), "renders GPU full detail for CPU parity");

		renderer.m_GpuCuller.m_LodMaxErrorPixels = savedLodError;

		renderer.m_CullMode = rg::CullMode::CPU;
		const f32 savedCpuLodError = renderer.m_CpuLodMaxErrorPixels;
		renderer.m_CpuLodMaxErrorPixels = 0.0f;
		rg::FrameStats cpuStats;
		std::vector<u8> cpuLit;
		Check(Render(renderer, scene, cpuStats, cpuLit), "renders through the CPU path");
		Check(IsSame(fullDetailGpuLit, cpuLit), "the indirect draws give the CPU path's picture");
		// With levels of detail on both paths (the same tolerance), the CPU path picks the GPU culler's levels.
		renderer.m_CpuLodMaxErrorPixels = savedCpuLodError;
		std::vector<u8> cpuLodLit;
		Check(Render(renderer, scene, cpuStats, cpuLodLit), "renders through the CPU path with LODs");

		Check(IsSame(lit, cpuLodLit), "the CPU path's levels of detail give the GPU path's picture");

		renderer.m_CullMode = rg::CullMode::GPU;

		renderer.m_UsesPackedInstances = true;
		std::vector<u8> packed;
		Check(Render(renderer, scene, stats, packed) && IsSame(lit, packed), "the packed record switch changes nothing");

		renderer.m_UsesPackedInstances = false;

		// A scene with every instance far outside the view shows the backdrop alone.
		rg::StressScene empty;
		rg::CreateStressScene(empty, { .m_InstanceCount = 0 }, 1.0f);
		empty.m_ViewProjection = scene.m_ViewProjection;
		empty.m_CameraPosition = scene.m_CameraPosition;
		empty.m_FarDistance = scene.m_FarDistance;
		std::vector<u8> backdrop;
		Check(Render(renderer, empty, stats, backdrop), "renders the backdrop alone");
		const size_t lastPixel = PICTURE_BYTES - 4;
		Check(std::memcmp(backdrop.data(), &backdrop[lastPixel], 3) != 0, "the backdrop is a picture, not a clear colour");

		renderer.m_EnvironmentSettings.m_BackgroundPeak = 0.05f;
		std::vector<u8> limited;
		Check
		(
			Render(renderer, empty, stats, limited) &&
				MeanBrightness(limited) < MeanBrightness(backdrop),
			"a backdrop peak darkens the backdrop"
		);

		renderer.m_EnvironmentSettings = {};
		rg::DestroyStressScene(empty);

		renderer.m_EnvironmentSettings.m_Exposure = 0.25f;
		std::vector<u8> dim;
		Check
		(
			Render(renderer, scene, stats, dim) && MeanBrightness(dim) < MeanBrightness(lit),
			"a lower exposure darkens the picture"
		);

		renderer.m_EnvironmentSettings = { .m_Yaw = 2.0f };
		std::vector<u8> turned;
		Check(Render(renderer, scene, stats, turned) && IsOther(lit, turned), "the yaw turns the environment");

		renderer.m_EnvironmentSettings = {};

		Check(rg::SetRendererEnvironment(renderer, MakeSmallEnvironment(), shaderDirectory), "a second environment attaches");

		std::vector<u8> again;
		Check(Render(renderer, scene, stats, again) && IsSame(lit, again), "and draws the same picture");

		rg::ClearRendererEnvironment(renderer);
		std::vector<u8> restored;
		Check(Render(renderer, scene, stats, restored), "renders after the environment is detached");

		Check(restored == plain, "the picture without an environment is back, pixel for pixel");
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	rg::gputest::CommonOptions options;

	for (int i = 1; i < argc; ++i)
	{
		rg::gputest::ParseCommonOption(argc, argv, i, options);
	}

	// Debug mode: SDL GPU loads the Vulkan validation layer or the Direct3D 12 debug layer.
	rg::Device device;

	if (!rg::CreateDevice
		(
			device,
			{
				.m_Backend = options.m_Backend,
				.m_DisabledTiers = options.m_DisabledTiers,
				.m_IsDebugMode = true,
				.m_FrameSlotCount = options.m_FrameSlotCount,
			}
		))
	{
		std::printf("SKIP: no GPU device\n");

		return rg::gputest::EXIT_SKIPPED;
	}

	std::printf("Showcase with an environment on %s\n", rg::GetBackendName(device));
	char shaderDirectory[512];
	rg::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
	bool hasShaders = false;
	{
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		rg::ShaderBlobs blobs;
		rg::Renderer renderer;
		hasShaders = rg::LoadShaderBlobs(shaderDirectory, rg::UsesSpirvShaders(device), blobs) &&
			rg::CreateRenderer(renderer, device, WIDTH, HEIGHT, blobs, { .m_Jobs = &jobSystem }) &&
			rg::EnableGPUCulling(renderer, shaderDirectory);

		if (hasShaders)
		{
			renderer.m_CullMode = rg::CullMode::GPU;
			renderer.m_Occlusion.m_IsEnabled = true;
			const rg::ModelAsset model = rg::MakeMaterialGridModel(3, 3);
			rg::StressScene scene;
			Check
			(
				rg::CreateModelShowcase
				(
					scene,
					{ &model },
					{ .m_InstanceCount = INSTANCE_COUNT },
					static_cast<f32>(WIDTH) / static_cast<f32>(HEIGHT)
				),
				"the showcase is built"
			);

			CheckShowcase(renderer, scene, shaderDirectory);
			rg::DestroyStressScene(scene);
		}

		rg::DestroyRenderer(renderer);
	}

	if (!hasShaders)
	{
		rg::DestroyDevice(device);

		if constexpr (PRISMLAB_HAS_SHADER_BLOBS != 0)
		{
			Check(false, "shader blobs of this build");

			return rg::gputest::FinishTest(g_FailureCount);
		}
		else
		{
			std::printf("SKIP: shader blobs not built here (they need DXC)\n");

			return rg::gputest::EXIT_SKIPPED;
		}
	}

	const char* const validation = std::getenv("PRISMLAB_VULKAN_VALIDATION");

	if (device.m_Backend == rg::DeviceBackend::VULKAN && validation != nullptr && std::strcmp(validation, "1") == 0)
	{
		std::printf("  validation layer active: %d\n", rg::IsValidationActive(device) ? 1 : 0);
	}

	std::printf("  validation messages: %u\n", rg::GetValidationMessageCount(device));
	Check(rg::GetValidationMessageCount(device) == 0, "no validation messages");
	rg::DestroyDevice(device);

	return rg::gputest::FinishTest(g_FailureCount);
}
