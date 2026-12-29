// Source/Render/Tests/ShowcaseEnvironmentGPUTest.cpp
// The model showcase lit by an environment (Renderer.h SetRendererEnvironment), per backend, with the debug layers on:
//   - the environment draws a backdrop where no instance is and lights the instances;
//   - GPU culling with Hi-Z occlusion stays on: it keeps the same instances as without the environment,
//     and its picture matches the CPU path's;
//   - the packed record switch and the yaw, exposure and backdrop peak settings do what Renderer.h says;
//   - detaching the environment gives back the picture from before it was attached, pixel for pixel;
//
//   - a textured showcase (a model whose base colour is a checkerboard) draws its texture,
//     with and without the environment.
//     The pixels of the model are not black and show the texture's sharp cell borders.
//     The same model drawn with its factors only does not.
//     That check needs the bindless tier. Without it the section is reported as skipped.
//
// Validation messages:
//   - The native Vulkan validation messages are counted here.
//   - The SDL GPU backends report through the layer's own output and SDL's log.
//     The CTest entries fail on those (Tests/CMakeLists.txt).
//
// Usage:
//   PrismLabRenderShowcaseEnvironmentGPUTests [--backend direct3d12|sdlgpu-vulkan|vulkan]
//   - Exit codes: 0 = pass, 1 = fail, 77 = skipped.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "GPUTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Render/Device.h"
#include "Render/IBL.h"
#include "Render/ModelImages.h"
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
	// The textured showcase section: a few copies of one sphere with a checkerboard as its base colour.
	constexpr u32 TEXTURED_INSTANCE_COUNT = 9;
	constexpr u32 CHECKER_IMAGE_SIZE = 64;
	constexpr u32 CHECKER_CELL_SIZE = 8; // texels per square
	constexpr u8 CHECKER_DARK = 24;
	constexpr u8 CHECKER_BRIGHT = 235;
	// a pixel belongs to the model when some channel differs from the backdrop's by more than this
	constexpr u32 MODEL_PIXEL_THRESHOLD = 8;
	// fewest pixels the textured spheres must cover, so the statistics below mean something
	constexpr size_t MIN_MODEL_PIXELS = 400;
	// mean luminance (0 to 255) of the model's pixels under which the model counts as drawn black
	constexpr f64 MIN_MODEL_MEAN = 12.0;
	// Two neighbouring model pixels whose luminance differs by more than this lie on an edge of the checkerboard: smooth lighting
	// changes by a few levels per pixel, the cell borders by the contrast of the texture
	constexpr f64 EDGE_LUMINANCE_STEP = 30.0;
	// fewest edge pixels the textured models show, and how many times more than the same models with factors only
	constexpr size_t MIN_EDGE_PIXELS = 100;
	constexpr size_t TEXTURE_EDGE_RATIO = 4;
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

	// The luminance (0 to 255) statistics of the pixels that differ from `backdrop` by more than MODEL_PIXEL_THRESHOLD.
	struct ModelStatistics
	{
		size_t m_PixelCount = 0;
		f64 m_Mean = 0.0;
		// model pixels whose right neighbour is a model pixel of a luminance more than EDGE_LUMINANCE_STEP away
		size_t m_EdgePixelCount = 0;
	};

	ModelStatistics MeasureModel(const std::vector<u8>& pixels, const std::vector<u8>& backdrop)
	{
		constexpr f64 RED_WEIGHT = 0.2126;
		constexpr f64 GREEN_WEIGHT = 0.7152;
		constexpr f64 BLUE_WEIGHT = 0.0722;
		const size_t pixelCount = std::min(pixels.size(), backdrop.size()) / 4;
		// luminance per pixel, negative where the pixel is the backdrop's
		std::vector<f64> luminance(pixelCount, -1.0);
		ModelStatistics statistics;
		f64 sum = 0.0;

		for (size_t p = 0; p < pixelCount; ++p)
		{
			u32 largestDifference = 0;

			for (size_t c = 0; c < 3; ++c)
			{
				const size_t at = p * 4 + c;
				const u32 difference =
					static_cast<u32>(std::abs(static_cast<int>(pixels[at]) - static_cast<int>(backdrop[at])));

				largestDifference = std::max(largestDifference, difference);
			}

			if (largestDifference <= MODEL_PIXEL_THRESHOLD)
			{
				continue;
			}

			luminance[p] = RED_WEIGHT * pixels[p * 4] + GREEN_WEIGHT * pixels[p * 4 + 1] + BLUE_WEIGHT * pixels[p * 4 + 2];
			sum += luminance[p];
			++statistics.m_PixelCount;
		}

		for (size_t p = 0; p + 1 < pixelCount; ++p)
		{
			const bool areBothModel = luminance[p] >= 0.0 && luminance[p + 1] >= 0.0;
			const bool hasEdge = areBothModel && std::fabs(luminance[p + 1] - luminance[p]) > EDGE_LUMINANCE_STEP;
			statistics.m_EdgePixelCount += hasEdge ? 1u : 0u;
		}

		if (statistics.m_PixelCount > 0)
		{
			const f64 count = static_cast<f64>(statistics.m_PixelCount);
			statistics.m_Mean = sum / count;
		}

		return statistics;
	}

	// One sphere model whose base colour factor is white and whose base colour texture is a checkerboard.
	rg::ModelAsset MakeCheckerModel()
	{
		rg::ModelAsset model = rg::MakeMaterialGridModel(1, 1);
		rg::ModelImage image;
		image.m_Width = CHECKER_IMAGE_SIZE;
		image.m_Height = CHECKER_IMAGE_SIZE;
		image.m_IsSrgb = true;
		image.m_Rgba.resize(size_t{ CHECKER_IMAGE_SIZE } * CHECKER_IMAGE_SIZE * 4);

		for (u32 y = 0; y < CHECKER_IMAGE_SIZE; ++y)
		{
			for (u32 x = 0; x < CHECKER_IMAGE_SIZE; ++x)
			{
				const bool isBright = ((x / CHECKER_CELL_SIZE) + (y / CHECKER_CELL_SIZE)) % 2 == 0;
				const u8 value = isBright ? CHECKER_BRIGHT : CHECKER_DARK;
				u8* texel = &image.m_Rgba[(size_t{ y } * CHECKER_IMAGE_SIZE + x) * 4];
				texel[0] = texel[1] = texel[2] = value;
				texel[3] = 255;
			}
		}

		model.m_Images.push_back(std::move(image));
		rg::ModelMaterial& material = model.m_Materials[0];
		material.m_BaseColor[0] = material.m_BaseColor[1] = material.m_BaseColor[2] = 1.0f;
		material.m_Metallic = 0.0f;
		material.m_Roughness = 0.6f;
		material.m_BaseColorTexture.m_Image = 0;

		return model;
	}

	// Renders `scene` in the current lighting and measures what differs from the backdrop picture.
	bool MeasureScene(
		rg::Renderer& renderer,
		rg::StressScene& scene,
		const std::vector<u8>& backdrop,
		ModelStatistics& statistics
	)
	{
		rg::FrameStats stats;
		std::vector<u8> pixels;

		if (!Render(renderer, scene, stats, pixels))
		{
			return false;
		}

		statistics = MeasureModel(pixels, backdrop);

		return true;
	}

	// The textured showcase in the lighting of the renderer now: not black, and more varied than its factors-only twin.
	void CheckTexturedLighting(
		rg::Renderer& renderer,
		rg::StressScene& textured,
		rg::StressScene& factorsOnly,
		const rg::StressScene& view,
		const char* name
	)
	{
		rg::StressScene empty;
		rg::CreateStressScene(empty, { .m_InstanceCount = 0 }, 1.0f);
		empty.m_ViewProjection = view.m_ViewProjection;
		empty.m_CameraPosition = view.m_CameraPosition;
		empty.m_FarDistance = view.m_FarDistance;
		rg::FrameStats stats;
		std::vector<u8> backdrop;
		const bool hasBackdrop = Render(renderer, empty, stats, backdrop);
		rg::DestroyStressScene(empty);
		ModelStatistics withTexture;
		ModelStatistics withFactors;
		const bool isRendered = hasBackdrop && MeasureScene(renderer, textured, backdrop, withTexture) &&
			MeasureScene(renderer, factorsOnly, backdrop, withFactors);

		const char* const report = "  %s: textured %zu px, mean %.1f, %zu edges; factors %zu px, mean %.1f, %zu edges\n";
		std::printf
		(
			report,
			name,
			withTexture.m_PixelCount,
			withTexture.m_Mean,
			withTexture.m_EdgePixelCount,
			withFactors.m_PixelCount,
			withFactors.m_Mean,
			withFactors.m_EdgePixelCount
		);

		Check(isRendered, "both pictures render");
		Check(withTexture.m_PixelCount >= MIN_MODEL_PIXELS, "the textured models cover enough pixels");
		Check(withTexture.m_Mean > MIN_MODEL_MEAN, "the textured models are not drawn black");
		Check(withTexture.m_EdgePixelCount >= MIN_EDGE_PIXELS, "the checkerboard's cell borders show in the models");
		Check
		(
			withTexture.m_EdgePixelCount > TEXTURE_EDGE_RATIO * withFactors.m_EdgePixelCount,
			"the textured models have far more sharp borders than the same models with factors only"
		);
	}

	// The checkerboard sphere through the bindless forward shader and through the environment's bindless surface shader.
	void CheckTexturedShowcase(
		rg::Device& device,
		rg::Renderer& renderer,
		jobs::JobSystem& jobSystem,
		const char* shaderDirectory
	)
	{
		if (!rg::HasTier(device.m_Capabilities, rg::DEVICE_TIER_BINDLESS))
		{
			std::printf("  textured showcase: skipped, the device has no bindless tier\n");

			return;
		}

		const rg::ModelAsset model = MakeCheckerModel();
		const rg::StressDesc desc = { .m_InstanceCount = TEXTURED_INSTANCE_COUNT, .m_MaterialVariantCount = 1 };
		const f32 aspect = static_cast<f32>(WIDTH) / static_cast<f32>(HEIGHT);
		rg::StressScene textured;
		rg::StressScene factorsOnly;
		rg::ShowcaseTextures showcaseTextures;
		std::vector<rg::TextureHandle> textureHandles;
		const bool isBuilt =
			rg::CreateModelShowcase(textured, { &model }, desc, aspect, core::HeapAllocator(), &showcaseTextures) &&
			rg::CreateModelShowcase(factorsOnly, { &model }, desc, aspect);

		Check(isBuilt, "the textured showcase is built");
		const bool isUploaded =
			isBuilt && rg::UploadShowcaseTextures(device, textured, { &model }, showcaseTextures, &jobSystem, textureHandles);

		Check(isUploaded, "the showcase textures upload");

		if (isUploaded)
		{
			Check(!rg::HasRendererEnvironment(renderer), "no environment before the textured run");
			CheckTexturedLighting(renderer, textured, factorsOnly, textured, "directional light");

			Check(rg::SetRendererEnvironment(renderer, MakeSmallEnvironment(), shaderDirectory), "the environment attaches");
			Check(rg::HasBindlessEnvironment(renderer), "the environment has its bindless surface pipeline");
			CheckTexturedLighting(renderer, textured, factorsOnly, textured, "environment");
			rg::ClearRendererEnvironment(renderer);
		}

		for (const rg::TextureHandle texture : textureHandles)
		{
			if (!core::IsNullHandle(texture))
			{
				rg::DestroyTexture(device, texture);
			}
		}

		rg::DestroyStressScene(textured);
		rg::DestroyStressScene(factorsOnly);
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
		const bool isBackdropComplete = backdrop.size() == PICTURE_BYTES;
		Check(isBackdropComplete, "the backdrop picture has the full size");
		Check
		(
			isBackdropComplete && std::memcmp(backdrop.data(), &backdrop[lastPixel], 3) != 0,
			"the backdrop is a picture, not a clear colour"
		);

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
		hasShaders = rg::LoadShaderBlobs(shaderDirectory, rg::UsesSPIRVShaders(device), blobs) &&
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
			renderer.m_CullMode = rg::CullMode::GPU;
			CheckTexturedShowcase(device, renderer, jobSystem, shaderDirectory);
		}

		rg::DestroyRenderer(renderer);
	}

	if (!hasShaders)
	{
		rg::DestroyDevice(device);

#if PRISMLAB_HAS_SHADER_BLOBS
		Check(false, "shader blobs of this build");

		return rg::gputest::FinishTest(g_FailureCount);
#else
		std::printf("SKIP: shader blobs not built here (they need DXC)\n");

		return rg::gputest::EXIT_SKIPPED;
#endif
	}

	const char* const validation = std::getenv("PRISMLAB_VULKAN_VALIDATION");

	if (device.m_Backend == rg::DeviceBackend::VULKAN && validation != nullptr && std::strcmp(validation, "1") == 0)
	{
		std::printf("  validation layer active: %d\n", rg::IsValidationActive(device) ? 1 : 0);
	}

	std::printf("  validation messages: %u\n", rg::GetValidationMessageCount(device));
	Check(rg::gputest::HasNoValidationMessages(device), "no validation messages");
	rg::DestroyDevice(device);

	return rg::gputest::FinishTest(g_FailureCount);
}
