// Source/Editor/EditorHostPerformance.cpp
// The Performance panel's samples and plots, and the frame time report.

#include <algorithm>
#include <cstdio>
#include <vector>

#include "SDL3/SDL.h"
#include "imgui.h"

#include "Core/Assert.h"
#include "Editor/EditorHostParts.h"
#include "Editor/RendererChoice.h"
#include "Jobs/JobSystem.h"
#include "Profile/Profile.h"
#include "Reflect/ProfileStats.h"

namespace
{
	float Percentile(std::vector<float> values, float fraction)
	{
		if (values.empty())
		{
			return 0.0f;
		}

		std::sort(values.begin(), values.end());
		const std::size_t index = static_cast<std::size_t>(fraction * static_cast<float>(values.size() - 1) + 0.5f);

		return values[index];
	}

	const char* CullingPathName(bool usesGpuCulling)
	{
		return usesGpuCulling ? "gpu" : "cpu";
	}

	// Where the frames run, for the Performance panel: adapter, backend, output size, UI scale, thermal state and memory.
	void FillPerformanceContext(
		const editor_host::HostRun& host,
		const editor_host::FrameLoop& loop,
		editor::PerformanceContext& context
	)
	{
		const editor::EditorGPU& editorGpu = host.m_Application->m_EditorGpu;
		const render::Capabilities& capabilities = editorGpu.m_Device.m_Capabilities;
		const char* rendererName = host.m_Window.m_IsNativeVulkan
			? editor::NATIVE_VULKAN_RENDERER_NAME
																  : SDL_GetRendererName(host.m_Window.m_Renderer);

		const bool hasGpuDriver = editorGpu.m_IsReady && capabilities.m_Driver[0] != '\0';
		std::snprintf
		(
			context.m_Backend,
			sizeof(context.m_Backend),
			hasGpuDriver ? "%s (%s)" : "%s",
			rendererName != nullptr ? rendererName : "none",
			capabilities.m_Driver
		);

		std::snprintf(context.m_Device, sizeof(context.m_Device), "%s", editorGpu.m_IsReady ? capabilities.m_DeviceName : "");
		editor_host::FormatCullingPaths(*host.m_Application, context.m_Culling, static_cast<u32>(sizeof(context.m_Culling)));

		int pixelWidth = 0;
		int pixelHeight = 0;

		if (host.m_Window.m_IsNativeVulkan)
		{
			MARK_UNUSED(SDL_GetWindowSizeInPixels(host.m_Window.m_Window, &pixelWidth, &pixelHeight));
		}
		else
		{
			MARK_UNUSED(SDL_GetRenderOutputSize(host.m_Window.m_Renderer, &pixelWidth, &pixelHeight));
		}

		context.m_PixelWidth = static_cast<u32>(std::max(pixelWidth, 0));
		context.m_PixelHeight = static_cast<u32>(std::max(pixelHeight, 0));
		context.m_UIScale = ui::UIScale();
		context.m_Thermal = loop.m_ThermalState;
		context.m_HasPersistentHeap = host.m_AllocationTracker != nullptr;

		if (host.m_AllocationTracker != nullptr)
		{
			const core::AllocationStats stats = core::GetAllocationStats(*host.m_AllocationTracker);
			context.m_PersistentHeapBytes = stats.m_LiveBytes;
			context.m_PersistentHeapPeakBytes = stats.m_PeakBytes;
		}

		const core::ScratchArenas* scratch = host.m_Engine->m_Memory != nullptr
			? host.m_Engine->m_Memory->m_Scratch
			: nullptr;

		context.m_HasScratchArena = scratch != nullptr && scratch->m_Arenas != nullptr;

		if (!context.m_HasScratchArena)
		{
			return;
		}

		// The reservation (m_Capacity) of every slot is read: it is written only when an arena is created or destroyed
		// (Arena.cpp), so a worker's allocations cannot race with it. The peak is written by every allocation, so only the
		// calling (main) thread's arenas are read for it: the workers write theirs while this runs.
		const u32 mainSlot = jobs::CurrentScratchSlot(*host.m_Jobs);
		context.m_ScratchPeakBytes = 0;
		context.m_ScratchReservedBytes = 0;

		for (u32 i = 0; i < scratch->m_SlotCount * core::SCRATCH_ARENAS_PER_THREAD; ++i)
		{
			context.m_ScratchReservedBytes += scratch->m_Arenas[i].m_Capacity;

			if (i / core::SCRATCH_ARENAS_PER_THREAD == mainSlot)
			{
				context.m_ScratchPeakBytes += scratch->m_Arenas[i].m_PeakUsedSize;
			}
		}
	}

	// Adds one picture's GPU time; a time of 0 (no timestamp queries) leaves the sample at NO_GPU_TIME.
	void AddGPUTime(editor::PerformanceSample& sample, f32 gpuMillis)
	{
		if (gpuMillis > 0.0f)
		{
			sample.m_GpuMs = std::max(sample.m_GpuMs, 0.0f) + gpuMillis;
		}
	}

	// Adds one renderer picture's submission counts and GPU time to the frame's sample.
	void AddRendererStats(editor::PerformanceSample& sample, const render::FrameStats& stats)
	{
		sample.m_DrawCount += stats.m_DrawCalls;
		sample.m_TriangleCount += stats.m_TrianglesSubmitted;
		sample.m_UploadBytes += stats.m_BytesUploaded;
		AddGPUTime(sample, stats.m_GpuTimestampMs);
	}
} // namespace

namespace editor_host
{
	// Statistics tagged `plot` become profile plot series (Reflect/ProfileStats.h): one call per statistics struct.
	void PlotFrameStats(FrameLoop& loop, editor::Workspace& workspace)
	{
		CORE_ASSERT_MESSAGE(loop.m_PlotNames != nullptr, "the plot names are set up with the frame loop");

		if (loop.m_FrameStatsType != nullptr)
		{
			reflect::PlotStats(*loop.m_PlotNames, *loop.m_FrameStatsType, &workspace.m_StressPanel.m_Stats);
		}

		if (loop.m_CanvasStatsType != nullptr)
		{
			reflect::PlotStats(*loop.m_PlotNames, *loop.m_CanvasStatsType, &workspace.m_Canvas.m_Stats);
		}
	}

	// The culling for the Performance panel and a --cull run: the editor's policy, then the path each renderer took in its last
	// frame ("-" = no frame yet), e.g. "auto (gpu from 30000 rows); stress gpu, preview cpu".
	void FormatCullingPaths(const EditorApplication& application, char* text, u32 capacity)
	{
		char policy[48];
		editor::FormatEditorCulling(application.m_EditorGpu, policy, static_cast<u32>(sizeof policy));
		const editor::StressGPU& stress = application.m_StressGPU;
		const render::EditorPreview& preview = application.m_EditorPreview;
		const bool stressUsesGpu = stress.m_Renderer.m_DidLastFrameUseGpuCulling;
		const bool previewUsesGpu = preview.m_Preview.m_Renderer.m_DidLastFrameUseGpuCulling;
		const char* const stressPath = stress.m_PictureCount == 0 ? "-" : CullingPathName(stressUsesGpu);
		const char* const previewPath = preview.m_RenderCount == 0 ? "-" : CullingPathName(previewUsesGpu);
		std::snprintf(text, capacity, "%s; stress %s, preview %s", policy, stressPath, previewPath);
	}

	// The frame's measurements for the Performance panel and HUD: call after the UI is rendered, with its CPU time.
	void PushPerformanceFrame(HostRun& host, FrameLoop& loop, f32 cpuMillis)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		const editor::StressGPU& stress = host.m_Application->m_StressGPU;
		editor::PerformanceSample sample;
		sample.m_FrameMs = loop.m_FrameIntervalMillis;
		sample.m_CpuMs = cpuMillis;
		sample.m_CanvasMs = workspace.m_Canvas.m_Stats.m_CpuMilliseconds;

		if (const ImDrawData* drawData = ImGui::GetDrawData(); drawData != nullptr && drawData->Valid)
		{
			for (const ImDrawList* list : drawData->CmdLists)
			{
				sample.m_DrawCount += static_cast<u32>(list->CmdBuffer.Size);
			}

			sample.m_TriangleCount = static_cast<u64>(drawData->TotalIdxCount) / 3;
			sample.m_UploadBytes = static_cast<u64>(drawData->TotalVtxCount) * sizeof(ImDrawVert) +
				static_cast<u64>(drawData->TotalIdxCount) * sizeof(ImDrawIdx);
		}

		// Each GPU picture's numbers count only on the frame that drew it; the GPU time adds up the pictures drawn
		// this frame.
		if (stress.m_PictureCount != loop.m_SeenStressPictureCount)
		{
			loop.m_SeenStressPictureCount = stress.m_PictureCount;
			AddRendererStats(sample, stress.m_Stats);
		}

		const render::MaterialPreview& preview = host.m_Application->m_EditorPreview.m_Preview;
		const u32 previewRenderCount = host.m_Application->m_EditorPreview.m_RenderCount;

		if (previewRenderCount != loop.m_SeenPreviewRenderCount)
		{
			loop.m_SeenPreviewRenderCount = previewRenderCount;
			AddRendererStats(sample, preview.m_Stats);
		}

		const editor::ModelViewerGPU& modelViewer = host.m_Application->m_ModelViewerGpu;

		if (modelViewer.m_RenderCount != loop.m_SeenModelViewerRenderCount)
		{
			loop.m_SeenModelViewerRenderCount = modelViewer.m_RenderCount;
			// The post passes (bloom levels, composite) are fullscreen draws that m_DrawCalls leaves out.
			const render::ViewerFrameCost& cost = modelViewer.m_Viewer.m_FrameCost;
			sample.m_DrawCount += cost.m_DrawCalls + cost.m_PostPasses;
			sample.m_TriangleCount += cost.m_TrianglesSubmitted;
			sample.m_UploadBytes += cost.m_BytesUploaded;
			AddGPUTime(sample, modelViewer.m_GpuMilliseconds);
		}

		FillPerformanceContext(host, loop, workspace.m_PerformancePanel.m_Context);
		editor::PushPerformanceSample(workspace.m_PerformancePanel, sample);
	}

	// What the run prints about its frame times (--timing).
	void ReportTiming(const HostRun& host, const FrameLoop& loop)
	{
		if (!host.m_Options.m_ShouldReportTiming)
		{
			return;
		}

		const editor::Workspace& workspace = host.m_Application->m_Workspace;
		std::printf
		(
			"timing scene=%s zoom=%.2f frames=%zu visible_nodes=%u\n",
			host.m_Options.m_Workspace.m_Scene,
			static_cast<double>(workspace.m_Canvas.m_View.m_Zoom),
			loop.m_CanvasMillis.size(),
			loop.m_VisibleNodeCount
		);

		std::printf
		(
			"  canvas cpu ms: median %.3f  p95 %.3f  max %.3f\n",
			static_cast<double>(Percentile(loop.m_CanvasMillis, 0.5f)),
			static_cast<double>(Percentile(loop.m_CanvasMillis, 0.95f)),
			static_cast<double>(Percentile(loop.m_CanvasMillis, 1.0f))
		);

		std::printf
		(
			"  whole ImGui frame cpu ms (no SDL render): median %.3f  p95 %.3f\n",
			static_cast<double>(Percentile(loop.m_FrameMillis, 0.5f)),
			static_cast<double>(Percentile(loop.m_FrameMillis, 0.95f))
		);

		std::printf
		(
			"  draw commands (last frame): whole ImGui %u  canvas %u\n",
			loop.m_UiDrawCommandCount,
			loop.m_CanvasDrawCommandCount
		);

		const editor::VulkanCanvasRenderer& canvas = host.m_Application->m_VulkanUi.m_Canvas;

		if (host.m_Window.m_IsNativeVulkan && canvas.m_IsReady)
		{
			const ui::CanvasGPUScene& scene = workspace.m_Canvas.m_GpuScene;
			std::printf
			(
				"  GPU canvas pass (last frame): %u vkCmdDraw, %zu callback commands, table upload %llu bytes "
				"(%zu nodes, %zu pins, %zu wires)\n",
				canvas.m_LastDrawCalls,
				scene.m_Commands.size(),
				static_cast<unsigned long long>(canvas.m_LastUploadBytes),
				scene.m_Nodes.m_Records.size(),
				scene.m_Pins.m_Records.size(),
				scene.m_Wires.m_Records.size()
			);
		}
	}
} // namespace editor_host
