// Source/Render/Tools/RenderToolViewer.cpp
// The Model Viewer modes of PrismLabRender: models, environment and lights, one picture or a turntable, and the
// benchmarks of the viewer and of the lighting bake.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "GPUTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Render/Device.h"
#include "Render/GLTFImport.h"
#include "Render/IBL.h"
#include "Render/ModelViewer.h"
#include "Render/SceneColorAtlas.h"
#include "Render/Tangents.h"
#include "Render/Tools/RenderToolParts.h"

namespace
{
	// False, with the reason printed, when the device cannot draw into a picture of this side.
	bool CheckPictureSide(const render::Device& device, u32 side)
	{
		const u32 maxSide = device.m_Capabilities.m_MaxTextureSide;

		if (side <= maxSide)
		{
			return true;
		}

		std::printf("FAIL: a picture of %u pixels a side is larger than this GPU draws (%u)\n", side, maxSide);

		return false;
	}

	// ------------------------------------------------------------------------------------------------ PBR model viewer
	constexpr u32 VIEWER_GRID_COLUMNS = 7;
	constexpr u32 VIEWER_GRID_ROWS = 5;
	const render::IBLDesc VIEWER_IBL =
	{
		.m_SpecularSize = 128,
		.m_SpecularMipCount = 6,
		.m_SpecularSampleCount = 96,
		.m_LutSize = 64,
		.m_BrdfLutSampleCount = 128,
	};

	// the source cube made from an equirectangular image for the showcase bake
	constexpr u32 STUDIO_CUBE_SIZE = 256;
	constexpr u32 GOLDEN_CUBE_SIZE = 128; // the source cube size of the golden runs
	constexpr u32 SKY_CUBE_SIZE = 256;
	// Most specular mip levels a showcase bake of --ibl-size gets (a 2048 texel face has 12).
	constexpr u32 MAX_SHOWCASE_SPECULAR_MIPS = 12;

	// The environment named on the command line as an equirectangular source cube: "sky", "studio" (Assets/Studio.exr, the sky when
	// the file is not found) or a Radiance .hdr / OpenEXR file.
	bool BuildEnvironmentCube
	(
		const char* name,
		const char* searchDirectory,
		u32 imageCubeSize,
		render::EnvironmentCube& cube,
		std::string& described,
		bool isSmooth = false
	)
	{
		std::string path = name;

		if (std::strcmp(name, "studio") == 0)
		{
			if (!render::FindStudioEnvironment(path, searchDirectory))
			{
				std::fprintf
				(
					stderr,
					"PrismLabRender: %.*s not found from the current directory up; using the procedural sky\n",
					static_cast<int>(render::STUDIO_ENVIRONMENT_PATHS[0].size()),
					render::STUDIO_ENVIRONMENT_PATHS[0].data()
				);

				name = "sky";
			}
		}

		if (std::strcmp(name, "sky") == 0)
		{
			render::RenderSkyToCube({}, SKY_CUBE_SIZE, cube);
			described = "sky";

			return true;
		}

		described = path;

		return render::LoadEnvironmentCube(path.c_str(), 0.0f, imageCubeSize, cube, isSmooth);
	}

	// Adds the lights named by --light (a comma separated list) to the viewer. "model" is already there (ViewerSetModel adds the
	// file's lights), "none" removes everything first. The sun matches the procedural sky; the point and the spot light are placed
	// relative to the model so any model gets a visible effect.
	void ApplyLightOption(render::ModelViewer& viewer, const std::string& names, const core::Sphere& bounds, f32 sunScale)
	{
		// illuminance of about 6 lux at one radius
		constexpr f32 POINT_LIGHT_CANDELA_PER_SQUARE_RADIUS = 6.0f;
		// a spot light is this many times the point light's candela, its cone is narrow
		constexpr f32 SPOT_CANDELA_FACTOR = 3.0f;
		constexpr f32 SPOT_INNER_CONE = 0.25f;
		constexpr f32 SPOT_OUTER_CONE = 0.45f;
		const render::SkyDesc sky;
		size_t begin = 0;

		while (begin <= names.size())
		{
			size_t end = names.find(',', begin);
			end = end == std::string::npos ? names.size() : end;
			const std::string name = names.substr(begin, end - begin);
			const f32 radius = std::fmax(bounds.m_Radius, 1e-3f);
			const bool hasName = !name.empty();
			const bool isModelName = name == "model";

			if (name == "none")
			{
				render::ViewerClearLights(viewer);
			}
			else if (name == "sun")
			{
				render::ViewerAddLight
				(
					viewer,
					render::MakeSunLight
					(
						render::Vec3Of(sky.m_SunDirection),
						render::Vec3Of(sky.m_SunRadiance) * sunScale,
						sky.m_SunAngularRadius
					)
				);
			}
			else if (name == "point")
			{
				const core::Vec3 position = bounds.m_Center +
					core::Vec3
					{
						.x = -0.6f,
						.y = 0.7f,
						.z = 0.8f,
					} * radius;
				render::ViewerAddLight
				(
					viewer,
					render::MakePointLight(position, POINT_LIGHT_CANDELA_PER_SQUARE_RADIUS * radius * radius)
				);
			}
			else if (name == "spot")
			{
				const core::Vec3 position = bounds.m_Center +
					core::Vec3
					{
						.x = 0.5f,
						.y = 1.2f,
						.z = 1.2f,
					} * radius;
				const core::Vec3 direction = bounds.m_Center - position;
				render::ViewerAddLight
				(
					viewer,
					render::MakeSpotLight
					(
						position,
						direction,
						POINT_LIGHT_CANDELA_PER_SQUARE_RADIUS * radius * radius * SPOT_CANDELA_FACTOR,
						SPOT_INNER_CONE,
						SPOT_OUTER_CONE
					)
				);
			}
			else if (hasName && !isModelName)
			{
				std::fprintf(stderr, "PrismLabRender: unknown --light %s (model|none|sun|point|spot)\n", name.c_str());
			}

			begin = end + 1;
		}
	}

	constexpr u32 VIEWER_WORKER_THREADS = 3; // job system threads for loading a model in this tool

	// One full turn of the camera around the model, `options.m_FrameCount` frames, each saved as <directory>/frame_<n>.png. The orbit
	// starts at the view's own yaw, so the last frame stops one step short of the first: the clip loops without a repeated picture.
	bool RenderViewerTurntable
	(
		const render_tool::FormatOptions& options,
		render::ModelViewer& viewer,
		render::ViewerCamera view,
		std::vector<u8>& rgba
	)
	{
		std::error_code error;
		std::filesystem::create_directories(reinterpret_cast<const char8_t*>(options.m_TurntableDirectory), error); // UTF-8

		if (error) // say why (a file in the way, no permission) instead of "frame 0 failed"
		{
			std::fprintf
			(
				stderr,
				"PrismLabRender: cannot create %s: %s\n",
				options.m_TurntableDirectory,
				error.message().c_str()
			);

			return false;
		}

		const f32 startYaw = view.m_Yaw;

		for (u32 frame = 0; frame < options.m_FrameCount; ++frame)
		{
			view.m_Yaw = startYaw +
				2.0f * core::PI * static_cast<f32>(frame) / static_cast<f32>(options.m_FrameCount);

			char path[1024];
			std::snprintf(path, sizeof path, "%s/frame_%04u.png", options.m_TurntableDirectory, frame);

			bool isFrameSaved = render::ViewerRender(viewer, view, &rgba);

			if (isFrameSaved)
			{
				isFrameSaved = render::gputest::SavePNG(path, rgba, options.m_Size, options.m_Size);
			}

			if (!isFrameSaved)
			{
				std::fprintf(stderr, "PrismLabRender: turntable frame %u failed (%s)\n", frame, path);

				return false;
			}
		}

		std::printf("turntable: %u frames in %s\n", options.m_FrameCount, options.m_TurntableDirectory);

		return true;
	}

	// The benchmark's frames: the camera orbits from the --yaw it starts at. With --screenshot one more frame,
	// outside the measurement, is read back into `rgba`.
	bool RenderViewerBenchFrames
	(
		const render_tool::FormatOptions& options,
		render::ModelViewer& viewer,
		render::ViewerCamera view,
		std::vector<u8>& rgba,
		render_tool::ViewerBenchRun& run
	)
	{
		run.m_Frames.reserve(options.m_FrameCount);

		for (u32 frame = 0; frame < options.m_FrameCount + render_tool::BENCH_WARMUP_FRAMES; ++frame)
		{
			view.m_Yaw = options.m_Yaw + render_tool::BENCH_ORBIT_PER_FRAME * static_cast<f32>(frame);
			view.m_EnvironmentRotation = options.m_EnvironmentYaw;
			view.m_BackgroundPeak = options.m_BackgroundPeak;

			if (!render::ViewerRender(viewer, view, nullptr))
			{
				return false;
			}

			if (frame >= render_tool::BENCH_WARMUP_FRAMES)
			{
				run.m_Frames.push_back(viewer.m_FrameCost);
			}
		}

		const bool isScreenshotWanted = options.m_ScreenshotPath != nullptr;

		if (!isScreenshotWanted)
		{
			return true;
		}

		render_tool::BeginCapturedFrame(options);
		const bool isRendered = render::ViewerRender(viewer, view, &rgba);
		render_tool::EndCapturedFrame(options);

		return isRendered;
	}

	// The golden runs that keep the small bake, no bloom and RGBA8 textures. They check the lighting and the tone curve, and
	// the small bake keeps the stored pictures comparable. RGBA8 on every GPU is the ModelViewer.h contract for golden images:
	// compressed, the normal map decodes from BC5 on desktop GPUs but from ASTC 4x4 on ARM Mali GPUs, so the bumps would
	// differ.
	bool IsStoredGoldenRun(const render_tool::FormatOptions& options)
	{
		return options.m_ViewerGoldenPath != nullptr ||
			options.m_ViewerLightsGoldenPath != nullptr ||
			options.m_ViewerAlphaGoldenPath != nullptr ||
			options.m_ViewerCoatGoldenPath != nullptr ||
			options.m_ViewerNormalGoldenPath != nullptr;
	}

	// Fills `model` from `modelName`: a built-in scene or a glTF file. False (after reporting it) when the file cannot be imported.
	bool LoadViewerModel
	(
		const render_tool::FormatOptions& options,
		const char* modelName,
		jobs::JobSystem& jobSystem,
		render::ModelAsset& model
	)
	{
		if (std::strcmp(modelName, "grid") == 0)
		{
			model = render::MakeMaterialGridModel(VIEWER_GRID_COLUMNS, VIEWER_GRID_ROWS);
		}
		else if (std::strcmp(modelName, "lit-grid") == 0)
		{
			model = render::MakeLitGridModel(VIEWER_GRID_COLUMNS, VIEWER_GRID_ROWS);
		}
		else if (std::strcmp(modelName, "alpha-blend") == 0)
		{
			model = render::MakeAlphaBlendModel();
		}
		else if (std::strcmp(modelName, "transmission") == 0)
		{
			model = render::MakeTransmissionModel();
		}
		else if (std::strcmp(modelName, "clearcoat-transform") == 0)
		{
			model = render::MakeClearcoatTransformModel();
		}
		else if (std::strcmp(modelName, "normal-map") == 0)
		{
			model = render::MakeNormalMapModel();

			if (options.m_AreTangentsGenerated)
			{
				render::GenerateModelTangents(model, &jobSystem);
			}
		}
		else
		{
			render::GLTFReport report;
			render::GLTFImportOptions importOptions = { .m_Jobs = &jobSystem };
			importOptions.m_MeshOptions.m_LodCount = options.m_LodCount;
			importOptions.m_AreTangentsGenerated = options.m_AreTangentsGenerated;

			if (!render::ImportGLTFFile(modelName, model, report, importOptions))
			{
				std::fprintf(stderr, "PrismLabRender: %s\n", report.m_Error.c_str());

				return false;
			}

			for (const std::string& warning : report.m_Warnings)
			{
				std::printf("warning: %s\n", warning.c_str());
			}

			const render::OptimizeReport& optimized = report.m_MeshOptimization;
			std::printf
			(
				"meshes: vertex cache ACMR %.3f -> %.3f, fetch overfetch %.3f -> %.3f, %u LOD levels\n",
				optimized.m_Before.m_AverageCacheMissRatio,
				optimized.m_After.m_AverageCacheMissRatio,
				optimized.m_Before.m_Overfetch,
				optimized.m_After.m_Overfetch,
				optimized.m_LodLevelCount
			);
		}

		return true;
	}

	// Opens the device for the viewer. False (after reporting the skip) when there is none.
	bool CreateViewerDevice(const render_tool::FormatOptions& options, render::Device& device)
	{
		if (!render::CreateDevice
		(
			device,
			{
				.m_Backend = options.m_Backend,
				.m_DisabledTiers = options.m_DisabledTiers,
				.m_IsDebugMode = false,
				.m_FrameSlotCount = options.m_FrameSlotCount,
			}
		))
		{
			std::printf
			(
				"SKIP: no GPU device%s%s\n",
				options.m_Backend ? " for backend " : "",
				options.m_Backend ? options.m_Backend : ""
			);

			return false;
		}

		return true;
	}

	// Bakes the environment and gives the viewer its model, environment and bloom. False when any of that fails.
	bool SetUpViewerScene
	(
		const render_tool::FormatOptions& options,
		const char* environment,
		const render::ModelAsset& model,
		jobs::JobSystem& jobSystem,
		render::ModelViewer& viewer
	)
	{
		const bool isStoredGolden = IsStoredGoldenRun(options);
		viewer.m_IsTextureCompressionEnabled = !isStoredGolden;
		render::BakedIBL ibl;
		const char* searchDirectory = nullptr;

		if (!options.m_EnvironmentSearchDirectory.empty())
		{
			searchDirectory = options.m_EnvironmentSearchDirectory.c_str();
		}

		bool ready = render_tool::BuildEnvironment
		(
			environment,
			searchDirectory,
			!isStoredGolden,
			options.m_IBLSize,
			options.m_BackgroundSize,
			jobSystem,
			ibl
		);

		if (ready)
		{
			ready = render::ViewerSetModel(viewer, model, &jobSystem);
		}

		if (ready)
		{
			ready = render::ViewerSetEnvironment(viewer, ibl);
		}

		render::ViewerBloomSettings bloom;
		bloom.m_IsEnabled = options.m_IsBloomEnabled && !isStoredGolden;

		if (options.m_BloomIntensity >= 0.0f)
		{
			bloom.m_Intensity = options.m_BloomIntensity;
		}

		render::ViewerSetBloom(viewer, bloom);

		return ready;
	}

	// Renders what the options ask for: the benchmark frames, a turntable, or one picture.
	bool RenderViewerOutput
	(
		const render_tool::FormatOptions& options,
		render::ModelViewer& viewer,
		const render::ViewerCamera& view,
		std::vector<u8>& rgba,
		render_tool::ViewerBenchRun* benchmark
	)
	{
		if (benchmark != nullptr)
		{
			return RenderViewerBenchFrames(options, viewer, view, rgba, *benchmark);
		}

		if (options.m_TurntableDirectory != nullptr)
		{
			return RenderViewerTurntable(options, viewer, view, rgba);
		}

		render_tool::BeginCapturedFrame(options);
		const bool isRendered = render::ViewerRender(viewer, view, &rgba);
		render_tool::EndCapturedFrame(options);

		if (!isRendered)
		{
			std::printf("FAIL: the viewer drew no picture of %u pixels a side\n", viewer.m_Width);
		}

		return isRendered;
	}

	// False, with the reason printed, when the model has glass and the copy of the scene behind it does not fit into a texture:
	// that copy is wider than the picture.
	bool CheckGlassPictureSide(const render::Device& device, const render::ModelViewer& viewer)
	{
		const u32 side = viewer.m_Width; // the pictures of this tool are square
		const u32 maxSide = device.m_Capabilities.m_MaxTextureSide;
		bool hasGlass = false;

		for (const render::ViewerMaterial& material : viewer.m_Materials)
		{
			hasGlass = hasGlass || material.m_IsTransmissive;
		}

		const bool isFitting = render::DoesSceneColorAtlasFit(side, maxSide);

		if (!hasGlass || isFitting)
		{
			return true;
		}

		std::printf
		(
			"FAIL: a picture of %u pixels a side with glass needs a texture %u wide, more than this GPU has (%u)\n",
			side,
			render::SceneColorAtlasWidth(side),
			maxSide
		);

		return false;
	}

	// Applies the shadow settings, renders what the options ask for, and takes the device verdict. False at the first failure.
	bool RenderViewerChecked
	(
		const render_tool::FormatOptions& options,
		const render::Device& device,
		render::ModelViewer& viewer,
		const render::ViewerCamera& view,
		const render::ShadowSettings& shadow,
		std::vector<u8>& rgba,
		render_tool::ViewerBenchRun* benchmark
	)
	{
		if (!render::ViewerSetShadowSettings(viewer, shadow))
		{
			return false;
		}

		if (!CheckGlassPictureSide(device, viewer))
		{
			return false;
		}

		if (!RenderViewerOutput(options, viewer, view, rgba, benchmark))
		{
			return false;
		}

		return render_tool::IsDeviceRunClean(device);
	}

	// job system threads of --ibl-bench, besides the calling thread
	constexpr u32 IBL_BENCH_WORKERS = 7;

	bool IsSameBake(const render::BakedIBL& a, const render::BakedIBL& b)
	{
		const bool isSameSpecular = a.m_PrefilteredSpecular == b.m_PrefilteredSpecular;
		const bool isSameLut = a.m_BrdfLut == b.m_BrdfLut;
		const bool isSameIrradiance = std::memcmp(a.m_ShIrradiance, b.m_ShIrradiance, sizeof a.m_ShIrradiance) == 0;

		return isSameSpecular && isSameLut && isSameIrradiance;
	}

	// ------------------------------------------------------------------------------------------------ viewer benchmark
	struct ViewerBenchStage
	{
		const char* m_Name = "";
		f32 render::ViewerFrameCost::* m_Milliseconds = nullptr;
	};

	constexpr ViewerBenchStage VIEWER_BENCH_STAGES[] =
	{
		{
			.m_Name = "setup (camera, lights, shadow fit)",
			.m_Milliseconds = &render::ViewerFrameCost::m_SetupMs,
		},
		{ .m_Name = "begin frame", .m_Milliseconds = &render::ViewerFrameCost::m_BeginFrameMs },
		{ .m_Name = "draw lists", .m_Milliseconds = &render::ViewerFrameCost::m_DrawListMs },
		{
			.m_Name = "frame graph (declare, compile)",
			.m_Milliseconds = &render::ViewerFrameCost::m_GraphMs,
		},
		{ .m_Name = "record commands", .m_Milliseconds = &render::ViewerFrameCost::m_RecordMs },
		{ .m_Name = "submit and GPU wait", .m_Milliseconds = &render::ViewerFrameCost::m_SubmitMs },
		{ .m_Name = "total", .m_Milliseconds = &render::ViewerFrameCost::m_TotalMs },
	};

	// The viewer benchmark's table: median and p95 of each CPU stage over the measured frames, then the last frame's counters.
	void PrintViewerBenchStages(const render_tool::ViewerBenchRun& run)
	{
		const render::ViewerFrameCost& last = run.m_Frames.back(); // --frames is at least 1
		std::printf("| CPU stage | median ms | p95 ms |\n");
		std::printf("|---|---:|---:|\n");
		std::vector<f32> values;

		for (const ViewerBenchStage& stage : VIEWER_BENCH_STAGES)
		{
			values.clear();

			for (const render::ViewerFrameCost& frame : run.m_Frames)
			{
				values.push_back(frame.*stage.m_Milliseconds);
			}

			std::printf("| %s | %.4f | %.4f |\n", stage.m_Name, render_tool::Median(values), render_tool::Percentile95(values));
		}

		std::printf
		(
			"last frame: %u draw calls, %u uniform pushes, %llu vertex uniform bytes, %llu fragment uniform bytes\n",
			last.m_DrawCalls,
			last.m_UniformPushes,
			static_cast<unsigned long long>(last.m_VertexUniformBytes),
			static_cast<unsigned long long>(last.m_FragmentUniformBytes)
		);
	}

	// The frame-data buffers' peaks per slot and over the run's lifetime.
	void PrintViewerBenchFrameData(const render::FrameStats& frameData)
	{
		for (u32 slot = 0; slot < frameData.m_FrameDataSlotCount; ++slot)
		{
			std::printf
			(
				"frame-data slot %u: peak %u / %u bytes, %u rollovers\n",
				slot,
				frameData.m_FrameDataPeakBytes[slot],
				frameData.m_FrameDataCapacityBytes[slot],
				frameData.m_FrameDataRollovers[slot]
			);
		}

		if (frameData.m_FrameDataSlotCount != 0)
		{
			std::printf
			(
				"frame-data lifetime peaks: %u bytes used, %u bytes capacity, %u rollovers\n",
				frameData.m_FrameDataLifetimePeakBytes,
				frameData.m_FrameDataLifetimePeakCapacityBytes,
				frameData.m_FrameDataLifetimePeakRollovers
			);
		}
	}
} // namespace

namespace render_tool
{
	// The environment as lighting data. `isShowcase` bakes the larger IBL (MakeShowcaseIBLDesc, `iblSize` overrides its edge) from a
	// larger source cube; the golden runs keep VIEWER_IBL and their small cube so their stored pictures stay comparable. Prints what it
	// built and how long the bake took on `jobSystem`.
	bool BuildEnvironment
	(
		const char* name,
		const char* searchDirectory,
		bool isShowcase,
		u32 iblSize,
		u32 backgroundSize,
		jobs::JobSystem& jobSystem,
		render::BakedIBL& ibl
	)
	{
		render::EnvironmentCube cube;
		std::string described;

		// Mip 0 of the specular cube takes one source texel each, so the source has its size.
		const u32 showcaseCubeSize = iblSize != 0 ? iblSize : STUDIO_CUBE_SIZE;

		if (!BuildEnvironmentCube(name, searchDirectory, isShowcase ? showcaseCubeSize : GOLDEN_CUBE_SIZE, cube, described))
		{
			return false;
		}

		render::IBLDesc desc = isShowcase ? render::MakeShowcaseIBLDesc() : VIEWER_IBL;

		if (isShowcase && iblSize != 0)
		{
			desc.m_SpecularSize = iblSize;
			desc.m_SpecularMipCount = 1;

			while ((iblSize >> desc.m_SpecularMipCount) >= 1 && desc.m_SpecularMipCount < MAX_SHOWCASE_SPECULAR_MIPS)
			{
				++desc.m_SpecularMipCount;
			}
		}

		const auto start = std::chrono::steady_clock::now();
		render::BuildIBL(cube, desc, ibl, &jobSystem);

		if (isShowcase && backgroundSize != 0)
		{
			render::EnvironmentCube backdrop;
			std::string backdropDescribed;

			if (BuildEnvironmentCube(name, searchDirectory, backgroundSize, backdrop, backdropDescribed, true))
			{
				ibl.m_BackgroundSize = backdrop.m_Size;
				ibl.m_Background = std::move(backdrop.m_Rgba);
			}
			else
			{
				// the viewer then draws the lighting cube as the backdrop
				std::printf
				(
					"environment %s: the backdrop did not load; the lighting cube is the backdrop\n",
					described.c_str()
				);
			}
		}

		const f64 milliseconds = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();

		std::printf
		(
			"environment %s: specular %u texels, %u mips, %u samples, baked in %.1f ms on %u threads\n",
			described.c_str(),
			desc.m_SpecularSize,
			desc.m_SpecularMipCount,
			desc.m_SpecularSampleCount,
			milliseconds,
			jobs::ThreadCount(jobSystem)
		);

		return true;
	}

	// Renders `modelName` ("grid" or a glTF file) in `environment` into `rgba` (size x size). With `benchmark` it renders the
	// benchmark's frames instead of one picture.
	int RenderViewer
	(
		const FormatOptions& options,
		const char* modelName,
		const char* environment,
		u32 size,
		std::vector<u8>& rgba,
		std::string& backend,
		ViewerBenchRun* benchmark
	)
	{
		render::Device device;

		if (!CreateViewerDevice(options, device))
		{
			return EXIT_SKIPPED;
		}

		if (!CheckPictureSide(device, size))
		{
			render::DestroyDevice(device);

			return 1;
		}

		char defaultDir[512];
		render::DefaultShaderDirectory(defaultDir, sizeof defaultDir);
		render::ModelViewer viewer;

		if (!render::CreateModelViewer
		(
			viewer,
			device,
			size,
			size,
			options.m_ShaderDirectory ? options.m_ShaderDirectory : defaultDir,
			core::HeapAllocator(),
			options.m_HdrFormat
		))
		{
			render::DestroyDevice(device);

			return ReportMissingShaders(options);
		}

		// which HDR target the run measured (an A/B of --hdr-format on a phone reads it from the log)
		std::printf("hdr format: %s\n", render::TextureFormatName(viewer.m_HdrFormat));

		// The app owns the job system: image decoding and mip generation of the model run on it.
		jobs::JobSystem jobSystem({ .m_WorkerThreadCount = VIEWER_WORKER_THREADS });
		render::ModelAsset model;

		if (!LoadViewerModel(options, modelName, jobSystem, model))
		{
			render::DestroyModelViewer(viewer);
			render::DestroyDevice(device);

			return 1;
		}

		if (benchmark != nullptr)
		{
			if (options.m_HasInstanceCount)
			{
				render::RepeatModelInstances(model, std::max(options.m_InstanceCount, 1u));
			}

			benchmark->m_InstanceCount = static_cast<u32>(model.m_Instances.size());
		}

		const bool ready = SetUpViewerScene(options, environment, model, jobSystem, viewer);
		render::ViewerCamera view;
		view.m_Yaw = options.m_Yaw;
		view.m_EnvironmentRotation = options.m_EnvironmentYaw;
		view.m_BackgroundPeak = options.m_BackgroundPeak;
		view.m_Pitch = options.m_Pitch;
		view.m_Exposure = options.m_Exposure;
		view.m_DistanceScale = options.m_DistanceScale;
		render::ShadowSettings shadow;
		shadow.m_IsEnabled = options.m_IsShadowEnabled;
		shadow.m_Resolution = options.m_ShadowSize;

		if (ready)
		{
			ApplyLightOption(viewer, options.m_Light, model.m_BoundingSphere, options.m_SunScale);
		}

		bool ok = ready;

		if (ok)
		{
			ok = RenderViewerChecked(options, device, viewer, view, shadow, rgba, benchmark);
		}

		backend = render::GetBackendName(device);

		if (benchmark != nullptr)
		{
			render::CopyFrameDataStats(device, benchmark->m_FrameDataStats);
		}

		render::DestroyModelViewer(viewer);
		render::DestroyDevice(device);

		return ok ? 0 : 1;
	}

	int RunViewer(const FormatOptions& options)
	{
		std::vector<u8> rgba;
		std::string backend;

		if (const int code = RenderViewer(options, options.m_ViewerModel, options.m_Environment, options.m_Size, rgba, backend))
		{
			return code;
		}

		if (options.m_TurntableDirectory != nullptr)
		{
			return 0; // the frames are saved
		}

		if (options.m_ScreenshotPath == nullptr)
		{
			std::printf("rendered %s on %s (no --screenshot: nothing saved)\n", options.m_ViewerModel, backend.c_str());

			return 0;
		}

		std::printf
		(
			"viewer %s in %s on %s -> %s\n",
			options.m_ViewerModel,
			options.m_Environment,
			backend.c_str(),
			options.m_ScreenshotPath
		);

		return render::gputest::SavePNG(options.m_ScreenshotPath, rgba, options.m_Size, options.m_Size) ? 0 : 1;
	}

	// Bakes the environment of --env with the default and the showcase IBLDesc, on one thread and on the job system: prints both
	// times and fails when the two results differ in a byte (the bake is meant to be the same for any thread count).
	int RunIBLBench(const FormatOptions& options)
	{
		render::EnvironmentCube cube;
		std::string described;

		if (!BuildEnvironmentCube(options.m_Environment, nullptr, STUDIO_CUBE_SIZE, cube, described))
		{
			return 1;
		}

		jobs::JobSystem jobSystem({ .m_WorkerThreadCount = IBL_BENCH_WORKERS });
		std::printf
		(
			"ibl bench: %s, source cube %u texels, %u threads%s",
			described.c_str(),
			cube.m_Size,
			jobs::ThreadCount(jobSystem),
			"\n"
		);

		bool isSame = true;
		const render::IBLDesc descs[] = { render::IBLDesc{}, VIEWER_IBL, render::MakeShowcaseIBLDesc() };
		const char* const names[] = { "default", "golden ", "showcase" };

		constexpr u32 IBL_BENCH_CASE_COUNT = 3;

		for (u32 i = 0; i < IBL_BENCH_CASE_COUNT; ++i)
		{
			render::BakedIBL serial;
			render::BakedIBL parallel;
			const auto serialStart = std::chrono::steady_clock::now();
			render::BuildIBL(cube, descs[i], serial, nullptr);
			const auto serialEnd = std::chrono::steady_clock::now();
			render::BuildIBL(cube, descs[i], parallel, &jobSystem);
			const auto parallelEnd = std::chrono::steady_clock::now();
			const f64 serialMs = std::chrono::duration<f64, std::milli>(serialEnd - serialStart).count();

			const f64 parallelMs = std::chrono::duration<f64, std::milli>(parallelEnd - serialEnd).count();

			const bool same = IsSameBake(serial, parallel);
			isSame = isSame && same;
			std::printf
			(
				"  %s: specular %u texels, %u mips, %u samples: %.1f ms on one thread, %.1f ms on the job system (%.1fx), bytes %s\n",
				names[i],
				descs[i].m_SpecularSize,
				descs[i].m_SpecularMipCount,
				descs[i].m_SpecularSampleCount,
				serialMs,
				parallelMs,
				serialMs / std::max(parallelMs, 1e-3),
				same ? "identical" : "DIFFER"
			);
		}

		std::printf
		(
			"%s\n",
			isSame
				? "PASS: the bake is the same for any thread count"
				: "FAIL: serial and parallel bakes differ"
		);

		return isSame ? 0 : 1;
	}

	int RunViewerBench(const FormatOptions& options)
	{
		std::vector<u8> rgba;
		std::string backend;
		ViewerBenchRun run;

		if (const int code =
				RenderViewer(options, options.m_ViewerModel, options.m_Environment, options.m_Size, rgba, backend, &run))
		{
			return code;
		}

		std::printf
		(
			"viewer bench %s on %s: %u x %u pixels, %u instances, %u frames after %u warm-up frames\n",
			options.m_ViewerModel,
			backend.c_str(),
			options.m_Size,
			options.m_Size,
			run.m_InstanceCount,
			static_cast<u32>(run.m_Frames.size()),
			BENCH_WARMUP_FRAMES
		);

		PrintViewerBenchStages(run);
		PrintViewerBenchFrameData(run.m_FrameDataStats);

		if (options.m_ScreenshotPath != nullptr)
		{
			if (!render::gputest::SavePNG(options.m_ScreenshotPath, rgba, options.m_Size, options.m_Size))
			{
				std::fprintf(stderr, "PrismLabRender: cannot write %s\n", options.m_ScreenshotPath);

				return 1;
			}

			std::printf("screenshot %s\n", options.m_ScreenshotPath);
		}

		return 0;
	}
} // namespace render_tool
