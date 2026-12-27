// Source/Editor/EditorHost.cpp
// PrismLab editor host: SDL3 window, Dear ImGui docking, the editor workspace (Editor/Workspace.h).
// `--smoke` renders 3 frames headless and exits. `--screenshot out.png --after N` renders N frames headless (dummy video
// driver, software renderer: no window, no input) and writes the last one as a PNG. `--scene` picks a demo scene.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#ifdef __OHOS__
#include <unistd.h>
#endif

#include "SDL3/SDL.h"
#if defined(__OHOS__) && !defined(PRISMLAB_OHOS_APP)
// On OpenHarmony a plain executable keeps its own main: SDL must not replace it.
#define SDL_MAIN_HANDLED
#include "SDL3/SDL_main.h"
#endif

#include "imgui.h"

#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "imgui_internal.h"

#include "App/EngineContext.h"
#include "App/Version.h"
#include "Core/Assert.h"
#include "Core/Log.h"
#include "Core/MemoryContext.h"
#include "Core/TrackingAllocator.h"
#include "Editor/AppOptions.h"
#include "Editor/DocumentRecovery.h"
#include "Editor/DocumentSave.h"
#include "Editor/EditorGPU.h"
#include "Editor/EditorHostSupport.h"
#include "Editor/FrameSequence.h"
#include "Editor/MSDFTextHost.h"
#include "Editor/MaterialXFile.h"
#include "Editor/ModelViewerGPU.h"
#include "Editor/PrivateClipboard.h"
#include "Editor/RendererChoice.h"
#include "Editor/Screenshot.h"
#include "Editor/SelfTest.h"
#include "Editor/Settings.h"
#include "Editor/StressGPU.h"
#include "Editor/TouchpadWheel.h"
#include "Editor/UIScale.h"
#include "Editor/VulkanDeviceLoss.h"
#include "Editor/VulkanUIHost.h"
#ifdef _WIN32
#include "Editor/WindowsTouchpad.h"
#endif
#include "Editor/Workspace.h"
#include "Jobs/JobSystem.h"
#include "Material/NodeCatalog.h"
#include "Platform/Assets.h"
#ifdef __ANDROID__
#include "Platform/ContentURI.h"
#endif
#include "Platform/CrashHandler.h"
#include "Platform/FrameLimiter.h"
#include "Platform/IdleRedraw.h"
#include "Platform/PlatformContext.h"
#include "Platform/ThreadQos.h"
#include "Profile/Profile.h"
#include "Reflect/ProfileStats.h"
#include "Reflect/Registry.h"
#include "Render/EditorPreview.h"
#include "Render/RenderReflection.h"
#include "Render/RenderSystems.h"
#include "UI/Canvas.h"
#include "UI/Theme.h"

namespace
{
	constexpr int SMOKE_FRAME_COUNT = 3;
	constexpr const char* CPU_CANVAS_ENVIRONMENT = "PRISMLAB_CPU_CANVAS";
	// A test sets it: every attempt to make a lost device again fails, as when the driver does not come back. With the value
	// `crash` the process ends inside the recovery instead, as when the driver takes it down.
	constexpr const char* FAIL_DEVICE_RECOVERY_ENVIRONMENT = "PRISMLAB_FAIL_DEVICE_RECOVERY";
	constexpr const char* CRASH_IN_RECOVERY_VALUE = "crash";
	constexpr int CRASH_IN_RECOVERY_EXIT_CODE = 3;
	// A test's switch too: the folder a scripted run with --inject-device-loss writes its autosave into.
	constexpr const char* TEST_AUTOSAVE_FOLDER_ENVIRONMENT = "PRISMLAB_TEST_AUTOSAVE_FOLDER";
	// Recorded frames a tour step stands before the next (frames while its pointer command plays are not counted).
	constexpr int TOUR_STEP_FRAME_INTERVAL = 120;
	constexpr float FPS_SMOOTHING_WEIGHT = 0.1f; // Weight of the latest frame in the FPS estimate.
	// Keep polling lifecycle events without rendering.
	constexpr u32 BACKGROUND_WAIT_MILLISECONDS = 50;
	constexpr u64 THERMAL_POLL_INTERVAL_MICROS = 1000000; // Thermal.h: poll about once per second
	// Thermal.h SmoothThermalScale: a thermal step changes the levels of detail over about this long, not in one frame
	constexpr f32 THERMAL_LOD_TIME_CONSTANT_SECONDS = 1.5f;
	constexpr f32 MICROSECONDS_TO_SECONDS = 1e-6f;
	constexpr int WINDOW_WIDTH = 1280;
	constexpr int WINDOW_HEIGHT = 720;
	constexpr int SCREENSHOT_WIDTH = 1920;
	constexpr int SCREENSHOT_HEIGHT = 1080;
	// how often the live frame graph is compared with the shown one
	constexpr int FRAME_GRAPH_REFRESH_FRAMES = 30;
	constexpr u64 SCRATCH_RESERVE_PER_ARENA = 64ull
		<< 20; // address space per scratch arena; pages are committed as jobs use them
	// the main thread is job thread 0; workers fill the other hardware threads
	constexpr u32 RESERVED_THREAD_COUNT = 1;
#ifdef __ANDROID__
	constexpr std::size_t CONTENT_URI_CHUNK_BYTES = 1 << 14; // one read from a content:// stream
#endif
#if defined(__OHOS__) && !defined(PRISMLAB_OHOS_APP)
	constexpr std::size_t PROGRAM_PATH_BYTES = 512;
#endif
#ifndef NDEBUG
	constexpr u32 LEAK_GUARD_BYTES = 16; // checked bytes before and after each tracked block

	// Logs what its tracker still holds when it is destroyed.
	struct LeakReportAtExit
	{
		~LeakReportAtExit()
		{
			core::ReportLeaks(m_Tracker);
		}

		core::AllocationTracker& m_Tracker;
	};
#endif
	constexpr int EXIT_SKIPPED = 77; // CTest SKIP_RETURN_CODE
	// Internal only, never a process exit code: native Vulkan could not start by default, so the window starts again
	// on SDL.
	constexpr int EXIT_NATIVE_VULKAN_UNAVAILABLE = -77;
	// A lost device is rebuilt this many times in one run; a GPU that keeps going away ends the run.
	constexpr int MAX_DEVICE_RECOVERIES = 3;
	// Attempts at creating the new device after a loss (the driver may still be resetting) and the pause between them.
	constexpr int DEVICE_RECREATE_ATTEMPTS = 3;
	constexpr u64 DEVICE_RECREATE_PAUSE_NANOSECONDS = 250'000'000; // 250 ms, slept through the platform frame clock
	// font bakes and the dock layout make the first frames slow
	constexpr int TIMING_WARMUP_FRAMES = 4;
	constexpr int SELF_TEST_ACTION_VIDEO_FRAMES = 45;
	constexpr int SELF_TEST_RESULT_VIDEO_FRAMES = 15;
	constexpr int SELF_TEST_HOVER_FRAMES = 45;
	constexpr float SELF_TEST_CAPTION_HEIGHT = 62.0f;
	// The self-test's frame time. ImGui tells a double click from two clicks by time, and the test's clicks count frames.
	constexpr float SELF_TEST_SECONDS_PER_FRAME = 1.0f / 60.0f;
	// crash files land in the preferences folder
	constexpr const char* CRASH_FILE_PREFIX = "PrismLabEditor-Crash";
	// A phone app: its files are in a package, and its one window fills the screen.
#if defined(__ANDROID__) || defined(PRISMLAB_OHOS_APP)
	constexpr bool IS_APP_PACKAGE = true;
#else
	constexpr bool IS_APP_PACKAGE = false;
#endif

#ifdef __ANDROID__
	// Keeps the menu bar and the dock space out from under the status and navigation bars. Call after ImGui::NewFrame
	// and before the first window of the frame. SDL reports the safe area in window coordinates and keeps it current
	// through rotation.
	void ReserveSystemBars(SDL_Window* window)
	{
		SDL_Rect safeArea;

		// A minimized or zero-sized window has an empty safe area, which would collapse the work area.
		const bool hasSafeArea = SDL_GetWindowSafeArea(window, &safeArea);

		if (!hasSafeArea || safeArea.w <= 0 || safeArea.h <= 0)
		{
			return;
		}

		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		const ImVec2 insetMin(std::max(static_cast<float>(safeArea.x), 0.0f), std::max(static_cast<float>(safeArea.y), 0.0f));

		const ImVec2 insetMax
		(
			std::max(viewport->Size.x - static_cast<float>(safeArea.x + safeArea.w), 0.0f),
			std::max(viewport->Size.y - static_cast<float>(safeArea.y + safeArea.h), 0.0f)
		);

		editor_host::ReserveWindowEdges(insetMin, insetMax);
	}

	// content:// I/O for engine::platform (Platform/ContentURI.h): SDL_IOFromFile opens such a URI through the
	// activity's ContentResolver.
	platform::PlatformStatus ReadContentURI(
		const char* uri,
		void* userData,
		platform::ContentURIAppendFn append,
		void* destination
	)
	{
		MARK_UNUSED(userData);
		SDL_IOStream* stream = SDL_IOFromFile(uri, "rb");

		if (stream == nullptr)
		{
			CORE_LOG_ERROR("cannot open %s: %s", uri, SDL_GetError());

			return platform::PlatformStatus::NOT_FOUND;
		}

		platform::PlatformStatus status = platform::PlatformStatus::OK;
		u8 chunk[CONTENT_URI_CHUNK_BYTES];
		size_t count = 0;

		while ((count = SDL_ReadIO(stream, chunk, sizeof chunk)) > 0)
		{
			if (!append(destination, chunk, count))
			{
				status = platform::PlatformStatus::OUT_OF_MEMORY;
				break;
			}
		}

		// SDL_ReadIO returns 0 at the end of the content and on an error alike, so the stream status decides.
		const SDL_IOStatus streamStatus = SDL_GetIOStatus(stream);

		if (status == platform::PlatformStatus::OK && streamStatus != SDL_IO_STATUS_EOF)
		{
			status = platform::PlatformStatus::IO_ERROR;
		}

		SDL_CloseIO(stream);

		return status;
	}

	platform::PlatformStatus WriteContentURI(const char* uri, std::span<const u8> bytes, void* userData)
	{
		MARK_UNUSED(userData);
		SDL_IOStream* stream = SDL_IOFromFile(uri, "wb");

		if (stream == nullptr)
		{
			CORE_LOG_ERROR("cannot open %s for writing: %s", uri, SDL_GetError());

			return platform::PlatformStatus::IO_ERROR;
		}

		const bool hasBytes = !bytes.empty();
		bool isWritten = true; // no bytes: nothing to write

		if (hasBytes)
		{
			isWritten = SDL_WriteIO(stream, bytes.data(), bytes.size()) == bytes.size();
		}

		bool isFlushed = false;

		if (isWritten)
		{
			isFlushed = SDL_FlushIO(stream);
		}

		const bool isClosed = SDL_CloseIO(stream); // always, also after a failure

		return isFlushed && isClosed ? platform::PlatformStatus::OK : platform::PlatformStatus::IO_ERROR;
	}

	// Registers the handler for its own lifetime, so every way out of main clears it.
	struct ContentURIRegistration
	{
		ContentURIRegistration()
		{
			platform::SetContentURIHandler(
			{
				.m_Read = ReadContentURI,
				.m_Write = WriteContentURI,
			});
		}

		~ContentURIRegistration()
		{
			platform::SetContentURIHandler({});
		}

		ContentURIRegistration(const ContentURIRegistration&) = delete;
		ContentURIRegistration& operator=(const ContentURIRegistration&) = delete;
	};

#endif
	// What every job worker does once, on itself, before its first job (JobSystemDesc::m_WorkerStartCallback): take the
	// JOB_WORKER thread role (priority, core placement, the Android hint session) and register for crash reports, so a
	// stack overflow on a worker is still written down. Counts the workers that went through here, for --smoke.
	struct WorkerStartContext
	{
		platform::PlatformContext* m_Platform = nullptr;
		platform::CrashHandler* m_CrashHandler = nullptr; // null when no handler is installed
		std::atomic<u32> m_StartedCount{ 0 };
	};

	void StartEditorBlockingThread(void* userData, u32 scratchSlot)
	{
		MARK_UNUSED(scratchSlot);
		WorkerStartContext& context = *static_cast<WorkerStartContext*>(userData);

		if (context.m_CrashHandler != nullptr)
		{
			MARK_UNUSED(platform::RegisterThreadForCrashHandling(*context.m_CrashHandler));
		}
	}

	void StartEditorWorker(void* userData, u32 workerIndex)
	{
		WorkerStartContext& context = *static_cast<WorkerStartContext*>(userData);
		platform::ApplyJobWorkerRoleCallback(context.m_Platform, workerIndex);

		if (context.m_CrashHandler != nullptr)
		{
			// Registration can fail; the worker still reports crashes other than stack overflows.
			MARK_UNUSED(platform::RegisterThreadForCrashHandling(*context.m_CrashHandler));
		}

		context.m_StartedCount.fetch_add(1, std::memory_order_relaxed);
	}

	// Read bundled fonts through the platform layer on desktop, with SDL_LoadFile as the fallback.
	struct BundledFonts
	{
		std::vector<u8> m_UiBytes;
		std::vector<u8> m_BoldBytes;
		std::vector<u8> m_MonoBytes;
		void* m_UiData = nullptr;
		size_t m_UiSize = 0;
		void* m_BoldData = nullptr;
		size_t m_BoldSize = 0;
		void* m_MonoData = nullptr;
		size_t m_MonoSize = 0;
	};

	// The folder of the bundled files, with a trailing slash.
	const char* ProgramFolder()
	{
#if defined(__OHOS__) && !defined(PRISMLAB_OHOS_APP)
		// SDL answers "assets://" here, which only an app package has; a plain executable reads beside itself.
		static char folder[PROGRAM_PATH_BYTES];
		const ssize_t length = readlink("/proc/self/exe", folder, sizeof(folder) - 1);
		char* slash = length > 0 ? std::strrchr(folder, '/') : nullptr;

		if (!slash)
		{
			return "";
		}

		slash[1] = '\0';
		return folder;
#else
		return SDL_GetBasePath();
#endif
	}

	// Fills `bytes` and returns its data pointer (null when the font is missing); `size` receives the byte count.
	void* LoadFontFile(const platform::PlatformContext& platformContext, const char* name, std::vector<u8>& bytes, size_t& size)
	{
		char assetPath[256];
		std::snprintf(assetPath, sizeof(assetPath), "Fonts/%s", name);
		const platform::PlatformStatus status = platform::ReadWholeAsset(platformContext, assetPath, bytes);

		if (status != platform::PlatformStatus::OK)
		{
			char path[512];
			const char* base = ProgramFolder();
			std::snprintf(path, sizeof(path), "%s%s", base ? base : "", assetPath);
			void* loaded = SDL_LoadFile(path, &size);

			if (!loaded)
			{
				CORE_LOG_WARNING
				(
					"bundled font %s not found (asset: %s, file: %s), using the fallback",
					assetPath,
					platform::GetPlatformStatusName(status),
					SDL_GetError()
				);

				size = 0;

				return nullptr;
			}

			bytes.assign(static_cast<const u8*>(loaded), static_cast<const u8*>(loaded) + size);
			SDL_free(loaded);
		}

		size = bytes.size();

		return bytes.data();
	}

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

	// Everything the editor owns for its lifetime, in one struct. Large (text
	// buffers), so it lives on the heap; its members are destroyed in reverse order when its owner goes out of scope, after
	// the explicit shutdown calls.
	struct EditorApplication
	{
		ui::Context m_Ui; // fonts and canvas text backends
		editor::MSDFTextHost m_MSDFText;
		editor::Workspace m_Workspace;
		// the one GPU device and shader service of the three below, created on first use
		editor::EditorGPU m_EditorGpu;
		render::EditorPreview m_EditorPreview; // the material preview of the Viewport
		editor::StressGPU m_StressGPU; // the stress scene's 3D picture
		editor::ModelViewerGPU m_ModelViewerGpu; // the Model Viewer panel's picture
		editor::VulkanUIHost m_VulkanUi; // unified native Vulkan swapchain + ImGui_ImplVulkan
		editor::VulkanPanelTexture m_StressVulkanTexture;
		editor::VulkanPanelTexture m_ModelViewerVulkanTexture;
		editor::VulkanPanelTexture m_PreviewVulkanTexture;
	};

	// Per-thread scratch memory for the temporaries of one job or one function (Core/MemoryContext.h): one table sized
	// for the job system's threads, handed down in the EngineContext. The workers are joined (JobSystemJoiner) before it is
	// released.
	struct ScratchOwner
	{
		explicit ScratchOwner(u32 slotCount)
		{
			m_IsCreated = core::CreateScratchArenas(m_Arenas, core::HeapAllocator(), slotCount, SCRATCH_RESERVE_PER_ARENA);
		}

		~ScratchOwner()
		{
			core::DestroyScratchArenas(m_Arenas);
		}

		ScratchOwner(const ScratchOwner&) = delete;
		ScratchOwner& operator=(const ScratchOwner&) = delete;
		core::ScratchArenas m_Arenas;
		bool m_IsCreated = false;
	};

	// Joins the job system's workers when it goes out of scope. The scratch table needs the job system's thread count, so the
	// job system is declared first and would otherwise be destroyed last: a job still running at exit could then use arenas
	// that ScratchOwner already freed. Declared after ScratchOwner, this runs before it; the later ~JobSystem finds an
	// empty system and does nothing.
	struct JobSystemJoiner
	{
		explicit JobSystemJoiner(jobs::JobSystem& system)
			: m_System(system) {}

		~JobSystemJoiner()
		{
			jobs::DestroyJobSystem(m_System);
		}

		JobSystemJoiner(const JobSystemJoiner&) = delete;
		JobSystemJoiner& operator=(const JobSystemJoiner&) = delete;
		jobs::JobSystem& m_System;
	};

	// MaterialX file dialogs (File menu): SDL calls the callback when the user chooses or cancels, possibly on another
	// thread.
	struct FileDialogResult
	{
		std::mutex m_Mutex;
		bool m_IsOpen = false; // a dialog is showing
		bool m_IsReady = false; // a path was chosen
		editor::FileRequest m_Request = editor::FileRequest::NONE;
		u32 m_DocumentSerial = 0; // Workspace::m_DocumentSerial when the dialog was shown
		std::string m_Path;
		std::string m_Error; // why the last dialog failed, until it is logged
	};

	// The window and the renderer that draws into it.
	struct HostWindow
	{
		SDL_Window* m_Window = nullptr;
		SDL_Renderer* m_Renderer = nullptr;
		int m_Width = 0;
		int m_Height = 0;
		bool m_IsNativeVulkan = false;
		bool m_MayFallBackToSDL = false; // native Vulkan by default: a failed start goes on with an SDL renderer
		// Why CreateHostWindow failed, and the video driver at that time: both are kept here because it quits SDL, which
		// drops them.
		std::string m_Error;
		std::string m_VideoDriver;
	};

	// The long-lived objects the startup stages share. Each stage fills in what it owns. The objects live on the stack of the
	// stage that created them, so they are destroyed in reverse order of declaration.
	struct HostRun
	{
		editor_host::HostArguments& m_Options;
		reflect::Registry& m_Registry;
		const core::Allocator& m_Allocator;
		HostWindow m_Window;
		bool m_IsHeadless = false;
		bool m_HasNativeVulkanFailed = false; // InitializeFrameLoop could not start native Vulkan
		const char* m_BasePath = nullptr;
		const BundledFonts* m_Fonts = nullptr;
		platform::PlatformContext* m_Platform = nullptr;
		EditorApplication* m_Application = nullptr;
		platform::CrashHandler m_CrashHandler = {}; // without a state when none is installed
		const std::string* m_CrashFolder = nullptr;
		WorkerStartContext* m_WorkerStart = nullptr;
		u32 m_DefaultWorkerCount = 0;
		jobs::JobSystem* m_Jobs = nullptr;
		app::EngineContext* m_Engine = nullptr;
		// the editor allocator's counters (Debug builds); nullptr when the allocator does not count
		const core::AllocationTracker* m_AllocationTracker = nullptr;
		// settings.json; null or empty when nothing is to be saved (LoadHostSettings)
		const std::string* m_SettingsPath = nullptr;
		// the settings as this run loaded or last saved them (SaveSettingsOfRun)
		editor::UserSettings m_KnownSettings = {};
		editor_host::LifecycleWatch* m_LifecycleWatch = nullptr; // while the frame loop runs
	};

	// The state of the frame loop. It owns the self test, so where the FrameLoop is declared decides when the self test is
	// destroyed.
	struct FrameLoop
	{
		editor::SelfTest m_SelfTest;
		// The clipboard of a run the command line drives (ApplyClipboardMode); it outlives the ImGui context, which
		// ShutdownEditor destroys.
		editor::PrivateClipboard m_PrivateClipboard;
		// Loop passes: demos, tours, screenshots and the self test step by it, so it advances on every pass.
		int m_FrameCount = 0;
		// passes whose native Vulkan frame was not drawn (no swapchain image yet); --smoke reports them
		int m_SkippedFrameCount = 0;
		bool m_IsFrameSkipped = false; // the native Vulkan frame of this loop pass was not drawn
		int m_RecordedFrameCount = 0;
		// A tour recording: frames the shown step has stood with its pointer command played (AdvanceTourRecording).
		int m_TourFramesSinceStep = 0;
		int m_SelfTestHoverFrames = 0;
		int m_TargetFrameCount = 0;
		bool m_IsRunning = true;
		// PRISMLAB_CPU_CANVAS is set (read once in InitializeFrameLoop: the environment cannot change under a running frame loop)
		bool m_IsCpuCanvas = false;
		bool m_IsBackgrounded = false;
		// IsTourDriving of the last frame. It starts as true because CreateHostWindow turns the on-screen keyboard off for a
		// --tour-play run.
		bool m_WasTourDriving = true;
		bool m_HasScreenshotFailed = false;
		bool m_IsCutShort = false; // ended before the picture or the tour it was started for
		// Device losses the run recovered from (RecoverNativeVulkan, RemakeRendererTextures), and whether the
		// --inject-device-loss one was made.
		int m_DeviceRecoveryCount = 0;
		// read before ShutdownEditor resets the UI host; FinishRun reports the run as lost
		bool m_IsEndedByDeviceLoss = false;
		bool m_HasInjectedDeviceLoss = false;
		editor::FrameSequenceWriter m_FrameSequence; // --tour-frames, --selftest-frames
		std::vector<float> m_CanvasMillis;
		std::vector<float> m_FrameMillis;
		u32 m_VisibleNodeCount = 0;
		// Dear ImGui draw commands (ImDrawCmd, callbacks included) of the last reported frame: the whole UI and the
		// canvas alone.
		u32 m_UiDrawCommandCount = 0;
		u32 m_CanvasDrawCommandCount = 0;
		u64 m_PreviousMicros = 0; // start of the previous frame; 0 = none (the first frame, and after the background)
		f32 m_FrameIntervalMillis = 0.0f; // start of the previous frame to the start of this one; 0 without one
		// The renderers' picture counts the Performance panel last counted: a renderer's numbers count once per new
		// picture.
		u32 m_SeenStressPictureCount = 0;
		u64 m_SeenModelViewerRenderCount = 0;
		u32 m_SeenPreviewRenderCount = 0;
		// The culling of the editor's renderers (EditorGPU.h), noted by EndFrameLoop before the shutdown destroys the
		// EditorGPU: a smoke run reports it and checks a --cull it was given (CheckCullRequest).
		char m_CullingText[80] = {};
		u32 m_EditorRendererCount = 0;
		u32 m_GpuCullerCount = 0;
		u32 m_GpuCullerFailureCount = 0;
		bool m_IsIndirectDrawMissing = false;
		u32 m_GpuCulledFrameCount = 0; // frames the editor's renderers drew on each path
		u32 m_CpuCulledFrameCount = 0;
		f32 m_SmoothedFramesPerSecond = 60.0f;
		editor::TouchState m_Touch;
		editor_host::BackKeyState m_BackKey; // Android and OpenHarmony
		jobs::JobSystem* m_LoadJobs = nullptr;
		platform::FrameLimiterConfig m_FrameLimiterConfig;
		platform::FrameLimiterState m_FrameLimiterState;
		platform::FrameClock m_FrameClock;
		platform::ThermalState m_ThermalState;
		u64 m_LastThermalPollMicros = 0;
		// The LOD error factor every LOD path uses now (Thermal.h GetLODErrorScale, smoothed); 1 = the renderer's
		// default error.
		f32 m_ThermalLodErrorScale = 1.0f;
		u64 m_LastThermalLodMicros = 0;
		// Idle redraw gate (Platform/IdleRedraw.h): an idle editor waits for the next event instead of drawing the
		// same frame.
		platform::IdleRedrawConfig m_IdleRedrawConfig;
		platform::IdleRedrawState m_IdleRedrawState;
		// whether the run may use the idle redraw gate at all (ConfigureIdleRedraw); Edit > Preferences can only turn
		// it off
		bool m_IsIdleRedrawAllowed = false;
		// the frame limiter's idle frame count before Preferences turned the power-save off
		u32 m_DefaultIdleAfterFrames = platform::FrameLimiterConfig{}.m_IdleAfterFrames;
		// Edit > Preferences' UI scale as the host last applied it; the first frame only notes it (--ui-scale still
		// wins until the user changes it)
		bool m_HasSeenUIScaleSetting = false;
		f32 m_AppliedUIScaleSetting = 0.0f;
		u32 m_UIScaleChoiceCount = 0; // Workspace::m_UIScaleChoiceCount as last applied
		bool m_IsUIScaleSettingChanged = false; // in this run
		// On the heap: a dialog still showing at quit may answer after this function's locals are gone.
		std::unique_ptr<FileDialogResult> m_FileDialogOwner = std::make_unique<FileDialogResult>();
		editor::PreviewView m_PreviewView;
		// Workspace::m_DocumentSerial of the document whose shader the preview holds; none yet.
		u32 m_PreviewDocumentSerial = ~0u;
		// The shader failure the Log panel shows already: each one is written once.
		u64 m_LoggedShaderFailureVersion = 0;
		std::string m_LoggedShaderError;
		ui::View m_LoggedView;
		editor::WheelInput m_WheelInput;
#ifdef _WIN32
		editor::WheelGestureHold m_WheelHold;
		u32 m_WheelMarkerEvent = 0;
		bool m_IsNextWheelPan = false;
		bool m_IsNextWheelHorizontal = false;
		i32 m_NextWheelDelta = 0;
#endif
		// series names of the plotted statistics, alive until the trace is written
		reflect::PlotNames* m_PlotNames = nullptr;
		const reflect::TypeInfo* m_FrameStatsType = nullptr;
		const reflect::TypeInfo* m_CanvasStatsType = nullptr;
	};

	// What one frame knows from its start to its end.
	struct FrameInfo
	{
		u64 m_StartMicros = 0;
		double m_StartGpuWaitMilliseconds = 0.0; // render::Device::m_GpuWaitMilliseconds at that time
		editor::SelfTestFrameInfo m_SelfTest;
		u32 m_FailedCountBefore = 0;
		bool m_IsHoverFrame = false;
		bool m_IsCaseFinished = false;
	};

#ifdef PRISMLAB_OHOS_APP
	// The arguments an app package carries; argv points into them, so they live as long as RunEditor.
	struct PackagedArguments
	{
		std::vector<std::string> m_Arguments;
		std::vector<char*> m_Argv;
	};

	// Appends the lines of arguments.txt (if the package has one) to argv.
	void LoadPackagedArguments(PackagedArguments& packaged, int& argc, char**& argv)
	{
		std::size_t argumentsSize = 0;
		void* arguments = SDL_LoadFile("arguments.txt", &argumentsSize);

		if (arguments == nullptr)
		{
			return;
		}

		const char* line = static_cast<const char*>(arguments);
		const char* end = line + argumentsSize;

		while (line < end)
		{
			const char* next = static_cast<const char*>(std::memchr(line, '\n', static_cast<std::size_t>(end - line)));

			const char* lineEnd = next ? next : end;

			if (lineEnd > line && lineEnd[-1] == '\r')
			{
				--lineEnd;
			}

			if (lineEnd > line)
			{
				packaged.m_Arguments.emplace_back(line, lineEnd);
			}

			line = next ? next + 1 : end;
		}

		SDL_free(arguments);
		packaged.m_Argv.reserve(static_cast<std::size_t>(argc) + packaged.m_Arguments.size());

		for (int i = 0; i < argc; ++i)
		{
			packaged.m_Argv.push_back(argv[i]);
		}

		for (std::string& argument : packaged.m_Arguments)
		{
			packaged.m_Argv.push_back(argument.data());
		}

		argc = static_cast<int>(packaged.m_Argv.size());
		argv = packaged.m_Argv.data();
	}

	// An app starts in "/", which it cannot write: documents and settings go beside its preferences.
	void EnterPreferencesFolder()
	{
		if (char* folder = SDL_GetPrefPath("PrismLab", "PrismLab"))
		{
			if (chdir(folder) != 0)
			{
				CORE_LOG_WARNING("cannot work in %s: saving will fail", folder);
			}

			SDL_free(folder);
		}
	}
#endif

	// Fills the registry with every reflected type and finalizes it; false (logged) when it does not finalize.
	bool BuildRegistry(reflect::Registry& registry)
	{
		editor::RegisterEditorReflection(registry);
		material::RegisterNodeRecords(registry);
		render::RegisterRenderReflection(registry);
		std::string reflectionErrors;

		if (!reflect::FinalizeRegistry(registry, &reflectionErrors))
		{
			// The generated tables are part of every build, so a registry that does not finalize is a build defect.
			CORE_LOG_ERROR("reflection registry: %s", reflectionErrors.c_str());

			return false;
		}

		return true;
	}

	// Checks the parsed options against each other and fills in what they imply; false (printed) for a combination that
	// cannot run. `isHeadless` receives whether the command line drives the run without a visible window.
	bool ConfigureOptions(editor_host::HostArguments& options, bool& isHeadless)
	{
		const bool isDemo = options.m_DemoName[0] != '\0';

		if (isDemo)
		{
			const bool isKnownDemo = editor::IsDemoName(options.m_DemoName);

			if (!isKnownDemo)
			{
				std::fprintf(stderr, "PrismLabEditor: unknown demo '%s'\n", options.m_DemoName);

				return false;
			}
		}

		const bool usesMaterialNodes = options.m_IsSelfTest || isDemo;

		if (usesMaterialNodes && !options.m_HasScene)
		{
			// the scripted checks address the nodes of the material scene by index
			options.m_Workspace.m_Scene = "material";
		}

		isHeadless = options.m_IsSmokeRun || options.m_IsSelfTest || options.m_ScreenshotPath != nullptr ||
			options.m_TourFramePrefix != nullptr;
		// No question may stop a run that the command line drives (--demo plays in a window).
		options.m_Workspace.m_IsScripted = isHeadless || isDemo;
		options.m_Workspace.m_IsTourAutoPlayed = options.m_ShouldPlayTour;

		// A window falls back to the material scene and says so in its log; a scripted run must not pass on another scene.
		const bool isSceneChecked = isHeadless && options.m_HasScene;

		if (isSceneChecked)
		{
			const bool isKnownScene = editor::MakeScene(options.m_Workspace.m_Scene) != nullptr;

			if (!isKnownScene)
			{
				std::fprintf(stderr, "PrismLabEditor: unknown scene '%s'\n", options.m_Workspace.m_Scene);

				return false;
			}
		}

		if (usesMaterialNodes)
		{
			const bool isMaterialScene = std::strcmp(options.m_Workspace.m_Scene, "material") == 0;

			if (!isMaterialScene)
			{
				std::fprintf(stderr, "PrismLabEditor: the self test and the demos run on the material scene only\n");

				return false;
			}
		}

		return true;
	}

	// The requested size, else the screenshot size for a screenshot run, else the window default.
	int PickWindowSize(bool isScreenshotRun, int requested, int screenshotSize, int windowSize)
	{
		if (requested > 0)
		{
			return requested;
		}

		return isScreenshotRun ? screenshotSize : windowSize;
	}

	// The size of the first window: the screenshot or default size, or one that follows the display's scale when the run
	// asks for no size and shows a window.
	void PickHostWindowSize(const editor_host::HostArguments& options, bool isHeadless, HostWindow& result)
	{
		const bool isScreenshotRun = options.m_ScreenshotPath != nullptr;
		result.m_Width = PickWindowSize(isScreenshotRun, options.m_Width, SCREENSHOT_WIDTH, WINDOW_WIDTH);

		result.m_Height = PickWindowSize(isScreenshotRun, options.m_Height, SCREENSHOT_HEIGHT, WINDOW_HEIGHT);

		const bool isSizeRequested = options.m_Width > 0 || options.m_Height > 0;

		if (!isHeadless && !isScreenshotRun && !isSizeRequested)
		{
			const SDL_DisplayID display = SDL_GetPrimaryDisplay();
			SDL_Rect usableArea = {}; // stays empty when the display does not tell
			MARK_UNUSED(SDL_GetDisplayUsableBounds(display, &usableArea));

			// macOS and Wayland report 1 here: their window sizes are scaled by the system
			const editor::WindowSize wanted = { .m_Width = result.m_Width, .m_Height = result.m_Height };
			const editor::WindowSize usable = { .m_Width = usableArea.w, .m_Height = usableArea.h };
			const editor::WindowSize size = editor::FirstWindowSize(wanted, SDL_GetDisplayContentScale(display), usable);

			result.m_Width = size.m_Width;
			result.m_Height = size.m_Height;
		}
	}

	// Keeps why the window could not be made, then quits SDL.
	void QuitAfterWindowFailure(HostWindow& window)
	{
		const char* const videoDriver = SDL_GetCurrentVideoDriver();
		window.m_Error = SDL_GetError();
		window.m_VideoDriver = videoDriver != nullptr ? videoDriver : "";
		SDL_Quit();
	}

	// Creates the window and its renderer. On failure it logs, destroys the window if there is one, quits SDL and
	// returns false.
	// `isNativeRefused`: native Vulkan already failed to start by default, so the window takes an SDL renderer.
	bool CreateHostWindow(
		const editor_host::HostArguments& options,
		const editor::AppOptions& appOptions,
		bool isHeadless,
		bool isNativeRefused,
		HostWindow& result
	)
	{
		PickHostWindowSize(options, isHeadless, result);
#ifdef __OHOS__
		// SDL draws nothing into a hidden window on this platform; screenshot runs use the offscreen video driver anyway.
		constexpr SDL_WindowFlags HEADLESS_WINDOW_FLAGS = 0;
#else
		constexpr SDL_WindowFlags HEADLESS_WINDOW_FLAGS = SDL_WINDOW_HIDDEN;
#endif
		SDL_WindowFlags windowFlags = appOptions.m_IsFullscreen ? SDL_WINDOW_FULLSCREEN : SDL_WINDOW_RESIZABLE;

		if (isHeadless)
		{
			// Headless runs never show a window (an explicit --renderer needs a real video driver, hence hidden).
			windowFlags = HEADLESS_WINDOW_FLAGS;
		}

		const bool isNativeVulkan = editor::ShouldTryNativeVulkan(options.m_RendererName, isHeadless, isNativeRefused);
		const bool mayFallBack = editor::MayFallBackFromNativeVulkan(options.m_RendererName);

#ifdef __ANDROID__
		// Landscape only, turning between the two landscape sides (sensorLandscape, as EditorActivity.java asks).
		SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
		// Back comes as a key event (HandleBackKey), also as the gesture of Android 13 and later; else the system closes the app.
		SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
#endif
		// A tour that plays by itself types its own text: the on-screen keyboard would only cover the editor.
		SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, appOptions.m_ShouldPlayTour ? "0" : "auto");
		SDL_Window* window = nullptr;

		if (isNativeVulkan)
		{
			window = SDL_CreateWindow("PrismLab", result.m_Width, result.m_Height, windowFlags | SDL_WINDOW_VULKAN);

			if (window != nullptr)
			{
				result.m_Window = window;
				result.m_Renderer = nullptr;
				result.m_IsNativeVulkan = true;
				result.m_MayFallBackToSDL = mayFallBack;

				return true;
			}

			if (!mayFallBack)
			{
				CORE_LOG_ERROR("Vulkan window creation failed: %s", SDL_GetError());
				QuitAfterWindowFailure(result);

				return false;
			}

			// no Vulkan loader: the window draws with an SDL renderer
			CORE_LOG_WARNING("native Vulkan window unavailable (%s); using an SDL renderer", SDL_GetError());
		}

		window = SDL_CreateWindow("PrismLab", result.m_Width, result.m_Height, windowFlags);

		const char* const rendererName =
			editor::PickRendererName(options.m_RendererName, isHeadless, editor::IS_GPU_RENDERER_DEFAULT);

		SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, rendererName) : nullptr;

		bool isRendererDefault = options.m_RendererName == nullptr;

		if (!isRendererDefault)
		{
			isRendererDefault = editor::IsAutoRenderer(options.m_RendererName);
		}

		if (window != nullptr && renderer == nullptr && isRendererDefault && rendererName != nullptr)
		{
			// the default "gpu" renderer needs a GPU driver this device lacks: SDL's own default draws instead
			CORE_LOG_WARNING("renderer '%s' unavailable (%s); using SDL's default", rendererName, SDL_GetError());

			renderer = SDL_CreateRenderer(window, nullptr);
		}

		if (!window || !renderer)
		{
			CORE_LOG_ERROR("window or renderer creation failed: %s", SDL_GetError());

			if (window != nullptr)
			{
				SDL_DestroyWindow(window);
			}

			QuitAfterWindowFailure(result);

			return false;
		}

		result.m_Window = window;
		result.m_Renderer = renderer;

		return true;
	}

	// ImGui keeps the dock layout in "imgui.ini" in the working directory by default, which is wherever the editor was
	// started: a run the user drives keeps it in the preferences folder. `layoutFile` holds the path ImGui points at.
	void SetLayoutFile(const editor_host::HostArguments& options, ImGuiIO& io, std::string& layoutFile)
	{
		char* preferencesFolder = SDL_GetPrefPath("PrismLab", "PrismLab");
		const editor::ClipboardMode mode = editor::ChooseClipboardMode(options, SDL_GetCurrentVideoDriver());
		// the runs that must not touch the user's clipboard must not touch the user's layout either
		layoutFile = editor::LayoutFilePath(preferencesFolder, mode == editor::ClipboardMode::PRIVATE);
		SDL_free(preferencesFolder);

		io.IniFilename = editor::ChooseLayoutFile(layoutFile, io.IniFilename, IS_APP_PACKAGE);
	}

	// Creates the ImGui context and starts its two SDL backends. A backend that fails is logged and what did start is shut
	// down again (the context included), so the caller has only the renderer, the window and SDL left to tear down.
	// `layoutFile` outlives the context.
	bool InitializeImGui(
		const HostWindow& window,
		const editor_host::HostArguments& options,
		bool isHeadless,
		std::string& layoutFile
	)
	{
		CORE_ASSERT_MESSAGE
		(
			window.m_Window != nullptr && (window.m_Renderer != nullptr || window.m_IsNativeVulkan),
			"the window and its renderer (or native Vulkan mode) exist before ImGui starts"
		);

		IMGUI_CHECKVERSION();
		ImGui::CreateContext();
		ImGuiIO& io = ImGui::GetIO();
		io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;

		if (isHeadless)
		{
			io.IniFilename = nullptr; // headless runs must not write imgui.ini
		}
		else
		{
			SetLayoutFile(options, io, layoutFile);
		}

		ui::ApplyStyle(ImGui::GetStyle());

		if (window.m_IsNativeVulkan)
		{
			// ImGui_ImplSDL3_InitForVulkan and ImGui_ImplVulkan_Init run in InitializeFrameLoop once EditorGPU creates VkDevice.
			return true;
		}

		if (!ImGui_ImplSDL3_InitForSDLRenderer(window.m_Window, window.m_Renderer))
		{
			CORE_LOG_ERROR("ImGui SDL3 platform backend init failed: %s", SDL_GetError());
			ImGui::DestroyContext();

			return false;
		}

		if (!ImGui_ImplSDLRenderer3_Init(window.m_Renderer))
		{
			CORE_LOG_ERROR("ImGui SDL renderer backend init failed: %s", SDL_GetError());
			ImGui_ImplSDL3_Shutdown();
			ImGui::DestroyContext();

			return false;
		}

		return true;
	}

	// Creates the platform context for the program folder and returns that folder.
	const char* CreateHostPlatform(platform::PlatformContext& platformContext)
	{
		// Desktop reads bundled data next to the executable; mobile builds use SDL_LoadFile.
		platform::PlatformDesc platformDesc;
		const char* basePath = ProgramFolder();
		platformDesc.m_AssetRootDirectory = basePath ? basePath : "";

		if (platform::CreatePlatformContext(platformDesc, platformContext) != platform::PlatformStatus::OK)
		{
			CORE_LOG_WARNING("platform context not created (asset root too long?): bundled data falls back to SDL_LoadFile");
		}

		return basePath;
	}

	// Reads the three bundled fonts.
	void LoadBundledFonts(const platform::PlatformContext& platformContext, BundledFonts& fonts)
	{
		fonts.m_UiData = LoadFontFile(platformContext, "NotoSans-Regular.ttf", fonts.m_UiBytes, fonts.m_UiSize);

		fonts.m_BoldData = LoadFontFile(platformContext, "NotoSans-Bold.ttf", fonts.m_BoldBytes, fonts.m_BoldSize);

		fonts.m_MonoData = LoadFontFile(platformContext, "CascadiaCode.ttf", fonts.m_MonoBytes, fonts.m_MonoSize);
	}

	// The UI scale (Editor/UIScale.h) applied to the ImGui style and fonts and to the application's UI context, which the
	// canvas and the panels read. Logs the numbers it came from, so a blurry capture can be traced.
	// `userScale` > 0 is the scale chosen in Edit > Preferences: it goes before --ui-scale and the display's.
	void ApplyHostUIScale(EditorApplication& application, const HostRun& host, f32 userScale = 0.0f)
	{
		SDL_Window* window = host.m_Window.m_Window;
		const f32 displayScale = SDL_GetWindowDisplayScale(window);
		const f32 pixelDensity = SDL_GetWindowPixelDensity(window);
		editor::WindowSize screen;
		[[maybe_unused]] SDL_Rect safeArea;

		if constexpr (IS_APP_PACKAGE)
		{
			if (SDL_GetWindowSafeArea(window, &safeArea))
			{
				screen = { .m_Width = safeArea.w, .m_Height = safeArea.h };
			}
		}

		const f32 scale = editor::ResolveUIScale
		(
			editor::IsValidUIScale(userScale) ? userScale : host.m_Options.m_UIScale,
			host.m_IsHeadless,
			displayScale,
			pixelDensity,
			screen
		);

		ui::ApplyScaledStyle(application.m_Ui, ImGui::GetStyle(), scale);
		int width = 0;
		int height = 0;
		int pixelWidth = 0;
		int pixelHeight = 0;
		SDL_GetWindowSize(window, &width, &height);
		SDL_GetWindowSizeInPixels(window, &pixelWidth, &pixelHeight);
		CORE_LOG_INFO
		(
			"UI scale %.2f (%s): window %d x %d, framebuffer %d x %d, display scale %.2f, pixel density %.2f",
			static_cast<double>(scale),
			editor::IsValidUIScale(userScale)
				? "preferences"
				: editor::IsValidUIScale(host.m_Options.m_UIScale)
				? "--ui-scale"
																   : (host.m_IsHeadless ? "headless" : "display"),
			width,
			height,
			pixelWidth,
			pixelHeight,
			static_cast<double>(displayScale),
			static_cast<double>(pixelDensity)
		);
	}

	// Makes the application's UI context current and loads the fonts into it.
	void LoadUIFonts(EditorApplication& application, const BundledFonts& fonts)
	{
		ui::FontSources sources;
		sources.m_RegularData = fonts.m_UiData;
		sources.m_RegularSize = static_cast<i32>(fonts.m_UiSize);
		sources.m_BoldData = fonts.m_BoldData;
		sources.m_BoldSize = static_cast<i32>(fonts.m_BoldSize);
		sources.m_MonospaceData = fonts.m_MonoData;
		sources.m_MonospaceSize = static_cast<i32>(fonts.m_MonoSize);
		ui::SetCurrentContext(&application.m_Ui);
		ui::LoadFonts(application.m_Ui, sources);
	}

	// Crash files (Platform/CrashHandler.h) go to the preferences folder, which SDL creates. Installed before the job
	// system so that job threads register as they start. Uninstalled only between the native run and the run on an SDL
	// renderer (RunWithPlatform): else a crash during shutdown is reported too, and the process ends right after.
	// `crashFolder` stays empty when no handler is installed.
	void InstallHostCrashHandler(platform::CrashHandler& crashHandler, std::string& crashFolder, u32 maxThreads)
	{
		if (char* preferencesFolder = SDL_GetPrefPath("PrismLab", "PrismLab"))
		{
			crashFolder = preferencesFolder;
			SDL_free(preferencesFolder);
			const platform::PlatformStatus crashStatus = platform::InstallCrashHandler
			(
				{
					.m_OutputDirectory = crashFolder.c_str(),
					.m_FilePrefix = CRASH_FILE_PREFIX,
					.m_MaxThreads = maxThreads,
				},
				crashHandler
			);

			if (crashStatus != platform::PlatformStatus::OK)
			{
				CORE_LOG_WARNING("crash handler not installed: %s", platform::GetPlatformStatusName(crashStatus));

				crashFolder.clear();
			}
		}
	}

	// The swapchain format or turn changed: the MSDF text pipeline is rebuilt for it
	// (VulkanUIHost::m_SwapchainChanged). When that fails the canvas goes back to the bitmap glyphs: its MSDF quads would
	// otherwise be drawn with ImGui's own pipeline.
	void RebuildMSDFTextForSwapchain(void* context, VkFormat format, editor::SurfaceRotation rotation)
	{
		EditorApplication& application = *static_cast<EditorApplication*>(context);

		if (!editor::SyncMSDFTextVulkanSwapchain(application.m_MSDFText, format, rotation))
		{
			CORE_LOG_ERROR
			(
				"canvas text: the MSDF pipeline could not be rebuilt for swapchain format %d",
				static_cast<int>(format)
			);

			ui::SetMSDFText(application.m_Ui, nullptr, nullptr, nullptr);
		}
	}

	// The allocator of the glyph atlas bake: the engine context's persistent one (the heap when there is no memory context).
	core::Allocator MSDFAllocator(const HostRun& host)
	{
		const bool hasMemory = host.m_Engine != nullptr && host.m_Engine->m_Memory != nullptr;

		return hasMemory ? core::GetPersistentAllocator(*host.m_Engine->m_Memory) : core::HeapAllocator();
	}

	// Crisp canvas text at any zoom: only with SDL's GPU renderer (`--renderer gpu`); other renderers keep the bitmap
	// glyphs.
	void InitializeCanvasMSDFText(HostRun& host)
	{
		CORE_ASSERT_MESSAGE
		(
			host.m_Fonts != nullptr && host.m_Application != nullptr && host.m_Jobs != nullptr,
			"fonts, application and job system exist before the MSDF text starts"
		);

		EditorApplication& application = *host.m_Application;
		const BundledFonts& fonts = *host.m_Fonts;
		editor::MSDFTextHost& msdfText = application.m_MSDFText;
		const core::Allocator allocator = MSDFAllocator(host);
		// The glyph atlases are built on the application's one job system.
		const editor::MSDFFontBytes msdfFonts[editor::MSDF_FONT_COUNT] =
		{
			{ .m_Data = fonts.m_UiData, .m_Size = fonts.m_UiSize },
			{ .m_Data = fonts.m_BoldData, .m_Size = fonts.m_BoldSize },
			{ .m_Data = fonts.m_MonoData, .m_Size = fonts.m_MonoSize },
		};

		if (editor::InitializeMSDFTextHost
			(
				msdfText,
				host.m_Window.m_Renderer,
				msdfFonts,
				ui::TextStyle{},
				host.m_Jobs,
				allocator
			))
		{
			ui::SetMSDFText
			(
				application.m_Ui,
				editor::MSDFBackend(msdfText, 0),
				editor::MSDFBackend(msdfText, 1),
				editor::MSDFBackend(msdfText, 2)
			);

			CORE_LOG_INFO("canvas text: MSDF on the GPU renderer");
		}
	}

	// Crisp canvas text on the unified native Vulkan editor: the MSDF atlas image and pipeline live on the Vulkan UI
	// host's device,
	// so this runs after InitializeFrameLoop created it. Without the shaders or on any failure the bitmap glyphs stay.
	void InitializeCanvasMSDFTextVulkan(HostRun& host)
	{
		CORE_ASSERT_MESSAGE
		(
			host.m_Fonts != nullptr && host.m_Application != nullptr && host.m_Jobs != nullptr,
			"fonts, application and job system exist before the MSDF text starts"
		);

		EditorApplication& application = *host.m_Application;
		const BundledFonts& fonts = *host.m_Fonts;
		editor::MSDFTextHost& msdfText = application.m_MSDFText;
		const core::Allocator allocator = MSDFAllocator(host);
		editor::VulkanUIHost& vulkanUi = application.m_VulkanUi;
		const editor::MSDFFontBytes msdfFonts[editor::MSDF_FONT_COUNT] =
		{
			{ .m_Data = fonts.m_UiData, .m_Size = fonts.m_UiSize },
			{ .m_Data = fonts.m_BoldData, .m_Size = fonts.m_BoldSize },
			{ .m_Data = fonts.m_MonoData, .m_Size = fonts.m_MonoSize },
		};

		if (!vulkanUi.m_IsReady)
		{
			return;
		}

		const bool isStarted = editor::InitializeMSDFTextHostVulkan
		(
			msdfText,
			vulkanUi.m_Handles,
			vulkanUi.m_SwapchainFormat,
			vulkanUi.m_PreRotation.m_Rotation,
			msdfFonts,
			ui::TextStyle{},
			host.m_Jobs,
			allocator
		);

		if (!isStarted)
		{
			return;
		}

		vulkanUi.m_SwapchainChanged = RebuildMSDFTextForSwapchain;
		vulkanUi.m_SwapchainChangedContext = &application;
		ui::SetMSDFText
		(
			application.m_Ui,
			editor::MSDFBackend(msdfText, 0),
			editor::MSDFBackend(msdfText, 1),
			editor::MSDFBackend(msdfText, 2)
		);

		CORE_LOG_INFO("canvas text: MSDF on the native Vulkan renderer");
	}

	// Writes the settings and the recent files, when this run saves them.
	void SaveHostSettings(HostRun& host)
	{
		if (host.m_SettingsPath == nullptr)
		{
			return;
		}

		if (host.m_SettingsPath->empty())
		{
			return;
		}

		const editor::UserSettings userSettings = editor::ReadUserSettings(host.m_Application->m_Workspace);
		const char* const path = host.m_SettingsPath->c_str();

		if (!editor::SaveSettingsOfRun(host.m_Registry, path, userSettings, host.m_KnownSettings))
		{
			CORE_LOG_ERROR("settings not saved: %s", path);
		}
	}

	// Persistent user settings (Editor/Settings.h): loaded now, saved at exit. Headless runs never read or write the file.
	// `settingsPath` stays empty when nothing is to be saved.
	void LoadHostSettings(HostRun& host, std::string& settingsPath)
	{
		if (host.m_IsHeadless)
		{
			return;
		}

		char* preferencesFolder = SDL_GetPrefPath("PrismLab", "PrismLab");

		editor::Workspace& workspace = host.m_Application->m_Workspace;

		if (preferencesFolder == nullptr)
		{
			const char* const reason = SDL_GetError();
			CORE_LOG_WARNING("no folder for settings and autosaves: %s", reason);
			editor::LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"This run keeps no settings and writes no autosaves: the system gave no folder for them (%s)",
				reason
			);

			return;
		}

		settingsPath = std::string(preferencesFolder) + "settings.json";
		// the Outliner's scene file too: the folder an installed app starts in may not be writable
		workspace.m_OutlinerPanel.m_SceneFolder = preferencesFolder;

		// Autosave files go beside the settings, a folder the user can write to. A demo drives itself: no files.
		if (!host.m_Options.m_Workspace.m_IsScripted)
		{
			// stays 0 without a clock: the autosaves then skip the names earlier runs took
			SDL_Time startTime = 0;
			SDL_GetCurrentTime(&startTime);
			editor::EnableAutosave(workspace, preferencesFolder, static_cast<u64>(SDL_NS_TO_MS(startTime)));

			// Look for autosaves of a run that did not close cleanly. The question about them would stop a --tour-play tour,
			// so such a run leaves them for the next start.
			if (!host.m_Options.m_ShouldPlayTour)
			{
				editor::FindRecoveryOffers(workspace);
			}
		}

		SDL_free(preferencesFolder);

		if (!editor::LoadWorkspaceSettings(host.m_Registry, settingsPath.c_str(), workspace))
		{
			settingsPath.clear(); // nothing is saved at exit
		}

		host.m_KnownSettings = editor::ReadUserSettings(workspace);
	}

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

	// The idle redraw gate is on only in an interactive window with the frame limiter: never in a headless, scripted
	// (demo, tour,
	// self test) or frame-counted run (smoke, screenshot, timing report, benchmark), which must draw every frame.
	void ConfigureIdleRedraw(const HostRun& host, FrameLoop& loop)
	{
		const editor_host::HostArguments& options = host.m_Options;
		loop.m_DefaultIdleAfterFrames = loop.m_FrameLimiterConfig.m_IdleAfterFrames;
		loop.m_IsIdleRedrawAllowed = loop.m_FrameLimiterConfig.m_IsEnabled &&
			platform::IsIdleRedrawAllowed(
			{
				.m_IsHeadless = host.m_IsHeadless,
				.m_IsScripted = options.m_DemoName[0] != '\0' || options.m_IsSelfTest ||
					options.m_Workspace.m_TourPath[0] != '\0' || options.m_TourFramePrefix != nullptr ||
					options.m_SelfTestFramePrefix != nullptr,
				.m_CountsFrames = options.m_IsSmokeRun || options.m_ScreenshotPath != nullptr || options.m_ShouldReportTiming ||
					options.m_ZoneSummaryPath != nullptr,
				.m_IsBenchmark = options.m_ShouldDisableFrameLimit,
			});

		loop.m_IdleRedrawConfig.m_IsEnabled = loop.m_IsIdleRedrawAllowed;
	}

	// Edit > Preferences, live: the idle power-save (frame limiter idle rate and idle redraw gate), whether this frame
	// is throttled by it (the Performance HUD says so), and the UI scale. Called between frames, before the ImGui frame
	// starts.
	void ApplyPreferences(HostRun& host, FrameLoop& loop, bool hasInputEvent)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		// a tour that plays by itself has no input events: at the idle rate its steps would crawl
		const bool isTourDriving = editor::IsTourDriving(workspace);
		const bool isPowerSave = workspace.m_IsIdlePowerSaveEnabled && !isTourDriving;
		// no idle frame count is ever reached with the power-save off
		loop.m_FrameLimiterConfig.m_IdleAfterFrames =
			isPowerSave ? loop.m_DefaultIdleAfterFrames : std::numeric_limits<u32>::max();

		loop.m_IdleRedrawConfig.m_IsEnabled = isPowerSave && loop.m_IsIdleRedrawAllowed;
		workspace.m_IsIdleThrottled = isPowerSave && loop.m_FrameLimiterConfig.m_IsEnabled && !hasInputEvent &&
			loop.m_FrameLimiterState.m_UnchangedFrameCount >= loop.m_FrameLimiterConfig.m_IdleAfterFrames;

		// Once the tour has ended or the user has taken over, the on-screen keyboard is theirs again.
		if (host.m_Options.m_ShouldPlayTour && isTourDriving != loop.m_WasTourDriving)
		{
			SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, isTourDriving ? "0" : "auto");
			loop.m_WasTourDriving = isTourDriving;
		}

		const f32 setting = workspace.m_UIScaleSetting;

		if (!loop.m_HasSeenUIScaleSetting)
		{
			loop.m_HasSeenUIScaleSetting = true;
			loop.m_AppliedUIScaleSetting = setting;

			const bool isSettingValid = editor::IsValidUIScale(setting);
			const bool shouldCheckOption = isSettingValid && !host.m_IsHeadless;
			// the option is read only when the setting could be applied at all
			const bool shouldApplySetting = shouldCheckOption && !editor::IsValidUIScale(host.m_Options.m_UIScale);

			if (shouldApplySetting)
			{
				ApplyHostUIScale(*host.m_Application, host, setting);
			}
		}
		else if (setting != loop.m_AppliedUIScaleSetting || workspace.m_UIScaleChoiceCount != loop.m_UIScaleChoiceCount)
		{
			// Choosing the saved scale while --ui-scale is in effect does not change the setting, but the scale must still be
			// applied.
			loop.m_AppliedUIScaleSetting = setting;
			loop.m_UIScaleChoiceCount = workspace.m_UIScaleChoiceCount;
			loop.m_IsUIScaleSettingChanged = true;
			ApplyHostUIScale(*host.m_Application, host, setting);
		}
	}

	// Sleeps briefly between two checks of the window's events while nothing can be drawn.
	void RestWithoutDrawing()
	{
		SDL_Delay(BACKGROUND_WAIT_MILLISECONDS);
	}

	// A window that is minimized while the editor starts has no size, so no swapchain can be made for it: waits until it is
	// shown again. The events stay queued for the frame loop. A request to quit ends the wait and brings the window back, as
	// a quit of a minimized window does later (the question about unsaved changes must be seen).
	void WaitForWindowToBeShown(const HostRun& host)
	{
		SDL_Window* const window = host.m_Window.m_Window;
		SDL_PumpEvents();
		bool isMinimized = (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0;

		while (editor::IsStartWaitingForWindow(host.m_IsHeadless, isMinimized, SDL_HasEvent(SDL_EVENT_QUIT)))
		{
			RestWithoutDrawing();
			SDL_PumpEvents();
			isMinimized = (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0;
		}

		if (isMinimized && !host.m_IsHeadless)
		{
			SDL_RestoreWindow(window);
			SDL_SyncWindow(window);
		}
	}

	// Starts native Vulkan for the frame loop: the device, the swapchain and the UI backends. False (logged, and
	// m_HasNativeVulkanFailed set) when it cannot start.
	bool StartNativeVulkan(HostRun& host, EditorApplication& application, editor::EditorGPU& editorGpu)
	{
		const editor_host::HostArguments& options = host.m_Options;
		editor::AttachEditorGPUWindow(editorGpu, host.m_Window.m_Window);
		// A headless run's hidden window is never shown, so it does not wait for vsync: FIFO on an unmapped Wayland
		// surface waits for a frame callback that never comes.
		const bool shouldDisableVSync = options.m_ShouldDisableFrameLimit || host.m_IsHeadless;

		// Before the device too: it makes the surface of the window, and an Android window has none while the screen is dark.
		WaitForWindowToBeShown(host);
		bool isStarted = editor::EnsureEditorGPU(editorGpu);

		if (isStarted)
		{
			// Making the device takes long enough to minimize the window meanwhile.
			WaitForWindowToBeShown(host);
			isStarted = editor::InitializeVulkanUIHost
			(
				application.m_VulkanUi,
				host.m_Window.m_Window,
				editorGpu.m_Device,
				shouldDisableVSync
			);
		}

		// A frame sequence copies the swapchain image: a surface that cannot be copied (no TRANSFER_SRC usage, or a
		// format of another size than four bytes) cannot record, and a window that may fall back records on SDL
		// instead.
		const bool capturesFrames = options.m_TourFramePrefix != nullptr || options.m_SelfTestFramePrefix != nullptr;

		const bool isCopyable = editor::CanCaptureVulkanUIFrames(application.m_VulkanUi);

		if (isStarted && capturesFrames && !isCopyable)
		{
			CORE_LOG_WARNING("vulkan ui: this swapchain cannot be copied, so it cannot record a frame sequence");
			isStarted = false;
		}

		if (isStarted)
		{
			return true;
		}

		host.m_HasNativeVulkanFailed = true;

		if (host.m_Window.m_MayFallBackToSDL)
		{
			CORE_LOG_WARNING("vulkan ui: native Vulkan cannot start on this device; the editor starts again on SDL");
		}
		else
		{
			CORE_LOG_ERROR("vulkan ui: unified native Vulkan initialization failed");
		}

		return false;
	}

	// A run the command line drives copies and pastes in loop.m_PrivateClipboard, never on the system clipboard
	// (PrivateClipboard.h). Called after each start of the ImGui platform backend, which sets its own SDL hooks.
	void ApplyClipboardMode(const HostRun& host, FrameLoop& loop)
	{
		const char* const videoDriverName = SDL_GetCurrentVideoDriver();

		const editor::ClipboardMode mode = editor::ChooseClipboardMode(host.m_Options, videoDriverName);

		if (mode == editor::ClipboardMode::PRIVATE)
		{
			editor::InstallPrivateClipboard(ImGui::GetPlatformIO(), loop.m_PrivateClipboard);
		}
	}

	// Sets the frame loop up as it is when the first frame starts: frame target, background loads, frame limiter, GPU.
	bool InitializeFrameLoop(HostRun& host, FrameLoop& loop, reflect::PlotNames& plotNames)
	{
		CORE_ASSERT_MESSAGE
		(
			host.m_Application != nullptr && host.m_Jobs != nullptr &&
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
		const bool isLoadingInBackground = !host.m_IsHeadless && hasBackgroundQueue && options.m_DemoName[0] == '\0' &&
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

	// Destroys the native Vulkan GPU state in the one safe order: the canvas text and the panel descriptors first (they live on
	// the ImGui backend and the device), then the UI host, the panels' GPU objects, and the shader service and the device last.
	// Only GPU objects go: the workspace (document, undo history, panel requests) is CPU data, and a panel's picture is made
	// again from its request the next time it is asked for. `loadJobs` is the one the model viewer loads with.
	void DestroyNativeVulkanGPU(EditorApplication& application, jobs::JobSystem* loadJobs)
	{
		editor::EditorGPU& editorGpu = application.m_EditorGpu;
		render::WaitVulkanDeviceIdle(editorGpu.m_Device);
		// the canvas stops using the atlas, then its image and pipeline go while the ImGui Vulkan backend (which owns the
		// atlas descriptor set) and the device are still alive
		ui::SetMSDFText(application.m_Ui, nullptr, nullptr, nullptr);
		editor::ShutdownMSDFTextHost(application.m_MSDFText);
		editor::ReleaseVulkanPanelTexture(application.m_VulkanUi, application.m_ModelViewerVulkanTexture);
		editor::ReleaseVulkanPanelTexture(application.m_VulkanUi, application.m_StressVulkanTexture);
		editor::ReleaseVulkanPanelTexture(application.m_VulkanUi, application.m_PreviewVulkanTexture);
		editor::ShutdownVulkanUIHost(application.m_VulkanUi);
		editor::DestroyModelViewerGPU(application.m_ModelViewerGpu, editorGpu, loadJobs);
		editor::DestroyStressGPU(application.m_StressGPU, editorGpu);
		render::DestroyEditorPreview(application.m_EditorPreview);
		editor::DestroyEditorGPU(editorGpu);
	}

	// True when the UI host or the shared render device saw VK_ERROR_DEVICE_LOST.
	bool IsNativeVulkanLost(const HostRun& host)
	{
		const EditorApplication& application = *host.m_Application;

		const bool isRenderDeviceLost = render::IsVulkanDeviceLost(application.m_EditorGpu.m_Device);

		const bool isUiHostLost = application.m_VulkanUi.m_IsDeviceLost;

		const bool isRecoveryNeeded = editor::IsRecoveryNeeded(isUiHostLost, isRenderDeviceLost);

		return host.m_Window.m_IsNativeVulkan && isRecoveryNeeded;
	}

	// True when a loss is pending and cannot be repaired yet (editor::IsRecoveryWaitingForWindow).
	bool IsWaitingToRecover(const HostRun& host)
	{
		const bool isLost = IsNativeVulkanLost(host);
		const bool isMinimized = (SDL_GetWindowFlags(host.m_Window.m_Window) & SDL_WINDOW_MINIMIZED) != 0;

		return editor::IsRecoveryWaitingForWindow(isLost, isMinimized);
	}

	// Creates the device, the swapchain and the UI backends again, the way InitializeFrameLoop did the first time; true when the
	// editor can draw again.
	bool StartNativeVulkan(HostRun& host)
	{
		EditorApplication& application = *host.m_Application;
		editor::EditorGPU& editorGpu = application.m_EditorGpu;
		editorGpu.m_Context = { .m_Jobs = host.m_Jobs, .m_Allocator = host.m_Allocator };
		// DestroyEditorGPU reset it: without this a recovery falls back to automatic culling
		editorGpu.m_CullRequest = host.m_Options.m_CullRequest;
		editor::AttachEditorGPUWindow(editorGpu, host.m_Window.m_Window);
		// as in InitializeFrameLoop: a headless run's hidden window never waits for vsync
		const bool shouldDisableVSync = host.m_Options.m_ShouldDisableFrameLimit || host.m_IsHeadless;

		const bool isGPUReady = editor::EnsureEditorGPU(editorGpu);

		if (!isGPUReady)
		{
			return false;
		}

		return editor::InitializeVulkanUIHost
		(
			application.m_VulkanUi,
			host.m_Window.m_Window,
			editorGpu.m_Device,
			shouldDisableVSync
		);
	}

	// The panels name their pictures by the ids of descriptor sets of the old device (ReleaseVulkanPanelTexture freed them): none
	// is drawn until a new picture is made, and the counters that follow the renderers' picture counts start over with them.
	void ForgetPanelPictures(EditorApplication& application, FrameLoop& loop)
	{
		editor::Workspace& workspace = application.m_Workspace;
		editor::ModelViewerPanel& modelViewer = workspace.m_ModelViewerPanel;
		modelViewer.m_Texture = 0;
		modelViewer.m_TextureWidth = 0;
		modelViewer.m_TextureHeight = 0;
		editor::StressPanel& stress = workspace.m_StressPanel;
		stress.m_TextureId = 0;
		stress.m_TextureWidth = 0;
		stress.m_TextureHeight = 0;
		editor::ViewportSlot& slot = editor::GetViewport(workspace);
		slot.m_TextureId = 0;
		slot.m_Width = 0;
		slot.m_Height = 0;
		loop.m_SeenStressPictureCount = 0;
		loop.m_SeenModelViewerRenderCount = 0;
		loop.m_SeenPreviewRenderCount = 0;
	}

	// SDL lost what the textures of its renderer held, or the textures themselves: Direct3D after a driver reset, OpenGL ES after
	// Android took the context of an app in the background. The interface's own textures and the panels' pictures are all made
	// again in the next frame. Between two frames only: no recorded draw data may still name them.
	void RemakeRendererTextures(HostRun& host, FrameLoop& loop)
	{
		if (host.m_Window.m_IsNativeVulkan)
		{
			return; // draws without an SDL renderer
		}

		EditorApplication& application = *host.m_Application;
		ForgetPanelPictures(application, loop);
		editor::InvalidateModelViewerPicture(application.m_ModelViewerGpu);
		editor::InvalidateStressPicture(application.m_StressGPU);
		render::InvalidateEditorPreviewPicture(application.m_EditorPreview);
		ImGui_ImplSDLRenderer3_DestroyDeviceObjects(); // Dear ImGui asks for them again with the next draw data
		++loop.m_DeviceRecoveryCount;
		CORE_LOG_INFO("the window renderer was reset: its textures are made again (recovery %d)", loop.m_DeviceRecoveryCount);
	}

	// A test's stand-in for a driver that takes the process down while the device is made again: no destructor and no handler
	// runs.
	void CrashIfTheTestOrdersIt(const char* recoveryFailure)
	{
		if (recoveryFailure == nullptr)
		{
			return;
		}

		if (std::strcmp(recoveryFailure, CRASH_IN_RECOVERY_VALUE) == 0)
		{
			std::_Exit(CRASH_IN_RECOVERY_EXIT_CODE);
		}
	}

	// The Vulkan device was lost (a driver reset, a GPU hang, a removed GPU): destroys everything that lived on it and makes
	// the device, the swapchain and the UI backends again. The document and every panel's request stay; the panels' pictures
	// and the canvas text are made again from them. False when it could not be done (or the GPU keeps going away): the run ends
	// with the error.
	bool RecoverNativeVulkan(HostRun& host, FrameLoop& loop)
	{
		EditorApplication& application = *host.m_Application;

		if (loop.m_DeviceRecoveryCount >= MAX_DEVICE_RECOVERIES)
		{
			CORE_LOG_ERROR
			(
				"vulkan ui: the device was lost %d times in this run; the editor quits",
				loop.m_DeviceRecoveryCount + 1
			);

			return false;
		}

		CORE_LOG_WARNING
		(
			"vulkan ui: the device was lost; recreating the device, the swapchain and the GPU resources (the document is kept)"
		);

		// A frame copy still on the GPU, or read but not yet taken by the picture writer, goes with the device: the run reports
		// the capture as failed instead of leaving a numbered sequence with a hole and a success.
		bool isCaptureLost = !application.m_VulkanUi.m_CapturedPictures.empty();

		for (const editor::VulkanUIFrameSlot& slot : application.m_VulkanUi.m_Frames)
		{
			isCaptureLost = isCaptureLost || slot.m_Readback.m_IsPending;
		}

		if (isCaptureLost)
		{
			CORE_LOG_ERROR("vulkan ui: frame captures were still in flight when the device was lost; they are dropped");
			loop.m_HasScreenshotFailed = true;
		}

		editor::Workspace& workspace = application.m_Workspace;

		// The model on screen goes with the device, and one that waits for the Outliner's edits may not take its place.
		editor::ModelViewerPanel& viewer = workspace.m_ModelViewerPanel;
		const editor::OutlinerPanel& outliner = workspace.m_OutlinerPanel;

		if (editor::OutlinerNeedsItsModel(outliner, viewer.m_Request.m_ModelPath))
		{
			editor::ChooseModel(viewer, outliner.m_ModelKey);
		}

		const std::string textureCacheFolder = application.m_ModelViewerGpu.m_TextureCacheDirectory;
		DestroyNativeVulkanGPU(application, loop.m_LoadJobs);
		ForgetPanelPictures(application, loop);
		const char* const recoveryFailure = SDL_getenv(FAIL_DEVICE_RECOVERY_ENVIRONMENT);
		CrashIfTheTestOrdersIt(recoveryFailure);
		const bool isRecreationRefused = recoveryFailure != nullptr;
		bool isStarted = false;

		for (int attempt = 0; attempt < DEVICE_RECREATE_ATTEMPTS && !isStarted; ++attempt)
		{
			if (attempt > 0)
			{
				loop.m_FrameClock.m_SleepNanoseconds(loop.m_FrameClock.m_UserData, DEVICE_RECREATE_PAUSE_NANOSECONDS);
				DestroyNativeVulkanGPU(application, loop.m_LoadJobs);
				application.m_ModelViewerGpu.m_TextureCacheDirectory = textureCacheFolder;
			}

			isStarted = !isRecreationRefused && StartNativeVulkan(host);
		}

		if (!isStarted)
		{
			CORE_LOG_ERROR("vulkan ui: the device could not be created again after it was lost");
			application.m_VulkanUi.m_IsDeviceLost = true; // FinishRun reports the run as lost

			return false;
		}

		// after the attempts: each failed one destroys the GPU objects and this folder name with them
		application.m_ModelViewerGpu.m_TextureCacheDirectory = textureCacheFolder;
		InitializeCanvasMSDFTextVulkan(host);
		// the UI host started the ImGui platform backend again, with its SDL clipboard hooks
		ApplyClipboardMode(host, loop);
		++loop.m_DeviceRecoveryCount;
		CORE_LOG_INFO("vulkan ui: the device was recreated (recovery %d)", loop.m_DeviceRecoveryCount);

		return true;
	}

	// Only a headless run with an injected device loss: a scripted run writes no autosave otherwise, so no test could tell
	// whether one is written.
	void EnableTestAutosave(HostRun& host)
	{
		const char* const folder = SDL_getenv(TEST_AUTOSAVE_FOLDER_ENVIRONMENT);
		const bool isDeviceLossTest = host.m_IsHeadless && host.m_Options.m_InjectDeviceLossFrame > 0;

		if (folder == nullptr || !isDeviceLossTest)
		{
			return;
		}

		editor::Workspace& workspace = host.m_Application->m_Workspace;
		editor::EnableAutosave(workspace, folder, 0);
		workspace.m_Autosave.m_IsWrittenUnattended = true;
	}

	// --inject-device-loss N: after frame N the device is declared lost, on both the UI host and the render device, as a driver
	// reset would leave them; an SDL renderer sends the event it sends after a reset. Once per run.
	void InjectDeviceLossIfOrdered(HostRun& host, FrameLoop& loop)
	{
		const int frame = host.m_Options.m_InjectDeviceLossFrame;

		if (frame <= 0 || loop.m_HasInjectedDeviceLoss || loop.m_FrameCount + 1 < frame)
		{
			return;
		}

		loop.m_HasInjectedDeviceLoss = true;

		if (!host.m_Window.m_IsNativeVulkan)
		{
			SDL_Event event = {};
			event.type = SDL_EVENT_RENDER_DEVICE_RESET;
			MARK_UNUSED(SDL_PushEvent(&event));

			return;
		}

		editor::Workspace& workspace = host.m_Application->m_Workspace;

		if (workspace.m_Autosave.m_IsWrittenUnattended)
		{
			// the test's unsaved work
			MARK_UNUSED(workspace.m_Document->AddNode(0, workspace.m_GraphCenterWorld));
		}

		CORE_LOG_WARNING("vulkan ui: --inject-device-loss: the device is declared lost after frame %d", loop.m_FrameCount + 1);
		host.m_Application->m_VulkanUi.m_IsDeviceLost = true;
		render::InjectVulkanDeviceLoss(host.m_Application->m_EditorGpu.m_Device);
	}

#ifdef _WIN32
	// A marker event from the touchpad hook says how the next wheel event arrives; true when `event` was one.
	bool TakeWheelMarker(FrameLoop& loop, const SDL_Event& event)
	{
		const bool isMarker =
			loop.m_WheelMarkerEvent != 0 && event.type >= loop.m_WheelMarkerEvent && event.type - loop.m_WheelMarkerEvent < 4u;

		if (!isMarker)
		{
			return false;
		}

		const u32 markerFlags = event.type - loop.m_WheelMarkerEvent;
		loop.m_IsNextWheelPan = (markerFlags & 1u) != 0;
		loop.m_IsNextWheelHorizontal = (markerFlags & 2u) != 0;
		loop.m_NextWheelDelta = event.user.code;

		return true;
	}

	// Remembers a wheel event that the touchpad hook announced as a pan, once ImGui has queued it.
	void RecordWheelPanEvent(FrameLoop& loop, const SDL_Event& event, int previousInputCount)
	{
		const f32 expectedDelta = static_cast<f32>(loop.m_NextWheelDelta) / static_cast<f32>(editor::WHEEL_NOTCH_DELTA);

		const bool matchesMarker = loop.m_IsNextWheelHorizontal ?
			(event.wheel.x == expectedDelta && event.wheel.y == 0.0f)
																:
			(event.wheel.x == 0.0f && event.wheel.y == expectedDelta);

		if (loop.m_IsNextWheelPan && matchesMarker)
		{
			editor::RecordQueuedWheelPan(loop.m_WheelInput, previousInputCount);
		}

		loop.m_IsNextWheelPan = false;
		loop.m_NextWheelDelta = 0;
	}
#endif

#if defined(__ANDROID__) || defined(__OHOS__)
	// The system back key (GoBack); true when `event` was that key.
	bool HandleBackKey(editor_host::BackKeyState& state, const SDL_Event& event, editor::Workspace& workspace)
	{
		if (!editor_host::IsBackKeyPress(state, event))
		{
			return false;
		}

		editor::GoBack(workspace);

		return true;
	}
#endif

	// Gives the event to ImGui; on Windows it also notes a wheel event that the touchpad hook announced as a pan.
	void ForwardToImGui(FrameLoop& loop, const SDL_Event& event)
	{
#ifdef _WIN32
		const int previousInputCount = editor::QueuedInputEventCount();
#endif
		ImGui_ImplSDL3_ProcessEvent(&event);

		if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat)
		{
			const SDL_Keycode typed = SDL_GetKeyFromScancode(event.key.scancode, event.key.mod, false);
			editor_host::AddTypedPeriod(event.key.key, typed, ImGui::GetIO());
		}

#ifdef _WIN32
		if (event.type == SDL_EVENT_MOUSE_WHEEL)
		{
			RecordWheelPanEvent(loop, event, previousInputCount);
		}
#else
		MARK_UNUSED(loop);
#endif
	}

	// The window close request.
	void HandleQuitEvent(HostRun& host, FrameLoop& loop)
	{
#ifdef __ANDROID__
		// the activity is going away and waits for this thread: nothing can be asked, so keep the unsaved changes
		editor::WriteRecoveryFilesNow(host.m_Application->m_Workspace);
		loop.m_IsRunning = false;
#else
		// With unsaved changes the editor asks first and quits later through m_IsQuitRequested; a minimized window comes back
		// so that the question can be seen.
		MARK_UNUSED(loop);

		const bool isDiscarded = editor::RequestDiscard(host.m_Application->m_Workspace, editor::DiscardAction::QUIT, "");

		if (isDiscarded)
		{
			return;
		}

		const bool isMinimized = (SDL_GetWindowFlags(host.m_Window.m_Window) & SDL_WINDOW_MINIMIZED) != 0;

		if (isMinimized)
		{
			SDL_RestoreWindow(host.m_Window.m_Window);
		}
#endif
	}

	// Writes the dock layout now. ImGui writes it some seconds after a change, and a stopped app may not run that long.
	void SaveDockLayout()
	{
		if (ImGui::GetCurrentContext() == nullptr)
		{
			return;
		}

		const char* const layoutFile = ImGui::GetIO().IniFilename;
		// before the first frame ImGui has not read the file yet, and saving would empty it
		const bool isLayoutRead = ImGui::GetFrameCount() > 0;

		if (layoutFile != nullptr && isLayoutRead)
		{
			ImGui::SaveIniSettingsToDisk(layoutFile);
		}
	}

	void RunLifecycleStep(HostRun& host, editor::LifecycleStep step)
	{
		if (step == editor::LifecycleStep::SAVE_UNSAVED_WORK)
		{
			editor::WriteRecoveryFilesNow(host.m_Application->m_Workspace);
		}
		else if (step == editor::LifecycleStep::SAVE_SETTINGS)
		{
			SaveHostSettings(host);
			SaveDockLayout();
		}
		else if (step == editor::LifecycleStep::RELEASE_SURFACE)
		{
			// Android destroys the window's surface in the background: the swapchain and the surface go now (both events,
			// because a paused app may see them only after it is back) and the next frame makes them again.
			editor::ReleaseVulkanUISurface(host.m_Application->m_VulkanUi);
		}
	}

	// The saves of a lifecycle event (the unsaved work and the settings), run from the event watch (Editor/LifecycleWatch.h).
	// The surface release is not among them: it stays with HandleEvent.
	void SaveForLifecycleEvent(editor::LifecycleEvent lifecycleEvent, void* userData)
	{
		HostRun& host = *static_cast<HostRun*>(userData);
		const editor::LifecycleActions lifecycleActions = editor::LifecycleActionsFor(lifecycleEvent, false);

		for (const editor::LifecycleStep step : lifecycleActions.m_Steps)
		{
			RunLifecycleStep(host, step);
		}
	}

	// A key, button, wheel, finger, text or dropped file that came through the window; the tour's pointer makes none.
	bool IsUserPress(u32 eventType)
	{
		switch (eventType)
		{
			case SDL_EVENT_KEY_DOWN:
			case SDL_EVENT_TEXT_INPUT:
			case SDL_EVENT_MOUSE_BUTTON_DOWN:
			case SDL_EVENT_MOUSE_WHEEL:
			case SDL_EVENT_FINGER_DOWN:
			case SDL_EVENT_DROP_FILE: return true;

			default: return false;
		}
	}

	// One SDL event: the lifecycle steps, the system back key, touch gestures, then ImGui.
	void HandleEvent(HostRun& host, FrameLoop& loop, const SDL_Event& event, bool& hasInputEvent)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
#ifdef _WIN32
		if (TakeWheelMarker(loop, event))
		{
			return;
		}
#endif
		// The saves and the surface release for the lifecycle events, in the order LifecycleActionsFor gives (the save first:
		// the release waits for the GPU without a limit and must not hold the save back).
		const editor::LifecycleEvent lifecycleEvent = editor_host::ClassifyLifecycleEvent(event.type);
		const editor::LifecycleActions lifecycleActions =
			editor::LifecycleActionsFor(lifecycleEvent, host.m_Window.m_IsNativeVulkan);

		for (const editor::LifecycleStep step : lifecycleActions.m_Steps)
		{
			RunLifecycleStep(host, step);
		}

		// The tour's pointer feeds Dear ImGui directly, so a press that arrives here comes from the user: questions and
		// autosaves are allowed again.
		if (IsUserPress(event.type))
		{
			workspace.m_Options.m_IsTourAutoPlayed = false;
		}

		if (event.type == SDL_EVENT_WILL_ENTER_BACKGROUND)
		{
			loop.m_IsBackgrounded = true;
		}
		else if (event.type == SDL_EVENT_DID_ENTER_FOREGROUND)
		{
			loop.m_IsBackgrounded = false;
			loop.m_PreviousMicros = 0;
		}
#if defined(__ANDROID__) || defined(__OHOS__)
		if (HandleBackKey(loop.m_BackKey, event, workspace))
		{
			return;
		}
#endif
		hasInputEvent = true;

		if (editor_host::HandleTouch(loop.m_Touch, event, ImGui::GetIO(), workspace))
		{
			return; // consumed by a two-finger gesture
		}

		ForwardToImGui(loop, event);

		if (event.type == SDL_EVENT_QUIT)
		{
			HandleQuitEvent(host, loop);
		}

		// The window moved to a display with another scale: without --ui-scale the UI follows it (from the unscaled style
		// again, so the scales never multiply).
		const f32 userScale = host.m_Application->m_Workspace.m_UIScaleSetting;

		const bool isHostScaleValid = editor::IsValidUIScale(host.m_Options.m_UIScale);
		// a setting of an earlier run does not take the place of --ui-scale
		const bool isUserScaleValid =
			editor::IsValidUIScale(userScale) && (!isHostScaleValid || loop.m_IsUIScaleSettingChanged);

		// On a phone the system bars are known only after the window exists, and they can move: the scale must fit the area
		// they leave.
		const bool isScaleSourceChanged = event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED ||
			(IS_APP_PACKAGE && event.type == SDL_EVENT_WINDOW_SAFE_AREA_CHANGED);

		if (isScaleSourceChanged && !host.m_IsHeadless && (!isHostScaleValid || isUserScaleValid))
		{
			ApplyHostUIScale(*host.m_Application, host, userScale);
		}

		if (event.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED ||
			event.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED)
		{
			RefreshFrameLimiterTarget(host, loop);
		}

		if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED && host.m_Window.m_IsNativeVulkan)
		{
			editor::MarkVulkanSwapchainDirty(host.m_Application->m_VulkanUi);
		}

		if (editor_host::AreRendererTexturesLost(event))
		{
			RemakeRendererTextures(host, loop);
		}
	}

	// Handles every event SDL has queued; `hasInputEvent` says whether the user did anything.
	void PumpEvents(HostRun& host, FrameLoop& loop, bool& hasInputEvent)
	{
		SDL_Event event;

		while (SDL_PollEvent(&event))
		{
			HandleEvent(host, loop, event, hasInputEvent);
		}
	}

	// The start of a frame: touch timers, frame timing and the self test's or the demo's step before the frame.
	FrameInfo BeginFrame(HostRun& host, FrameLoop& loop)
	{
		const editor_host::HostArguments& options = host.m_Options;
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		editor_host::ApplyLongPress(editor::UpdateTouchTime(loop.m_Touch, SDL_GetTicks()), ImGui::GetIO(), workspace);

		FrameInfo frame;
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

	// A tour recording (--tour-frames) or a --tour-play run takes its next step once the shown step has stood
	// TOUR_STEP_FRAME_INTERVAL frames with its pointer command played. Frames while the pointer acts are not counted, so a
	// tour without pointer commands steps on frames 121, 241 and so on. A pointer command that cannot find its widget
	// writes a line to the Log and the recording goes on.
	void AdvanceTourRecording(HostRun& host, FrameLoop& loop)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		const bool isAdvancing = editor_host::IsTourSteppingAlone(host.m_Options, workspace.m_Options);

		if (!isAdvancing || loop.m_FrameCount <= 1)
		{
			return;
		}

		const bool isPointerIdle = editor::IsTourPointerIdle(workspace.m_TourPointer, workspace.m_Tour);

		if (!isPointerIdle)
		{
			return;
		}

		++loop.m_TourFramesSinceStep;

		if (loop.m_TourFramesSinceStep < TOUR_STEP_FRAME_INTERVAL)
		{
			return;
		}

		loop.m_TourFramesSinceStep = 0;

		// A step can end the tour, by a new document for example, or start another one, which waits for an answer about unsaved
		// changes. No step comes after that, so nothing would end the recording.
		const bool isTourStopped = workspace.m_Tour.m_Status == editor::TourStatus::IDLE ||
			workspace.m_Tour.m_Status == editor::TourStatus::NEEDS_SAVE_DECISION;

		if (isTourStopped && host.m_Options.m_TourFramePrefix != nullptr)
		{
			CORE_LOG_WARNING("tour recording failed: the tour was stopped before its last step was recorded");

			loop.m_HasScreenshotFailed = true;

			return;
		}

		if (workspace.m_Tour.m_Status != editor::TourStatus::RUNNING)
		{
			return;
		}

		if (!editor::TourNext(workspace.m_Tour, *workspace.m_Document))
		{
			CORE_LOG_WARNING("tour recording failed: %s", workspace.m_Tour.m_Error.c_str());

			loop.m_HasScreenshotFailed = true;

			return;
		}

		// which frame each step starts on, for the chapters of an encoded video
		const u32 frame = static_cast<u32>(loop.m_FrameCount);
		CORE_LOG_INFO("tour step %u at frame %u", workspace.m_Tour.m_ShownStep, frame);

		// A pointer step acts on what the step before left selected; other steps start with nothing selected.
		const editor::TourStep* step = editor::ShownTourStep(workspace.m_Tour);
		const bool isPointerStep = step != nullptr && editor::IsTourPointerCommand(step->m_Command);

		if (!isPointerStep)
		{
			ui::ClearSelection(workspace.m_Canvas);
		}
	}

	// Starts the backends' frames and ImGui's own; a tour recording takes its next step and the tour's pointer plays in
	// between.
	void StartImGuiFrame(HostRun& host, FrameLoop& loop)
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

		AdvanceTourRecording(host, loop);
		// After the backend, which may have queued the real mouse: while the tour's pointer acts, its events must come last.
		editor::TourPointerBeforeFrame(workspace, ImGui::GetIO());
		ImGui::NewFrame();
	}

	// What the first window of the frame needs: the wheel totals, the system bars, the self test's caption bar.
	void PrepareFrameWindows(HostRun& host, FrameLoop& loop)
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
		ReserveSystemBars(host.m_Window.m_Window);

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
				SELF_TEST_CAPTION_HEIGHT,
				ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings
			);

			ImGui::End();
		}
	}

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

	// SDL calls this when the user chooses a file or cancels, possibly on another thread.
	void OnFileChosen(void* userdata, const char* const* fileList, int)
	{
		FileDialogResult& result = *static_cast<FileDialogResult*>(userdata);
		const std::lock_guard<std::mutex> lock(result.m_Mutex);
		result.m_IsOpen = false;

		if (fileList == nullptr) // an error; an empty list is a cancel
		{
			// SDL keeps the message per thread: it is read on this one
			const char* reason = SDL_GetError();

			result.m_Error = reason[0] != '\0' ? reason : "no reason reported";
		}
		else if (fileList[0] != nullptr)
		{
			result.m_Path = fileList[0];
			result.m_IsReady = true;
		}
	}

	// Shows the dialog for a file request taken from the workspace.
	void ShowFileDialog(editor::FileRequest request, SDL_Window* window, FileDialogResult& fileDialog)
	{
		CORE_ASSERT_MESSAGE(request != editor::FileRequest::NONE, "a dialog is shown for a request");

		static const SDL_DialogFileFilter MATERIALX_FILTERS[] =
		{
			{ "MaterialX (*.mtlx)", "mtlx" },
		};

		static const SDL_DialogFileFilter DOCUMENT_FILTERS[] =
		{
			{ "PrismLab document (*.prismdoc)",
				editor::DOCUMENT_FILE_EXTENSION },
		};

		switch (request)
		{
			case editor::FileRequest::IMPORT_MATERIALX:
				SDL_ShowOpenFileDialog(OnFileChosen, &fileDialog, window, MATERIALX_FILTERS, 1, nullptr, false);

				break;
			case editor::FileRequest::OPEN_DOCUMENT:
				SDL_ShowOpenFileDialog(OnFileChosen, &fileDialog, window, DOCUMENT_FILTERS, 1, nullptr, false);

				break;
			case editor::FileRequest::SAVE_DOCUMENT:
				SDL_ShowSaveFileDialog(OnFileChosen, &fileDialog, window, DOCUMENT_FILTERS, 1, "material.prismdoc");

				break;
			default: SDL_ShowSaveFileDialog(OnFileChosen, &fileDialog, window, MATERIALX_FILTERS, 1, "material.mtlx"); break;
		}
	}

	// Takes the workspace's file request, if any, and shows its dialog when none is open.
	void StartFileDialog(HostRun& host, FileDialogResult& fileDialog)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;

		if (workspace.m_FileRequest == editor::FileRequest::NONE)
		{
			return;
		}

		editor::FileRequest request = editor::FileRequest::NONE;
		{
			const std::lock_guard<std::mutex> lock(fileDialog.m_Mutex);
			// One dialog at a time; an unread answer still needs the fields a new dialog would write over.
			request = editor::TakeFileRequest(workspace, fileDialog.m_IsOpen || fileDialog.m_IsReady);

			if (request != editor::FileRequest::NONE)
			{
				fileDialog.m_IsOpen = true;
				fileDialog.m_Request = request;
				fileDialog.m_DocumentSerial = workspace.m_DocumentSerial;
			}
		}
		// Shown without the lock: SDL calls the callback from inside the call when it cannot show a dialog.
		if (request != editor::FileRequest::NONE)
		{
			ShowFileDialog(request, host.m_Window.m_Window, fileDialog);
		}
	}

	// Acts on the answer of a file dialog, if one came: logs its failure, or imports, exports, opens or saves the file.
	void HandleFileDialogAnswer(editor::Workspace& workspace, FileDialogResult& fileDialog)
	{
		std::string chosenPath;
		editor::FileRequest chosenRequest = editor::FileRequest::NONE;
		u32 chosenDocumentSerial = 0;
		std::string dialogError;
		{
			const std::lock_guard<std::mutex> lock(fileDialog.m_Mutex);
			dialogError.swap(fileDialog.m_Error);

			if (fileDialog.m_IsReady)
			{
				chosenPath = fileDialog.m_Path;
				chosenRequest = fileDialog.m_Request;
				chosenDocumentSerial = fileDialog.m_DocumentSerial;
				fileDialog.m_IsReady = false;
			}
		}

		if (!dialogError.empty())
		{
			CORE_LOG_ERROR("file dialog failed: %s", dialogError.c_str());
			editor::LogToWorkspace(workspace, editor::LogLevel::ERR, "File dialog failed: %s", dialogError.c_str());
		}

		if (chosenRequest == editor::FileRequest::IMPORT_MATERIALX)
		{
			if (editor::IsReplacementStillAllowed(workspace, editor::DiscardAction::IMPORT_MATERIALX))
			{
				editor::ImportMaterialXFile(workspace, chosenPath.c_str());
			}
		}
		else if (chosenRequest == editor::FileRequest::EXPORT_MATERIALX)
		{
			if (editor::IsSaveStillAllowed(workspace, chosenDocumentSerial))
			{
				editor::ExportMaterialXFile(workspace, editor::AddMissingExtension(chosenPath, ".mtlx").c_str());
			}
		}
		else if (chosenRequest == editor::FileRequest::OPEN_DOCUMENT)
		{
			if (editor::IsReplacementStillAllowed(workspace, editor::DiscardAction::OPEN_DOCUMENT))
			{
				editor::OpenDocumentFromPath(workspace, chosenPath.c_str());
			}
		}
		else if (chosenRequest == editor::FileRequest::SAVE_DOCUMENT)
		{
			if (editor::IsSaveStillAllowed(workspace, chosenDocumentSerial))
			{
				editor::SaveDocumentToPath(workspace, editor::AddMissingExtension(chosenPath, ".prismdoc").c_str());
			}
		}
	}

	// Renders the Model Viewer panel's picture, when the panel wants one, and hands the texture to the panel.
	void UpdateModelViewerPicture(HostRun& host, FrameLoop& loop)
	{
		EditorApplication& application = *host.m_Application;
		editor::Workspace& workspace = application.m_Workspace;
		editor::ModelViewerGPU& modelViewerGpu = application.m_ModelViewerGpu;
		editor::ModelViewerPanel& modelViewer = workspace.m_ModelViewerPanel;

		// "Discard edits and show the model" in the Outliner loads the model even while another tab hides the viewer.
		const bool isModelAllowed = workspace.m_OutlinerPanel.m_IsModelChangeAllowed;

		if (!modelViewer.m_WantsPicture && !isModelAllowed)
		{
			return;
		}

		const u64 renderCountBefore = modelViewerGpu.m_RenderCount;
		modelViewer.m_MaterialDocumentSerial = workspace.m_DocumentSerial;
		SDL_Texture* modelPicture = editor::UpdateModelViewerGPU
		(
			modelViewerGpu,
			application.m_EditorGpu,
			host.m_Window.m_Renderer,
			modelViewer,
			workspace.m_Document->Material(),
			&workspace.m_OutlinerPanel,
			loop.m_LoadJobs
		);

		// Read before another picture renders on the shared device and replaces the device's last GPU time.
		if (modelViewerGpu.m_RenderCount != renderCountBefore &&
			modelViewerGpu.m_Viewer.m_Device != nullptr)
		{
			modelViewerGpu.m_GpuMilliseconds = static_cast<f32>(modelViewerGpu.m_Viewer.m_Device->m_LastFrameGpuMilliseconds);
		}

		if (host.m_Window.m_IsNativeVulkan)
		{
			const u64 textureId = modelViewerGpu.m_HasPicture
				? editor::SyncVulkanPanelTexture(
																	application.m_VulkanUi,
																	application.m_ModelViewerVulkanTexture,
																	application.m_EditorGpu.m_Device,
																	modelViewerGpu.m_Viewer.m_ColorTarget
																)
															  : 0;
			modelViewer.m_Texture = textureId;
			modelViewer.m_IsRendererAvailable = modelViewerGpu.m_IsReady;
			modelViewer.m_TextureWidth = textureId != 0 ? modelViewerGpu.m_Width : 0;
			modelViewer.m_TextureHeight = textureId != 0 ? modelViewerGpu.m_Height : 0;
		}
		else
		{
			modelViewer.m_Texture = static_cast<u64>(reinterpret_cast<std::uintptr_t>(modelPicture));

			modelViewer.m_IsRendererAvailable = modelViewerGpu.m_IsReady;
			modelViewer.m_TextureWidth = modelPicture ? modelViewerGpu.m_Width : 0;
			modelViewer.m_TextureHeight = modelPicture ? modelViewerGpu.m_Height : 0;
		}
	}

	// Renders the stress scene's 3D picture, when the panel wants one.
	void UpdateStressPicture(HostRun& host)
	{
		EditorApplication& application = *host.m_Application;
		editor::StressPanel& stress = application.m_Workspace.m_StressPanel;

		if (!stress.m_WantsPicture)
		{
			return;
		}

		// The renderer's 3D picture of the stress scene (StressGPU.h), shown in the panel, the Viewport or both. It is
		// rendered at the size it is shown at (the panel's picture area or the Viewport).
		const editor::ViewportSlot& slot = editor::GetViewport(application.m_Workspace);
		SDL_Texture* picture = editor::UpdateStressGPU
		(
			application.m_StressGPU,
			application.m_EditorGpu,
			host.m_Window.m_Renderer,
			stress,
			editor::StressPictureRequest(stress, slot.m_PanelWidth, slot.m_PanelHeight)
		);

		if (host.m_Window.m_IsNativeVulkan)
		{
			const u64 textureId = application.m_StressGPU.m_HasPicture
				? editor::SyncVulkanPanelTexture(
																			 application.m_VulkanUi,
																			 application.m_StressVulkanTexture,
																			 application.m_EditorGpu.m_Device,
																			 application.m_StressGPU.m_Renderer.m_ColorTarget
																		 )
																	   : 0;
			stress.m_TextureId = textureId;
			stress.m_PictureStats = application.m_StressGPU.m_Stats;
			stress.m_TextureWidth = textureId != 0 ? application.m_StressGPU.m_Width : 0;
			stress.m_TextureHeight = textureId != 0 ? application.m_StressGPU.m_Height : 0;
		}
		else
		{
			stress.m_TextureId = static_cast<u64>(reinterpret_cast<std::uintptr_t>(picture));
			stress.m_PictureStats = application.m_StressGPU.m_Stats;
			stress.m_TextureWidth = picture ? application.m_StressGPU.m_Width : 0;
			stress.m_TextureHeight = picture ? application.m_StressGPU.m_Height : 0;
		}
	}

	// Writes a new shader failure to the Log panel (each failure once).
	void LogMaterialShaderFailure(
		FrameLoop& loop,
		editor::Workspace& workspace,
		const editor::MaterialResult& material,
		const std::string& programError
	)
	{
		const bool isNewShaderFailure =
			loop.m_LoggedShaderFailureVersion != material.m_Version ||
			loop.m_LoggedShaderError != programError;

		if (!isNewShaderFailure)
		{
			return;
		}

		editor::LogToWorkspace(workspace, editor::LogLevel::ERR, "Material shader failed: %s", programError.c_str());

		loop.m_LoggedShaderFailureVersion = material.m_Version;
		loop.m_LoggedShaderError = programError;
	}

	// Updates the renderer's live picture of the material into the Viewport slot (Source/Render/EditorPreview.h): a
	// new HLSL version recompiles in the background, value edits rewrite the parameter block, no GPU or DXC keeps the CPU
	// placeholder in the panel.
	void UpdateMaterialPreview(
		HostRun& host,
		FrameLoop& loop,
		editor::ViewportSlot& slot,
		const editor::MaterialResult& material
	)
	{
		CORE_ASSERT_MESSAGE(material.m_Version != 0, "a preview needs a compiled material version");
		EditorApplication& application = *host.m_Application;
		editor::Workspace& workspace = application.m_Workspace;
		render::EditorPreview& editorPreview = application.m_EditorPreview;
		slot.m_OverlayText[0] = '\0';
		render::EditorPreviewInput input;
		editor::ControlPreviewView(loop.m_PreviewView, input.m_Shape, slot.m_Input);
		input.m_Version = material.m_Version;
		input.m_Hlsl = &material.m_Hlsl;
		input.m_AlphaMode = material.m_AlphaMode;
		input.m_Parameters = &material.m_Parameters;
		input.m_ParameterPlaces = &material.m_ParameterPlaces;
		input.m_Yaw = loop.m_PreviewView.m_Yaw;
		input.m_Camera = loop.m_PreviewView.m_Camera;
		input.m_TargetWidth = slot.m_PanelWidth;
		input.m_TargetHeight = slot.m_PanelHeight;
		render::MaterialProgramState programState = render::MaterialProgramState::EMPTY;
		const std::string* programError = nullptr;
		SDL_Texture* texture = editor::UpdateEditorPreviewGPU
		(
			application.m_EditorGpu,
			editorPreview,
			host.m_Window.m_Renderer,
			input,
			programState,
			programError
		);

		// The preview keeps its last good shader and picture across documents: another document's are not shown,
		// so a new one starts from the placeholder until a shader of its own is ready.
		if (programState == render::MaterialProgramState::READY)
		{
			loop.m_PreviewDocumentSerial = workspace.m_DocumentSerial;
		}

		const bool isPictureOfThisDocument = loop.m_PreviewDocumentSerial == workspace.m_DocumentSerial;

		if (host.m_Window.m_IsNativeVulkan)
		{
			const u64 textureId = isPictureOfThisDocument && editorPreview.m_RenderCount > 0
				? editor::SyncVulkanPanelTexture(
					  application.m_VulkanUi,
					  application.m_PreviewVulkanTexture,
					  application.m_EditorGpu.m_Device,
					  editorPreview.m_Preview.m_Renderer.m_ColorTarget
				  )
				: 0;
			slot.m_TextureId = textureId;
			slot.m_Width = textureId != 0 ? editorPreview.m_Width : 0;
			slot.m_Height = textureId != 0 ? editorPreview.m_Height : 0;
		}
		else
		{
			if (!isPictureOfThisDocument)
			{
				texture = nullptr;
			}

			slot.m_TextureId = static_cast<u64>(reinterpret_cast<std::uintptr_t>(texture));
			slot.m_Width = texture ? editorPreview.m_Width : 0;
			slot.m_Height = texture ? editorPreview.m_Height : 0;
		}

		const bool isProgramFailed = programState == render::MaterialProgramState::FAILED;
		bool hasProgramError = false;

		if (isProgramFailed)
		{
			hasProgramError = !programError->empty();
		}

		if (hasProgramError)
		{
			std::snprintf(slot.m_OverlayText, sizeof slot.m_OverlayText, "%s", programError->c_str());
		}

		slot.m_MaterialProgramState = programState;
		slot.m_HasMaterialPipeline =
			isPictureOfThisDocument &&
			!core::IsNullHandle(editorPreview.m_Program.m_Pipelines.m_LitPipeline);

		if (programState == render::MaterialProgramState::FAILED)
		{
			LogMaterialShaderFailure(loop, workspace, material, *programError);
		}

		if (editorPreview.m_IsReady && loop.m_FrameCount % FRAME_GRAPH_REFRESH_FRAMES == 0)
		{
			// the renderer's own plan of its last frame replaces the demo graph in the Frame Graph panel
			editor::RefreshLiveFrameGraph(workspace.m_FrameGraphPanel, editorPreview.m_Preview.m_Renderer.m_FrameGraph);
		}
	}

	// Updates the panels' GPU pictures and what the Viewport shows: the stress scene, the material preview, or nothing.
	void UpdatePanelPictures(HostRun& host, FrameLoop& loop)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		editor::ViewportSlot& slot = editor::GetViewport(workspace);
		UpdateModelViewerPicture(host, loop);
		UpdateStressPicture(host);
		const editor::StressPanel& stress = workspace.m_StressPanel;
		// A hidden Stress panel does not step or render (m_WantsPicture is false): its last picture would stay frozen in the
		// Viewport.
		const bool isStressPictureLive = stress.m_ShowsInViewport && stress.m_WantsPicture;
		const bool stressInViewport = isStressPictureLive && stress.m_TextureId != 0;
		// Only a material preview below says anything about a shader.
		slot.m_MaterialProgramState = render::MaterialProgramState::EMPTY;
		slot.m_HasMaterialPipeline = false;
		slot.m_IsStressPicture = stressInViewport;

		if (stressInViewport)
		{
			slot.m_TextureId = stress.m_TextureId;
			slot.m_Width = stress.m_TextureWidth;
			slot.m_Height = stress.m_TextureHeight;
			std::memcpy(slot.m_OverlayText, stress.m_OverlayText, sizeof(slot.m_OverlayText));
		}
		else if (const editor::MaterialResult* material = workspace.m_Document->Material();
				 material != nullptr && material->m_Version != 0)
		{
			UpdateMaterialPreview(host, loop, slot, *material);
		}
		else
		{
			// Nothing to render, such as in an empty scene: the picture of an earlier frame must not stay.
			slot.m_TextureId = 0;
			slot.m_Width = 0;
			slot.m_Height = 0;
			slot.m_OverlayText[0] = '\0';
		}
	}

	// Draws the self test's caption (case name and result) and a marker at the pointer on top of the frame.
	void DrawSelfTestCaption(const editor::SelfTest& selftest, const FrameInfo& frame)
	{
		CORE_ASSERT_MESSAGE(frame.m_SelfTest.m_Name != nullptr, "a caption needs a running case");
		ImDrawList* const draw = ImGui::GetForegroundDrawList();
		const ImGuiIO& input = ImGui::GetIO();
		const float captionWidth = std::max(100.0f, input.DisplaySize.x - 32.0f);
		draw->AddRectFilled
		(
			ImVec2(8.0f, 8.0f),
			ImVec2(input.DisplaySize.x - 8.0f, SELF_TEST_CAPTION_HEIGHT - 2.0f),
			IM_COL32(0, 0, 0, 220),
			4.0f
		);

		const char* result = "RUNNING";

		if (frame.m_IsCaseFinished)
		{
			result = selftest.m_FailedCount == frame.m_FailedCountBefore ? "PASS" : "FAIL";
		}

		const std::string caption = std::string(result) + "  " + frame.m_SelfTest.m_Name;
		draw->AddText
		(
			ImGui::GetFont(),
			20.0f,
			ImVec2(16.0f, 14.0f),
			IM_COL32(255, 255, 255, 255),
			caption.c_str(),
			nullptr,
			captionWidth
		);

		if (input.MousePos.x >= 0.0f && input.MousePos.y >= 0.0f && input.MousePos.x < input.DisplaySize.x &&
			input.MousePos.y < input.DisplaySize.y)
		{
			const bool isPressed = input.MouseDown[0] || input.MouseDown[1] || input.MouseDown[2];
			draw->AddCircleFilled(input.MousePos, 9.0f, isPressed ? IM_COL32(255, 100, 40, 240) : IM_COL32(255, 255, 255, 220));

			draw->AddCircle(input.MousePos, 9.0f, IM_COL32(0, 0, 0, 255), 0, 2.0f);
			std::string buttons;

			if (input.MouseDown[0])
			{
				buttons += "L";
			}

			if (input.MouseDown[1])
			{
				buttons += "R";
			}

			if (input.MouseDown[2])
			{
				buttons += "M";
			}

			draw->AddText
			(
				ImVec2(input.MousePos.x + 12.0f, input.MousePos.y + 8.0f),
				IM_COL32(255, 120, 50, 255),
				buttons.c_str()
			);
		}
	}

	// After the frame: the self test's checks, the hover countdown and the caption.
	void FinishSelfTestFrame(HostRun& host, FrameLoop& loop, FrameInfo& frame)
	{
		CORE_ASSERT_MESSAGE(loop.m_SelfTestHoverFrames >= 0, "the hover countdown never goes below zero");

		if (host.m_Options.m_IsSelfTest && !frame.m_IsHoverFrame)
		{
			editor::SelfTestAfterFrame(loop.m_SelfTest, host.m_Application->m_Workspace);
		}

		frame.m_IsCaseFinished =
			!frame.m_IsHoverFrame && frame.m_SelfTest.m_Name != nullptr && loop.m_SelfTest.m_FrameInTest == 0;
		const ImGuiIO& io = ImGui::GetIO();

		if (frame.m_IsHoverFrame)
		{
			--loop.m_SelfTestHoverFrames;
		}
		else if (frame.m_SelfTest.m_Name != nullptr && !frame.m_IsCaseFinished &&
				 (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f) && !io.MouseDown[0] && !io.MouseDown[1] &&
				 !io.MouseDown[2])
		{
			loop.m_SelfTestHoverFrames = SELF_TEST_HOVER_FRAMES;
		}

		if (frame.m_SelfTest.m_Name != nullptr)
		{
			DrawSelfTestCaption(loop.m_SelfTest, frame);
		}
	}

	const char* CullingPathName(bool usesGpuCulling)
	{
		return usesGpuCulling ? "gpu" : "cpu";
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

	// Where the frames run, for the Performance panel: adapter, backend, output size, UI scale, thermal state and memory.
	void FillPerformanceContext(const HostRun& host, const FrameLoop& loop, editor::PerformanceContext& context)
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
		FormatCullingPaths(*host.m_Application, context.m_Culling, static_cast<u32>(sizeof(context.m_Culling)));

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

	// Renders ImGui's draw data into the window's renderer; returns the CPU time of the frame so far, the UI's
	// draw recording included. The waits for the GPU and the display are not in it, nor is the present.
	f32 RenderImGuiFrame(HostRun& host, FrameLoop& loop, const FrameInfo& frame)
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
			InjectDeviceLossIfOrdered(host, loop);
		}
		else
		{
			SDL_Renderer* renderer = host.m_Window.m_Renderer;
			SDL_SetRenderDrawColorFloat(renderer, clearColor.x, clearColor.y, clearColor.z, 1.0f);
			SDL_RenderClear(renderer);
			ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
			InjectDeviceLossIfOrdered(host, loop);
		}

		const f32 frameMilliseconds = static_cast<f32>(profile::CurrentTimeMicroseconds() - frame.m_StartMicros) * 0.001f;

		return editor::CPUWorkMilliseconds(frameMilliseconds, waitMilliseconds);
	}

	// Log view changes (touch pan and pinch included) so a headless device run can prove them from logcat.
	void LogCanvasViewChange(FrameLoop& loop, const editor::Workspace& workspace)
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

	// Writes the --screenshot picture when the target frame has been rendered.
	void SaveTargetScreenshot(HostRun& host, FrameLoop& loop)
	{
		const editor_host::HostArguments& options = host.m_Options;

		if (!options.m_ScreenshotPath || loop.m_FrameCount != loop.m_TargetFrameCount)
		{
			return;
		}

		const bool saved = host.m_Window.m_IsNativeVulkan
			? editor::SaveVulkanUIScreenshot(host.m_Application->m_VulkanUi, options.m_ScreenshotPath)
			: editor::SaveScreenshot(host.m_Window.m_Renderer, options.m_ScreenshotPath);

		if (saved)
		{
			std::printf
			(
				"screenshot written: %s (frame %d, %dx%d)\n",
				options.m_ScreenshotPath,
				loop.m_FrameCount,
				host.m_Window.m_Width,
				host.m_Window.m_Height
			);
		}
		else
		{
			std::printf("screenshot FAILED: %s\n", options.m_ScreenshotPath);
			loop.m_HasScreenshotFailed = true;
		}
	}

	// The numbered files of the tour's or the self test's picture sequence that this frame fills.
	struct SequenceFramePlan
	{
		const char* m_Prefix = nullptr;
		u32 m_FirstNumber = 0;
		u32 m_CopyCount = 0; // 0: this frame is not recorded
		bool m_IsRequested = false; // native Vulkan: the frame was asked for before it is rendered
	};

	// Decides whether this frame is recorded and which files it fills (a self test frame repeats to fit the video),
	// and takes those numbers.
	SequenceFramePlan PlanSequenceFrame(const HostRun& host, FrameLoop& loop, const FrameInfo& frame)
	{
		const editor_host::HostArguments& options = host.m_Options;
		const char* framePrefix = options.m_TourFramePrefix ? options.m_TourFramePrefix : options.m_SelfTestFramePrefix;

		if (!framePrefix || !(options.m_TourFramePrefix || frame.m_SelfTest.m_Name != nullptr))
		{
			return {};
		}

		int copies = 1;

		if (frame.m_SelfTest.m_Name != nullptr && !frame.m_IsHoverFrame)
		{
			// Repeat the rendered image, leaving the test and ImGui frame timing untouched.
			copies = std::max
			(
				1,
				(frame.m_SelfTest.m_Frame + 1) * SELF_TEST_ACTION_VIDEO_FRAMES / frame.m_SelfTest.m_FrameCount -
					frame.m_SelfTest.m_Frame * SELF_TEST_ACTION_VIDEO_FRAMES / frame.m_SelfTest.m_FrameCount
			);

			if (frame.m_IsCaseFinished)
			{
				copies += SELF_TEST_RESULT_VIDEO_FRAMES;
			}
		}

		const SequenceFramePlan plan =
		{
			.m_Prefix = framePrefix,
			.m_FirstNumber = static_cast<u32>(loop.m_RecordedFrameCount) + 1,
			.m_CopyCount = static_cast<u32>(copies),
		};

		loop.m_RecordedFrameCount += copies;

		return plan;
	}

	// Gives the file numbers of a frame that was not recorded back, so the sequence stays without gaps.
	void CancelSequenceFrame(FrameLoop& loop, SequenceFramePlan& plan)
	{
		loop.m_RecordedFrameCount -= static_cast<int>(plan.m_CopyCount);
		plan = {};
	}

	// Native Vulkan copies the frame inside its own command buffer, so the copy is asked for before the frame is
	// rendered; the picture reaches the writer two frames later (TakeVulkanSequencePictures). An SDL renderer reads the
	// frame back after it.
	void RequestSequenceFrame(HostRun& host, FrameLoop& loop, SequenceFramePlan& plan)
	{
		if (plan.m_CopyCount == 0 || !host.m_Window.m_IsNativeVulkan)
		{
			return;
		}

		const editor::VulkanFrameCaptureRequest request =
		{
			.m_Prefix = plan.m_Prefix,
			.m_FirstNumber = plan.m_FirstNumber,
			.m_CopyCount = plan.m_CopyCount,
		};

		if (editor::RequestVulkanUIFrameCapture(host.m_Application->m_VulkanUi, request))
		{
			plan.m_IsRequested = true;

			return;
		}

		loop.m_HasScreenshotFailed = true;
		CancelSequenceFrame(loop, plan);
	}

	// Hands the pictures that native Vulkan has read back to the writer (it owns them from there) and notes a failed
	// read-back.
	void TakeVulkanSequencePictures(HostRun& host, FrameLoop& loop)
	{
		editor::VulkanUIHost& vulkanUi = host.m_Application->m_VulkanUi;
		std::vector<editor::VulkanCapturedPicture> pictures;
		editor::TakeVulkanUICapturedPictures(vulkanUi, pictures);
		const u64 start = SDL_GetPerformanceCounter();

		for (editor::VulkanCapturedPicture& picture : pictures)
		{
			const editor::VulkanFrameCaptureRequest& request = picture.m_Request;

			if (!editor::QueueSequenceSurface
				(
					loop.m_FrameSequence,
					picture.m_Pixels,
					request.m_Prefix,
					request.m_FirstNumber,
					request.m_CopyCount
				))
			{
				loop.m_HasScreenshotFailed = true;
			}
		}

		loop.m_FrameSequence.m_CallerTicks += SDL_GetPerformanceCounter() - start;

		if (editor::HasVulkanUICaptureFailed(vulkanUi))
		{
			loop.m_HasScreenshotFailed = true;
		}
	}

	// Writes this frame to the tour's or the self test's numbered picture sequence.
	void SaveSequenceFrames(HostRun& host, FrameLoop& loop, SequenceFramePlan& plan)
	{
		if (host.m_Window.m_IsNativeVulkan)
		{
			// a frame the Vulkan host skipped (a minimised window) was not copied: its numbers go back
			bool isFrameCopied = true; // nothing was requested: nothing to take back

			if (plan.m_IsRequested)
			{
				isFrameCopied = editor::EndVulkanUIFrameCapture(host.m_Application->m_VulkanUi);
			}

			if (!isFrameCopied)
			{
				CancelSequenceFrame(loop, plan);
			}

			TakeVulkanSequencePictures(host, loop);

			return;
		}

		if (plan.m_CopyCount == 0)
		{
			return;
		}

		// One read-back per frame; the copies share one PNG encoded on a job (FrameSequence.h).
		if (!editor::QueueSequenceFrame
			(
				loop.m_FrameSequence,
				host.m_Window.m_Renderer,
				plan.m_Prefix,
				plan.m_FirstNumber,
				plan.m_CopyCount
			))
		{
			loop.m_HasScreenshotFailed = true;
		}
	}

	// After the last frame: waits for the copies still on the GPU (on their frames' fences) and hands them to the writer.
	void FinishVulkanSequencePictures(HostRun& host, FrameLoop& loop)
	{
		if (!host.m_Window.m_IsNativeVulkan)
		{
			return;
		}

		editor::FlushVulkanUICaptures(host.m_Application->m_VulkanUi);
		TakeVulkanSequencePictures(host, loop);
	}

	// Hot device (SEVERE or CRITICAL level, or low headroom): coarser levels of detail on every LOD path (the stress
	// renderer's GPU and CPU culling, and the model viewer), eased in over a second or two.
	void ApplyThermalLOD(HostRun& host, FrameLoop& loop, u64 nowMicros)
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

		EditorApplication& application = *host.m_Application;
		application.m_StressGPU.m_Renderer.m_GpuCuller.m_LodMaxErrorPixels =
			render::LOD_MAX_ERROR_PIXELS * loop.m_ThermalLodErrorScale;

		application.m_StressGPU.m_Renderer.m_CpuLodMaxErrorPixels = render::LOD_MAX_ERROR_PIXELS * loop.m_ThermalLodErrorScale;

		application.m_ModelViewerGpu.m_Viewer.m_LodMaxErrorPixels = render::LOD_MAX_ERROR_PIXELS * loop.m_ThermalLodErrorScale;
	}

	// Tells the idle redraw gate whether this frame had input or something that moves by itself: turntables and a
	// running stress scene keep every frame.
	void NoteIdleFrame(const HostRun& host, FrameLoop& loop, bool hasInputEvent)
	{
		platform::IdleRedrawFrame idleFrame;
		idleFrame.m_HasInputEvent = hasInputEvent;
		idleFrame.m_IsAnimating = editor::IsWorkspaceAnimating(host.m_Application->m_Workspace);
		platform::NoteIdleRedrawFrame(loop.m_IdleRedrawState, idleFrame);
	}

	// Presents the frame, then rests to the target rate when the frame limiter is on.
	void PresentFrame(HostRun& host, FrameLoop& loop, bool hasInputEvent)
	{
		if (host.m_Window.m_IsNativeVulkan)
		{
			// A loss a panel's frame or the UI submit saw earlier in this frame: rebuild now, before the present touches the
			// lost device; the frame is dropped.
			const bool isLostBeforePresent = IsNativeVulkanLost(host);

			if (!isLostBeforePresent)
			{
				editor::PresentVulkanUIFrame(host.m_Application->m_VulkanUi);
			}

			// A loss seen by the acquire, the submit, the present or a panel's frame: rebuild the GPU side now, between frames.
			// A minimized window has no surface to rebuild on: the work is saved and RunFrameLoop rests until it is back.
			const bool isWaiting = IsWaitingToRecover(host);
			const bool isLost = IsNativeVulkanLost(host);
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
				isRecovered = RecoverNativeVulkan(host, loop);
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
	bool IsTourRecorded(const editor::Workspace& workspace, const FrameLoop& loop)
	{
		if (workspace.m_Tour.m_Status != editor::TourStatus::FINISHED)
		{
			return false;
		}

		const bool isPointerIdle = editor::IsTourPointerIdle(workspace.m_TourPointer, workspace.m_Tour);

		return isPointerIdle && loop.m_TourFramesSinceStep + 1 >= TOUR_STEP_FRAME_INTERVAL;
	}

	// Whether the run is over: a tour recorded, a quit asked for, the target frame count reached, or the self test done.
	bool IsRunFinished(const HostRun& host, const FrameLoop& loop)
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
	bool IsPictureMissing(const HostRun& host, const FrameLoop& loop)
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
	void ApplySystemConsoleRequest(HostRun& host)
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
	void RunFrame(HostRun& host, FrameLoop& loop, bool hasInputEvent)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		FileDialogResult& fileDialog = *loop.m_FileDialogOwner;
		FrameInfo frame = BeginFrame(host, loop);
		ApplyPreferences(host, loop, hasInputEvent);
		StartImGuiFrame(host, loop);
		PrepareFrameWindows(host, loop);
		editor::DrawWorkspace(workspace, loop.m_SmoothedFramesPerSecond);
		ApplySystemConsoleRequest(host);
		PlotFrameStats(loop, workspace);
		StartFileDialog(host, fileDialog);
		HandleFileDialogAnswer(workspace, fileDialog);

		if (!host.m_Options.m_IsSmokeRun)
		{
			UpdatePanelPictures(host, loop);
		}

		FinishSelfTestFrame(host, loop, frame);
		SequenceFramePlan sequencePlan = PlanSequenceFrame(host, loop, frame);
		RequestSequenceFrame(host, loop, sequencePlan);
		const f32 cpuMillis = RenderImGuiFrame(host, loop, frame);
		PushPerformanceFrame(host, loop, cpuMillis);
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

		SaveTargetScreenshot(host, loop);
		SaveSequenceFrames(host, loop, sequencePlan);
		PresentFrame(host, loop, hasInputEvent);

		if (loop.m_FrameCount == SMOKE_FRAME_COUNT)
		{
			CORE_LOG_INFO
			(
				"rendered %d frames: video driver %s, renderer %s",
				loop.m_FrameCount,
				SDL_GetCurrentVideoDriver(),
				host.m_Window.m_IsNativeVulkan ? editor::NATIVE_VULKAN_RENDERER_NAME
											   : SDL_GetRendererName(host.m_Window.m_Renderer)
			);
		}

		if (IsRunFinished(host, loop))
		{
			loop.m_IsRunning = false;
			loop.m_IsCutShort = IsPictureMissing(host, loop);
		}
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

	// True when native Vulkan failed to start by default: this run ends and the window starts again on an SDL renderer.
	bool IsFallingBackToSDL(const HostRun& host)
	{
		return host.m_HasNativeVulkanFailed && host.m_Window.m_MayFallBackToSDL;
	}

	// Tells the user why a window run ends and where to see more: an editor started by a double click has no console that
	// shows the log.
	void ShowFailure(
		const editor_host::HostArguments& options,
		bool isHeadless,
		const std::string& reason,
		const char* videoDriver = SDL_GetCurrentVideoDriver()
	)
	{
		if (!editor::ShouldShowFailureBox(isHeadless, options.m_Workspace.m_IsScripted, videoDriver))
		{
			return;
		}

		std::string text = reason;

		if (options.m_RendererName != nullptr)
		{
			text += "\n\nStarted without --renderer, PrismLab picks a renderer itself.";
		}

#if !defined(__ANDROID__) && !defined(__OHOS__)
		text += "\n\nRun PrismLab from a terminal to see its log.";
#endif

		if (!SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "PrismLab", text.c_str(), nullptr))
		{
			CORE_LOG_ERROR("SDL_ShowSimpleMessageBox failed: %s", SDL_GetError());
		}
	}

	// What the editor does when the frame loop ends: notes the culling its renderers took, clears its recovery records after a
	// clean exit and lets go of a file dialog that is still showing.
	void EndFrameLoop(HostRun& host, FrameLoop& loop)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		const editor::EditorGPU& editorGpu = host.m_Application->m_EditorGpu;
		FormatCullingPaths(*host.m_Application, loop.m_CullingText, static_cast<u32>(sizeof(loop.m_CullingText)));
		loop.m_EditorRendererCount = editorGpu.m_RendererCount;
		loop.m_GpuCullerCount = editorGpu.m_GpuCullerCount;
		loop.m_GpuCullerFailureCount = editorGpu.m_GpuCullerFailureCount;
		loop.m_IsIndirectDrawMissing = editorGpu.m_IsIndirectDrawMissing;
		loop.m_GpuCulledFrameCount = editorGpu.m_GpuCulledFrameCount;
		loop.m_CpuCulledFrameCount = editorGpu.m_CpuCulledFrameCount;

		editor::EndDocumentSession(workspace);

		FileDialogResult& fileDialog = *loop.m_FileDialogOwner;
		const std::lock_guard<std::mutex> lock(fileDialog.m_Mutex);

		if (fileDialog.m_IsOpen)
		{
			// Never freed: SDL has no way to close the dialog, and its callback writes here whenever it is answered.
			MARK_UNUSED(loop.m_FileDialogOwner.release());
		}
	}

	// Destroys the GPU state, the backends, the context, the window and SDL (in that order), saves the settings and writes
	// the zone summary.
	void ShutdownEditor(HostRun& host, FrameLoop& loop)
	{
		EditorApplication& application = *host.m_Application;
		editor::Workspace& workspace = application.m_Workspace;
		editor::EditorGPU& editorGpu = application.m_EditorGpu;

		editor::RestoreSelfTestClipboard(loop.m_SelfTest);
		loop.m_IsEndedByDeviceLoss = host.m_Window.m_IsNativeVulkan && application.m_VulkanUi.m_IsDeviceLost;

		if (host.m_Window.m_IsNativeVulkan)
		{
			DestroyNativeVulkanGPU(application, loop.m_LoadJobs);
			editor::DestroyStressPanel(workspace.m_StressPanel);
		}
		else
		{
			editor::DestroyModelViewerGPU(application.m_ModelViewerGpu, editorGpu, loop.m_LoadJobs);
			editor::DestroyStressGPU(application.m_StressGPU, editorGpu);
			editor::DestroyStressPanel(workspace.m_StressPanel);
			render::DestroyEditorPreview(application.m_EditorPreview);
			// after every panel's GPU state: the shader service, then the device
			editor::DestroyEditorGPU(editorGpu);

			ui::SetMSDFText(application.m_Ui, nullptr, nullptr, nullptr);
			editor::ShutdownMSDFTextHost(application.m_MSDFText);
			ImGui_ImplSDLRenderer3_Shutdown();
			ImGui_ImplSDL3_Shutdown();
		}

		ImGui::DestroyContext();
		platform::DestroyFrameLimiter(loop.m_FrameLimiterState);
		platform::DestroyPlatformContext(*host.m_Platform);

		if (host.m_Window.m_Renderer != nullptr)
		{
			SDL_DestroyRenderer(host.m_Window.m_Renderer);
		}

		SDL_DestroyWindow(host.m_Window.m_Window);

		SaveHostSettings(host);

		if (IsFallingBackToSDL(host))
		{
			return; // SDL and the zone statistics stay for the run on the SDL renderer
		}

		SDL_Quit();
	}

	// Checks the path every frame of the editor's renderers took in a smoke or screenshot run given --cull cpu or gpu (the
	// default, auto, checks nothing). Returns
	// - 1 when a frame took the other path, or a GPU culler failed on a device with indirect draw;
	// - EXIT_SKIPPED when it cannot be checked here: no frame was drawn (no GPU device, no shaders, or a smoke run whose
	// three frames end before the stress picture), or gpu was asked for and the device has no indirect draw;
	// - 0 otherwise.
	int CheckCullRequest(const FrameLoop& loop, const char* cullRequest)
	{
		if (std::strcmp(cullRequest, editor::AUTO_CULL_REQUEST) == 0)
		{
			return 0;
		}

		const u32 gpuFrames = loop.m_GpuCulledFrameCount;
		const u32 cpuFrames = loop.m_CpuCulledFrameCount;
		std::printf("--cull %s: %s\n", cullRequest, loop.m_CullingText);
		std::printf("editor renderer frames culled: %u on the GPU, %u on the CPU\n", gpuFrames, cpuFrames);

		if (gpuFrames + cpuFrames == 0)
		{
			std::printf("--cull %s not checked: no editor renderer drew (no GPU device or shaders)\n", cullRequest);

			return EXIT_SKIPPED;
		}

		const bool isGpuRequest = std::strcmp(cullRequest, editor::GPU_CULL_REQUEST) == 0;

		// a missing capability is a skip; a culler that failed on a device that has it is a failure
		if (isGpuRequest && loop.m_IsIndirectDrawMissing)
		{
			std::printf("--cull gpu not checked: the device has no indirect draw\n");

			return EXIT_SKIPPED;
		}

		if (isGpuRequest && loop.m_GpuCullerFailureCount != 0)
		{
			std::fprintf(stderr, "PrismLabEditor: --cull gpu: a GPU culler failed on a device with indirect draw\n");

			return 1;
		}

		const u32 otherPathFrames = isGpuRequest ? cpuFrames : gpuFrames;

		if (otherPathFrames != 0)
		{
			std::fprintf(stderr, "PrismLabEditor: --cull %s: %u frames took the other path\n", cullRequest, otherPathFrames);

			return 1;
		}

		return 0;
	}

	// What the smoke summary names as the thing that ran: "scene pbr", or "document X.prismdoc" (file name only) when
	// --document replaced the scene.
	std::string SmokeSubjectText(const editor::WorkspaceOptions& workspace)
	{
		if (workspace.m_DocumentPath[0] == '\0')
		{
			return std::string("scene ") + workspace.m_Scene;
		}

		const std::string documentPath = workspace.m_DocumentPath;
		const std::size_t nameStart = documentPath.find_last_of("/\\") + 1; // npos + 1 = 0: no folder part

		return "document " + documentPath.substr(nameStart);
	}

	// --save-document: writes the open document after a headless run. False, with the reason on stderr, when it cannot.
	bool SaveDocumentAfterRun(editor::Workspace& workspace, const char* path)
	{
		if (!editor::CanSaveDocument(workspace))
		{
			std::fprintf(stderr, "PrismLabEditor: the open scene cannot be saved as a document\n");

			return false;
		}

		if (!editor::SaveDocumentToPath(workspace, path))
		{
			const std::string reason = workspace.m_Log.empty() ? "Document save failed" : workspace.m_Log.back().m_Text;
			std::fprintf(stderr, "PrismLabEditor: %s\n", reason.c_str());

			return false;
		}

		return true;
	}

	// The process exit code of a finished run; a smoke run prints its summary first.
	int FinishRun(const HostRun& host, const FrameLoop& loop, const std::string& videoDriver)
	{
		const editor_host::HostArguments& options = host.m_Options;
		editor::Workspace& workspace = host.m_Application->m_Workspace;

		if (loop.m_HasScreenshotFailed)
		{
			return 1;
		}

		// recovered losses are not failures; the line is what the device-loss test looks for
		if (loop.m_DeviceRecoveryCount > 0)
		{
			std::printf("PrismLabEditor: device loss: recovered %d time(s)\n", loop.m_DeviceRecoveryCount);
		}

		// a run that lost its device and could not recover ended early: never a success
		if (loop.m_IsEndedByDeviceLoss)
		{
			std::fprintf(stderr, "PrismLabEditor: the Vulkan device was lost after %d frames\n", loop.m_FrameCount);

			// no box for a run that the user was already closing
			if (!editor::IsQuitUnderWay(workspace))
			{
				ShowFailure
				(
					options,
					host.m_IsHeadless,
					editor::DeviceLostMessage(!workspace.m_Autosave.m_RecordedAutosaves.empty()),
					videoDriver.c_str()
				);
			}

			return 1;
		}

		const bool hasStartupFailure = !workspace.m_StartupFailure.empty();

		if (host.m_IsHeadless && hasStartupFailure)
		{
			std::fprintf(stderr, "PrismLabEditor: %s\n", workspace.m_StartupFailure.c_str());

			return 1;
		}

		if (loop.m_IsCutShort)
		{
			std::fprintf(stderr, "PrismLabEditor: the run ended before its pictures were taken\n");

			return 1;
		}

		// after the check above: a run that was cut short must not write the scene it had reached
		if (options.m_SaveDocumentPath != nullptr)
		{
			if (!SaveDocumentAfterRun(workspace, options.m_SaveDocumentPath))
			{
				return 1;
			}
		}

		if (options.m_IsSelfTest)
		{
			return loop.m_SelfTest.m_IsDone && loop.m_SelfTest.m_FailedCount == 0 ? 0 : 1;
		}

		if (options.m_IsSmokeRun)
		{
			// The crash folder and the worker start count prove that the editor runs its crash handler and thread roles.
			std::printf
			(
				"smoke ok: %d frames (%d not drawn), driver %s, %s, crash folder %s, workers started %u of %u, "
				"culling %s (%u of %u renderers with the GPU culler)\n",
				loop.m_FrameCount,
				loop.m_SkippedFrameCount,
				videoDriver.c_str(),
				SmokeSubjectText(options.m_Workspace).c_str(),
				host.m_CrashFolder->empty() ? "(none)" : host.m_CrashFolder->c_str(),
				host.m_WorkerStart->m_StartedCount.load(std::memory_order_relaxed),
				jobs::WorkerCount(*host.m_Jobs),
				loop.m_CullingText,
				loop.m_GpuCullerCount,
				loop.m_EditorRendererCount
			);
		}

		// a screenshot run's later frames have the stress picture, which a smoke run's three frames do not reach
		if (options.m_IsSmokeRun || options.m_ScreenshotPath != nullptr)
		{
			return CheckCullRequest(loop, options.m_CullRequest);
		}

		return 0;
	}

	// The last stage: the workspace and the frame loop, then the shutdown. Everything it borrows lives in the stages
	// above it.
	int RunWithEngine(HostRun& host)
	{
		CORE_ASSERT_MESSAGE
		(
			host.m_Application != nullptr && host.m_Engine != nullptr && host.m_Platform != nullptr,
			"the earlier stages fill in the application, the engine context and the platform"
		);

		editor_host::HostArguments& options = host.m_Options;
		InitializeCanvasMSDFText(host);
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		// series names of the plotted statistics, alive until the trace is written
		reflect::PlotNames plotNames;
		// Bundled tours sit next to the executable (copied by the build), like the fonts.
		const std::string tourFolder = std::string(host.m_BasePath ? host.m_BasePath : "") + "Tours/";
		options.m_Workspace.m_TourFolder = tourFolder.c_str();
		// The bundled examples are copied beside the executable too. Android (BundledFile maps the path to the APK assets) and
		// OpenHarmony read the relative path "Examples/" directly.
#if defined(__ANDROID__) || defined(__OHOS__)
		const std::string exampleFolder = "Examples/";
#else
		const std::string exampleFolder = std::string(host.m_BasePath ? host.m_BasePath : "") + "Examples/";
#endif
		options.m_Workspace.m_ExampleFolder = exampleFolder.c_str();
		options.m_Workspace.m_ShouldShowWholeGraph = IS_APP_PACKAGE;
		options.m_Workspace.m_IsWithoutWindow = host.m_IsHeadless;
		editor::InitializeWorkspace(workspace, options.m_Workspace, *host.m_Engine);
		workspace.m_ShouldShowFramesPerSecond = !host.m_IsHeadless;
		workspace.m_SystemConsole = platform::ReadSystemConsole();
		std::string settingsPath;
		LoadHostSettings(host, settingsPath);
		EnableTestAutosave(host);
		host.m_SettingsPath = &settingsPath;
		FrameLoop loop;

		if (!InitializeFrameLoop(host, loop, plotNames))
		{
			if (!IsFallingBackToSDL(host))
			{
				ShowFailure(host.m_Options, host.m_IsHeadless, "PrismLab could not start its renderer.");
			}

			EndFrameLoop(host, loop);
			ShutdownEditor(host, loop);

			if (IsFallingBackToSDL(host))
			{
				return EXIT_NATIVE_VULKAN_UNAVAILABLE;
			}

			return host.m_IsHeadless ? EXIT_SKIPPED : 1;
		}

		if (host.m_Window.m_IsNativeVulkan)
		{
			InitializeCanvasMSDFTextVulkan(host);
		}

		editor::InitializeFrameSequenceWriter(loop.m_FrameSequence, host.m_Jobs);
		RunFrameLoop(host, loop);
		FinishVulkanSequencePictures(host, loop);

		// The last pictures of a recording are still encoding on jobs.
		const u32 sequencePictures = loop.m_FrameSequence.m_PictureCount;
		const f64 ticksPerSecond = static_cast<f64>(SDL_GetPerformanceFrequency());
		const f64 sequenceCallerSeconds = static_cast<f64>(loop.m_FrameSequence.m_CallerTicks) / ticksPerSecond;
		const f64 sequenceWaitSeconds = static_cast<f64>(loop.m_FrameSequence.m_WaitTicks) / ticksPerSecond;

		if (!editor::FinishFrameSequence(loop.m_FrameSequence))
		{
			std::printf("frame sequence FAILED: a picture could not be written\n");
			loop.m_HasScreenshotFailed = true;
		}
		else if (sequencePictures > 0)
		{
			std::printf
			(
				"frame sequence: %u files from %u pictures; the frame loop spent %.1f s reading back and handing over, "
				"%.1f s of it waiting for an encoder\n",
				loop.m_FrameSequence.m_WrittenFileCount,
				sequencePictures,
				sequenceCallerSeconds,
				sequenceWaitSeconds
			);
		}

		EndFrameLoop(host, loop);
		// read while SDL is still running
		const char* const videoDriverName = SDL_GetCurrentVideoDriver();

		const std::string videoDriver = videoDriverName != nullptr ? videoDriverName : "(none)";

		ReportTiming(host, loop);
		ShutdownEditor(host, loop);

		return FinishRun(host, loop, videoDriver);
	}

	// The stage that owns the crash handler, the job system, the scratch memory and the engine context.
	int RunWithApplication(HostRun& host)
	{
		CORE_ASSERT_MESSAGE
		(
			host.m_Platform != nullptr && host.m_Application != nullptr,
			"the platform stage fills in the platform context and the application"
		);

		platform::CrashHandler& crashHandler = host.m_CrashHandler;
		std::string crashFolder;
		// The application owns the one job system and passes it down with the registry (App/EngineContext.h).
		const u32 hardwareThreads = std::max(1u, std::thread::hardware_concurrency());
		const u32 defaultWorkerCount = hardwareThreads > RESERVED_THREAD_COUNT ? hardwareThreads - RESERVED_THREAD_COUNT : 0;
		const u32 workerCount =
			host.m_Options.m_WorkerThreadCount >= 0 ? static_cast<u32>(host.m_Options.m_WorkerThreadCount) : defaultWorkerCount;
		const u32 blockingCount = std::min(jobs::DefaultJobPolicy().m_BlockingThreadCount, jobs::MAXIMUM_BLOCKING_THREAD_COUNT);
		const u64 requiredCrashThreads = static_cast<u64>(workerCount) + blockingCount + 1;
		const u64 crashThreadLimit = std::max<u64>(platform::CRASH_HANDLER_DEFAULT_MAX_THREADS, requiredCrashThreads);
		InstallHostCrashHandler(crashHandler, crashFolder, static_cast<u32>(std::min<u64>(crashThreadLimit, UINT32_MAX)));
		WorkerStartContext workerStart
		{
			.m_Platform = host.m_Platform,
			.m_CrashHandler = crashHandler.m_State != nullptr ? &crashHandler : nullptr,
		};

		jobs::JobSystem jobSystem(
		{
			.m_WorkerThreadCount = workerCount,
			.m_WorkerStartCallback = StartEditorWorker,
			.m_WorkerStartUserData = &workerStart,
			.m_BlockingThreadStartCallback = StartEditorBlockingThread,
			.m_BlockingThreadStartUserData = &workerStart,
		});

		// creator, workers and blocking threads each own a slot
		ScratchOwner scratchOwner(jobs::ScratchSlotCount(jobSystem));

		if (!scratchOwner.m_IsCreated)
		{
			CORE_LOG_ERROR("cannot reserve scratch memory for %u threads", jobs::ScratchSlotCount(jobSystem));
			ShowFailure(host.m_Options, host.m_IsHeadless, "PrismLab could not reserve its memory.");

			return 1;
		}

		const JobSystemJoiner jobSystemJoiner(jobSystem);

		const core::MemoryContext memoryContext
		{
			.m_Mode = core::DEFAULT_ALLOCATOR_MODE,
			.m_Persistent = host.m_Allocator,
			.m_Frames = nullptr,
			.m_Scratch = &scratchOwner.m_Arenas,
		};

		app::EngineContext engine;
		engine.m_Jobs = &jobSystem;
		engine.m_Memory = &memoryContext;
		engine.m_Registry = &host.m_Registry;
		host.m_CrashFolder = &crashFolder;
		host.m_WorkerStart = &workerStart;
		host.m_DefaultWorkerCount = defaultWorkerCount;
		host.m_Jobs = &jobSystem;
		host.m_Engine = &engine;

		return RunWithEngine(host);
	}

	// The stage that owns the platform context, the bundled fonts and the editor application.
	int RunWithPlatform(HostRun& host)
	{
		platform::PlatformContext platformContext;
		host.m_BasePath = CreateHostPlatform(platformContext);
		BundledFonts fonts;
		LoadBundledFonts(platformContext, fonts);
		const std::unique_ptr<EditorApplication> application = std::make_unique<EditorApplication>();

		LoadUIFonts(*application, fonts);
		ApplyHostUIScale(*application, host);
		host.m_Fonts = &fonts;
		host.m_Platform = &platformContext;
		host.m_Application = application.get();
		const int exitCode = RunWithApplication(host);

		if (exitCode == EXIT_NATIVE_VULKAN_UNAVAILABLE)
		{
			// The threads of this run have ended; the next run installs a handler of its own, which its threads register with.
			platform::UninstallCrashHandler(host.m_CrashHandler);
		}

		return exitCode;
	}

	// The window with its ImGui backends and everything after it, on a running SDL. `isNativeRefused`: native Vulkan
	// already failed to start by default, so the window takes an SDL renderer. Returns EXIT_NATIVE_VULKAN_UNAVAILABLE when
	// native Vulkan fails to start by default, with everything torn down but SDL.
	int RunHostWindow(
		editor_host::HostArguments& options,
		const editor::AppOptions& appOptions,
		reflect::Registry& registry,
		const core::Allocator& editorAllocator,
		const core::AllocationTracker* allocationTracker,
		bool isHeadless,
		bool isNativeRefused
	)
	{
		HostWindow window;

		if (!CreateHostWindow(options, appOptions, isHeadless, isNativeRefused, window))
		{
			if (isHeadless && options.m_RendererName != nullptr)
			{
				// the requested renderer is not available here (CTest SKIP_RETURN_CODE)
				return EXIT_SKIPPED;
			}

			const char* const videoDriver = window.m_VideoDriver.c_str();
			ShowFailure(options, isHeadless, "PrismLab could not open its window.\n\n" + window.m_Error, videoDriver);

			return 1;
		}

		std::string layoutFile; // ImGui points at it until its context is destroyed

		if (!InitializeImGui(window, options, isHeadless, layoutFile))
		{
			ShowFailure(options, isHeadless, "PrismLab could not start its user interface.");
			SDL_DestroyRenderer(window.m_Renderer);
			SDL_DestroyWindow(window.m_Window);
			SDL_Quit();

			return 1;
		}

		HostRun host{ options, registry, editorAllocator, window, isHeadless };
		host.m_AllocationTracker = allocationTracker;

		return RunWithPlatform(host);
	}

	// The stage that owns the SDL window with its ImGui backends. Failures before the window exists need
	// no teardown beyond what the failing helper does; a backend failure leaves the renderer, the window and SDL to close.
	int RunWithVideo(
		editor_host::HostArguments& options,
		const editor::AppOptions& appOptions,
		reflect::Registry& registry,
		const core::Allocator& editorAllocator,
		const core::AllocationTracker* allocationTracker,
		bool isHeadless
	)
	{
		if (!SDL_Init(SDL_INIT_VIDEO))
		{
			CORE_LOG_ERROR("SDL_Init failed: %s", SDL_GetError());

			// A headless GPU run on a machine with no video device (a Linux container) is skipped, like a missing GPU
			// (CTest
			// SKIP_RETURN_CODE). Every other SDL failure stays a failure.
			const bool hasNoVideoDevice = std::strstr(SDL_GetError(), "No available video device") != nullptr;

			if (isHeadless && options.m_RendererName != nullptr && hasNoVideoDevice)
			{
				return EXIT_SKIPPED;
			}

			// Read before the call: its default argument asks SDL for the video driver, which replaces the error text, and
			// the order in which arguments are evaluated is open.
			const std::string reason = std::string("PrismLab could not start the video system.\n\n") + SDL_GetError();
			ShowFailure(options, isHeadless, reason);

			return 1;
		}

		// native Vulkan records a frame sequence too (a swapchain that cannot be copied is turned down in InitializeFrameLoop)
		const int exitCode =
			RunHostWindow(options, appOptions, registry, editorAllocator, allocationTracker, isHeadless, false);

		if (exitCode != EXIT_NATIVE_VULKAN_UNAVAILABLE)
		{
			return exitCode;
		}

		// everything of the native run is gone but SDL: the same arguments again, with an SDL renderer
		return RunHostWindow(options, appOptions, registry, editorAllocator, allocationTracker, isHeadless, true);
	}

	// The stage that owns the profiler and the zone statistics. The zone table is written however the run ended; a run that
	// was asked for a table and could not write it has failed.
	int RunWithProfiler(
		editor_host::HostArguments& options,
		const editor::AppOptions& appOptions,
		reflect::Registry& registry,
		const core::Allocator& editorAllocator,
		const core::AllocationTracker* allocationTracker,
		bool isHeadless
	)
	{
		// Before the job system: its threads name themselves in Tracy as they start, and the profiler must outlive them.
		const profile::ProfilerLifetime profilerLifetime(options.m_ShouldStartProfiler);

		const bool isProfilerRunning = profile::IsProfilerRunning();

		if (options.m_ShouldStartProfiler && !isProfilerRunning)
		{
			CORE_LOG_WARNING("--profile: this build has no Tracy (ENGINE_PROFILER is native or off)");
		}

		profile::SetThreadName("Main thread");

		if (options.m_ZoneSummaryPath == nullptr)
		{
			return RunWithVideo(options, appOptions, registry, editorAllocator, allocationTracker, isHeadless);
		}

		profile::BeginZoneStatistics();
		const int exitCode = RunWithVideo(options, appOptions, registry, editorAllocator, allocationTracker, isHeadless);
		const bool isTableWritten = profile::WriteZoneSummary(options.m_ZoneSummaryPath);
		profile::EndZoneStatistics();

		if (!isTableWritten)
		{
			CORE_LOG_ERROR("zone summary not written: %s", options.m_ZoneSummaryPath);
		}
		else if (profile::DroppedZoneCount() > 0)
		{
			CORE_LOG_WARNING
			(
				"zone summary: it covers only the start of this long run, %u later zones are not in it",
				profile::DroppedZoneCount()
			);
		}

		return exitCode == 0 && !isTableWritten ? EXIT_FAILURE : exitCode;
	}

	// The stage that owns the reflection registry and the parsed options.
	int RunWithAllocator(
		int argc,
		char** argv,
		const core::Allocator& editorAllocator,
		const core::AllocationTracker* allocationTracker
	)
	{
		// The application owns the one reflection registry (and below the one job system) and passes them down
		// (App/EngineContext.h). The registry comes first because the command-line flags are generated from it.
		editor_host::HostArguments options;
		reflect::Registry registry = reflect::MakeRegistry();

		if (!BuildRegistry(registry))
		{
			return EXIT_FAILURE;
		}

		editor::AppOptions appOptions; // the strings HostArguments points into
		int exitCode = 0;

		if (!editor_host::ParseOptionsReflected(registry, argc, argv, appOptions, options, &exitCode))
		{
			return exitCode;
		}

		bool isHeadless = false;

		if (!ConfigureOptions(options, isHeadless))
		{
			return 2;
		}

		if (isHeadless && options.m_RendererName == nullptr)
		{
			// no display needed (an explicit --renderer needs a real window)
			SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
		}

		return RunWithProfiler(options, appOptions, registry, editorAllocator, allocationTracker, isHeadless);
	}
} // namespace

int RunEditor(int argc, char** argv)
{
	platform::ReleaseOwnConsole();
#if defined(__OHOS__) && !defined(PRISMLAB_OHOS_APP)
	SDL_SetMainReady();
#endif
#ifdef __ANDROID__
	const ContentURIRegistration contentURIRegistration;
#endif
#ifdef PRISMLAB_OHOS_APP
	PackagedArguments packagedArguments;
	LoadPackagedArguments(packagedArguments, argc, argv);
	EnterPreferencesFolder();
#endif
	// Debug builds count what the owners that take this allocator ask for, and report what they did not free. Declared
	// first, so that the tracker outlives every one of them.
#ifndef NDEBUG
	core::AllocationTracker allocationTracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "editor",
		.m_GuardSize = LEAK_GUARD_BYTES,
		.m_IsThreadSafe = true,
	};

	const core::Allocator editorAllocator = core::TrackingAllocator(allocationTracker);
	const LeakReportAtExit leakReport{ .m_Tracker = allocationTracker };
	const core::AllocationTracker* const countingTracker = &allocationTracker;
#else
	const core::Allocator editorAllocator = core::HeapAllocator();
	const core::AllocationTracker* const countingTracker = nullptr;
#endif

	return RunWithAllocator(argc, argv, editorAllocator, countingTracker);
}
