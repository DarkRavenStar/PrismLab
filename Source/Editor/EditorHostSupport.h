#pragma once
#include "SDL3/SDL.h"
#include "imgui.h"

#include "Editor/TouchGestures.h"
#include "Editor/Workspace.h"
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
		const char* m_SelfTestFramePrefix = nullptr;
		int m_ScreenshotAfterFrames = 8;
		int m_Width = 0;
		int m_Height = 0;
		f32 m_UIScale = 0.0f; // --ui-scale; 0 = not given (editor::NO_UI_SCALE, Editor/UIScale.h)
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

	bool
	ParseOptionsReflected(const reflect::Registry&, int, char**, editor::AppOptions&, HostArguments&, int*);

	bool HandleTouch(editor::TouchState&, const SDL_Event&, ImGuiIO&, editor::Workspace&);
}
