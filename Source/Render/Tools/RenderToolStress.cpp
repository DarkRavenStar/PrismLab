// Source/Render/Tools/RenderToolStress.cpp
// The stress scene of PrismLabRender: the GPU run with its report and particles, and the CPU benchmark.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "GPUTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Profile/Profile.h"
#include "Render/Cull.h"
#include "Render/Device.h"
#include "Render/FrameGraph/FrameGraph.h"
#include "Render/GLTFImport.h"
#include "Render/GPUCuller.h"
#include "Render/IBL.h"
#include "Render/ModelImages.h"
#include "Render/ModelShowcase.h"
#include "Render/ParticleSystem.h"
#include "Render/Renderer.h"
#include "Render/StressScene.h"
#include "Render/Tools/RenderToolParts.h"

namespace
{
	struct BenchResult
	{
		const char* m_Label = "";
		f32 m_BuildMs = 0.0f; // adding all instances
		f32 m_CullMs = 0.0f;
		f32 m_SortMs = 0.0f;
		f32 m_StreamMs = 0.0f;
		f32 m_CpuMs = 0.0f;
		u32 m_VisibleCount = 0;
		u32 m_DrawCount = 0;
		// draw stream words + instance row list, what the CPU hands to the GPU path each frame
		u32 m_StreamBytes = 0;
	};

	render::CullView MakeOrbitCullView(u32 count, f32 spacing, f32 aspect, u32 frame)
	{
		const render::StressCameraState camera =
			render::MakeStressCamera(count, spacing, aspect, render_tool::BENCH_ORBIT_PER_FRAME * static_cast<f32>(frame));

		return render::MakeCullView
		(
			camera.m_ViewProjection,
			camera.m_Position,
			camera.m_FarDistance,
			render::PassType::FORWARD
		);
	}

	BenchResult BenchDOD(render::StressScene& scene, const render::StressDesc& desc, u32 frames, f32 aspect, f32 animatePercent)
	{
		BenchResult result;
		result.m_Label = "DOD";
		render::FrameScratch scratch;
		render::DrawList stream;
		std::vector<f32> cullMs, sort, streamMs, total;

		for (u32 frame = 0; frame < frames + render_tool::BENCH_WARMUP_FRAMES; ++frame)
		{
			render::FrameStats stats;

			if (animatePercent > 0.0f)
			{
				render::AnimateStressScene(scene, frame, animatePercent);
				render::ClearDirty(scene.m_Instances.m_DirtyRows);
			}

			render::PrepareDrawStream
			(
				scene.m_Instances,
				scene.m_Materials,
				MakeOrbitCullView(desc.m_InstanceCount, desc.m_Spacing, aspect, frame),
				scratch,
				stream,
				stats
			);

			if (frame >= render_tool::BENCH_WARMUP_FRAMES)
			{
				cullMs.push_back(stats.m_CullMs);
				sort.push_back(stats.m_SortMs);
				streamMs.push_back(stats.m_StreamMs);
				total.push_back(stats.m_CpuMs);
				result.m_VisibleCount = stats.m_InstancesVisible;
				result.m_DrawCount = stats.m_DrawCalls;
				result.m_StreamBytes = (stats.m_StreamWords + stats.m_InstancesVisible) * 4;
			}
		}

		result.m_CullMs = render_tool::Median(cullMs);
		result.m_SortMs = render_tool::Median(sort);
		result.m_StreamMs = render_tool::Median(streamMs);
		result.m_CpuMs = render_tool::Median(total);

		return result;
	}

	render::StressDesc MakeStressDesc(const render_tool::FormatOptions& options)
	{
		render::StressDesc desc =
		{
			.m_InstanceCount = options.m_InstanceCount,
			.m_MeshCount = options.m_MeshCount,
		};

		if (options.m_MaterialVariants != 0)
		{
			desc.m_MaterialVariantCount = options.m_MaterialVariants;
		}

		// One variant is the identity tint: the models keep their own colours.
		if (options.m_IsTintOff)
		{
			desc.m_MaterialVariantCount = 1;
		}

		return desc;
	}

	int RunStressBench(const render_tool::FormatOptions& options)
	{
		const render::StressDesc desc = MakeStressDesc(options);
		const f32 aspect = static_cast<f32>(options.m_Width) / static_cast<f32>(options.m_Height);
		render::StressScene scene;
		const f64 buildStart = render::GetTimeInSeconds();
		render::CreateStressScene(scene, desc, aspect);
		const f32 dodBuildMs = static_cast<f32>((render::GetTimeInSeconds() - buildStart) * 1000.0);
		std::vector<BenchResult> results;
		results.push_back(BenchDOD(scene, desc, options.m_FrameCount, aspect, options.m_AnimatePercent));

		results.back().m_BuildMs = dodBuildMs;
		std::printf("| instances | version | build ms | cull ms | keys+sort ms | stream ms | CPU ms | visible | draws | "
					"bytes/frame |\n");

		std::printf("|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|\n");

		for (const BenchResult& r : results)
		{
			std::printf
			(
				"| %u | %s | %.2f | %.3f | %.3f | %.3f | %.3f | %u | %u | %u |\n",
				options.m_InstanceCount,
				r.m_Label,
				r.m_BuildMs,
				r.m_CullMs,
				r.m_SortMs,
				r.m_StreamMs,
				r.m_CpuMs,
				r.m_VisibleCount,
				r.m_DrawCount,
				r.m_StreamBytes
			);
		}

		render::DestroyStressScene(scene);

		return 0;
	}

	// --models a.glb,b.glb: loads each model into `models` (grid = the built-in material grid). False (after reporting it)
	// when a file cannot be imported.
	bool LoadShowcaseModels(const char* modelList, u32 lodCount, std::vector<render::ModelAsset>& models)
	{
		const std::string list = modelList;

		for (size_t start = 0; start <= list.size();)
		{
			const size_t comma = std::min(list.find(',', start), list.size());
			const std::string path = list.substr(start, comma - start);
			start = comma + 1;
			render::ModelAsset model;
			render::GLTFReport report;
			render::GLTFImportOptions importOptions;
			importOptions.m_MeshOptions.m_LodCount = lodCount;

			if (path == "grid")
			{
				model = render::MakeMaterialGridModel(3, 3);
			}
			else if (!render::ImportGLTFFile(path.c_str(), model, report, importOptions))
			{
				std::fprintf(stderr, "PrismLabRender: %s: %s\n", path.c_str(), report.m_Error.c_str());

				return false;
			}

			for (const std::string& warning : report.m_Warnings)
			{
				std::printf("warning: %s: %s\n", path.c_str(), warning.c_str());
			}

			for (const std::string& loss : render::FindShowcaseLosses(model))
			{
				std::printf("warning: %s: the showcase is simpler than the viewer: %s\n", path.c_str(), loss.c_str());
			}

			models.push_back(std::move(model));
		}

		return true;
	}

	// The scene of the GPU stress run: the stress lattice, or with --models copies of those models (showcase). 0 = ok.
	int MakeSceneForRun
	(
		const render_tool::FormatOptions& options,
		render::Device& device,
		jobs::JobSystem& jobSystem,
		render::StressScene& scene,
		const render::StressDesc& desc,
		f32 aspect
	)
	{
		if (options.m_Models == nullptr)
		{
			render::CreateStressScene(scene, desc, aspect);

			return 0;
		}

		std::vector<render::ModelAsset> showcaseModels; // kept alive until the pointers are used

		if (!LoadShowcaseModels(options.m_Models, options.m_LodCount, showcaseModels))
		{
			return 1;
		}

		std::vector<const render::ModelAsset*> pointers;

		for (const render::ModelAsset& model : showcaseModels)
		{
			pointers.push_back(&model);
		}

		render::ShowcaseTextures showcaseTextures;

		if (!render::CreateModelShowcase(scene, pointers, desc, aspect, core::HeapAllocator(), &showcaseTextures))
		{
			std::fprintf(stderr, "PrismLabRender: the showcase could not be built\n");

			return 1;
		}

		// The textures go into the bindless heap; the device frees them with its pools.
		std::vector<render::TextureHandle> showcaseTextureHandles;

		if (!render::UploadShowcaseTextures(device, scene, pointers, showcaseTextures, &jobSystem, showcaseTextureHandles))
		{
			std::fprintf(stderr, "PrismLabRender: the showcase textures need native Vulkan with the bindless tier\n");

			return 1;
		}

		return 0;
	}

	// The sum of one channel over the factor x factor block of the source picture that becomes pixel (x, y).
	u32 SumBlockChannel(const std::vector<u8>& source, size_t sourceRowBytes, u32 factor, u32 x, u32 y, u32 channel)
	{
		u32 sum = 0;

		for (u32 sy = 0; sy < factor; ++sy)
		{
			for (u32 sx = 0; sx < factor; ++sx)
			{
				sum += source
					[(static_cast<size_t>(y) * factor + sy) * sourceRowBytes + (static_cast<size_t>(x) * factor + sx) * 4 +
					 channel];
			}
		}

		return sum;
	}

	// Averages the factor x factor block that becomes pixel (x, y), channel by channel, into `out`.
	void DownsamplePixel
	(
		std::vector<u8>& out,
		const std::vector<u8>& source,
		size_t sourceRowBytes,
		u32 width,
		u32 factor,
		u32 x,
		u32 y
	)
	{
		const u32 sampleCount = factor * factor;

		for (u32 c = 0; c < 4; ++c)
		{
			const u32 sum = SumBlockChannel(source, sourceRowBytes, factor, x, y, c);
			out[(static_cast<size_t>(y) * width + x) * 4 + c] = static_cast<u8>((sum + sampleCount / 2) / sampleCount);
		}
	}

	// Averages each factor x factor block of an RGBA8 picture of (width * factor) x (height * factor) into one pixel. The
	// values are averaged as stored (sRGB), which keeps thin dark silhouettes from fading.
	std::vector<u8> DownsamplePicture(const std::vector<u8>& source, u32 width, u32 height, u32 factor)
	{
		std::vector<u8> out(static_cast<size_t>(width) * height * 4);
		const size_t sourceRowBytes = static_cast<size_t>(width) * factor * 4;

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				DownsamplePixel(out, source, sourceRowBytes, width, factor, x, y);
			}
		}

		return out;
	}

	void ConfigureStressCullMode(render::Renderer& renderer, render::Device& device, const render_tool::FormatOptions& options)
	{
		char defaultDir[512];
		render::DefaultShaderDirectory(defaultDir, sizeof defaultDir);
		const char* shaderDir = options.m_ShaderDirectory ? options.m_ShaderDirectory : defaultDir;
		const render::GPUCullingProbe probe = render::ProbeGPUCulling(device, shaderDir);
		std::printf
		(
			"GPU-driven probe: supported %d, recommended %d (%s)\n",
			probe.m_IsSupported,
			probe.m_IsRecommended,
			probe.m_Reason
		);

		// --cull cpu / gpu as asked; auto (also when --cull is not given) follows the probe's recommendation.
		renderer.m_CullMode = render::ChooseCullMode(options.m_CullMode.c_str(), probe);
		std::printf
		(
			"culling: %s\n",
			renderer.m_CullMode == render::CullMode::GPU
				? "gpu"
				: (renderer.m_CullMode == render::CullMode::AUTO ? "auto (gpu from the crossover)" : "cpu")
		);

		bool isGPUCullingUnavailable = false;

		if (renderer.m_CullMode != render::CullMode::CPU)
		{
			isGPUCullingUnavailable = !render::EnableGPUCulling(renderer, shaderDir);
		}

		if (isGPUCullingUnavailable)
		{
			std::printf("GPU culling not available, using the CPU path\n");
		}

		renderer.m_Occlusion.m_IsEnabled = options.m_IsOcclusionOn;

		if (options.m_IsOcclusionOn && renderer.m_CullMode == render::CullMode::CPU)
		{
			std::printf("--occlusion on needs --cull gpu (or auto): occlusion culling is part of the GPU path\n");
		}

		renderer.m_UsesPackedInstances = options.m_UsesPackedInstances;

		const bool hasNoPackedPipeline = core::IsNullHandle(renderer.m_PackedPipeline);
		const bool hasBindlessPipeline = !core::IsNullHandle(renderer.m_BindlessPipeline);

		if (options.m_UsesPackedInstances && (hasNoPackedPipeline || hasBindlessPipeline))
		{
			std::printf("--packed-instances on has no effect: no packed pipeline, or the bindless pipeline draws\n");
		}
	}

	// Appends the Hi-Z pyramid timer results of the device's last frame to `hizGpuMs`.
	void AppendHizGPUTimings(const render::Device& device, std::vector<f32>& hizGpuMs)
	{
		for (const render::GPUTiming& timing : device.m_LastFrameGpuTimings)
		{
			if (std::strcmp(timing.m_Name, render::HIZ_GPU_TIMER_NAME) == 0)
			{
				hizGpuMs.push_back(static_cast<f32>(timing.m_Milliseconds));
			}
		}
	}

	// What the stress GPU run measured: the last frame's numbers, the per-frame timings after the warm-up, and the picture.
	struct StressRun
	{
		std::vector<u8> m_Pixels;
		render::FrameStats m_Stats;
		std::vector<f32> m_CpuMs;
		std::vector<f32> m_UploadMs;
		std::vector<f32> m_GPUFrameMs;
		std::vector<f32> m_GPUTimestampMs;
		std::vector<f32> m_HizGPUMs;
		u32 m_DrawCommands = 0;
	};

	// --env: image based lighting and the backdrop. False (after reporting it) when the environment cannot be used.
	bool SetupStressEnvironment
	(
		const render_tool::FormatOptions& options,
		jobs::JobSystem& jobSystem,
		render::Renderer& renderer
	)
	{
		char defaultDir[512];
		render::DefaultShaderDirectory(defaultDir, sizeof defaultDir);
		render::BakedIBL ibl;

		bool isEnvironmentReady = render_tool::BuildEnvironment
		(
			options.m_Environment,
			nullptr,
			true,
			options.m_IBLSize,
			options.m_BackgroundSize,
			jobSystem,
			ibl
		);

		if (isEnvironmentReady)
		{
			isEnvironmentReady = render::SetRendererEnvironment
			(
				renderer,
				ibl,
				options.m_ShaderDirectory ? options.m_ShaderDirectory : defaultDir
			);
		}

		if (!isEnvironmentReady)
		{
			std::fprintf(stderr, "PrismLabRender: the environment %s could not be used\n", options.m_Environment);

			return false;
		}

		renderer.m_EnvironmentSettings =
		{
			.m_Yaw = options.m_EnvironmentYaw,
			.m_Exposure = options.m_Exposure,
			.m_BackgroundPeak = options.m_BackgroundPeak,
		};

		return true;
	}

	// --particles N: a fountain of N GPU particles in the middle of the lattice, scaled to its size.
	void SetupStressParticles
	(
		const render_tool::FormatOptions& options,
		const render::StressDesc& desc,
		render::Device& device,
		render::Renderer& renderer,
		render::ParticleSystem& particles
	)
	{
		char defaultDir[512];
		render::DefaultShaderDirectory(defaultDir, sizeof defaultDir);
		const render::ParticleDesc particleDesc =
			render::MakeStressParticleDesc(desc.m_InstanceCount, desc.m_Spacing, options.m_ParticleCount);

		if (!render::CreateParticles
		(
			particles,
			device,
			particleDesc,
			options.m_ShaderDirectory ? options.m_ShaderDirectory : defaultDir,
			renderer.m_SampleCount // drawn inside the renderer's forward pass
		))
		{
			std::fprintf(stderr, "PrismLabRender: particle shaders not found\n");
		}
		else
		{
			renderer.m_Particles = &particles;
		}
	}

	// Renders the stress scene for the requested frames, collecting the timings after the warm-up into `run`.
	bool RunStressFrames
	(
		const render_tool::FormatOptions& options,
		const render::StressDesc& desc,
		f32 aspect,
		render::Device& device,
		render::Renderer& renderer,
		render::StressScene& scene,
		StressRun& run
	)
	{
		std::vector<u8>& rgba = run.m_Pixels;
		render::FrameStats& stats = run.m_Stats;
		bool ok = true;

		for (u32 frame = 0; frame < options.m_FrameCount && ok; ++frame)
		{
			if (options.m_AnimatePercent > 0.0f && frame > 0)
			{
				render::AnimateStressScene(scene, frame, options.m_AnimatePercent);
			}

			const render::StressCameraState camera = render::MakeStressCamera
			(
				desc.m_InstanceCount,
				desc.m_Spacing,
				aspect,
				render_tool::BENCH_ORBIT_PER_FRAME * static_cast<f32>(frame)
			);

			const render::CullView cull = render::MakeCullView
			(
				camera.m_ViewProjection,
				camera.m_Position,
				camera.m_FarDistance,
				render::PassType::FORWARD
			);

			render::ViewParameters view;
			view.m_ViewProjection = camera.m_ViewProjection;
			view.m_CameraPosition = camera.m_Position;
			render::ComputeCameraAxes
			(
				camera.m_Position,
				{
					.x = 0.0f,
					.y = 0.0f,
					.z = 0.0f,
				},
				view.m_CameraRight,
				view.m_CameraUp
			);

			const bool isLastFrame = frame + 1 == options.m_FrameCount;

			if (isLastFrame)
			{
				render_tool::BeginCapturedFrame(options);
			}

			ok = render::RenderScene
			(
				renderer,
				scene.m_Meshes,
				scene.m_Materials,
				scene.m_Instances,
				cull,
				view,
				stats,
				isLastFrame ? &rgba : nullptr
			);

			if (isLastFrame)
			{
				render_tool::EndCapturedFrame(options);
			}

			if (frame >= render_tool::BENCH_WARMUP_FRAMES ||
				isLastFrame) // a run shorter than the warm-up measures its last frame
			{
				run.m_CpuMs.push_back(stats.m_CpuMs);
				run.m_UploadMs.push_back(stats.m_UploadMs);
				run.m_GPUFrameMs.push_back(stats.m_GpuMs);
				run.m_GPUTimestampMs.push_back(stats.m_GpuTimestampMs);
				run.m_DrawCommands = device.m_DrawCallsThisFrame;
				AppendHizGPUTimings(device, run.m_HizGPUMs);
			}
		}

		return ok;
	}

	// The run's summary lines: the last frame's counters, then the medians and 95th percentiles of the measured frames.
	void PrintStressReport
	(
		const render_tool::FormatOptions& options,
		const render::Device& device,
		const render::Renderer& renderer,
		const StressRun& run
	)
	{
		const render::FrameStats& stats = run.m_Stats;
		const std::vector<f32>& cpuMs = run.m_CpuMs;
		const std::vector<f32>& upload = run.m_UploadMs;
		const std::vector<f32>& gpuFrameMs = run.m_GPUFrameMs;
		const std::vector<f32>& gpuTimestampMs = run.m_GPUTimestampMs;
		const std::vector<f32>& hizGpuMs = run.m_HizGPUMs;
		const u32 drawCommands = run.m_DrawCommands;

		std::printf
		(
			"stress %u instances on %s: visible %u, draws %u, triangles %llu, uploaded %u rows (%u KiB) in the last "
			"frame\n",
			options.m_InstanceCount,
			render::GetBackendName(device),
			stats.m_InstancesVisible,
			stats.m_DrawCalls,
			static_cast<unsigned long long>(stats.m_TrianglesSubmitted),
			stats.m_DirtyRowsUploaded,
			stats.m_BytesUploaded / 1024
		);

		std::printf
		(
			"frame graph: %u render pass(es), %u compute pass(es), %llu attachment bytes per frame\n",
			stats.m_RenderPasses,
			stats.m_ComputePasses,
			static_cast<unsigned long long>(stats.m_AttachmentBytes)
		);

		if (renderer.m_Occlusion.m_IsEnabled)
		{
			std::printf
			(
				"occlusion (Hi-Z, two-phase): %u drawn, %u hidden by this frame depth\n",
				stats.m_InstancesVisible,
				stats.m_InstancesOccluded
			);

			// The pyramid build alone (timestamps tier, native Vulkan): median and p95 over the measured frames.
			if (!hizGpuMs.empty())
			{
				std::printf
				(
					"Hi-Z pyramid GPU median %.4f ms, p95 %.4f ms over %zu frames\n",
					render_tool::Median(hizGpuMs),
					render_tool::Percentile95(hizGpuMs),
					hizGpuMs.size()
				);
			}
		}

		std::printf
		(
			"median CPU %.3f ms (cull %.3f, sort %.3f, stream %.3f in the last frame), sync+upload %.3f ms, frame wall "
			"time %.3f ms\n",
			render_tool::Median(cpuMs),
			stats.m_CullMs,
			stats.m_SortMs,
			stats.m_StreamMs,
			render_tool::Median(upload),
			render_tool::Median(gpuFrameMs)
		);

		// 0.000 for the GPU on a backend without timestamps.
		std::printf
		(
			"p95 CPU %.3f ms, frame wall time %.3f ms, GPU %.3f ms\n",
			render_tool::Percentile95(cpuMs),
			render_tool::Percentile95(gpuFrameMs),
			render_tool::Percentile95(gpuTimestampMs)
		);

		// GPU time between the first and last command of the frame (timestamps tier); "n/a" without timestamps (SDL GPU).
		if (render::HasTier(device.m_Capabilities, render::DEVICE_TIER_TIMESTAMPS))
		{
			std::printf
			(
				"median GPU %.3f ms (timestamps), draw commands recorded %u\n",
				render_tool::Median(gpuTimestampMs),
				drawCommands
			);
		}
		else
		{
			std::printf("median GPU n/a (no timestamps on this backend), draw commands recorded %u\n", drawCommands);
		}

		// Native Vulkan counts barriers and descriptor-set cache hits and misses; SDL GPU leaves them at 0.
		std::printf
		(
			"dispatches %u, barriers %u, descriptor sets reused %u, created %u\n",
			device.m_DispatchesThisFrame,
			device.m_BarriersThisFrame,
			device.m_DescriptorSetCacheHitsThisFrame,
			device.m_DescriptorSetCacheMissesThisFrame
		);
	}

	// True when the run has no --env, or its environment was set up (SetupStressEnvironment).
	bool IsStressEnvironmentUsed
	(
		const render_tool::FormatOptions& options,
		jobs::JobSystem& jobSystem,
		render::Renderer& renderer
	)
	{
		if (!options.m_HasEnvironment)
		{
			return true;
		}

		return SetupStressEnvironment(options, jobSystem, renderer);
	}

	// The screenshot of the last frame (down-sampled when rendered with supersampling) as a PNG; false when it cannot be saved.
	bool SaveStressScreenshot(const render_tool::FormatOptions& options, std::vector<u8>& rgba)
	{
		if (options.m_Supersample > 1)
		{
			rgba = DownsamplePicture(rgba, options.m_Width, options.m_Height, options.m_Supersample);
		}

		const bool ok = render::gputest::SavePNG(options.m_ScreenshotPath, rgba, options.m_Width, options.m_Height);

		if (ok)
		{
			std::printf("screenshot %s\n", options.m_ScreenshotPath);
		}

		return ok;
	}

	// The options of a stress run: a showcase (--models) with no --env of its own is lit by the studio environment when
	// Assets/Studio.exr is found, unless --no-env says otherwise; a plain stress scene keeps the directional light.
	render_tool::FormatOptions WithDefaultShowcaseEnvironment(const render_tool::FormatOptions& requested)
	{
		render_tool::FormatOptions options = requested;
		const bool isShowcaseWithoutChoice =
			options.m_Models != nullptr && !options.m_HasEnvironment && !options.m_IsEnvironmentOff;

		std::string studioPath;
		bool hasStudio = false;

		if (isShowcaseWithoutChoice)
		{
			hasStudio = render::FindStudioEnvironment(studioPath);
		}

		if (hasStudio)
		{
			options.m_HasEnvironment = true;
			options.m_IsEnvironmentDefault = true;
		}

		return options;
	}

	// Prints how many particles were alive in the last frame and frees the fountain, when the run had one.
	void ReportAndDestroyParticles
	(
		const render_tool::FormatOptions& options,
		render::Renderer& renderer,
		render::ParticleSystem& particles
	)
	{
		if (renderer.m_Particles == nullptr)
		{
			return;
		}

		std::printf
		(
			"particles: %u of %u alive in the last frame\n",
			render::ParticleLiveCount(particles),
			options.m_ParticleCount
		);

		render::DestroyParticles(particles);
		renderer.m_Particles = nullptr;
	}

	// --occlusion on with --msaa above 1: the Hi-Z pyramid then reads the depth resolved with MAX (Renderer::m_Occlusion).
	//
	// Refusal:
	//   - Only native Vulkan devices with Capabilities::m_SupportsDepthResolveMax have that depth.
	//   - Elsewhere the renderer would drop the occlusion culling the run is meant to measure, so the run is refused.
	//   - Returns 2 (a usage error) when refused, otherwise 0.
	//
	// Sample count:
	//   - It is the one the renderer will take (ChooseSampleCount, as CreateRenderer does).
	//   - A device that gives one sample for the request culls with occlusion as asked.
	int CheckOcclusionSampleCount(const render_tool::FormatOptions& options, const render::Device& device)
	{
		const render::Capabilities& caps = device.m_Capabilities;
		const u32 sampleCount = render::ChooseSampleCount(options.m_SampleCount, caps.m_AttachmentSampleCounts);
		const bool isMultisampleWithOcclusion = options.m_IsOcclusionOn && sampleCount > render::SINGLE_SAMPLE;

		if (!isMultisampleWithOcclusion || caps.m_SupportsDepthResolveMax)
		{
			return 0;
		}

		constexpr const char* MESSAGE = "PrismLabRender: --occlusion on --msaa %u: no MAX depth resolve on %s\n";
		std::fprintf(stderr, MESSAGE, sampleCount, render::GetBackendName(device));

		return 2;
	}

	int RunStressGPU(const render_tool::FormatOptions& requested)
	{
		const render_tool::FormatOptions options = WithDefaultShowcaseEnvironment(requested);
		render::Device device;
		render::ShaderBlobs blobs;

		if (const int code = render_tool::OpenDeviceAndShaders(options, device, blobs))
		{
			return code;
		}

		if (const int code = CheckOcclusionSampleCount(options, device))
		{
			render::DestroyDevice(device);

			return code;
		}

		const render::StressDesc desc = MakeStressDesc(options);
		const f32 aspect = static_cast<f32>(options.m_Width) / static_cast<f32>(options.m_Height);
		render::StressScene scene;

		jobs::JobSystem jobSystem(render_tool::TOOL_WORKER_COUNT);

		if (const int code = MakeSceneForRun(options, device, jobSystem, scene, desc, aspect))
		{
			render::DestroyStressScene(scene);
			render::DestroyDevice(device);

			return code;
		}

		render::Renderer renderer;

		if (!render::CreateRenderer
		(
			renderer,
			device,
			options.m_Width * options.m_Supersample,
			options.m_Height * options.m_Supersample,
			blobs,
			{ .m_Jobs = &jobSystem },
			options.m_SampleCount
		))
		{
			render::DestroyStressScene(scene);
			render::DestroyDevice(device);

			return 1;
		}

		ConfigureStressCullMode(renderer, device, options);

		const bool isEnvironmentUsed = IsStressEnvironmentUsed(options, jobSystem, renderer);

		// a default environment that cannot be used leaves the directional light; one the user asked for is an error
		if (!isEnvironmentUsed && !options.m_IsEnvironmentDefault)
		{
			render::DestroyRenderer(renderer);
			render::DestroyStressScene(scene);
			render::DestroyDevice(device);

			return 1;
		}

		render::ParticleSystem particles;

		if (options.m_ParticleCount != 0) // a zero-capacity fountain would build kernels and fail on empty buffers
		{
			SetupStressParticles(options, desc, device, renderer, particles);
		}

		StressRun run;
		bool ok = RunStressFrames(options, desc, aspect, device, renderer, scene, run);

		if (ok && options.m_PrintFrameGraph)
		{
			std::printf("%s", render::DescribeFrameGraph(renderer.m_FrameGraph).c_str());
		}

		if (ok)
		{
			PrintStressReport(options, device, renderer, run);

			if (options.m_ScreenshotPath != nullptr)
			{
				ok = SaveStressScreenshot(options, run.m_Pixels);
			}
		}

		ReportAndDestroyParticles(options, renderer, particles);
		ok = render_tool::IsDeviceRunClean(device) && ok;
		render::DestroyRenderer(renderer);
		render::DestroyStressScene(scene);
		render::DestroyDevice(device);

		return ok ? 0 : 1;
	}
} // namespace

namespace render_tool
{
	// ------------------------------------------------------------------------------------------------ stress scene
	f32 Median(std::vector<f32> values)
	{
		if (values.empty())
		{
			return 0.0f;
		}

		std::sort(values.begin(), values.end());
		const size_t middle = values.size() / 2;

		// an even count has two middle values: their mean, not the upper one
		if (values.size() % 2 == 0)
		{
			return 0.5f * (values[middle - 1] + values[middle]);
		}

		return values[middle];
	}

	// Nearest-rank 95th percentile: 95 of 100 values are at or below it.
	f32 Percentile95(std::vector<f32> values)
	{
		if (values.empty())
		{
			return 0.0f;
		}

		std::sort(values.begin(), values.end());

		return values[(values.size() * 95 + 99) / 100 - 1];
	}

	// --scene stress: the GPU path, or with --bench (and no --screenshot) the CPU benchmark, which opens no device and so
	// refuses an option of the GPU path (`gpuOnlyOption`).
	int RunStressScene(const FormatOptions& options, const char* gpuOnlyOption)
	{
		if (!options.m_IsBenchmark || options.m_ScreenshotPath != nullptr)
		{
			return RunStressGPU(options);
		}

		if (gpuOnlyOption != nullptr)
		{
			std::fprintf
			(
				stderr,
				"PrismLabRender: --scene stress --bench is the CPU benchmark (no GPU device) and cannot use %s; "
				"add --screenshot out.png for the GPU path, or drop the option\n",
				gpuOnlyOption
			);

			return 2;
		}

		return RunStressBench(options);
	}
} // namespace render_tool
