// Source/Render/Tests/FrameGraphPrepareGPUTest.cpp
// CPU preparation through the real executor and the real renderer.
//
// Checked:
//   - Prepare jobs finish before the first command is recorded.
//   - A culled pass neither prepares nor records.
//   - Passes record in plan order on the device thread.
//   - RenderScene's CPU path builds its draw stream in the Forward pass's prepare job.
//     The check fails if that work runs before the graph.
//   - Every readback pass of a frame reaches the CPU, not only the last.
//
// Usage:
//   PrismLabRenderFramePrepareGPUTests [--backend direct3d12|sdlgpu-vulkan|vulkan]     exit 0 = pass, 1 = fail, 77 = skipped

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
		{
			.m_DebugName = "Target",
			.m_Width = TARGET_SIZE,
			.m_Height = TARGET_SIZE,
			.m_Format = rg::TextureFormat::RGBA8,
		};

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

	// Rewriting a texture after a copy must not change the pixels captured by that copy.
	void AddClearAndReadback(rg::FrameGraph& graph, rg::FrameGraphTexture texture, const rg::FrameGraphClearValue& clear)
	{
		rg::FrameGraphPassBuilder write = rg::BeginPass(graph, "ClearAgain");
		rg::WriteColorAttachment(write, texture, { .m_HasClear = true, .m_ClearValue = clear });
		rg::FrameGraphPassBuilder read = rg::BeginPass(graph, "ReadAgain");
		rg::ReadbackTexture(read, texture);
	}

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

		AddClearAndReadback(graph, first, SECOND_CLEAR);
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

		AddClearAndReadback(graph, second, FIRST_CLEAR);
		rg::FrameGraphPassBuilder finalClear = rg::BeginPass(graph, "FinalClear");
		rg::WriteColorAttachment(finalClear, second, { .m_HasClear = true, .m_ClearValue = SECOND_CLEAR });
		// Nothing in the graph reads this clear; EndFrame's own readback does, so the pass must not be culled.
		rg::MarkSideEffect(finalClear);
		Check(rg::CompileFrameGraph(graph, pool), "graph compiled");
		Check(rg::BeginFrame(device), "frame begun");
		const rg::FrameGraphExecuteResult result = rg::ExecuteFrameGraph(graph, pool, gpuPool, device, context);

		std::vector<std::vector<u8>> pixels;
		rg::QueueFrameGraphReadbacks(device, result, pixels);
		std::vector<u8> finalPixels;
		Check(rg::EndFrame(device, importedTarget, &finalPixels) && result.m_Ok, "frame executed and submitted");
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

		Check(result.m_ReadbackRequests.size() == 4 && pixels.size() == 4, "four distinct copies reported");

		Check(pixels.size() == 4 && isFilledWith(pixels[0], 255, 0), "pool texture was red at its first copy");

		Check(pixels.size() == 4 && isFilledWith(pixels[1], 0, 255), "pool texture was blue at its second copy");
		Check(pixels.size() == 4 && isFilledWith(pixels[2], 0, 255), "imported texture was blue at its first copy");
		Check(pixels.size() == 4 && isFilledWith(pixels[3], 255, 0), "imported texture was red at its second copy");
		Check(isFilledWith(finalPixels, 0, 255), "EndFrame's explicit readback still captures the final contents");

		Check(device.m_TextureReadbacks.empty(), "EndFrame emptied the texture readback queue");
		rg::DestroyGPUPool(gpuPool, device);
		rg::DestroyTexture(device, importedTarget);
	}

	void CheckAliasingSurvivesOptionalPasses(rg::Device& device)
	{
		if (device.m_Backend != rg::DeviceBackend::VULKAN || !rg::HasTier(device.m_Capabilities, rg::DEVICE_TIER_ALIASING))
		{
			return;
		}

		rg::FrameGraph graph;
		rg::FrameGraphPool pool;
		rg::FrameGraphGPUPool gpuPool;
		void* block = nullptr;
		rg::TextureHandle commonHandle;
		rg::TextureHandle optionalHandle;
		constexpr u32 TOGGLE_FRAME_COUNT = 4;
		constexpr u32 OPTIONAL_TARGET_SIZE = TARGET_SIZE / 2;
		const bool hasTransient = rg::HasTier(device.m_Capabilities, rg::DEVICE_TIER_TRANSIENT);
		const u32 frameCount = TOGGLE_FRAME_COUNT + (hasTransient ? 1u : 0u);

		for (u32 frame = 0; frame < frameCount; ++frame)
		{
			rg::ResetFrameGraph(graph);
			const bool isTransient = frame == TOGGLE_FRAME_COUNT;
			const bool hasOptional = frame % 2 == 0;
			rg::FrameGraphTextureDesc desc =
			{
				.m_DebugName = "Common",
				.m_Width = TARGET_SIZE,
				.m_Height = TARGET_SIZE,
				.m_Format = rg::TextureFormat::RGBA8,
			};

			rg::FrameGraphPassBuilder write = rg::BeginPass(graph, "Common");
			const rg::FrameGraphTexture common = rg::CreateTransientTexture(write, desc);
			rg::WriteColorAttachment(write, common, { .m_HasClear = true });
			rg::MarkSideEffect(write);
			rg::FrameGraphTexture optional;

			if (hasOptional)
			{
				desc.m_Width = OPTIONAL_TARGET_SIZE;
				rg::FrameGraphPassBuilder extra = rg::BeginPass(graph, "Optional");
				optional = rg::CreateTransientTexture(extra, desc);
				rg::WriteColorAttachment(extra, optional, { .m_HasClear = true });
				rg::FrameGraphPassBuilder read = rg::BeginPass(graph, "ReadOptional");
				rg::ReadbackTexture(read, optional);
			}

			if (!isTransient)
			{
				rg::FrameGraphPassBuilder read = rg::BeginPass(graph, "ReadCommon");
				rg::ReadbackTexture(read, common);
			}

			if (!rg::CompileFrameGraph(graph, pool) || !rg::BeginFrame(device))
			{
				Check(false, "optional-pass graph compiled and began");
				break;
			}

			const rg::FrameGraphExecuteResult result = rg::ExecuteFrameGraph(graph, pool, gpuPool, device, {});
			Check(rg::EndFrame(device, {}, nullptr) && result.m_Ok, "optional-pass frame finished");
			const size_t commonSlot = static_cast<size_t>(graph.m_Textures[common.m_Index].m_PoolSlot);

			if (frame == 0)
			{
				block = gpuPool.m_Block.m_Allocation;
				commonHandle = gpuPool.m_Textures[commonSlot];
				optionalHandle = gpuPool.m_Textures[static_cast<size_t>(graph.m_Textures[optional.m_Index].m_PoolSlot)];
				Check(block != nullptr, "alias block was allocated");
			}

			Check(gpuPool.m_Block.m_Allocation == block, "toggling a pass keeps the alias block");
			Check(isTransient || gpuPool.m_Textures[commonSlot] == commonHandle, "the common placed texture is reused");

			if (hasOptional && !isTransient)
			{
				const size_t slot = static_cast<size_t>(graph.m_Textures[optional.m_Index].m_PoolSlot);
				Check(gpuPool.m_Textures[slot] == optionalHandle, "the optional placed texture survives its inactive frame");
			}

			Check
			(
				!isTransient || gpuPool.m_IsTransient[commonSlot] != 0,
				"an active lazy attachment leaves cached alias placement"
			);
		}

		rg::DestroyGPUPool(gpuPool, device);
	}

	void CheckRenderer(rg::Device& device, const char* shaderDirectory, jobs::JobSystem& jobSystem)
	{
		std::printf("RenderScene\n");
		constexpr u32 SIZE = 96;
		rg::ShaderBlobs blobs;
		rg::Renderer renderer;

		if (!rg::LoadShaderBlobs(shaderDirectory, rg::UsesSPIRVShaders(device), blobs))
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
		CheckAliasingSurvivesOptionalPasses(device);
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
