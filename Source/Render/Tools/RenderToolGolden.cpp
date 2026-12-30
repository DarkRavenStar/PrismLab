// Source/Render/Tools/RenderToolGolden.cpp
// The preview picture, the comparison of a rendered picture with a stored one, and the golden picture modes.

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "SDL3/SDL.h"

#include "GPUTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Render/Device.h"
#include "Render/FrameGraph/FrameGraph.h"
#include "Render/MaterialPreview.h"
#include "Render/Tools/RenderToolParts.h"

namespace
{
	constexpr u32 GOLDEN_SIZE = 256;
	// Golden images are drawn with one sample per pixel whatever --msaa says: where a multisampled edge pixel lands depends on
	// the device's sample positions and resolve, which the APIs leave to the vendor, so a 4x golden would differ per GPU.
	constexpr u32 GOLDEN_SAMPLE_COUNT = render::SINGLE_SAMPLE;
	constexpr f32 GOLDEN_YAW = 0.6f;
	// Golden comparison tolerance: D3D12 and Vulkan rasterize and round differently at triangle edges and in the pow() of the
	// shader, so the image is compared statistically, not bit for bit.
	constexpr f64 GOLDEN_MAX_MEAN_ERROR = 1.0; // mean absolute channel difference (0..255)
	// a pixel is "off" when any channel differs by more than this
	constexpr u32 GOLDEN_BAD_PIXEL_DIFFERENCE = 12;
	constexpr f64 GOLDEN_MAX_BAD_FRACTION = 0.005; // at most 0.5 % of the pixels may be off

	bool LoadPNG(const char* path, std::vector<u8>& rgba, u32& width, u32& height)
	{
		SDL_Surface* loaded = SDL_LoadPNG(path);

		if (loaded == nullptr)
		{
			return false;
		}

		SDL_Surface* converted = SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32);
		SDL_DestroySurface(loaded);

		if (converted == nullptr)
		{
			return false;
		}

		width = static_cast<u32>(converted->w);
		height = static_cast<u32>(converted->h);
		rgba.resize(static_cast<size_t>(width) * height * 4);

		for (u32 y = 0; y < height; ++y)
		{
			std::memcpy
			(
				rgba.data() + static_cast<size_t>(y) * width * 4,
				static_cast<const u8*>(converted->pixels) +
					static_cast<size_t>(y) * converted->pitch,
				static_cast<size_t>(width) * 4
			);
		}

		SDL_DestroySurface(converted);

		return true;
	}

	// The image the golden test renders: a fixed material on a sphere.
	bool RenderGolden
	(
		render::Device& device,
		const render::ShaderBlobs& blobs,
		std::vector<u8>& rgba,
		render::FrameStats& stats
	)
	{
		jobs::JobSystem jobSystem(render_tool::TOOL_WORKER_COUNT);
		render::MaterialPreview preview;

		const bool isCreated =
			render::CreateMaterialPreview(preview, device, blobs, GOLDEN_SIZE, { .m_Jobs = &jobSystem }, GOLDEN_SAMPLE_COUNT);

		if (!isCreated)
		{
			return false;
		}

		render::MaterialRecord material;
		material.m_BaseColor[0] = 0.85f;
		material.m_BaseColor[1] = 0.35f;
		material.m_BaseColor[2] = 0.2f;
		material.m_Metallic = 0.2f;
		material.m_Roughness = 0.35f;
		render::SetPreviewShape(preview, render::MeshShape::SPHERE);
		render::SetMaterial(preview.m_Materials, preview.m_Material, material);
		render::SetPreviewYaw(preview, GOLDEN_YAW);
		const bool ok = render::RenderPreview(preview, rgba);
		stats = preview.m_Stats;
		render::DestroyMaterialPreview(preview);

		return ok;
	}

	// Compares `image` (size x size RGBA8) with the stored golden, or writes it when `write`. Prints the verdict; 0 = pass.
	int CompareWithGolden
	(
		const std::vector<u8>& image,
		u32 size,
		const char* goldenPath,
		bool shouldWrite,
		const std::string& backend
	)
	{
		if (shouldWrite)
		{
			const bool ok = render::gputest::SavePNG(goldenPath, image, size, size);
			std::printf("golden %s %s from %s\n", ok ? "written to" : "NOT written to", goldenPath, backend.c_str());

			return ok ? 0 : 1;
		}

		std::vector<u8> golden;
		u32 width = 0;
		u32 height = 0;

		const bool isGoldenLoaded = LoadPNG(goldenPath, golden, width, height);

		if (!isGoldenLoaded || width != size || height != size)
		{
			std::printf("FAIL: golden image %s missing or not %ux%u\n", goldenPath, size, size);

			return 1;
		}

		const render::gputest::PictureDifference difference =
			render::gputest::ComparePictures(image, golden, GOLDEN_BAD_PIXEL_DIFFERENCE);

		const f64 mean = difference.m_Mean;
		const f64 badFraction = difference.m_BadFraction;
		const u32 maxDifference = difference.m_MaxDifference;

		if (!render_tool::g_ActualDirectory.empty())
		{
			// the name without its folder and whatever extension it has (none, or not four characters, included)
			const std::string goldenStem = std::filesystem::path(goldenPath).stem().string();
			const std::string actualPath = render_tool::g_ActualDirectory + "/" + goldenStem + "." + backend + ".png";
			const bool isSaved = render::gputest::SavePNG(actualPath.c_str(), image, size, size);
			std::printf("rendered image %s %s\n", isSaved ? "saved to" : "NOT saved to", actualPath.c_str());

			if (!isSaved)
			{
				return 1;
			}
		}

		const bool ok = mean <= GOLDEN_MAX_MEAN_ERROR && badFraction <= GOLDEN_MAX_BAD_FRACTION;
		std::printf
		(
			"golden %s on %s: mean error %.3f (max %.1f), off pixels %.3f %% (max %.1f %%), worst channel difference %u -> "
			"%s\n",
			goldenPath,
			backend.c_str(),
			mean,
			GOLDEN_MAX_MEAN_ERROR,
			badFraction * 100.0,
			GOLDEN_MAX_BAD_FRACTION * 100.0,
			maxDifference,
			ok ? "PASS" : "FAIL"
		);

		if (!ok)
		{
			char actualImagePath[600];
			std::snprintf(actualImagePath, sizeof actualImagePath, "%s.actual-%s.png", goldenPath, backend.c_str());

			const bool isActualSaved = render::gputest::SavePNG(actualImagePath, image, size, size);
			std::printf("actual image %s %s\n", isActualSaved ? "written to" : "NOT written to", actualImagePath);
		}

		return ok ? 0 : 1;
	}

	int RunGoldenCheck(const render_tool::FormatOptions& options)
	{
		render::Device device;
		render::ShaderBlobs blobs;

		if (const int code = render_tool::OpenDeviceAndShaders(options, device, blobs))
		{
			return code;
		}

		std::vector<u8> image;
		render::FrameStats planStats;

		if (!RenderGolden(device, blobs, image, planStats))
		{
			render::DestroyDevice(device);

			return 1;
		}

		// The frame graph's plan for this frame: the preview is one render pass, and the only attachment traffic is
		// storing the colour target; the depth stays in tile memory.
		constexpr u32 EXPECTED_RENDER_PASSES = 1;
		constexpr u64 EXPECTED_ATTACHMENT_BYTES = static_cast<u64>(GOLDEN_SIZE) * GOLDEN_SIZE * 4;
		const bool planOk =
			planStats.m_RenderPasses == EXPECTED_RENDER_PASSES &&
			planStats.m_AttachmentBytes == EXPECTED_ATTACHMENT_BYTES;
		std::printf
		(
			"frame graph: %u render pass(es), %llu attachment bytes (expected %u, %llu) -> %s\n",
			planStats.m_RenderPasses,
			static_cast<unsigned long long>(planStats.m_AttachmentBytes),
			EXPECTED_RENDER_PASSES,
			static_cast<unsigned long long>(EXPECTED_ATTACHMENT_BYTES),
			planOk ? "ok" : "FAIL"
		);

		bool isRunFailed = !planOk;

		if (!isRunFailed)
		{
			isRunFailed = !render_tool::IsDeviceRunClean(device);
		}

		if (isRunFailed)
		{
			render::DestroyDevice(device);

			return 1;
		}

		const std::string backend = render::GetBackendName(device);
		render::DestroyDevice(device);

		return CompareWithGolden(image, GOLDEN_SIZE, options.m_GoldenPath, options.m_ShouldWriteGolden, backend);
	}

	constexpr u32 VIEWER_GOLDEN_SIZE = 256;

	// Start from defaults so new picture options cannot change a stored golden.
	// Keep backend and tier coverage, shader lookup and the paths that identify the golden fixtures.
	[[nodiscard]] render_tool::FormatOptions MakeGoldenOptions(const render_tool::FormatOptions& options)
	{
		render_tool::FormatOptions golden;
		golden.m_Backend = options.m_Backend;
		golden.m_DisabledTiers = options.m_DisabledTiers;
		golden.m_ShaderDirectory = options.m_ShaderDirectory;
		golden.m_GoldenPath = options.m_GoldenPath;
		golden.m_ViewerGoldenPath = options.m_ViewerGoldenPath;
		golden.m_ViewerStudioGoldenPath = options.m_ViewerStudioGoldenPath;
		golden.m_ViewerLightsGoldenPath = options.m_ViewerLightsGoldenPath;
		golden.m_ViewerAlphaGoldenPath = options.m_ViewerAlphaGoldenPath;
		golden.m_ViewerCoatGoldenPath = options.m_ViewerCoatGoldenPath;
		golden.m_ViewerNormalGoldenPath = options.m_ViewerNormalGoldenPath;

		return golden;
	}

	int RunViewerGolden(const render_tool::FormatOptions& options)
	{
		std::vector<u8> rgba;
		std::string backend;
		render_tool::FormatOptions goldenOptions = MakeGoldenOptions(options);
		goldenOptions.m_Yaw = 0.0f;
		goldenOptions.m_Pitch = 0.0f;

		if (const int code = render_tool::RenderViewer(goldenOptions, "grid", "sky", VIEWER_GOLDEN_SIZE, rgba, backend))
		{
			return code;
		}

		return CompareWithGolden(rgba, VIEWER_GOLDEN_SIZE, options.m_ViewerGoldenPath, options.m_ShouldWriteGolden, backend);
	}

	// The material grid in the bundled studio environment with HDR bloom: the showcase path (larger IBL, RGBA16F scene, post pass).
	int RunViewerStudioGolden(const render_tool::FormatOptions& options)
	{
		std::vector<u8> rgba;
		std::string backend;
		render_tool::FormatOptions goldenOptions = MakeGoldenOptions(options);
		goldenOptions.m_Yaw = 0.0f;
		goldenOptions.m_Pitch = 0.0f;
		goldenOptions.m_IsBloomEnabled = true;
		// The tool is started from a build folder: "studio" is looked up from where the stored picture is (the source tree).
		goldenOptions.m_EnvironmentSearchDirectory =
			std::filesystem::path(options.m_ViewerStudioGoldenPath).parent_path().string();

		if (const int code = render_tool::RenderViewer(goldenOptions, "grid", "studio", VIEWER_GOLDEN_SIZE, rgba, backend))
		{
			return code;
		}

		return CompareWithGolden
		(
			rgba,
			VIEWER_GOLDEN_SIZE,
			options.m_ViewerStudioGoldenPath,
			options.m_ShouldWriteGolden,
			backend
		);
	}

	constexpr f32 LIGHTS_GOLDEN_YAW = 0.35f;
	constexpr f32 LIGHTS_GOLDEN_PITCH = 0.5f;
	// the matching sun is subtle next to the sky; the golden wants visible shadows
	constexpr f32 LIGHTS_GOLDEN_SUN_SCALE = 5.0f;

	int RunViewerLightsGolden(const render_tool::FormatOptions& options)
	{
		std::vector<u8> rgba;
		std::string backend;
		render_tool::FormatOptions goldenOptions = MakeGoldenOptions(options);
		goldenOptions.m_Yaw = LIGHTS_GOLDEN_YAW;
		goldenOptions.m_Pitch = LIGHTS_GOLDEN_PITCH;
		goldenOptions.m_Light = "sun";
		goldenOptions.m_SunScale = LIGHTS_GOLDEN_SUN_SCALE;
		goldenOptions.m_IsShadowEnabled = true;
		goldenOptions.m_ShadowSize = render::DEFAULT_SHADOW_RESOLUTION;

		if (const int code = render_tool::RenderViewer(goldenOptions, "lit-grid", "sky", VIEWER_GOLDEN_SIZE, rgba, backend))
		{
			return code;
		}

		return CompareWithGolden
		(
			rgba,
			VIEWER_GOLDEN_SIZE,
			options.m_ViewerLightsGoldenPath,
			options.m_ShouldWriteGolden,
			backend
		);
	}

	constexpr f32 ALPHA_GOLDEN_YAW = 0.3f;
	constexpr f32 ALPHA_GOLDEN_PITCH = 0.25f;
	constexpr f32 COAT_GOLDEN_YAW = 0.0f;
	constexpr f32 COAT_GOLDEN_PITCH = 0.0f;

	// One of the material-feature scenes against its stored image. The alpha scene is lit by the sun with a shadow map, so the
	// alpha-masked card's cut-out shadow and the missing shadows of the blended panes are in the picture.
	int RunViewerSceneGolden
	(
		const render_tool::FormatOptions& options,
		const char* scene,
		const char* goldenPath,
		f32 yaw,
		f32 pitch,
		const char* light
	)
	{
		std::vector<u8> rgba;
		std::string backend;
		render_tool::FormatOptions goldenOptions = MakeGoldenOptions(options);
		goldenOptions.m_Yaw = yaw;
		goldenOptions.m_Pitch = pitch;
		goldenOptions.m_Light = light;
		goldenOptions.m_SunScale = LIGHTS_GOLDEN_SUN_SCALE;
		goldenOptions.m_IsShadowEnabled = true;
		goldenOptions.m_ShadowSize = render::DEFAULT_SHADOW_RESOLUTION;

		if (const int code = render_tool::RenderViewer(goldenOptions, scene, "sky", VIEWER_GOLDEN_SIZE, rgba, backend))
		{
			return code;
		}

		return CompareWithGolden(rgba, VIEWER_GOLDEN_SIZE, goldenPath, options.m_ShouldWriteGolden, backend);
	}

	// The normal-mapped sphere with the vertex tangent frame (MikkTSpace) against its stored image, and against the same scene drawn with
	// the screen-space derivative frame: two independent ways to build the frame must agree, so a flipped tangent or bitangent (domes
	// that look like dents) fails here even though a stored image would have been written from the same wrong result.
	constexpr f64 NORMAL_FRAME_MAX_MEAN_DIFFERENCE = 3.0; // of 255, over the RGB channels

	int RunViewerNormalMapGolden(const render_tool::FormatOptions& options)
	{
		render_tool::FormatOptions goldenOptions = MakeGoldenOptions(options);
		goldenOptions.m_Yaw = 0.4f;
		goldenOptions.m_Pitch = 0.3f;
		goldenOptions.m_Light = "sun";
		goldenOptions.m_SunScale = LIGHTS_GOLDEN_SUN_SCALE;
		goldenOptions.m_IsShadowEnabled = false;
		std::vector<u8> withTangents;
		std::vector<u8> withDerivatives;
		std::string backend;
		goldenOptions.m_AreTangentsGenerated = true;

		if (const int code =
				render_tool::RenderViewer(goldenOptions, "normal-map", "sky", VIEWER_GOLDEN_SIZE, withTangents, backend))
		{
			return code;
		}

		goldenOptions.m_AreTangentsGenerated = false;

		if (const int code =
				render_tool::RenderViewer(goldenOptions, "normal-map", "sky", VIEWER_GOLDEN_SIZE, withDerivatives, backend))
		{
			return code;
		}

		f64 sum = 0.0;

		for (size_t i = 0; i < withTangents.size(); i += 4)
		{
			for (size_t c = 0; c < 3; ++c)
			{
				sum += std::fabs(static_cast<f64>(withTangents[i + c]) - static_cast<f64>(withDerivatives[i + c]));
			}
		}

		const f64 mean = sum / (static_cast<f64>(withTangents.size() / 4) * 3.0);
		std::printf
		(
			"normal map on %s: vertex tangents vs derivative frame, mean difference %.3f of 255 (limit %.1f)\n",
			backend.c_str(),
			mean,
			NORMAL_FRAME_MAX_MEAN_DIFFERENCE
		);

		if (mean > NORMAL_FRAME_MAX_MEAN_DIFFERENCE)
		{
			std::printf("FAIL: the two tangent frames disagree\n");

			return 1;
		}

		return CompareWithGolden
		(
			withTangents,
			VIEWER_GOLDEN_SIZE,
			options.m_ViewerNormalGoldenPath,
			options.m_ShouldWriteGolden,
			backend
		);
	}
} // namespace

namespace render_tool
{
	int RunPreview(const FormatOptions& options, const char* outputPath)
	{
		render::Device device;
		render::ShaderBlobs blobs;

		if (const int code = OpenDeviceAndShaders(options, device, blobs))
		{
			return code;
		}

		jobs::JobSystem jobSystem(TOOL_WORKER_COUNT);
		render::MaterialPreview preview;

		const bool isCreated = render::CreateMaterialPreview
		(
			preview,
			device,
			blobs,
			options.m_Size,
			{ .m_Jobs = &jobSystem },
			options.m_SampleCount
		);

		if (!isCreated)
		{
			render::DestroyDevice(device);

			return 1;
		}

		render::SetPreviewShape(preview, ParseShape(options.m_Shape));
		render::SetMaterial(preview.m_Materials, preview.m_Material, options.m_Material);
		render::SetPreviewYaw(preview, GOLDEN_YAW);
		std::vector<u8> rgba;
		bool ok = render::RenderPreview(preview, rgba);

		if (ok)
		{
			ok = render::gputest::SavePNG(outputPath, rgba, options.m_Size, options.m_Size);
		}

		if (ok)
		{
			ok = IsDeviceRunClean(device);
		}

		if (options.m_PrintFrameGraph)
		{
			std::printf("%s", render::DescribeFrameGraph(preview.m_Renderer.m_FrameGraph).c_str());
		}

		std::printf("preview %s on %s: %s\n", outputPath, render::GetBackendName(device), ok ? "ok" : "FAILED");

		render::DestroyMaterialPreview(preview);
		render::DestroyDevice(device);

		return ok ? 0 : 1;
	}

	// The golden runs: true, with their exit code in `code`, when the command line asks for one.
	bool TryRunGoldenMode(const FormatOptions& options, int& code)
	{
		if (options.m_GoldenPath != nullptr)
		{
			code = RunGoldenCheck(options);

			return true;
		}

		if (options.m_ViewerLightsGoldenPath != nullptr)
		{
			code = RunViewerLightsGolden(options);

			return true;
		}

		if (options.m_ViewerAlphaGoldenPath != nullptr)
		{
			code = RunViewerSceneGolden
			(
				options,
				"alpha-blend",
				options.m_ViewerAlphaGoldenPath,
				ALPHA_GOLDEN_YAW,
				ALPHA_GOLDEN_PITCH,
				"sun"
			);

			return true;
		}

		if (options.m_ViewerNormalGoldenPath != nullptr)
		{
			code = RunViewerNormalMapGolden(options);

			return true;
		}

		if (options.m_ViewerCoatGoldenPath != nullptr)
		{
			code = RunViewerSceneGolden
			(
				options,
				"clearcoat-transform",
				options.m_ViewerCoatGoldenPath,
				COAT_GOLDEN_YAW,
				COAT_GOLDEN_PITCH,
				"sun"
			);

			return true;
		}

		if (options.m_ViewerGoldenPath != nullptr)
		{
			code = RunViewerGolden(options);

			return true;
		}

		if (options.m_ViewerStudioGoldenPath != nullptr)
		{
			code = RunViewerStudioGolden(options);

			return true;
		}

		return false;
	}
} // namespace render_tool
