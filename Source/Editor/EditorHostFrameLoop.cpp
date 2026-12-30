// Source/Editor/EditorHostFrameLoop.cpp
// The frame loop of the editor host: its set-up, one frame from input to present, the thermal level of detail and
// the idle rest.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

#include "SDL3/SDL.h"
#include "imgui.h"

#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "imgui_internal.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Editor/DocumentRecovery.h"
#include "Editor/EditorHostParts.h"
#include "Editor/RendererChoice.h"
#include "Editor/VulkanDeviceLoss.h"
#include "Profile/Profile.h"
#include "Render/RenderSystems.h"

namespace
{
	constexpr int SMOKE_FRAME_COUNT = 3;
	constexpr const char* CPU_CANVAS_ENVIRONMENT = "PRISMLAB_CPU_CANVAS";
	constexpr float FPS_SMOOTHING_WEIGHT = 0.1f; // Weight of the latest frame in the FPS estimate.
	constexpr u64 THERMAL_POLL_INTERVAL_MICROS = 1000000; // Thermal.h: poll about once per second
	// Thermal.h SmoothThermalScale: a thermal step changes the levels of detail over about this long, not in one frame
	constexpr f32 THERMAL_LOD_TIME_CONSTANT_SECONDS = 1.5f;
	constexpr f32 MICROSECONDS_TO_SECONDS = 1e-6f;
	// font bakes and the dock layout make the first frames slow
	constexpr int TIMING_WARMUP_FRAMES = 4;
	// The self-test's frame time. ImGui tells a double click from two clicks by time, and the test's clicks count frames.
	constexpr float SELF_TEST_SECONDS_PER_FRAME = 1.0f / 60.0f;

	// Where the model viewer keeps its compressed textures.
	void SetTextureCacheFolder(editor::ModelViewerGPU& modelViewerGpu)
	{
		if (char* preferencesFolder = SDL_GetPrefPath("PrismLab", "PrismLab"))
		{
			modelViewerGpu.m_TextureCacheDirectory = std::string(preferencesFolder) + "texture-cache";
			SDL_free(preferencesFolder);
			// Without the folder every cache write fails and the next load compresses again: not an error.
			MARK_UNUSED(SDL_CreateDirectory(modelViewerGpu.m_TextureCacheDirectory.c_str()));
		}
	}

	// The frame count at which a headless run stops (0 for a run that ends on its own).
	int PickTargetFrameCount(const editor_host::HostArguments& options)
	{
		int targetFrameCount = options.m_IsSmokeRun ? SMOKE_FRAME_COUNT : 0;

		if (options.m_ScreenshotPath)
		{
			targetFrameCount = options.m_ScreenshotAfterFrames;
		}

		// A shorter screenshot run would end before these are applied, and pass over a file or a panel that is missing.
		if (options.m_ScreenshotPath)
		{
			targetFrameCount = std::max(targetFrameCount, static_cast<int>(editor::StartupFrameCount(options.m_Workspace)));
		}

		return targetFrameCount;
	}

	// The idle redraw gate is on only in an interactive window with the frame limiter: never in a headless, scripted
	// (demo, tour,
	// self test) or frame-counted run (smoke, screenshot, timing report, benchmark), which must draw every frame.
	void ConfigureIdleRedraw(const editor_host::HostRun& host, editor_host::FrameLoop& loop)
	{
		const editor_host::HostArguments& options = host.m_Options;
		loop.m_DefaultIdleAfterFrames = loop.m_FrameLimiterConfig.m_IdleAfterFrames;
		loop.m_IsIdleRedrawAllowed = loop.m_FrameLimiterConfig.m_IsEnabled &&
			platform::IsIdleRedrawAllowed
			(
				{
					.m_IsHeadless = host.m_IsHeadless,
					.m_IsScripted = options.m_DemoName[0] != '\0' ||
						options.m_IsSelfTest ||
						options.m_Workspace.m_TourPath[0] != '\0' ||
						options.m_TourFramePrefix != nullptr ||
						options.m_SelfTestFramePrefix != nullptr,
					.m_CountsFrames = options.m_IsSmokeRun ||
						options.m_ScreenshotPath != nullptr ||
						options.m_ShouldReportTiming ||
						options.m_ZoneSummaryPath != nullptr,
					.m_IsBenchmark = options.m_ShouldDisableFrameLimit,
				}
			);

		loop.m_IdleRedrawConfig.m_IsEnabled = loop.m_IsIdleRedrawAllowed;
	}

	// The start of a frame: touch timers, frame timing and the self test's or the demo's step before the frame.
	editor_host::FrameInfo BeginFrame(editor_host::HostRun& host, editor_host::FrameLoop& loop)
	{
		const editor_host::HostArguments& options = host.m_Options;
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		editor_host::ApplyLongPress(editor::UpdateTouchTime(loop.m_Touch, SDL_GetTicks()), ImGui::GetIO(), workspace);

		editor_host::FrameInfo frame;
		frame.m_StartMicros = profile::CurrentTimeMicroseconds();
		frame.m_StartGpuWaitMilliseconds = host.m_Application->m_EditorGpu.m_Device.m_GpuWaitMilliseconds;
		const u64 intervalMicros = loop.m_PreviousMicros != 0 ? frame.m_StartMicros - loop.m_PreviousMicros : 0;
		const f32 deltaSeconds = static_cast<f32>(intervalMicros) * 1.0e-6f;
		loop.m_PreviousMicros = frame.m_StartMicros;

		loop.m_FrameIntervalMillis = deltaSeconds * 1000.0f;

		if (deltaSeconds > 0.0f)
		{
			loop.m_SmoothedFramesPerSecond += (1.0f / deltaSeconds - loop.m_SmoothedFramesPerSecond) * FPS_SMOOTHING_WEIGHT;
		}

		frame.m_SelfTest =
			options.m_SelfTestFramePrefix
				? editor::GetSelfTestFrameInfo(loop.m_SelfTest)
				: editor::SelfTestFrameInfo{};

		frame.m_FailedCountBefore = loop.m_SelfTest.m_FailedCount;
		frame.m_IsHoverFrame = loop.m_SelfTestHoverFrames > 0;

		if (options.m_IsSelfTest && !frame.m_IsHoverFrame)
		{
			editor::SelfTestBeforeFrame(loop.m_SelfTest, workspace);
		}
		else if (options.m_DemoName[0] != '\0')
		{
			editor::DemoBeforeFrame(options.m_DemoName, loop.m_FrameCount, workspace);
		}

		return frame;
	}

	// Starts the backends' frames and ImGui's own; a tour recording takes its next step and the tour's pointer plays in
	// between.
	void StartImGuiFrame(editor_host::HostRun& host, editor_host::FrameLoop& loop)
	{
		const editor_host::HostArguments& options = host.m_Options;
		editor::Workspace& workspace = host.m_Application->m_Workspace;

		if (host.m_Window.m_IsNativeVulkan)
		{
			editor::NewVulkanUIFrame(host.m_Application->m_VulkanUi);
			// The node canvases draw their grid, cards, sockets and links through the GPU-driven pass;
			// PRISMLAB_CPU_CANVAS=1 keeps the
			// CPU tessellation (to compare the two).
			const ui::CanvasGPUHost gpuOptions =
				loop.m_IsCpuCanvas ? ui::CanvasGPUHost{} : editor::GetVulkanCanvasOptions(host.m_Application->m_VulkanUi);
			workspace.m_CanvasOptions.m_Gpu = gpuOptions;
			workspace.m_FrameGraphPanel.m_Options.m_Gpu = gpuOptions;
		}
		else
		{
			ImGui_ImplSDLRenderer3_NewFrame();
		}

		ImGui_ImplSDL3_NewFrame();

		if (options.m_IsSelfTest || options.m_TourFramePrefix)
		{
			// after the backend has written the measured time
			ImGui::GetIO().DeltaTime = SELF_TEST_SECONDS_PER_FRAME;
		}

		editor_host::AdvanceTourRecording(host, loop);
		// After the backend, which may have queued the real mouse: while the tour's pointer acts, its events must come last.
		editor::TourPointerBeforeFrame(workspace, ImGui::GetIO());
		ImGui::NewFrame();
	}

	// What the first window of the frame needs: the wheel totals, the system bars, the self test's caption bar.
	void PrepareFrameWindows(editor_host::HostRun& host, editor_host::FrameLoop& loop)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		const editor::WheelFrameTotals wheelTotals = editor::ReadWheelFrame(loop.m_WheelInput);

		for (ui::CanvasState* canvas : { &workspace.m_Canvas, &workspace.m_FrameGraphPanel.m_Canvas })
		{
			canvas->m_HasWheelFrameTotals = true;
			canvas->m_WheelPan = { .x = wheelTotals.m_PanX, .y = wheelTotals.m_PanY };
			canvas->m_WheelZoom = wheelTotals.m_Zoom;
		}
#ifdef __ANDROID__
		editor_host::ReserveSystemBars(host.m_Window.m_Window);

		if (editor_host::ShouldShowKeyboardAgain(ImGui::GetIO(), SDL_ScreenKeyboardShown(host.m_Window.m_Window)))
		{
			SDL_StartTextInput(host.m_Window.m_Window);
		}
#endif
		if (host.m_Options.m_SelfTestFramePrefix)
		{
			ImGui::BeginViewportSideBar
			(
				"##SelfTestCaption",
				ImGui::GetMainViewport(),
				ImGuiDir_Up,
				editor_host::SELF_TEST_CAPTION_HEIGHT,
				ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings
			);

			ImGui::End();
		}
	}

	// Renders ImGui's draw data into the window's renderer; returns the CPU time of the frame so far, the UI's
	// draw recording included. The waits for the GPU and the display are not in it, nor is the present.
	f32 RenderImGuiFrame(editor_host::HostRun& host, editor_host::FrameLoop& loop, const editor_host::FrameInfo& frame)
	{
		ImGui::Render();
		const ImVec4 clearColor = ImGui::GetStyle().Colors[ImGuiCol_DockingEmptyBg];
		// The pictures of the panels are drawn and waited for before this. A device made anew during the frame starts at 0.
		const double gpuWaitMilliseconds = host.m_Application->m_EditorGpu.m_Device.m_GpuWaitMilliseconds;
		f32 waitMilliseconds = static_cast<f32>(std::max(gpuWaitMilliseconds - frame.m_StartGpuWaitMilliseconds, 0.0));

		if (host.m_Window.m_IsNativeVulkan)
		{
			const float rgba[4] = { clearColor.x, clearColor.y, clearColor.z, 1.0f };
			loop.m_IsFrameSkipped = !editor::RenderVulkanUIFrame(host.m_Application->m_VulkanUi, rgba);
			waitMilliseconds += host.m_Application->m_VulkanUi.m_WaitMilliseconds;
			editor_host::InjectDeviceLossIfOrdered(host, loop);
		}
		else
		{
			SDL_Renderer* renderer = host.m_Window.m_Renderer;
			SDL_SetRenderDrawColorFloat(renderer, clearColor.x, clearColor.y, clearColor.z, 1.0f);
			SDL_RenderClear(renderer);
			ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
			editor_host::InjectDeviceLossIfOrdered(host, loop);
		}

		const f32 frameMilliseconds = static_cast<f32>(profile::CurrentTimeMicroseconds() - frame.m_StartMicros) * 0.001f;

		return editor::CPUWorkMilliseconds(frameMilliseconds, waitMilliseconds);
	}

	// Log view changes (touch pan and pinch included) so a headless device run can prove them from logcat.
	void LogCanvasViewChange(editor_host::FrameLoop& loop, const editor::Workspace& workspace)
	{
		const ui::View& view = workspace.m_Canvas.m_View;

		const f32 zoomChange = std::fabs(view.m_Zoom - loop.m_LoggedView.m_Zoom);
		const f32 panChangeX = std::fabs(view.m_Pan.x - loop.m_LoggedView.m_Pan.x);
		const f32 panChangeY = std::fabs(view.m_Pan.y - loop.m_LoggedView.m_Pan.y);

		if (zoomChange > 0.005f || panChangeX > 1.0f || panChangeY > 1.0f)
		{
			CORE_LOG_INFO
			(
				"canvas view: zoom %.3f pan %.1f %.1f",
				static_cast<double>(view.m_Zoom),
				static_cast<double>(view.m_Pan.x),
				static_cast<double>(view.m_Pan.y)
			);

			loop.m_LoggedView = view;
		}
	}

	// Hot device (SEVERE or CRITICAL level, or low headroom): coarser levels of detail on every LOD path (the stress
	// renderer's GPU and CPU culling, and the model viewer), eased in over a second or two.
	void ApplyThermalLOD(editor_host::HostRun& host, editor_host::FrameLoop& loop, u64 nowMicros)
	{
		const f32 elapsedSeconds = loop.m_LastThermalLodMicros == 0
			? 0.0f
			: static_cast<f32>(nowMicros - loop.m_LastThermalLodMicros) * MICROSECONDS_TO_SECONDS;
		loop.m_LastThermalLodMicros = nowMicros;
		loop.m_ThermalLodErrorScale = platform::SmoothThermalScale
		(
			loop.m_ThermalLodErrorScale,
			platform::GetLODErrorScale(loop.m_ThermalState, loop.m_FrameLimiterConfig.m_ThermalPolicy),
			elapsedSeconds,
			THERMAL_LOD_TIME_CONSTANT_SECONDS
		);

		editor_host::EditorApplication& application = *host.m_Application;
		application.m_StressGPU.m_Renderer.m_GpuCuller.m_LodMaxErrorPixels =
			render::LOD_MAX_ERROR_PIXELS * loop.m_ThermalLodErrorScale;

		application.m_StressGPU.m_Renderer.m_CpuLodMaxErrorPixels = render::LOD_MAX_ERROR_PIXELS * loop.m_ThermalLodErrorScale;

		application.m_ModelViewerGpu.m_Viewer.m_LodMaxErrorPixels = render::LOD_MAX_ERROR_PIXELS * loop.m_ThermalLodErrorScale;
	}

	// Tells the idle redraw gate whether this frame had input or something that moves by itself: turntables and a
	// running stress scene keep every frame.
	void NoteIdleFrame(const editor_host::HostRun& host, editor_host::FrameLoop& loop, bool hasInputEvent)
	{
		platform::IdleRedrawFrame idleFrame;
		idleFrame.m_HasInputEvent = hasInputEvent;
		idleFrame.m_IsAnimating = editor::IsWorkspaceAnimating(host.m_Application->m_Workspace);
		platform::NoteIdleRedrawFrame(loop.m_IdleRedrawState, idleFrame);
	}

	// Presents the frame, then rests to the target rate when the frame limiter is on.
	void PresentFrame(editor_host::HostRun& host, editor_host::FrameLoop& loop, bool hasInputEvent)
	{
		if (host.m_Window.m_IsNativeVulkan)
		{
			// A loss a panel's frame or the UI submit saw earlier in this frame: rebuild now, before the present touches the
			// lost device; the frame is dropped.
			const bool isLostBeforePresent = editor_host::IsNativeVulkanLost(host);

			if (!isLostBeforePresent)
			{
				editor::PresentVulkanUIFrame(host.m_Application->m_VulkanUi);
			}

			// A loss seen by the acquire, the submit, the present or a panel's frame: rebuild the GPU side now, between frames.
			// A minimized window has no surface to rebuild on: the work is saved and RunFrameLoop rests until it is back.
			const bool isWaiting = editor_host::IsWaitingToRecover(host);
			const bool isLost = editor_host::IsNativeVulkanLost(host);
			const bool isRecoveryDue = isLost && !isWaiting;
			bool isRecovered = false;

			if (isWaiting)
			{
				editor::WriteRecoveryFilesNow(host.m_Application->m_Workspace);
			}

			if (isRecoveryDue)
			{
				// recovery calls into a driver that just failed and may crash or hang: the unsaved changes are written first,
				// also with autosave off, because a run that ends here asks nothing
				editor::WriteRecoveryFilesNow(host.m_Application->m_Workspace);
				isRecovered = editor_host::RecoverNativeVulkan(host, loop);
			}

			if (isRecoveryDue && !isRecovered)
			{
				loop.m_IsRunning = false; // the error is logged; FinishRun reports the lost device
			}
		}
		else
		{
			SDL_RenderPresent(host.m_Window.m_Renderer);
		}

		PROFILE_FRAME();

		if (!loop.m_FrameLimiterConfig.m_IsEnabled)
		{
			return;
		}

		const u64 nowMicros = profile::CurrentTimeMicroseconds();

		if (nowMicros - loop.m_LastThermalPollMicros >= THERMAL_POLL_INTERVAL_MICROS)
		{
			loop.m_LastThermalPollMicros = nowMicros;
			// keeps the last state when unsupported
			MARK_UNUSED(platform::PollThermalState(*host.m_Platform, loop.m_ThermalState));
		}

		ApplyThermalLOD(host, loop, nowMicros);
		NoteIdleFrame(host, loop, hasInputEvent);
		// An event ends the idle rest; the 30 frames before it returns also cover animations that follow an event.
		const bool hasChanged = editor::HasVisibleChange(host.m_Application->m_Workspace, hasInputEvent);
		MARK_UNUSED(platform::EndFrame
		(
			loop.m_FrameLimiterConfig,
			loop.m_FrameLimiterState,
			loop.m_FrameClock,
			loop.m_ThermalState,
			hasChanged
		));
	}

	// The last tour step has stood its frames (AdvanceTourRecording counts them).
	bool IsTourRecorded(const editor::Workspace& workspace, const editor_host::FrameLoop& loop)
	{
		if (workspace.m_Tour.m_Status != editor::TourStatus::FINISHED)
		{
			return false;
		}

		const bool isPointerIdle = editor::IsTourPointerIdle(workspace.m_TourPointer, workspace.m_Tour);

		return isPointerIdle && loop.m_TourFramesSinceStep + 1 >= editor_host::TOUR_STEP_FRAME_INTERVAL;
	}

	// Whether the run is over: a tour recorded, a quit asked for, the target frame count reached, or the self test done.
	bool IsRunFinished(const editor_host::HostRun& host, const editor_host::FrameLoop& loop)
	{
		const editor_host::HostArguments& options = host.m_Options;
		const editor::Workspace& workspace = host.m_Application->m_Workspace;

		const bool hasStartupFailure = !workspace.m_StartupFailure.empty();
		const bool isTourRecorded = IsTourRecorded(workspace, loop);

		return (options.m_TourFramePrefix &&
			(loop.m_HasScreenshotFailed || hasStartupFailure || isTourRecorded)) ||
			workspace.m_IsQuitRequested ||
			(loop.m_TargetFrameCount > 0 && loop.m_FrameCount >= loop.m_TargetFrameCount) ||
			(options.m_IsSelfTest &&
				(loop.m_SelfTest.m_IsDone ||
					(options.m_SelfTestFramePrefix && loop.m_HasScreenshotFailed))
			);
	}

	// Whether a run that ends now was asked for a picture or a recorded tour and has not got that far: Ctrl+C, or a job that
	// was cancelled.
	bool IsPictureMissing(const editor_host::HostRun& host, const editor_host::FrameLoop& loop)
	{
		const editor_host::HostArguments& options = host.m_Options;
		const bool isScreenshotMissing = options.m_ScreenshotPath != nullptr && loop.m_FrameCount < loop.m_TargetFrameCount;
		const bool isTourRecorded = IsTourRecorded(host.m_Application->m_Workspace, loop);

		return isScreenshotMissing || (options.m_TourFramePrefix != nullptr && !isTourRecorded);
	}

	// How many draw commands the ImGui frame just rendered holds, over all its lists.
	u32 CountUIDrawCommands()
	{
		const ImDrawData* drawData = ImGui::GetDrawData();

		if (drawData == nullptr || !drawData->Valid)
		{
			return 0;
		}

		u32 commandCount = 0;

		for (const ImDrawList* list : drawData->CmdLists)
		{
			commandCount += static_cast<u32>(list->CmdBuffer.Size);
		}

		return commandCount;
	}

	// View > Toggle system console.
	void ApplySystemConsoleRequest(editor_host::HostRun& host)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;

		if (!workspace.m_IsSystemConsoleToggleRequested)
		{
			return;
		}

		workspace.m_IsSystemConsoleToggleRequested = false;
		platform::SystemConsole& console = workspace.m_SystemConsole;

		if (console.m_IsShown)
		{
			MARK_UNUSED(platform::HideSystemConsole(console));
		}
		else if (platform::ShowSystemConsole(console))
		{
			editor_host::GuardSystemConsole(*host.m_LifecycleWatch);
		}
	}

	// One frame: input-driven setup, the workspace, the panels' pictures, the self test, rendering, captures, present.
	void RunFrame(editor_host::HostRun& host, editor_host::FrameLoop& loop, bool hasInputEvent)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		editor_host::FileDialogResult& fileDialog = *loop.m_FileDialogOwner;
		editor_host::FrameInfo frame = BeginFrame(host, loop);
		editor_host::ApplyPreferences(host, loop, hasInputEvent);
		StartImGuiFrame(host, loop);
		PrepareFrameWindows(host, loop);
		editor::DrawWorkspace(workspace, loop.m_SmoothedFramesPerSecond);
		ApplySystemConsoleRequest(host);
		editor_host::PlotFrameStats(loop, workspace);
		editor_host::StartFileDialog(host, fileDialog);
		editor_host::HandleFileDialogAnswer(workspace, fileDialog);

		if (!host.m_Options.m_IsSmokeRun)
		{
			editor_host::UpdatePanelPictures(host, loop);
		}

		editor_host::FinishSelfTestFrame(host, loop, frame);
		editor_host::SequenceFramePlan sequencePlan = editor_host::PlanSequenceFrame(host, loop, frame);
		editor_host::RequestSequenceFrame(host, loop, sequencePlan);
		const f32 cpuMillis = RenderImGuiFrame(host, loop, frame);
		editor_host::PushPerformanceFrame(host, loop, cpuMillis);
		++loop.m_FrameCount;
		loop.m_SkippedFrameCount += loop.m_IsFrameSkipped ? 1 : 0;

		LogCanvasViewChange(loop, workspace);

		// Collected for the report only: without it a long session would grow two samples a frame.
		if (host.m_Options.m_ShouldReportTiming && loop.m_FrameCount > TIMING_WARMUP_FRAMES)
		{
			loop.m_CanvasMillis.push_back(workspace.m_Canvas.m_Stats.m_CpuMilliseconds);
			loop.m_FrameMillis.push_back(cpuMillis);
			loop.m_VisibleNodeCount = workspace.m_Canvas.m_Stats.m_VisibleNodeCount;
			loop.m_CanvasDrawCommandCount = workspace.m_Canvas.m_Stats.m_DrawCommandCount;
			loop.m_UiDrawCommandCount = CountUIDrawCommands();
		}

		editor_host::SaveTargetScreenshot(host, loop);
		editor_host::SaveSequenceFrames(host, loop, sequencePlan);
		PresentFrame(host, loop, hasInputEvent);

		if (loop.m_FrameCount == SMOKE_FRAME_COUNT)
		{
			CORE_LOG_INFO
			(
				"rendered %d frames: video driver %s, renderer %s",
				loop.m_FrameCount,
				SDL_GetCurrentVideoDriver(),
				host.m_Window.m_IsNativeVulkan
					? editor::NATIVE_VULKAN_RENDERER_NAME
					: SDL_GetRendererName(host.m_Window.m_Renderer)
			);
		}

		if (IsRunFinished(host, loop))
		{
			loop.m_IsRunning = false;
			loop.m_IsCutShort = IsPictureMissing(host, loop);
		}
	}
} // namespace

namespace editor_host
{
	// The active rate is the display's own (120 Hz panels run at 120 FPS); 60 when the display reports nothing. Called
	// at start and when the window moves to another display or its display changes mode.
	void RefreshFrameLimiterTarget(const HostRun& host, FrameLoop& loop)
	{
		if (host.m_Window.m_Window == nullptr)
		{
			return;
		}

		const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(host.m_Window.m_Window));

		loop.m_FrameLimiterConfig.m_TargetFramesPerSecond =
			platform::GetTargetFramesPerSecondForRefreshRate(mode ? mode->refresh_rate : 0.0f);
	}

	// Sets the frame loop up as it is when the first frame starts: frame target, background loads, frame limiter, GPU.
	bool InitializeFrameLoop(HostRun& host, FrameLoop& loop, reflect::PlotNames& plotNames)
	{
		CORE_ASSERT_MESSAGE
		(
			host.m_Application != nullptr &&
			host.m_Jobs != nullptr &&
			(host.m_Window.m_Renderer != nullptr || host.m_Window.m_IsNativeVulkan),
			"application, job system and renderer (or native Vulkan mode) exist before the frame loop"
		);

		const editor_host::HostArguments& options = host.m_Options;
		EditorApplication& application = *host.m_Application;
		loop.m_PlotNames = &plotNames;
		loop.m_IsCpuCanvas = SDL_getenv(CPU_CANVAS_ENVIRONMENT) != nullptr;
		loop.m_FrameStatsType = reflect::FindType(host.m_Registry, "render::FrameStats");
		loop.m_CanvasStatsType = reflect::FindType(host.m_Registry, "ui::CanvasStats");
		loop.m_TargetFrameCount = PickTargetFrameCount(options);
		// Model files load on background jobs only in an interactive run with workers: captures, demos and tours keep the
		// load inside the frame, so a given frame always shows the same thing.
		const bool hasJobWorkers =
			options.m_WorkerThreadCount != 0 && (options.m_WorkerThreadCount > 0 || host.m_DefaultWorkerCount > 0);

		// The job policy can switch the background queue off; a load submitted to it would then never start.
		const bool hasBackgroundQueue = hasJobWorkers && host.m_Jobs->m_BackgroundLane != nullptr;
		const bool isLoadingInBackground = !host.m_IsHeadless &&
			hasBackgroundQueue &&
			options.m_DemoName[0] == '\0' &&
			options.m_Workspace.m_TourPath[0] == '\0';
		loop.m_LoadJobs = isLoadingInBackground ? host.m_Jobs : nullptr;
		SetTextureCacheFolder(application.m_ModelViewerGpu);
		// Frame limiter (Platform/FrameLimiter.h): rests after each frame to the target rate to save battery and heat.
		// Off for headless runs (they must finish fast), scripted demos and --no-frame-limit (benchmarks).
		loop.m_FrameLimiterConfig.m_IsEnabled =
			!host.m_IsHeadless && !options.m_ShouldDisableFrameLimit && options.m_DemoName[0] == '\0';

		RefreshFrameLimiterTarget(host, loop);

		platform::CreateFrameLimiter(loop.m_FrameLimiterState);
		loop.m_FrameClock = platform::GetSystemFrameClock(loop.m_FrameLimiterState);
		ConfigureIdleRedraw(host, loop);
		editor::EditorGPU& editorGpu = application.m_EditorGpu;
		editorGpu.m_Context = { .m_Jobs = host.m_Jobs, .m_Allocator = host.m_Allocator };
		editorGpu.m_CullRequest = options.m_CullRequest;

		if (host.m_Window.m_IsNativeVulkan)
		{
			const bool isNativeVulkanStarted = StartNativeVulkan(host, application, editorGpu);

			if (!isNativeVulkanStarted)
			{
				return false;
			}
		}
		else
		{
			// "gpu" renderer: the panels' pictures need no readback
			editor::AttachEditorGPURenderer(editorGpu, host.m_Window.m_Renderer);
		}

		loop.m_LoggedView = application.m_Workspace.m_Canvas.m_View;
		ApplyClipboardMode(host, loop);
#ifdef _WIN32
		loop.m_WheelMarkerEvent = editor::InstallWindowsTouchpadHook(loop.m_WheelHold);
#endif
		return true;
	}

	void RunFrameLoop(HostRun& host, FrameLoop& loop)
	{
		editor_host::LifecycleWatch lifecycleWatch;

		if (!editor_host::StartLifecycleWatch(lifecycleWatch, SaveForLifecycleEvent, &host))
		{
			CORE_LOG_WARNING("no autosave when the app goes to the background: %s", SDL_GetError());
		}

		host.m_LifecycleWatch = &lifecycleWatch;

		while (loop.m_IsRunning)
		{
			PROFILE_ZONE("Frame");
			// Idle: sleep until an event arrives (it stays queued for the poll below) or the keep-alive time passes.
			const u32 idleWaitMilliseconds = platform::GetIdleWaitMilliseconds(loop.m_IdleRedrawConfig, loop.m_IdleRedrawState);

			if (idleWaitMilliseconds > 0)
			{
				MARK_UNUSED(SDL_WaitEventTimeout(nullptr, static_cast<Sint32>(idleWaitMilliseconds)));
			}

			// anything the user did: the frame limiter leaves its idle rate at once
			bool hasInputEvent = false;
			PumpEvents(host, loop, hasInputEvent);

			// A quit that needs no answer must end the run even while the window is away, and only a frame can end it.
			const bool isWaiting = IsWaitingToRecover(host);
			const bool isQuitUnderWay = editor::IsQuitUnderWay(host.m_Application->m_Workspace);
			const bool isResting = loop.m_IsBackgrounded || (isWaiting && !isQuitUnderWay);

			if (isResting && loop.m_IsRunning)
			{
				RestWithoutDrawing();
				continue;
			}

			if (!loop.m_IsRunning)
			{
				break;
			}

			RunFrame(host, loop, hasInputEvent);
		}

		host.m_LifecycleWatch = nullptr;
		editor_host::StopLifecycleWatch(lifecycleWatch);
	}
} // namespace editor_host
