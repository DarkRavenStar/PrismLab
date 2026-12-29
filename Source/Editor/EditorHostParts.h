// Source/Editor/EditorHostParts.h
// What the .cpp files of the editor host share and nothing outside them needs: the shared constants and structs, and the
// functions one of these files calls in another. The public interface is EditorHost.h.

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "SDL3/SDL.h"

#include "App/EngineContext.h"
#include "Core/TrackingAllocator.h"
#include "Editor/EditorGPU.h"
#include "Editor/EditorHostSupport.h"
#include "Editor/FrameSequence.h"
#include "Editor/MSDFTextHost.h"
#include "Editor/ModelViewerGPU.h"
#include "Editor/PrivateClipboard.h"
#include "Editor/SelfTest.h"
#include "Editor/Settings.h"
#include "Editor/StressGPU.h"
#include "Editor/TouchpadWheel.h"
#include "Editor/VulkanUIHost.h"
#ifdef _WIN32
#include "Editor/WindowsTouchpad.h"
#endif
#include "Editor/Workspace.h"
#include "Jobs/JobSystem.h"
#ifdef __ANDROID__
#include "Platform/ContentURI.h"
#endif
#include "Platform/CrashHandler.h"
#include "Platform/FrameLimiter.h"
#include "Platform/IdleRedraw.h"
#include "Platform/PlatformContext.h"
#include "Reflect/ProfileStats.h"
#include "Reflect/Registry.h"
#include "Render/EditorPreview.h"
#include "UI/Canvas.h"
#include "UI/Theme.h"

namespace editor_host
{
	// Constants used by several of the files.
	// Recorded frames a tour step stands before the next (frames while its pointer command plays are not counted).
	constexpr int TOUR_STEP_FRAME_INTERVAL = 120;
	constexpr float SELF_TEST_CAPTION_HEIGHT = 62.0f;
	// A phone app: its files are in a package, and its one window fills the screen.
#if defined(__ANDROID__) || defined(PRISMLAB_OHOS_APP)
	constexpr bool IS_APP_PACKAGE = true;
#else
	constexpr bool IS_APP_PACKAGE = false;
#endif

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

	// What every job worker does once, on itself, before its first job (JobSystemDesc::m_WorkerStartCallback): take the
	// JOB_WORKER thread role (priority, core placement, the Android hint session) and register for crash reports, so a
	// stack overflow on a worker is still written down. Counts the workers that went through here, for --smoke.
	struct WorkerStartContext
	{
		platform::PlatformContext* m_Platform = nullptr;
		platform::CrashHandler* m_CrashHandler = nullptr; // null when no handler is installed
		std::atomic<u32> m_StartedCount{ 0 };
	};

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
		editor_host::BackKeyState m_BackKey; // Android and OpenHarmony/HarmonyOS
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

	// The numbered files of the tour's or the self test's picture sequence that this frame fills.
	struct SequenceFramePlan
	{
		const char* m_Prefix = nullptr;
		u32 m_FirstNumber = 0;
		u32 m_CopyCount = 0; // 0: this frame is not recorded
		bool m_IsRequested = false; // native Vulkan: the frame was asked for before it is rendered
	};

	// EditorHostWindow.cpp

	bool CreateHostWindow
	(
		const editor_host::HostArguments& options,
		const editor::AppOptions& appOptions,
		bool isHeadless,
		bool isNativeRefused,
		HostWindow& result
	);

	bool InitializeImGui
	(
		const HostWindow& window,
		const editor_host::HostArguments& options,
		bool isHeadless,
		std::string& layoutFile
	);

	const char* CreateHostPlatform(platform::PlatformContext& platformContext);

	void LoadBundledFonts(const platform::PlatformContext& platformContext, BundledFonts& fonts);

	void ApplyHostUIScale(EditorApplication& application, const HostRun& host, f32 userScale = 0.0f);

	void LoadUIFonts(EditorApplication& application, const BundledFonts& fonts);

	void InstallHostCrashHandler(platform::CrashHandler& crashHandler, std::string& crashFolder, u32 maxThreads);

	void SaveHostSettings(HostRun& host);

	void LoadHostSettings(HostRun& host, std::string& settingsPath);

	void ApplyPreferences(HostRun& host, FrameLoop& loop, bool hasInputEvent);

	void RestWithoutDrawing();

	void ApplyClipboardMode(const HostRun& host, FrameLoop& loop);

	// EditorHostDevice.cpp

	void InitializeCanvasMSDFText(HostRun& host);

	void InitializeCanvasMSDFTextVulkan(HostRun& host);

	bool StartNativeVulkan(HostRun& host, EditorApplication& application, editor::EditorGPU& editorGpu);

	void DestroyNativeVulkanGPU(EditorApplication& application, jobs::JobSystem* loadJobs);

	bool IsNativeVulkanLost(const HostRun& host);

	bool IsWaitingToRecover(const HostRun& host);

	bool StartNativeVulkan(HostRun& host);

	void RemakeRendererTextures(HostRun& host, FrameLoop& loop);

	bool RecoverNativeVulkan(HostRun& host, FrameLoop& loop);

	void EnableTestAutosave(HostRun& host);

	void InjectDeviceLossIfOrdered(HostRun& host, FrameLoop& loop);

	// EditorHostEvents.cpp

#ifdef __ANDROID__
	void ReserveSystemBars(SDL_Window* window);

	[[nodiscard]] platform::PlatformStatus ReadContentURI
	(
		const char* uri,
		void* userData,
		platform::ContentURIAppendFn append,
		void* destination
	);

	[[nodiscard]] platform::PlatformStatus WriteContentURI(const char* uri, std::span<const u8> bytes, void* userData);
#endif

	void SaveForLifecycleEvent(editor::LifecycleEvent lifecycleEvent, void* userData);

	void PumpEvents(HostRun& host, FrameLoop& loop, bool& hasInputEvent);

	// EditorHostPictures.cpp

	void StartFileDialog(HostRun& host, FileDialogResult& fileDialog);

	void HandleFileDialogAnswer(editor::Workspace& workspace, FileDialogResult& fileDialog);

	void UpdatePanelPictures(HostRun& host, FrameLoop& loop);

	// EditorHostCapture.cpp

	void AdvanceTourRecording(HostRun& host, FrameLoop& loop);

	void FinishSelfTestFrame(HostRun& host, FrameLoop& loop, FrameInfo& frame);

	void SaveTargetScreenshot(HostRun& host, FrameLoop& loop);

	SequenceFramePlan PlanSequenceFrame(const HostRun& host, FrameLoop& loop, const FrameInfo& frame);

	void RequestSequenceFrame(HostRun& host, FrameLoop& loop, SequenceFramePlan& plan);

	void SaveSequenceFrames(HostRun& host, FrameLoop& loop, SequenceFramePlan& plan);

	void FinishVulkanSequencePictures(HostRun& host, FrameLoop& loop);

	// EditorHostPerformance.cpp

	void PlotFrameStats(FrameLoop& loop, editor::Workspace& workspace);

	void FormatCullingPaths(const EditorApplication& application, char* text, u32 capacity);

	void PushPerformanceFrame(HostRun& host, FrameLoop& loop, f32 cpuMillis);

	void ReportTiming(const HostRun& host, const FrameLoop& loop);

	// EditorHostFrameLoop.cpp

	void RefreshFrameLimiterTarget(const HostRun& host, FrameLoop& loop);

	bool InitializeFrameLoop(HostRun& host, FrameLoop& loop, reflect::PlotNames& plotNames);

	void RunFrameLoop(HostRun& host, FrameLoop& loop);
} // namespace editor_host
