// Source/Editor/main.cpp
// PrismLab editor host: SDL3 window, Dear ImGui docking, the editor workspace (Editor/Workspace.h).
// `--smoke` renders 3 frames headless and exits. `--screenshot out.png --after N` renders N frames headless (dummy video
// driver, software renderer: no window, no input) and writes the last one as a PNG. `--scene` picks a demo scene.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
// A plain executable on OpenHarmony: main stays main.
#define SDL_MAIN_HANDLED
#endif
#include "SDL3/SDL_main.h"
#include "imgui.h"

#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "imgui_internal.h"

#include "App/EngineContext.h"
#include "App/Version.h"
#include "Core/Log.h"
#include "Core/MemoryContext.h"
#include "Core/Study/TrackingAllocator.h"
#include "Editor/AppOptions.h"
#include "Editor/DocumentFile.h"
#include "Editor/EditorGpu.h"
#include "Editor/MaterialXFile.h"
#include "Editor/ModelViewerGpu.h"
#include "Editor/MsdfTextHost.h"
#include "Editor/Screenshot.h"
#include "Editor/SelfTest.h"
#include "Editor/Settings.h"
#include "Editor/StressGpu.h"
#include "Editor/Theme.h"
#include "Editor/TouchGestures.h"
#include "Editor/TouchpadWheel.h"
#ifdef _WIN32
#include "Editor/WindowsTouchpad.h"
#endif
#include "Editor/Workspace.h"
#include "Jobs/JobSystem.h"
#include "Material/NodeCatalog.h"
#include "Platform/Assets.h"
#ifdef __ANDROID__
#include "Platform/ContentUri.h"
#endif
#include "Platform/CrashHandler.h"
#include "Platform/FrameLimiter.h"
#include "Platform/PlatformContext.h"
#include "Platform/ThreadQos.h"
#include "Profile/Profile.h"
#include "Reflect/CommandLine.h"
#include "Reflect/ProfileStats.h"
#include "Reflect/Registry.h"
#include "Render/EditorPreview.h"
#include "Render/RenderReflection.h"
#include "Render/RenderSystems.h"
#include "Ui/Canvas.h"
#include "Ui/Theme.h"

namespace
{
	constexpr int SMOKE_FRAME_COUNT = 3;
	constexpr int TOUR_STEP_FRAME_INTERVAL = 120; // Recorded frames between tour steps.
	constexpr float FPS_SMOOTHING_WEIGHT = 0.1f; // Weight of the latest frame in the FPS estimate.
	constexpr u32 BACKGROUND_WAIT_MILLISECONDS = 50; // Keep polling lifecycle events without rendering.
	constexpr u64 THERMAL_POLL_INTERVAL_MICROS = 1000000; // Thermal.h: poll about once per second
	constexpr int STARTUP_TOUR_FRAME_COUNT = 2; // a --tour is applied in the second frame
	constexpr int WINDOW_WIDTH = 1280;
	constexpr int WINDOW_HEIGHT = 720;
	constexpr int SCREENSHOT_WIDTH = 1920;
	constexpr int SCREENSHOT_HEIGHT = 1080;
	constexpr int SCREENSHOT_DEFAULT_AFTER_FRAMES = 8;
	constexpr int FRAME_GRAPH_REFRESH_FRAMES = 30; // how often the live frame graph is compared with the shown one
	constexpr u64 SCRATCH_RESERVE_PER_ARENA = 64ull
		<< 20; // address space per scratch arena; pages are committed as jobs use them
	constexpr u32 RESERVED_THREAD_COUNT = 1; // the main thread is job thread 0; workers fill the other hardware threads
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
	constexpr int TIMING_WARMUP_FRAMES = 4; // font bakes and the dock layout make the first frames slow
	constexpr int SELF_TEST_ACTION_VIDEO_FRAMES = 45;
	constexpr int SELF_TEST_RESULT_VIDEO_FRAMES = 15;
	constexpr int SELF_TEST_HOVER_FRAMES = 45;
	constexpr float SELF_TEST_CAPTION_HEIGHT = 62.0f;
	// The self-test's frame time. ImGui tells a double click from two clicks by time, and the test's clicks count frames.
	constexpr float SELF_TEST_SECONDS_PER_FRAME = 1.0f / 60.0f;
	constexpr const char* CRASH_FILE_PREFIX = "prismlab-editor-crash"; // crash files land in the preferences folder

#ifdef __ANDROID__
	// Keeps the menu bar and the dock space out from under the status and navigation bars. Call after ImGui::NewFrame
	// and before the first window of the frame. SDL reports the safe area in window coordinates and keeps it current
	// through rotation.
	void ReserveSystemBars(SDL_Window* window)
	{
		SDL_Rect safeArea;
		// A minimized or zero-sized window has an empty safe area, which would collapse the work area.
		if (!SDL_GetWindowSafeArea(window, &safeArea) || safeArea.w <= 0 || safeArea.h <= 0)
		{
			return;
		}

		ImGuiViewportP* viewport = static_cast<ImGuiViewportP*>(ImGui::GetMainViewport());
		const ImVec2 insetMin(
			std::max(static_cast<float>(safeArea.x), 0.0f),
			std::max(static_cast<float>(safeArea.y), 0.0f)
		);
		const ImVec2 insetMax(
			std::max(viewport->Size.x - static_cast<float>(safeArea.x + safeArea.w), 0.0f),
			std::max(viewport->Size.y - static_cast<float>(safeArea.y + safeArea.h), 0.0f)
		);
		viewport->WorkInsetMin = viewport->BuildWorkInsetMin = insetMin;
		viewport->WorkInsetMax = viewport->BuildWorkInsetMax = insetMax;
		viewport->UpdateWorkRect();
	}

	// content:// I/O for engine::platform (Platform/ContentUri.h): SDL_IOFromFile opens such a URI through the
	// activity's ContentResolver.
	platform::PlatformStatus ReadContentUri(
		const char* uri,
		void* userData,
		platform::ContentUriAppendFn append,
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
		if (status == platform::PlatformStatus::OK && SDL_GetIOStatus(stream) != SDL_IO_STATUS_EOF)
		{
			status = platform::PlatformStatus::IO_ERROR;
		}

		SDL_CloseIO(stream);
		return status;
	}

	platform::PlatformStatus WriteContentUri(const char* uri, std::span<const u8> bytes, void* userData)
	{
		MARK_UNUSED(userData);
		SDL_IOStream* stream = SDL_IOFromFile(uri, "wb");

		if (stream == nullptr)
		{
			CORE_LOG_ERROR("cannot open %s for writing: %s", uri, SDL_GetError());
			return platform::PlatformStatus::IO_ERROR;
		}

		const bool isWritten = bytes.empty() || SDL_WriteIO(stream, bytes.data(), bytes.size()) == bytes.size();
		const bool isFlushed = isWritten && SDL_FlushIO(stream);
		const bool isClosed = SDL_CloseIO(stream); // always, also after a failure
		return isFlushed && isClosed ? platform::PlatformStatus::OK : platform::PlatformStatus::IO_ERROR;
	}

	// Registers the handler for its own lifetime, so every way out of main clears it.
	struct ContentUriRegistration
	{
		ContentUriRegistration()
		{
			platform::SetContentUriHandler
			(
				{
					.m_Read = ReadContentUri,
					.m_Write = WriteContentUri,
				}
			);
		}

		~ContentUriRegistration()
		{
			platform::SetContentUriHandler({});
		}

		ContentUriRegistration(const ContentUriRegistration&) = delete;
		ContentUriRegistration& operator=(const ContentUriRegistration&) = delete;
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

	void StartEditorWorker(void* userData, u32 workerIndex)
	{
		WorkerStartContext& context = *static_cast<WorkerStartContext*>(userData);
		platform::ApplyJobWorkerRoleCallback(context.m_Platform, workerIndex);
		if (context.m_CrashHandler != nullptr)
		{
			// Ignored on purpose: past CRASH_HANDLER_DEFAULT_MAX_THREADS (OUT_OF_MEMORY) the worker still reports every
			// crash but a stack overflow.
			MARK_UNUSED(platform::RegisterThreadForCrashHandling(*context.m_CrashHandler));
		}
		context.m_StartedCount.fetch_add(1, std::memory_order_relaxed);
	}

	struct FormatOptions
	{
		bool m_IsSmokeRun = false;
		bool m_ShouldStartProfiler = false;
		const char* m_ZoneSummaryPath = nullptr;
		const char* m_ScreenshotPath = nullptr;
		const char* m_TourFramePrefix = nullptr;
		const char* m_SelfTestFramePrefix = nullptr;
		int m_ScreenshotAfterFrames = SCREENSHOT_DEFAULT_AFTER_FRAMES;
		int m_Width = 0;
		int m_Height = 0;
		bool m_ShouldReportTiming = false;
		bool m_ShouldDisableFrameLimit = false;
		bool m_IsSelfTest = false;
		i32 m_WorkerThreadCount = -1; // --jobs N; -1 = hardware threads minus the main thread
		bool m_HasScene = false;
		const char* m_DemoName = "";
		// --renderer: an SDL renderer driver name; "gpu" turns on the crisp MSDF canvas text
		const char* m_RendererName = nullptr;
		editor::WorkspaceOptions m_Workspace;
	};

	// Flags generated from editor::AppOptions (Engine/Reflect/CommandLine.h). The pre-reflection spellings stay as aliases:
	// tools/scene_screenshots.py, tools/check.py and the Android launcher use them. `storage` owns the strings that
	// `options` points into. Returns false when the program should exit now with *exitCode (--help or a bad flag).
	bool ParseOptionsReflected(
		const reflect::Registry& registry,
		int argc,
		char** argv,
		editor::AppOptions& storage,
		FormatOptions& options,
		int* exitCode
	)
	{
		const reflect::CommandLineTarget targets[] =
		{
		    { "app", "editor::AppOptions", &storage },
		};
		const reflect::CommandLineAlias aliases[] =
		{
			{ "smoke", "app.is-smoke-run" },
			{ "selftest", "app.is-self-test" },
			{ "selftest-frames", "app.self-test-frame-prefix" },
			{ "profile", "app.should-start-profiler" },
			{ "zone-summary", "app.zone-summary-path" },
			{ "screenshot", "app.screenshot-path" },
			{ "tour-frames", "app.tour-frame-prefix" },
			{ "after", "app.screenshot-after-frames" },
			{ "size", "app.size" },
			{ "fullscreen", "app.is-fullscreen" },
			{ "report-timing", "app.should-report-timing" },
			{ "no-frame-limit", "app.should-disable-frame-limit" },
			{ "scene", "app.scene" },
			{ "renderer", "app.renderer-name" },
			{ "demo", "app.demo-name" },
			{ "select", "app.select-nodes" },
			{ "open", "app.open-panel" },
			{ "zoom", "app.zoom" },
			{ "focus", "app.focus-node" },
			{ "reset-layout", "app.should-reset-layout" },
			{ "jobs", "app.worker-thread-count" },
			{ "tour", "app.tour-path" },
			{ "tour-steps", "app.tour-step-count" },
		};
		const reflect::CommandLineResult result = reflect::ParseCommandLine(registry, argc, argv, targets, aliases);
		if (result.m_WantsHelp)
		{
			std::printf("%s", reflect::CommandLineHelp(registry, targets).c_str());
			*exitCode = 0;
			return false;
		}
		if (!result.m_IsOk)
		{
			std::fprintf(stderr, "prismlab_editor: %s (try --help)\n", result.m_Error.c_str());
			*exitCode = 2;
			return false;
		}
		options.m_IsSmokeRun = storage.m_IsSmokeRun;
		options.m_IsSelfTest = storage.m_IsSelfTest;
		options.m_ShouldReportTiming = storage.m_ShouldReportTiming;
		options.m_ShouldDisableFrameLimit = storage.m_ShouldDisableFrameLimit;
		options.m_ShouldStartProfiler = storage.m_ShouldStartProfiler;
		options.m_ZoneSummaryPath = storage.m_ZoneSummaryPath.empty() ? nullptr : storage.m_ZoneSummaryPath.c_str();
		options.m_ScreenshotPath = storage.m_ScreenshotPath.empty() ? nullptr : storage.m_ScreenshotPath.c_str();
		options.m_SelfTestFramePrefix =
			storage.m_SelfTestFramePrefix.empty() ? nullptr : storage.m_SelfTestFramePrefix.c_str();
		if (options.m_SelfTestFramePrefix && (!storage.m_IsSelfTest || storage.m_IsSmokeRun ||
			!storage.m_ScreenshotPath.empty() || !storage.m_TourPath.empty() || !storage.m_TourFramePrefix.empty() ||
			!storage.m_DemoName.empty()))
		{
			std::fprintf(stderr, "prismlab_editor: --selftest-frames requires --selftest and no other scripted mode\n");
			*exitCode = 2;
			return false;
		}
		options.m_TourFramePrefix = storage.m_TourFramePrefix.empty() ? nullptr : storage.m_TourFramePrefix.c_str();
		if (options.m_TourFramePrefix && (storage.m_TourPath.empty() || storage.m_IsSelfTest ||
			storage.m_IsSmokeRun || !storage.m_ScreenshotPath.empty() || storage.m_TourStepCount != 0 ||
			!storage.m_DemoName.empty() || !storage.m_RendererName.empty()))
		{
			std::fprintf(stderr, "prismlab_editor: --tour-frames requires --tour and no other scripted mode, renderer, or --tour-steps\n");
			*exitCode = 2;
			return false;
		}
		options.m_ScreenshotAfterFrames = std::max(storage.m_ScreenshotAfterFrames, 1);
		if (storage.m_IsFullscreen && !storage.m_Size.empty())
		{
			std::fprintf(stderr, "prismlab_editor: --size and --fullscreen cannot be combined\n");
			*exitCode = 2;
			return false;
		}
		if (!storage.m_Size.empty())
		{
			char trailing = '\0'; // anything after the height makes the third conversion succeed
			const int fieldCount =
				std::sscanf(storage.m_Size.c_str(), "%dx%d%c", &options.m_Width, &options.m_Height, &trailing);
			if (fieldCount != 2 || options.m_Width <= 0 || options.m_Height <= 0)
			{
				const char* const sizeText = storage.m_Size.c_str();
				std::fprintf(stderr, "prismlab_editor: --size expects WIDTHxHEIGHT, got '%s'\n", sizeText);
				*exitCode = 2;
				return false;
			}
		}
		if (!storage.m_Scene.empty())
		{
			options.m_Workspace.m_Scene = storage.m_Scene.c_str();
			options.m_HasScene = true;
		}
		options.m_RendererName = storage.m_RendererName.empty() ? nullptr : storage.m_RendererName.c_str();
		options.m_DemoName = storage.m_DemoName.c_str();
		options.m_Workspace.m_SelectNodes = storage.m_SelectNodes.c_str();
		options.m_Workspace.m_OpenPanel = storage.m_OpenPanel.c_str();
		if (storage.m_Zoom > 0.0f)
		{
			options.m_Workspace.m_HasZoom = true;
			options.m_Workspace.m_Zoom = storage.m_Zoom;
		}
		options.m_Workspace.m_FocusNode = storage.m_FocusNode;
		options.m_Workspace.m_ShouldResetLayout = storage.m_ShouldResetLayout;
		options.m_Workspace.m_TourPath = storage.m_TourPath.c_str();
		options.m_Workspace.m_TourStepCount = storage.m_TourStepCount;
		options.m_WorkerThreadCount = storage.m_WorkerThreadCount;
		return true;
	}

	// Bundled fonts (thirdparty/fonts, copied next to the executable or into the APK assets), read with SDL_LoadFile.
	// Bundled fonts (thirdparty/fonts, copied next to the executable or into the APK assets). They are read through
	// platform::ReadWholeAsset (plain files, AAssetManager or the HarmonyOS rawfile manager, whichever the context was given);
	// when that cannot open the file (for example an Android build whose context has no asset manager yet) SDL_LoadFile is the fallback.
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
	void* LoadFontFile(
		const platform::PlatformContext& platformContext,
		const char* name,
		std::vector<u8>& bytes,
		size_t& size
	)
	{
		char assetPath[256];
		std::snprintf(assetPath, sizeof(assetPath), "fonts/%s", name);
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

	// Two-finger gestures: SDL's pinch event zooms (wheel notches) and the finger centre pans (middle button held), see Editor/TouchGestures.h.
	// One finger stays with SDL's touch-to-mouse mapping (left button). While a gesture runs, SDL's synthesized mouse
	// events are dropped so they do not fight the gesture. A gesture takes back what the first finger was dragging on the
	// canvas. Returns true when the event was consumed.
	bool HandleTouch(editor::TouchState& touch, const SDL_Event& event, ImGuiIO& io, editor::Workspace& workspace)
	{
		const auto applyLongPress = [&](const editor::TouchResult& result)
		{
			if (result.m_HasLongPressStarted)
			{
				editor::RequestWorkspaceDragCancel(workspace);
				io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
				io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
				io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
			}
		};
		applyLongPress(editor::UpdateTouchTime(touch, SDL_GetTicks()));
		editor::TouchPhase phase = editor::TouchPhase::MOVE;
		switch (event.type)
		{
		case SDL_EVENT_FINGER_DOWN:
			phase = editor::TouchPhase::DOWN;
			break;
		case SDL_EVENT_FINGER_MOTION:
			phase = editor::TouchPhase::MOVE;
			break;
		case SDL_EVENT_FINGER_UP:
		case SDL_EVENT_FINGER_CANCELED:
			phase = editor::TouchPhase::UP;
			break;
		case SDL_EVENT_PINCH_UPDATE:
			if (touch.m_IsGestureActive)
			{
				io.AddMouseWheelEvent(0.0f, editor::PinchNotches(event.pinch.scale));
			}
			return false;
		case SDL_EVENT_MOUSE_MOTION:
			return event.motion.which == SDL_TOUCH_MOUSEID && (touch.m_IsGestureActive || touch.m_IsLongPressActive);
		case SDL_EVENT_MOUSE_BUTTON_DOWN:
		case SDL_EVENT_MOUSE_BUTTON_UP:
			return event.button.which == SDL_TOUCH_MOUSEID && (touch.m_IsGestureActive || touch.m_IsLongPressActive);
		default:
			return false;
		}
		const editor::TouchResult result = editor::UpdateTouch
		(
			touch,
			static_cast<u64>(event.tfinger.fingerID),
			phase,
			event.tfinger.x * io.DisplaySize.x,
			event.tfinger.y * io.DisplaySize.y,
			SDL_GetTicks()
		);
		applyLongPress(result);
		if (result.m_HasGestureStarted)
		{
			ui::RequestDragCancel(workspace.m_Canvas); // a plain release would commit the first finger's drag
			io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
			io.AddMousePosEvent(result.m_CenterX, result.m_CenterY);
			io.AddMouseButtonEvent(ImGuiMouseButton_Middle, true);
		}
		else if (result.m_IsGestureActive)
		{
			io.AddMousePosEvent(result.m_CenterX, result.m_CenterY);
		}
		else if (result.m_HasGestureEnded)
		{
			io.AddMouseButtonEvent(ImGuiMouseButton_Middle, false);
		}
		return touch.m_IsLongPressActive || result.m_HasLongPressEnded;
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
} // namespace

int main(int argc, char** argv)
{
#if defined(__OHOS__) && !defined(PRISMLAB_OHOS_APP)
	SDL_SetMainReady();
#endif
#ifdef __ANDROID__
	const ContentUriRegistration contentUriRegistration;
#endif
#ifdef PRISMLAB_OHOS_APP
	std::vector<std::string> packagedArguments;
	std::vector<char*> packagedArgv;
	std::size_t argumentsSize = 0;
	if (void* arguments = SDL_LoadFile("arguments.txt", &argumentsSize))
	{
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
				packagedArguments.emplace_back(line, lineEnd);
			}
			line = next ? next + 1 : end;
		}
		SDL_free(arguments);
		packagedArgv.reserve(static_cast<std::size_t>(argc) + packagedArguments.size());
		for (int i = 0; i < argc; ++i)
		{
			packagedArgv.push_back(argv[i]);
		}
		for (std::string& argument : packagedArguments)
		{
			packagedArgv.push_back(argument.data());
		}
		argc = static_cast<int>(packagedArgv.size());
		argv = packagedArgv.data();
	}
	// An app starts in "/", which it cannot write: documents and settings go beside its preferences.
	if (char* folder = SDL_GetPrefPath("PrismLab", "PrismLab"))
	{
		if (chdir(folder) != 0)
		{
			CORE_LOG_WARNING("cannot work in %s: saving will fail", folder);
		}
		SDL_free(folder);
	}
#endif
	// Debug builds count what the owners that take this allocator ask for, and report what they did not free. Declared
	// first, so that the tracker outlives every one of them.
#ifndef NDEBUG
	core::AllocationTracker allocationTracker{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "editor",
		.m_GuardSize = LEAK_GUARD_BYTES,
		.m_IsThreadSafe = true,
	};
	const core::Allocator editorAllocator = core::TrackingAllocator(allocationTracker);
	const LeakReportAtExit leakReport{ .m_Tracker = allocationTracker };
#else
	const core::Allocator editorAllocator = core::HeapAllocator();
#endif
	// The application owns the one reflection registry (and below the one job system) and passes them down
	// (App/EngineContext.h). The registry comes first because the command-line flags are generated from it.
	FormatOptions options;
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	render::RegisterRenderReflection(registry);
	std::string reflectionErrors;
	if (!reflect::FinalizeRegistry(registry, &reflectionErrors))
	{
		// The generated tables are part of every build, so a registry that does not finalize is a build defect.
		CORE_LOG_ERROR("reflection registry: %s", reflectionErrors.c_str());
		return EXIT_FAILURE;
	}
	editor::AppOptions appOptions; // the strings FormatOptions points into
	int exitCode = 0;
	if (!ParseOptionsReflected(registry, argc, argv, appOptions, options, &exitCode))
	{
		return exitCode;
	}
	const bool isDemo = options.m_DemoName[0] != '\0';
	if (isDemo && !editor::IsDemoName(options.m_DemoName))
	{
		std::fprintf(stderr, "prismlab_editor: unknown demo '%s'\n", options.m_DemoName);
		return 2;
	}
	const bool usesMaterialNodes = options.m_IsSelfTest || isDemo;
	if (usesMaterialNodes && !options.m_HasScene)
	{
		// the scripted checks address the nodes of the material scene by index
		options.m_Workspace.m_Scene = "material";
	}
	const bool isHeadless = options.m_IsSmokeRun || options.m_IsSelfTest || options.m_ScreenshotPath != nullptr ||
		options.m_TourFramePrefix != nullptr;
	// No question may stop a run that the command line drives (a --demo plays in a window).
	options.m_Workspace.m_IsScripted = isHeadless || isDemo;
	// A window falls back to the material scene and says so in its log; a scripted run must not pass on another scene.
	if (isHeadless && options.m_HasScene && editor::MakeScene(options.m_Workspace.m_Scene) == nullptr)
	{
		std::fprintf(stderr, "prismlab_editor: unknown scene '%s'\n", options.m_Workspace.m_Scene);
		return 2;
	}
	if (usesMaterialNodes && std::strcmp(options.m_Workspace.m_Scene, "material") != 0)
	{
		std::fprintf(stderr, "prismlab_editor: the self test and the demos run on the material scene only\n");
		return 2;
	}
	if (isHeadless && options.m_RendererName == nullptr)
	{
		SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy"); // no display needed (an explicit --renderer needs a real window)
	}
	// Before the job system: its threads name themselves in Tracy as they start, and the profiler must outlive them.
	const profile::ProfilerLifetime profilerLifetime(options.m_ShouldStartProfiler);
	if (options.m_ShouldStartProfiler && !profile::IsProfilerRunning())
	{
		CORE_LOG_WARNING("--profile: this build has no Tracy (ENGINE_PROFILER is native or off)");
	}
	profile::SetThreadName("Main thread");
	if (options.m_ZoneSummaryPath)
	{
		profile::BeginZoneStatistics();
	}
	if (!SDL_Init(SDL_INIT_VIDEO))
	{
		CORE_LOG_ERROR("SDL_Init failed: %s", SDL_GetError());
		return 1;
	}
	const int width =
		options.m_Width > 0 ? options.m_Width : (options.m_ScreenshotPath ? SCREENSHOT_WIDTH : WINDOW_WIDTH);
	const int height =
		options.m_Height > 0 ? options.m_Height : (options.m_ScreenshotPath ? SCREENSHOT_HEIGHT : WINDOW_HEIGHT);
#ifdef __OHOS__
	// SDL draws nothing into a hidden window on this platform; screenshot runs use the offscreen video driver anyway.
	constexpr SDL_WindowFlags HEADLESS_WINDOW_FLAGS = 0;
#else
	constexpr SDL_WindowFlags HEADLESS_WINDOW_FLAGS = SDL_WINDOW_HIDDEN;
#endif
	SDL_Window* window = SDL_CreateWindow
	(
		"PrismLab",
		width,
		height,
		isHeadless ? HEADLESS_WINDOW_FLAGS : (appOptions.m_IsFullscreen ? SDL_WINDOW_FULLSCREEN : SDL_WINDOW_RESIZABLE)
	); // headless runs never show a window (an explicit --renderer needs a real video driver, hence hidden)
	SDL_Renderer* renderer = window
		? SDL_CreateRenderer(
			  window,
			  options.m_RendererName ? options.m_RendererName : (isHeadless ? "software" : nullptr)
		  )
		: nullptr;
	if (!window || !renderer)
	{
		CORE_LOG_ERROR("window or renderer creation failed: %s", SDL_GetError());
		SDL_Quit();
		if (isHeadless && options.m_RendererName != nullptr)
		{
			return EXIT_SKIPPED; // the requested renderer is not available here (CTest SKIP_RETURN_CODE)
		}
		return 1;
	}

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
	if (isHeadless)
	{
		io.IniFilename = nullptr; // headless runs must not write imgui.ini
	}
#if defined(__ANDROID__) || defined(PRISMLAB_OHOS_APP)
	io.IniFilename = nullptr; // the working directory of an app package is not kept for ImGui's layout file
#endif
	editor::ApplyTheme(ImGui::GetStyle());
	ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
	ImGui_ImplSDLRenderer3_Init(renderer);
	// The platform layer: bundled-data access now, thread roles, thermal state and tracing for the systems that need them.
	// Desktop reads assets next to the executable; the Android AAssetManager / HarmonyOS resource manager would be passed in
	// PlatformDesc::m_NativeAssetManager (until then those builds use the SDL_LoadFile fallback in LoadFontFile).
	platform::PlatformContext platformContext;
	platform::PlatformDesc platformDesc;
	const char* basePath = ProgramFolder();
	platformDesc.m_AssetRootDirectory = basePath ? basePath : "";
	if (platform::CreatePlatformContext(platformDesc, platformContext) != platform::PlatformStatus::OK)
	{
		CORE_LOG_WARNING("platform context not created (asset root too long?): bundled data falls back to SDL_LoadFile"
		);
	}
	BundledFonts fonts;
	fonts.m_UiData = LoadFontFile(platformContext, "NotoSans-Regular.ttf", fonts.m_UiBytes, fonts.m_UiSize);
	fonts.m_BoldData = LoadFontFile(platformContext, "NotoSans-Bold.ttf", fonts.m_BoldBytes, fonts.m_BoldSize);
	fonts.m_MonoData = LoadFontFile(platformContext, "CascadiaCode.ttf", fonts.m_MonoBytes, fonts.m_MonoSize);
	ui::FontSources sources;
	sources.m_RegularData = fonts.m_UiData;
	sources.m_RegularSize = static_cast<i32>(fonts.m_UiSize);
	sources.m_BoldData = fonts.m_BoldData;
	sources.m_BoldSize = static_cast<i32>(fonts.m_BoldSize);
	sources.m_MonospaceData = fonts.m_MonoData;
	sources.m_MonospaceSize = static_cast<i32>(fonts.m_MonoSize);
	// Everything the editor owns for its lifetime, in one struct (these were function-local statics). Large (text buffers), so it
	// lives on the heap; its members are destroyed in reverse order when `application` goes out of scope, after the explicit
	// shutdown calls below.
	struct EditorApplication
	{
		ui::Context m_Ui; // fonts and canvas text backends
		editor::MsdfTextHost m_MsdfText;
		editor::Workspace m_Workspace;
		editor::EditorGpu m_EditorGpu; // the one GPU device and shader service of the three below, created on first use
		render::EditorPreview m_EditorPreview; // the material preview of the Viewport
		editor::StressGpu m_StressGpu; // the stress scene's 3D picture
		editor::ModelViewerGpu m_ModelViewerGpu; // the Model Viewer panel's picture
	};
	const std::unique_ptr<EditorApplication> application = std::make_unique<EditorApplication>();
	ui::SetCurrentContext(&application->m_Ui);
	ui::LoadFonts(application->m_Ui, sources);
	// Crash files (Platform/CrashHandler.h) go to the preferences folder, which SDL creates. Installed before the job
	// system so that every worker registers as it starts. Never uninstalled: a crash during shutdown is reported too,
	// and the process ends right after.
	platform::CrashHandler crashHandler;
	std::string crashFolder;
	if (char* preferencesFolder = SDL_GetPrefPath("PrismLab", "PrismLab"))
	{
		crashFolder = preferencesFolder;
		SDL_free(preferencesFolder);
		const platform::PlatformStatus crashStatus = platform::InstallCrashHandler
		(
			{ .m_OutputDirectory = crashFolder.c_str(), .m_FilePrefix = CRASH_FILE_PREFIX },
			crashHandler
		);
		if (crashStatus != platform::PlatformStatus::OK)
		{
			CORE_LOG_WARNING("crash handler not installed: %s", platform::GetPlatformStatusName(crashStatus));
			crashFolder.clear();
		}
	}
	// The application owns the one job system and passes it down with the registry (App/EngineContext.h).
	const u32 hardwareThreads = std::max(1u, std::thread::hardware_concurrency());
	const u32 defaultWorkerCount =
		hardwareThreads > RESERVED_THREAD_COUNT ? hardwareThreads - RESERVED_THREAD_COUNT : 0;
	WorkerStartContext workerStart{
		.m_Platform = &platformContext,
		.m_CrashHandler = crashHandler.m_State != nullptr ? &crashHandler : nullptr,
	};
	jobs::JobSystem jobSystem({
		.m_WorkerThreadCount =
			options.m_WorkerThreadCount >= 0 ? static_cast<u32>(options.m_WorkerThreadCount) : defaultWorkerCount,
		.m_WorkerStartCallback = StartEditorWorker,
		.m_WorkerStartUserData = &workerStart,
	});
	// Per-thread scratch memory for the temporaries of one job or one function (Core/MemoryContext.h): one table sized for the
	// job system's threads, handed down in the EngineContext. Declared after the job system, so it is released first.
	struct ScratchOwner
	{
		explicit ScratchOwner(u32 slotCount)
		{
			m_IsCreated =
				core::CreateScratchArenas(m_Arenas, core::HeapAllocator(), slotCount, SCRATCH_RESERVE_PER_ARENA);
		}
		~ScratchOwner()
		{
			core::DestroyScratchArenas(m_Arenas);
		}
		ScratchOwner(const ScratchOwner&) = delete;
		ScratchOwner& operator=(const ScratchOwner&) = delete;
		core::ScratchArenas m_Arenas;
		bool m_IsCreated = false;
	} scratchOwner(jobs::ScratchSlotCount(jobSystem)); // creator, workers and blocking threads each own a slot
	if (!scratchOwner.m_IsCreated)
	{
		CORE_LOG_ERROR("cannot reserve scratch memory for %u threads", jobs::ScratchSlotCount(jobSystem));
		return 1;
	}
	const core::MemoryContext memoryContext{
		.m_Mode = core::DEFAULT_ALLOCATOR_MODE,
		.m_Persistent = editorAllocator,
		.m_Frames = nullptr,
		.m_Scratch = &scratchOwner.m_Arenas,
	};
	app::EngineContext engine;
	engine.m_Jobs = &jobSystem;
	engine.m_Memory = &memoryContext;
	engine.m_Registry = &registry;

	// Crisp canvas text at any zoom: only with SDL's GPU renderer (`--renderer gpu`); other renderers keep the bitmap glyphs.
	editor::MsdfTextHost& msdfText = application->m_MsdfText;
	{
		// The glyph atlases are built on the application's one job system.
		const editor::MsdfFontBytes msdfFonts[editor::MSDF_FONT_COUNT] =
		{ { fonts.m_UiData, fonts.m_UiSize },
																		   { fonts.m_BoldData, fonts.m_BoldSize },
																		   { fonts.m_MonoData, fonts.m_MonoSize } };
		if (editor::InitMsdfTextHost(msdfText, renderer, msdfFonts, ui::TextStyle{}, &jobSystem))
		{
			ui::SetMsdfText
			(
				application->m_Ui,
				editor::MsdfBackend(msdfText, 0),
				editor::MsdfBackend(msdfText, 1),
				editor::MsdfBackend(msdfText, 2)
			);
			CORE_LOG_INFO("canvas text: MSDF on the GPU renderer");
		}
	}

	editor::Workspace& workspace = application->m_Workspace;
	reflect::PlotNames plotNames; // series names of the plotted statistics, alive until the trace is written
	const reflect::TypeInfo* frameStatsType = reflect::FindType(registry, "render::FrameStats");
	const reflect::TypeInfo* canvasStatsType = reflect::FindType(registry, "ui::CanvasStats");
	// Bundled tours sit next to the executable (copied by the build), like the fonts.
	const std::string tourFolder = std::string(basePath ? basePath : "") + "tours/";
	options.m_Workspace.m_TourFolder = tourFolder.c_str();
	editor::InitializeWorkspace(workspace, options.m_Workspace, engine);
	// Persistent user settings (Editor/Settings.h): loaded now, saved at exit. Headless runs never read or write the file.
	std::string settingsPath;
	if (!isHeadless)
	{
		if (char* preferencesFolder = SDL_GetPrefPath("PrismLab", "PrismLab"))
		{
			settingsPath = std::string(preferencesFolder) + "settings.json";
			// Autosave files go beside the settings, a folder the user can write to. A demo drives itself: no files.
			if (!options.m_Workspace.m_IsScripted)
			{
				SDL_Time startTime = 0; // stays 0 without a clock: the autosaves then skip the names earlier runs took
				SDL_GetCurrentTime(&startTime);
				editor::EnableAutosave(workspace, preferencesFolder, static_cast<u64>(SDL_NS_TO_MS(startTime)));
				editor::FindRecoveryOffers(workspace); // what a run that did not close cleanly left there
			}
			SDL_free(preferencesFolder);
			editor::UserSettings userSettings = editor::ReadUserSettings(workspace);
			const editor::SettingsLoadStatus settingsStatus =
				editor::LoadSettingsFile(registry, settingsPath.c_str(), userSettings);
			if (settingsStatus == editor::SettingsLoadStatus::LOADED)
			{
				editor::ApplyUserSettings(userSettings, workspace);
			}
			else if (settingsStatus == editor::SettingsLoadStatus::UNREADABLE)
			{
				// Saving at exit would replace what the user wrote with the defaults.
				CORE_LOG_WARNING("settings not read, left as they are: %s", settingsPath.c_str());
				settingsPath.clear();
			}
		}
	}

	editor::SelfTest selftest;
	int frameCount = 0;
	int recordedFrameCount = 0;
	int selfTestHoverFrames = 0;
	int targetFrameCount =
		options.m_ScreenshotPath ? options.m_ScreenshotAfterFrames : (options.m_IsSmokeRun ? SMOKE_FRAME_COUNT : 0);
	// A shorter screenshot run would end before the tour is read and pass over one that is missing.
	if (options.m_ScreenshotPath && options.m_Workspace.m_TourPath[0] != '\0')
	{
		targetFrameCount = std::max(targetFrameCount, STARTUP_TOUR_FRAME_COUNT);
	}
	bool isRunning = true;
	bool isBackgrounded = false;
	bool hasScreenshotFailed = false;
	std::vector<float> canvasMillis;
	std::vector<float> frameMillis;
	u32 visibleNodeCount = 0;
	u64 previousMicros = profile::CurrentTimeMicroseconds();
	f32 smoothedFramesPerSecond = 60.0f;
	editor::TouchState touch;
	// Model files load on background jobs only in an interactive run with workers: captures, demos and tours keep the
	// load inside the frame, so a given frame always shows the same thing.
	const bool hasJobWorkers = options.m_WorkerThreadCount != 0 && (options.m_WorkerThreadCount > 0 || defaultWorkerCount > 0);
	// The job policy can switch the background queue off; a load submitted to it would then never start.
	const bool hasBackgroundQueue = hasJobWorkers && jobSystem.m_BackgroundLane != nullptr;
	const bool isLoadingInBackground = !isHeadless && hasBackgroundQueue && options.m_DemoName[0] == '\0' &&
		options.m_Workspace.m_TourPath[0] == '\0';
	jobs::JobSystem* const loadJobs = isLoadingInBackground ? &jobSystem : nullptr;
	if (char* preferencesFolder = SDL_GetPrefPath("PrismLab", "PrismLab"))
	{
		application->m_ModelViewerGpu.m_TextureCacheDirectory = std::string(preferencesFolder) + "texture-cache";
		SDL_free(preferencesFolder);
		// Without the folder every cache write fails and the next load compresses again: not an error.
		MARK_UNUSED(SDL_CreateDirectory(application->m_ModelViewerGpu.m_TextureCacheDirectory.c_str()));
	}
	// Frame limiter (Platform/FrameLimiter.h): rests after each frame to the target rate to save battery and heat.
	// Off for headless runs (they must finish fast), scripted demos and --no-frame-limit (benchmarks).
	platform::FrameLimiterConfig frameLimiterConfig;
	frameLimiterConfig.m_IsEnabled = !isHeadless && !options.m_ShouldDisableFrameLimit && options.m_DemoName[0] == '\0';
	platform::FrameLimiterState frameLimiterState;
	platform::CreateFrameLimiter(frameLimiterState);
	const platform::FrameClock frameClock = platform::GetSystemFrameClock(frameLimiterState);
	platform::ThermalState thermalState;
	u64 lastThermalPollMicros = 0;
	// MaterialX file dialogs (File menu): SDL calls the callback when the user chooses or cancels, possibly on another thread.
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
	// On the heap: a dialog still showing at quit may answer after this function's locals are gone.
	std::unique_ptr<FileDialogResult> fileDialogOwner = std::make_unique<FileDialogResult>();
	FileDialogResult& fileDialog = *fileDialogOwner;
	auto onFileChosen = [](void* userdata, const char* const* fileList, int)
	{
		FileDialogResult& result = *static_cast<FileDialogResult*>(userdata);
		const std::lock_guard<std::mutex> lock(result.m_Mutex);
		result.m_IsOpen = false;
		if (fileList == nullptr) // an error; an empty list is a cancel
		{
			const char* reason = SDL_GetError(); // SDL keeps the message per thread: it is read on this one
			result.m_Error = reason[0] != '\0' ? reason : "no reason reported";
		}
		else if (fileList[0] != nullptr)
		{
			result.m_Path = fileList[0];
			result.m_IsReady = true;
		}
	};
	editor::EditorGpu& editorGpu = application->m_EditorGpu;
	editorGpu.m_Context = { .m_Jobs = &jobSystem, .m_Allocator = editorAllocator };
	editor::AttachEditorGpuRenderer(editorGpu, renderer); // "gpu" renderer: the panels' pictures need no readback
	render::EditorPreview& editorPreview = application->m_EditorPreview;
	editor::StressGpu& stressGpu = application->m_StressGpu;
	editor::ModelViewerGpu& modelViewerGpu = application->m_ModelViewerGpu;
	editor::PreviewView previewView;
	// Workspace::m_DocumentSerial of the document whose shader the preview holds; none yet.
	u32 previewDocumentSerial = ~0u;
	// The shader failure the Log panel shows already: each one is written once.
	u64 loggedShaderFailureVersion = 0;
	std::string loggedShaderError;
	ui::View loggedView = workspace.m_Canvas.m_View;
	editor::WheelInput wheelInput;
#ifdef _WIN32
	editor::WheelGestureHold wheelHold;
	const u32 wheelMarkerEvent = editor::InstallWindowsTouchpadHook(wheelHold);
	bool isNextWheelPan = false;
	bool isNextWheelHorizontal = false;
	i32 nextWheelDelta = 0;
#endif
	while (isRunning)
	{
		PROFILE_ZONE("Frame");
		SDL_Event event;
		bool hasInputEvent = false; // anything the user did: the frame limiter leaves its idle rate at once
		while (SDL_PollEvent(&event))
		{
#ifdef _WIN32
			if (wheelMarkerEvent != 0 && event.type >= wheelMarkerEvent && event.type - wheelMarkerEvent < 4u)
			{
				const u32 markerFlags = event.type - wheelMarkerEvent;
				isNextWheelPan = (markerFlags & 1u) != 0;
				isNextWheelHorizontal = (markerFlags & 2u) != 0;
				nextWheelDelta = event.user.code;
				continue;
			}
#endif
			if (event.type == SDL_EVENT_WILL_ENTER_BACKGROUND)
			{
				isBackgrounded = true;
			}
			else if (event.type == SDL_EVENT_DID_ENTER_FOREGROUND)
			{
				isBackgrounded = false;
				previousMicros = profile::CurrentTimeMicroseconds();
			}
#if defined(__ANDROID__) || defined(__OHOS__)
			if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
				(event.key.key == SDLK_AC_BACK || event.key.scancode == SDL_SCANCODE_AC_BACK))
			{
				ImGuiContext& context = *ImGui::GetCurrentContext();
				if (!context.OpenPopupStack.empty())
				{
					// Modal dialogs handle Escape as their cancel action on the next frame.
					if (ImGui::GetTopMostPopupModal() != nullptr)
					{
						io.AddKeyEvent(ImGuiKey_Escape, true);
						io.AddKeyEvent(ImGuiKey_Escape, false);
					}
					else
					{
						ImGui::ClosePopupToLevel(context.OpenPopupStack.Size - 1, true);
					}
				}
				else
				{
					editor::RequestDiscard(workspace, editor::DiscardAction::QUIT, "");
				}
				continue;
			}
#endif
			hasInputEvent = true;
			if (HandleTouch(touch, event, io, workspace))
			{
				continue; // consumed by a two-finger gesture
			}
#ifdef _WIN32
			const int previousInputCount = ImGui::GetCurrentContext()->InputEventsQueue.Size;
#endif
			ImGui_ImplSDL3_ProcessEvent(&event);
#ifdef _WIN32
			if (event.type == SDL_EVENT_MOUSE_WHEEL)
			{
				const ImVector<ImGuiInputEvent>& inputEvents = ImGui::GetCurrentContext()->InputEventsQueue;
				const f32 expectedDelta = static_cast<f32>(nextWheelDelta) / static_cast<f32>(editor::WHEEL_NOTCH_DELTA);
				const bool matchesMarker = isNextWheelHorizontal ?
					(event.wheel.x == expectedDelta && event.wheel.y == 0.0f) :
					(event.wheel.x == 0.0f && event.wheel.y == expectedDelta);
				if (isNextWheelPan && matchesMarker && inputEvents.Size > previousInputCount &&
					inputEvents.back().Type == ImGuiInputEventType_MouseWheel)
				{
					editor::RecordWheelPan(wheelInput, inputEvents.back().EventId);
				}
				isNextWheelPan = false;
				nextWheelDelta = 0;
			}
#endif
			if (event.type == SDL_EVENT_QUIT)
			{
#ifdef __ANDROID__
				isRunning = false; // the activity is going away and waits for this thread: nothing can be asked
#else
				// The window close request. With unsaved changes the editor asks first and quits later through
				// m_IsQuitRequested; a minimized window comes back so that the question can be seen.
				if (!editor::RequestDiscard(workspace, editor::DiscardAction::QUIT, "") &&
					(SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0)
				{
					SDL_RestoreWindow(window);
				}
#endif
			}

			if (event.type == SDL_EVENT_RENDER_TARGETS_RESET || event.type == SDL_EVENT_RENDER_DEVICE_RESET)
			{
				// The model viewer uploads only a changed picture: tell it the one it uploaded may be gone.
				editor::InvalidateModelViewerPicture(modelViewerGpu);
			}
		}
		if (isBackgrounded && isRunning)
		{
			SDL_Delay(BACKGROUND_WAIT_MILLISECONDS);
			continue;
		}
		if (!isRunning)
		{
			break;
		}
		const editor::TouchResult touchTimer = editor::UpdateTouchTime(touch, SDL_GetTicks());
		if (touchTimer.m_HasLongPressStarted)
		{
			editor::RequestWorkspaceDragCancel(workspace);
			io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
			io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
			io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
		}
		const u64 startMicros = profile::CurrentTimeMicroseconds();
		const f32 deltaSeconds = static_cast<f32>(startMicros - previousMicros) * 1.0e-6f;
		previousMicros = startMicros;
		if (deltaSeconds > 0.0f)
		{
			smoothedFramesPerSecond += (1.0f / deltaSeconds - smoothedFramesPerSecond) * FPS_SMOOTHING_WEIGHT;
		}
		const editor::SelfTestFrameInfo selfTestFrame = options.m_SelfTestFramePrefix
			? editor::GetSelfTestFrameInfo(selftest) : editor::SelfTestFrameInfo{};
		const u32 failedCountBeforeFrame = selftest.m_FailedCount;
		const bool isHoverFrame = selfTestHoverFrames > 0;
		if (options.m_IsSelfTest && !isHoverFrame)
		{
			editor::SelfTestBeforeFrame(selftest, workspace);
		}
		else if (options.m_DemoName[0] != '\0')
		{
			editor::DemoBeforeFrame(options.m_DemoName, frameCount, workspace);
		}
		ImGui_ImplSDLRenderer3_NewFrame();
		ImGui_ImplSDL3_NewFrame();
		if (options.m_IsSelfTest || options.m_TourFramePrefix)
		{
			ImGui::GetIO().DeltaTime = SELF_TEST_SECONDS_PER_FRAME; // after the backend has written the measured time
		}
		if (options.m_TourFramePrefix && frameCount > 1 && (frameCount - 1) % TOUR_STEP_FRAME_INTERVAL == 0 &&
			workspace.m_Tour.m_Status == editor::TourStatus::RUNNING)
		{
			if (!editor::TourNext(workspace.m_Tour, *workspace.m_Document))
			{
				std::fprintf(stderr, "tour recording failed: %s\n", workspace.m_Tour.m_Error.c_str());
				hasScreenshotFailed = true;
			}
			ui::ClearSelection(workspace.m_Canvas);
		}
		ImGui::NewFrame();
		const editor::WheelFrameTotals wheelTotals = editor::ReadWheelFrame(wheelInput);
		for (ui::CanvasState* canvas : { &workspace.m_Canvas, &workspace.m_FrameGraphPanel.m_Canvas })
		{
			canvas->m_HasWheelFrameTotals = true;
			canvas->m_WheelPan = { wheelTotals.m_PanX, wheelTotals.m_PanY };
			canvas->m_WheelZoom = wheelTotals.m_Zoom;
		}
#ifdef __ANDROID__
		ReserveSystemBars(window);
#endif
		if (options.m_SelfTestFramePrefix)
		{
			ImGui::BeginViewportSideBar("##SelfTestCaption", ImGui::GetMainViewport(), ImGuiDir_Up,
				SELF_TEST_CAPTION_HEIGHT, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
			ImGui::End();
		}
		editor::DrawWorkspace(workspace, smoothedFramesPerSecond);
		// Statistics tagged `plot` become profile plot series (Reflect/ProfileStats.h): one call per statistics struct.
		if (frameStatsType != nullptr)
		{
			reflect::PlotStats(plotNames, *frameStatsType, &workspace.m_StressPanel.m_Stats);
		}
		if (canvasStatsType != nullptr)
		{
			reflect::PlotStats(plotNames, *canvasStatsType, &workspace.m_Canvas.m_Stats);
		}
		if (workspace.m_FileRequest != editor::FileRequest::NONE)
		{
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
				static const SDL_DialogFileFilter MATERIALX_FILTERS[] =
				{
				    { "MaterialX (*.mtlx)", "mtlx" },
				};
				static const SDL_DialogFileFilter DOCUMENT_FILTERS[] =
				{ { "PrismLab document (*.prismdoc)",
																		   editor::DOCUMENT_FILE_EXTENSION } };
				switch (request)
				{
				case editor::FileRequest::IMPORT_MATERIALX:
					SDL_ShowOpenFileDialog(onFileChosen, &fileDialog, window, MATERIALX_FILTERS, 1, nullptr, false);
					break;
				case editor::FileRequest::OPEN_DOCUMENT:
					SDL_ShowOpenFileDialog(onFileChosen, &fileDialog, window, DOCUMENT_FILTERS, 1, nullptr, false);
					break;
				case editor::FileRequest::SAVE_DOCUMENT:
					SDL_ShowSaveFileDialog(onFileChosen, &fileDialog, window, DOCUMENT_FILTERS, 1, "material.prismdoc");
					break;
				default:
					SDL_ShowSaveFileDialog(onFileChosen, &fileDialog, window, MATERIALX_FILTERS, 1, "material.mtlx");
					break;
				}
			}
		}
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
				editor::LogToWorkspace
				(
					workspace,
					editor::LogLevel::ERR,
					"File dialog failed: %s",
					dialogError.c_str()
				);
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
					editor::ExportMaterialXFile(workspace, chosenPath.c_str());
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
					editor::SaveDocumentToPath(workspace, chosenPath.c_str());
				}
			}
		}
		if (!options.m_IsSmokeRun)
		{
			// The renderer's live picture of the material (Source/Render/EditorPreview.h): a new HLSL version recompiles in the
			// background, value edits rewrite the parameter block, no GPU or DXC keeps the CPU placeholder in the panel.
			editor::ViewportSlot& slot = editor::GetViewport(workspace);
			editor::ModelViewerPanel& modelViewer = workspace.m_ModelViewerPanel;
			if (modelViewer.m_WantsPicture)
			{
				SDL_Texture* modelPicture = editor::UpdateModelViewerGpu
				(
					modelViewerGpu,
					editorGpu,
					renderer,
					modelViewer,
					workspace.m_Document->Material(),
					&workspace.m_OutlinerPanel,
					loadJobs
				);
				modelViewer.m_Texture = static_cast<u64>(reinterpret_cast<std::uintptr_t>(modelPicture));
				modelViewer.m_IsRendererAvailable = modelViewerGpu.m_IsReady;
				modelViewer.m_TextureWidth = modelPicture ? modelViewerGpu.m_Width : 0;
				modelViewer.m_TextureHeight = modelPicture ? modelViewerGpu.m_Height : 0;
			}
			editor::StressPanel& stress = workspace.m_StressPanel;
			if (stress.m_WantsPicture)
			{
				// The renderer's 3D picture of the stress scene (StressGpu.h), shown in the panel and/or the Viewport.
				SDL_Texture* picture = editor::UpdateStressGpu(stressGpu, editorGpu, renderer, stress);
				stress.m_TextureId = static_cast<u64>(reinterpret_cast<std::uintptr_t>(picture));
				stress.m_TextureWidth = picture ? editor::STRESS_PICTURE_WIDTH : 0;
				stress.m_TextureHeight = picture ? editor::STRESS_PICTURE_HEIGHT : 0;
			}
			const bool stressInViewport = stress.m_ShowsInViewport && stress.m_TextureId != 0;
			// Only a material preview below says anything about a shader.
			slot.m_MaterialProgramState = render::MaterialProgramState::EMPTY;
			slot.m_HasMaterialPipeline = false;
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
				slot.m_OverlayText[0] = '\0';
				render::EditorPreviewInput input;
				editor::ControlPreviewView(previewView, input.m_Shape, slot.m_Input);
				input.m_Version = material->m_Version;
				input.m_Hlsl = &material->m_Hlsl;
				input.m_Parameters = &material->m_Parameters;
				input.m_ParameterPlaces = &material->m_ParameterPlaces;
				input.m_Yaw = previewView.m_Yaw;
				input.m_Camera = previewView.m_Camera;
				input.m_TargetWidth = slot.m_PanelWidth;
				input.m_TargetHeight = slot.m_PanelHeight;
				render::MaterialProgramState programState = render::MaterialProgramState::EMPTY;
				std::string programError;
				SDL_Texture* texture = editor::UpdateEditorPreviewGpu(editorGpu, editorPreview, renderer, input, programState, programError);
				// The preview keeps its last good shader and picture across documents: another document's are not shown,
				// so a new one starts from the placeholder until a shader of its own is ready.
				if (programState == render::MaterialProgramState::READY)
				{
					previewDocumentSerial = workspace.m_DocumentSerial;
				}

				const bool isPictureOfThisDocument = previewDocumentSerial == workspace.m_DocumentSerial;
				if (!isPictureOfThisDocument)
				{
					texture = nullptr;
				}

				slot.m_TextureId = static_cast<u64>(reinterpret_cast<std::uintptr_t>(texture));
				slot.m_Width = texture ? editorPreview.m_Width : 0;
				slot.m_Height = texture ? editorPreview.m_Height : 0;
				if (programState == render::MaterialProgramState::FAILED && !programError.empty())
				{
					std::snprintf(slot.m_OverlayText, sizeof slot.m_OverlayText, "%s", programError.c_str());
				}
				slot.m_MaterialProgramState = programState;
				slot.m_HasMaterialPipeline = isPictureOfThisDocument &&
					!core::IsNullHandle(editorPreview.m_Program.m_Pipelines.m_LitPipeline);
				const bool isNewShaderFailure =
					loggedShaderFailureVersion != material->m_Version || loggedShaderError != programError;
				if (programState == render::MaterialProgramState::FAILED && isNewShaderFailure)
				{
					editor::LogToWorkspace
					(
						workspace,
						editor::LogLevel::ERR,
						"Material shader failed: %s",
						programError.c_str()
					);
					loggedShaderFailureVersion = material->m_Version;
					loggedShaderError = programError;
				}
				if (editorPreview.m_IsReady && frameCount % FRAME_GRAPH_REFRESH_FRAMES == 0)
				{
					// the renderer's own plan of its last frame replaces the demo graph in the Frame Graph panel
					editor::RefreshLiveFrameGraph
					(
						workspace.m_FrameGraphPanel,
						editorPreview.m_Preview.m_Renderer.m_FrameGraph
					);
				}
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
		if (options.m_IsSelfTest && !isHoverFrame)
		{
			editor::SelfTestAfterFrame(selftest, workspace);
		}
		const bool isCaseFinished = !isHoverFrame && selfTestFrame.m_Name != nullptr && selftest.m_FrameInTest == 0;
		if (isHoverFrame)
		{
			--selfTestHoverFrames;
		}
		else if (selfTestFrame.m_Name != nullptr && !isCaseFinished &&
			(io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f) &&
			!io.MouseDown[0] && !io.MouseDown[1] && !io.MouseDown[2])
		{
			selfTestHoverFrames = SELF_TEST_HOVER_FRAMES;
		}
		if (selfTestFrame.m_Name != nullptr)
		{
			ImDrawList* const draw = ImGui::GetForegroundDrawList();
			const ImGuiIO& input = ImGui::GetIO();
			const float captionWidth = std::max(100.0f, input.DisplaySize.x - 32.0f);
			draw->AddRectFilled(ImVec2(8.0f, 8.0f), ImVec2(input.DisplaySize.x - 8.0f, SELF_TEST_CAPTION_HEIGHT - 2.0f),
				IM_COL32(0, 0, 0, 220), 4.0f);
			const char* result = isCaseFinished
				? (selftest.m_FailedCount == failedCountBeforeFrame ? "PASS" : "FAIL") : "RUNNING";
			const std::string caption = std::string(result) + "  " + selfTestFrame.m_Name;
			draw->AddText(ImGui::GetFont(), 20.0f, ImVec2(16.0f, 14.0f), IM_COL32(255, 255, 255, 255),
				caption.c_str(), nullptr, captionWidth);
			if (input.MousePos.x >= 0.0f && input.MousePos.y >= 0.0f && input.MousePos.x < input.DisplaySize.x &&
				input.MousePos.y < input.DisplaySize.y)
			{
				const bool isPressed = input.MouseDown[0] || input.MouseDown[1] || input.MouseDown[2];
				draw->AddCircleFilled
				(
					input.MousePos, 9.0f, isPressed ? IM_COL32(255, 100, 40, 240) : IM_COL32(255, 255, 255, 220)
				);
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
		ImGui::Render();
		const f32 cpuMillis = static_cast<f32>(profile::CurrentTimeMicroseconds() - startMicros) * 0.001f;
		const ImVec4 clearColor = ImGui::GetStyle().Colors[ImGuiCol_DockingEmptyBg];
		SDL_SetRenderDrawColorFloat(renderer, clearColor.x, clearColor.y, clearColor.z, 1.0f);
		SDL_RenderClear(renderer);
		ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
		++frameCount;
		{
			// Log view changes (touch pan and pinch included) so a headless device run can prove them from logcat.
			const ui::View& view = workspace.m_Canvas.m_View;
			if (std::fabs(view.m_Zoom - loggedView.m_Zoom) > 0.005f ||
				std::fabs(view.m_Pan.x - loggedView.m_Pan.x) > 1.0f ||
				std::fabs(view.m_Pan.y - loggedView.m_Pan.y) > 1.0f)
			{
				CORE_LOG_INFO
				(
					"canvas view: zoom %.3f pan %.1f %.1f",
					static_cast<double>(view.m_Zoom),
					static_cast<double>(view.m_Pan.x),
					static_cast<double>(view.m_Pan.y)
				);
				loggedView = view;
			}
		}
		// Collected for the report only: without it a long session would grow two samples a frame.
		if (options.m_ShouldReportTiming && frameCount > TIMING_WARMUP_FRAMES)
		{
			canvasMillis.push_back(workspace.m_Canvas.m_Stats.m_CpuMilliseconds);
			frameMillis.push_back(cpuMillis);
			visibleNodeCount = workspace.m_Canvas.m_Stats.m_VisibleNodeCount;
		}
		if (options.m_ScreenshotPath && frameCount == targetFrameCount)
		{
			if (editor::SaveScreenshot(renderer, options.m_ScreenshotPath))
			{
				std::printf
				(
					"screenshot written: %s (frame %d, %dx%d)\n",
					options.m_ScreenshotPath,
					frameCount,
					width,
					height
				);
			}
			else
			{
				std::printf("screenshot FAILED: %s\n", options.m_ScreenshotPath);
				hasScreenshotFailed = true;
			}
		}
		const char* framePrefix = options.m_TourFramePrefix ? options.m_TourFramePrefix : options.m_SelfTestFramePrefix;
		if (framePrefix && (options.m_TourFramePrefix || selfTestFrame.m_Name != nullptr))
		{
			int copies = 1;
			if (selfTestFrame.m_Name != nullptr && !isHoverFrame)
			{
				// Repeat the rendered image, leaving the test and ImGui frame timing untouched.
				copies = std::max
				(
					1,
					(selfTestFrame.m_Frame + 1) * SELF_TEST_ACTION_VIDEO_FRAMES / selfTestFrame.m_FrameCount -
						selfTestFrame.m_Frame * SELF_TEST_ACTION_VIDEO_FRAMES / selfTestFrame.m_FrameCount
				);
				if (isCaseFinished)
				{
					copies += SELF_TEST_RESULT_VIDEO_FRAMES;
				}
			}
			for (int copy = 0; copy < copies; ++copy)
			{
				char frameNumber[32];
				std::snprintf(frameNumber, sizeof(frameNumber), "%06d.png", ++recordedFrameCount);
				const std::string framePath = std::string(framePrefix) + frameNumber;
				if (!editor::SaveScreenshot(renderer, framePath.c_str()))
				{
					hasScreenshotFailed = true;
					break;
				}
			}
		}
		SDL_RenderPresent(renderer);
		PROFILE_FRAME();
		if (frameLimiterConfig.m_IsEnabled)
		{
			const u64 nowMicros = profile::CurrentTimeMicroseconds();
			if (nowMicros - lastThermalPollMicros >= THERMAL_POLL_INTERVAL_MICROS)
			{
				lastThermalPollMicros = nowMicros;
				MARK_UNUSED(platform::PollThermalState(platformContext, thermalState)); // keeps the last state when unsupported
			}
			// An event ends the idle rest; the 30 frames before it returns also cover animations that follow an event.
			MARK_UNUSED(platform::EndFrame(frameLimiterConfig, frameLimiterState, frameClock, thermalState, hasInputEvent));
		}
		if (frameCount == SMOKE_FRAME_COUNT)
		{
			CORE_LOG_INFO
			(
				"rendered %d frames: video driver %s, renderer %s",
				frameCount,
				SDL_GetCurrentVideoDriver(),
				SDL_GetRendererName(renderer)
			);
		}
		if ((options.m_TourFramePrefix && (hasScreenshotFailed || !workspace.m_StartupFailure.empty() ||
			(workspace.m_Tour.m_Status == editor::TourStatus::FINISHED && (frameCount - 1) % TOUR_STEP_FRAME_INTERVAL == 0))) ||
			workspace.m_IsQuitRequested || (targetFrameCount > 0 && frameCount >= targetFrameCount) ||
			(options.m_IsSelfTest && (selftest.m_IsDone || (options.m_SelfTestFramePrefix && hasScreenshotFailed))))
		{
			isRunning = false;
		}
	}

	// A clean exit: the user was asked about unsaved changes. A loop that ended otherwise leaves them to be recovered.
	if (workspace.m_IsQuitRequested)
	{
		editor::RemoveRecoveryRecords(workspace);
	}

	{
		const std::lock_guard<std::mutex> lock(fileDialog.m_Mutex);
		if (fileDialog.m_IsOpen)
		{
			// Never freed: SDL has no way to close the dialog, and its callback writes here whenever it is answered.
			MARK_UNUSED(fileDialogOwner.release());
		}
	}

	const char* const videoDriverName = SDL_GetCurrentVideoDriver(); // read while SDL is still running
	const std::string videoDriver = videoDriverName != nullptr ? videoDriverName : "(none)";

	if (options.m_ShouldReportTiming)
	{
		std::printf
		(
			"timing scene=%s zoom=%.2f frames=%zu visible_nodes=%u\n",
			options.m_Workspace.m_Scene,
			static_cast<double>(workspace.m_Canvas.m_View.m_Zoom),
			canvasMillis.size(),
			visibleNodeCount
		);
		std::printf
		(
			"  canvas cpu ms: median %.3f  p95 %.3f  max %.3f\n",
			static_cast<double>(Percentile(canvasMillis, 0.5f)),
			static_cast<double>(Percentile(canvasMillis, 0.95f)),
			static_cast<double>(Percentile(canvasMillis, 1.0f))
		);
		std::printf
		(
			"  whole ImGui frame cpu ms (no SDL render): median %.3f  p95 %.3f\n",
			static_cast<double>(Percentile(frameMillis, 0.5f)),
			static_cast<double>(Percentile(frameMillis, 0.95f))
		);
	}
	editor::DestroyModelViewerGpu(modelViewerGpu, editorGpu, loadJobs);
	editor::DestroyStressGpu(stressGpu, editorGpu);
	editor::DestroyStressPanel(workspace.m_StressPanel);
	render::DestroyEditorPreview(editorPreview);
	editor::DestroyEditorGpu(editorGpu); // after every panel's GPU state: the shader service, then the device
	ui::SetMsdfText(application->m_Ui, nullptr, nullptr, nullptr);
	editor::ShutdownMsdfTextHost(msdfText);
	ImGui_ImplSDLRenderer3_Shutdown();
	ImGui_ImplSDL3_Shutdown();
	ImGui::DestroyContext();
	platform::DestroyFrameLimiter(frameLimiterState);
	platform::DestroyPlatformContext(platformContext);
	SDL_DestroyRenderer(renderer);
	SDL_DestroyWindow(window);
	if (!settingsPath.empty())
	{
		const editor::UserSettings userSettings = editor::ReadUserSettings(workspace);
		if (!editor::SaveSettingsFile(registry, settingsPath.c_str(), userSettings))
		{
			CORE_LOG_ERROR("settings not saved: %s", settingsPath.c_str());
		}
	}
	SDL_Quit();
	if (options.m_ZoneSummaryPath)
	{
		if (!profile::WriteZoneSummary(options.m_ZoneSummaryPath))
		{
			CORE_LOG_ERROR("zone summary not written: %s", options.m_ZoneSummaryPath);
		}
		profile::EndZoneStatistics();
	}
	if (hasScreenshotFailed)
	{
		return 1;
	}
	if (isHeadless && !workspace.m_StartupFailure.empty())
	{
		std::fprintf(stderr, "prismlab_editor: %s\n", workspace.m_StartupFailure.c_str());
		return 1;
	}
	if (options.m_IsSelfTest)
	{
		return selftest.m_IsDone && selftest.m_FailedCount == 0 ? 0 : 1;
	}
	if (options.m_IsSmokeRun)
	{
		// The crash folder and the worker start count prove that the editor runs its crash handler and thread roles.
		std::printf
		(
			"smoke ok: %d frames, driver %s, scene %s, crash folder %s, workers started %u of %u\n",
			frameCount,
			videoDriver.c_str(),
			options.m_Workspace.m_Scene,
			crashFolder.empty() ? "(none)" : crashFolder.c_str(),
			workerStart.m_StartedCount.load(std::memory_order_relaxed),
			jobs::WorkerCount(jobSystem)
		);
	}
	return 0;
}
