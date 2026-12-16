// Source/Render/Tests/FrameGraphPrepareGPUTest.cpp
// CPU preparation through the real executor and the real renderer: prepare jobs finish before the first command is recorded, a
// culled pass neither prepares nor records, passes record in plan order on the device thread, and RenderScene's CPU path builds
// its draw stream in the Forward pass's prepare job (the check fails if that work moves back in front of the graph). Every
// readback
// pass of a frame reaches the CPU, not only the last.
//   prismlab_render_frame_prepare_gpu_tests [--backend direct3d12|sdlgpu-vulkan|vulkan]     exit 0 = pass, 1 = fail, 77 =
// skipped

#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>

#include "GPUTestSupport.h"

#include "Jobs/JobSystem.h"
#include "Render/Device.h"
#include "Render/FrameGraph/FrameGraphExecutor.h"
#include "Render/Renderer.h"
#include "Render/StressScene.h"

namespace rg = render;

// 1 where the build has to make the shader blobs (Tests/CMakeLists.txt).
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr bool ARE_SHADER_BLOBS_REQUIRED = PRISMLAB_HAS_SHADER_BLOBS != 0;
	// CTest SKIP_RETURN_CODE (GPUTestSupport.h)
	constexpr int EXIT_SKIPPED = rg::gputest::EXIT_SKIPPED;
	constexpr u32 TEST_WORKER_COUNT = 2; // workers of the test's own job system
	constexpr u32 TARGET_SIZE = 64;
	constexpr u32 STRESS_INSTANCE_COUNT = 2000;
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

	void CheckExecutor(rg::Device& device, jobs::JobSystem& jobSystem)
	{
		std::printf("ExecuteFrameGraph\n");
		const rg::RenderContext context = { .m_Jobs = &jobSystem };
		const rg::TextureHandle firstTarget = rg::CreateTexture
		(
			device,
			{
				.m_DebugName = "PrepareTestA",
				.m_Width = TARGET_SIZE,
				.m_Height = TARGET_SIZE,
				.m_Format = rg::TextureFormat::RGBA8,
			}
		);

		const rg::TextureHandle secondTarget = rg::CreateTexture
		(
			device,
			{
				.m_DebugName = "PrepareTestB",
				.m_Width = TARGET_SIZE,
				.m_Height = TARGET_SIZE,
				.m_Format = rg::TextureFormat::RGBA8,
			}
		);

		rg::FrameGraph graph;
		rg::FrameGraphPool pool;
		rg::FrameGraphGPUPool gpuPool;
		const rg::FrameGraphTextureDesc desc =
		{ .m_DebugName = "Target",
												 .m_Width = TARGET_SIZE,
												 .m_Height = TARGET_SIZE,
												 .m_Format = rg::TextureFormat::RGBA8 };

		const rg::FrameGraphTexture first = rg::ImportTexture(graph, desc, false, rg::PackTextureHandle(firstTarget));

		const rg::FrameGraphTexture second = rg::ImportTexture(graph, desc, false, rg::PackTextureHandle(secondTarget));

		rg::MarkOutput(graph, first);
		rg::MarkOutput(graph, second);
		const rg::FrameGraphTexture culled = rg::ImportTexture(graph, desc, false, rg::PackTextureHandle(secondTarget));

		constexpr u32 PREPARED_VALUE = 77;
		// CurrentThreadIndex of the thread that created the job system (it owns the device here)
		constexpr u32 DEVICE_THREAD_INDEX = 0;
		std::atomic<u32> preparedPasses{ 0 };
		std::atomic<u32> culledPrepares{ 0 };
		u32 firstValue = 0;
		u32 secondValue = 0;
		std::vector<u32> recordOrder;
		u32 culledRecords = 0;
		bool recordedOnDeviceThread = true;
		bool preparesDoneBeforeRecording = true;
		const auto noteRecord = [&](u32 passIndex)
		{
			recordOrder.push_back(passIndex);
			recordedOnDeviceThread = recordedOnDeviceThread &&
				jobs::CurrentThreadIndex(jobSystem) == DEVICE_THREAD_INDEX;
			preparesDoneBeforeRecording = preparesDoneBeforeRecording && preparedPasses.load() == 2;
		};

		rg::AddPass
		(
			graph,
			"First",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::WriteColorAttachment(builder, first, { .m_HasClear = true });
			},
			[&]
			{
				firstValue = PREPARED_VALUE;
				preparedPasses.fetch_add(1);
			},
			[&](const rg::FrameGraphPassContext&)
			{
				noteRecord(0);
				Check(firstValue == PREPARED_VALUE, "the first pass records what its prepare wrote");
			}
		);

		rg::AddPass
		(
			graph,
			"Culled",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::WriteColorAttachment(builder, culled, { .m_HasClear = true });
			},
			[&]
			{
				culledPrepares.fetch_add(1);
			},
			[&](const rg::FrameGraphPassContext&)
			{
				++culledRecords;
			}
		);

		rg::AddPass
		(
			graph,
			"Second",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::WriteColorAttachment(builder, second, { .m_HasClear = true });
			},
			[&]
			{
				secondValue = PREPARED_VALUE + 1;
				preparedPasses.fetch_add(1);
			},
			[&](const rg::FrameGraphPassContext&)
			{
				noteRecord(1);
				Check(secondValue == PREPARED_VALUE + 1, "the second pass records what its prepare wrote");
			}
		);

		Check(rg::CompileFrameGraph(graph, pool), "graph compiled");
		Check(rg::BeginFrame(device), "frame begun");
		const u64 executedBefore = jobs::GetJobStats(jobSystem).m_ExecutedCount;
		const rg::FrameGraphExecuteResult result = rg::ExecuteFrameGraph(graph, pool, gpuPool, device, context);

		const u64 executed = jobs::GetJobStats(jobSystem).m_ExecutedCount - executedBefore;
		Check(rg::EndFrame(device, {}, nullptr) && result.m_Ok, "frame executed and submitted");
		Check(result.m_PreparedPassCount == 2, "two prepares reported");
		Check(executed == 2, "exactly one job per surviving prepare went through the job system");
		Check(culledPrepares.load() == 0 && culledRecords == 0, "the culled pass cost nothing");
		Check(recordOrder == std::vector<u32>{ 0, 1 }, "recording follows the plan order");
		Check(recordedOnDeviceThread, "recording stayed on the device thread");
		Check(preparesDoneBeforeRecording, "every prepare finished before the first command");
		rg::DestroyGPUPool(gpuPool, device);
		rg::DestroyTexture(device, firstTarget);
		rg::DestroyTexture(device, secondTarget);
	}

	// Two readback passes in one frame, of a pool texture and an imported one, each cleared to its own colour: both
	// arrive on the
	// CPU (QueueFrameGraphReadbacks). Before, EndFrame copied only the last readback texture, so the first had no pixels.
	void CheckEveryReadback(rg::Device& device, jobs::JobSystem& jobSystem)
	{
		std::printf("Every readback of a frame\n");
		const rg::RenderContext context = { .m_Jobs = &jobSystem };
		const rg::TextureHandle importedTarget = rg::CreateTexture
		(
			device,
			{
				.m_DebugName = "ReadbackTestImported",
				.m_Width = TARGET_SIZE,
				.m_Height = TARGET_SIZE,
				.m_Format = rg::TextureFormat::RGBA8,
			}
		);

		const rg::FrameGraphTextureDesc desc =
		{
			.m_DebugName = "ReadbackTarget",
			.m_Width = TARGET_SIZE,
			.m_Height = TARGET_SIZE,
			.m_Format = rg::TextureFormat::RGBA8,
		};

		// Clear colours that RGBA8 stores exactly (0 and 1 per channel).
		constexpr rg::FrameGraphClearValue FIRST_CLEAR =
		{
			.m_Value = { 1.0f, 0.0f, 0.0f, 1.0f },
		};

		constexpr rg::FrameGraphClearValue SECOND_CLEAR =
		{
			.m_Value = { 0.0f, 0.0f, 1.0f, 1.0f },
		};

		rg::FrameGraph graph;
		rg::FrameGraphPool pool;
		rg::FrameGraphGPUPool gpuPool;
		rg::FrameGraphTexture first = {};
		rg::AddPass
		(
			graph,
			"ClearFirst",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				first = rg::CreateTransientTexture(builder, desc);
				rg::WriteColorAttachment(builder, first, { .m_HasClear = true, .m_ClearValue = FIRST_CLEAR });
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		rg::AddPass
		(
			graph,
			"ReadFirst",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::ReadbackTexture(builder, first);
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		const rg::FrameGraphTexture second = rg::ImportTexture(graph, desc, false, rg::PackTextureHandle(importedTarget));

		rg::AddPass
		(
			graph,
			"ClearSecond",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::WriteColorAttachment(builder, second, { .m_HasClear = true, .m_ClearValue = SECOND_CLEAR });
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		rg::AddPass
		(
			graph,
			"ReadSecond",
			[&](rg::FrameGraphPassBuilder& builder)
			{
				rg::ReadbackTexture(builder, second);
			},
			[](const rg::FrameGraphPassContext&)
			{
			}
		);

		Check(rg::CompileFrameGraph(graph, pool), "graph compiled");
		Check(rg::BeginFrame(device), "frame begun");
		const rg::FrameGraphExecuteResult result = rg::ExecuteFrameGraph(graph, pool, gpuPool, device, context);

		std::vector<std::vector<u8>> pixels;
		rg::QueueFrameGraphReadbacks(device, result, pixels);
		Check(rg::EndFrame(device, {}, nullptr) && result.m_Ok, "frame executed and submitted");
		constexpr size_t EXPECTED_BYTES = size_t{ TARGET_SIZE } * TARGET_SIZE * 4; // RGBA8
		const auto isFilledWith = [&](const std::vector<u8>& rgba, u8 red, u8 blue)
		{
			if (rgba.size() != EXPECTED_BYTES)
			{
				return false;
			}

			for (size_t i = 0; i < rgba.size(); i += 4)
			{
				if (rgba[i] != red || rgba[i + 1] != 0 || rgba[i + 2] != blue || rgba[i + 3] != 255)
				{
					return false;
				}
			}

			return true;
		};

		Check(result.m_ReadbackTextures.size() == 2 && pixels.size() == 2, "two readbacks reported");

		Check(pixels.size() == 2 && isFilledWith(pixels[0], 255, 0), "the first readback (pool texture) arrived, red");

		Check(pixels.size() == 2 && isFilledWith(pixels[1], 0, 255), "the second readback (imported texture) arrived, blue");

		Check(device.m_TextureReadbacks.empty(), "EndFrame emptied the texture readback queue");
		rg::DestroyGPUPool(gpuPool, device);
		rg::DestroyTexture(device, importedTarget);
	}

	void CheckRenderer(rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("RenderScene\n");
		constexpr u32 SIZE = 96;
		rg::ShaderBlobs blobs;
		rg::Renderer renderer;

		if (!rg::LoadShaderBlobs(shaderDirectory, rg::UsesSpirvShaders(device), blobs))
		{
			ReportMissingShaderBlobs();

			return;
		}

		if (!rg::CreateRenderer(renderer, device, SIZE, SIZE, blobs, { .m_Jobs = &jobSystem }))
		{
			Check(false, "renderer created");

			return;
		}

		rg::StressScene scene;
		rg::CreateStressScene(scene, { .m_InstanceCount = STRESS_INSTANCE_COUNT }, 1.0f);
		const rg::CullView cullView =
			rg::MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, rg::PassType::FORWARD);

		rg::ViewParameters view;
		view.m_ViewProjection = scene.m_ViewProjection;
		view.m_CameraPosition = scene.m_CameraPosition;
		rg::FrameStats stats;
		renderer.m_CullMode = rg::CullMode::CPU;
		const u64 itemsBefore = jobs::GetJobStats(jobSystem).m_ParallelForItemCount;
		Check
		(
			rg::RenderScene(renderer, scene.m_Meshes, scene.m_Materials, scene.m_Instances, cullView, view, stats, nullptr),
			"CPU path renders"
		);

		Check(renderer.m_LastPreparedPassCount == 1, "the draw stream was built in the Forward pass's prepare job");

		Check(stats.m_InstancesVisible != 0 && stats.m_DrawCalls != 0, "the prepare produced visible instances and draws");

		Check
		(
			jobs::GetJobStats(jobSystem).m_ParallelForItemCount - itemsBefore >= STRESS_INSTANCE_COUNT,
			"the cull went through the job system (one item per row)"
		);

		rg::DestroyStressScene(scene);
		rg::DestroyRenderer(renderer);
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

	rg::Device device;

	if (!rg::gputest::CreateTestDevice(device, options))
	{
		return EXIT_SKIPPED;
	}

	std::printf("Frame graph prepare jobs on %s\n", rg::GetBackendName(device));
	char shaderDirectory[512];
	rg::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
	{
		jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
		CheckExecutor(device, jobSystem);
		CheckEveryReadback(device, jobSystem);
		CheckRenderer(device, shaderDirectory, jobSystem);
	}
	rg::DestroyDevice(device);
	const int exitCode = rg::gputest::FinishTest(g_FailureCount);

	if (exitCode == 0 && g_HasSkippedSection)
	{
		std::printf("SKIP: at least one section did not run\n");

		return EXIT_SKIPPED;
	}

	return exitCode;
}
