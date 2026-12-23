// Source/Editor/EditorHostSupport.h
// Host argument parsing and touch input helpers.
// USAGE: ParseOptionsReflected(registry, argc, argv, options, arguments, &exitCode);

#pragma once
#include "Core/BasicTypes.h"
#include "Editor/LifecycleWatch.h"
#include "Editor/TouchGestures.h"
#include "Editor/Workspace.h"

// Forward declarations keep SDL and ImGui out of this header; the .cpp files that call HandleTouch include them.
union SDL_Event;
struct ImGuiIO;
struct ImVec2;

namespace reflect
{
	struct Registry;
}

namespace editor
{
	struct AppOptions;
}

namespace editor_host
{
	struct HostArguments
	{
		bool m_IsSmokeRun = false;
		bool m_ShouldStartProfiler = false;
		const char* m_ZoneSummaryPath = nullptr;
		const char* m_ScreenshotPath = nullptr;
		const char* m_TourFramePrefix = nullptr;
		bool m_ShouldPlayTour = false; // the tour takes its next step by itself
		const char* m_SelfTestFramePrefix = nullptr;
		int m_ScreenshotAfterFrames = 8;
		int m_Width = 0;
		int m_Height = 0;
		f32 m_UIScale = 0.0f; // --ui-scale; 0 = not given (editor::NO_UI_SCALE, Editor/UIScale.h)
		bool m_ShouldReportTiming = false;
		bool m_ShouldDisableFrameLimit = false;
		// --inject-device-loss N: the native Vulkan device is declared lost after N frames (0 = never); a test of the recovery
		i32 m_InjectDeviceLossFrame = 0;
		bool m_IsSelfTest = false;
		i32 m_WorkerThreadCount = -1; // --jobs N; -1 = hardware threads minus the main thread
		bool m_HasScene = false;
		const char* m_DemoName = "";
		// --renderer: an SDL renderer driver name; "gpu" turns on the crisp MSDF canvas text
		const char* m_RendererName = nullptr;
		// --cull: "cpu", "gpu" or "auto" (the default), for the editor's renderers (EditorGPU::m_CullRequest)
		const char* m_CullRequest = "auto";
		editor::WorkspaceOptions m_Workspace;
	};

	// Whether the tour takes its next step without a press on Next: a recording, or a --tour-play run until the
	// user takes the window over. `workspace` holds the options as the running workspace has them.
	inline bool IsTourSteppingAlone(const HostArguments& arguments, const editor::WorkspaceOptions& workspace)
	{
		return arguments.m_TourFramePrefix != nullptr || workspace.m_IsTourAutoPlayed;
	}

	// HostArguments borrows strings from AppOptions, which must remain alive and unchanged while they are used.
	// False requests exit with the code written to the final argument (help or invalid options).
	bool ParseOptionsReflected(const reflect::Registry&, int, char**, editor::AppOptions&, HostArguments&, int*);

	// True means the event was consumed; gesture and long-press handling can also queue ImGui mouse events.
	bool HandleTouch(editor::TouchState&, const SDL_Event&, ImGuiIO&, editor::Workspace&);

	// Turns a long press that has just started into a right click at the finger, in place of the left press it began as.
	void ApplyLongPress(const editor::TouchResult&, ImGuiIO&, editor::Workspace&);

	// Keeps the menu bar, the status bar and the dock space off the edges of the window: `insetMin` from the left and the
	// top, `insetMax` from the right and the bottom. Call after ImGui::NewFrame and before the first window of the frame.
	void ReserveWindowEdges(const ImVec2& insetMin, const ImVec2& insetMax);
} // namespace editor_host
