#include <algorithm>
#include <cstdio>

#include "Editor/AppOptions.h"
#include "Editor/EditorHostSupport.h"
#include "Reflect/CommandLine.h"
#include "UI/Canvas.h"

namespace editor_host
{

	// Flags generated from editor::AppOptions (Source/Reflect/CommandLine.h). The pre-reflection spellings stay as aliases:
	// Tools/scene_screenshots.py, Tools/check.py and the Android launcher use them. `storage` owns the strings that
	// `options` points into. Returns false when the program should exit now with *exitCode (--help or a bad flag).
	bool ParseOptionsReflected(
		const reflect::Registry& registry,
		int argc,
		char** argv,
		editor::AppOptions& storage,
		HostArguments& options,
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

		const reflect::CommandLineResult result =
			reflect::ParseCommandLine(registry, argc, argv, targets, aliases);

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
		options.m_ZoneSummaryPath =
			storage.m_ZoneSummaryPath.empty() ? nullptr : storage.m_ZoneSummaryPath.c_str();

		options.m_ScreenshotPath =
			storage.m_ScreenshotPath.empty() ? nullptr : storage.m_ScreenshotPath.c_str();

		options.m_SelfTestFramePrefix =
			storage.m_SelfTestFramePrefix.empty() ? nullptr : storage.m_SelfTestFramePrefix.c_str();

		if (options.m_SelfTestFramePrefix &&
			(!storage.m_IsSelfTest || storage.m_IsSmokeRun || !storage.m_ScreenshotPath.empty() ||
			 !storage.m_TourPath.empty() || !storage.m_TourFramePrefix.empty() ||
			 !storage.m_DemoName.empty()))
		{
			std::fprintf
			(
				stderr,
				"prismlab_editor: --selftest-frames requires --selftest and no other scripted mode\n"
			);

			*exitCode = 2;

			return false;
		}

		options.m_TourFramePrefix =
			storage.m_TourFramePrefix.empty() ? nullptr : storage.m_TourFramePrefix.c_str();

		if (options.m_TourFramePrefix &&
			(storage.m_TourPath.empty() || storage.m_IsSelfTest || storage.m_IsSmokeRun ||
			 !storage.m_ScreenshotPath.empty() || storage.m_TourStepCount != 0 ||
			 !storage.m_DemoName.empty() || !storage.m_RendererName.empty()))
		{
			std::fprintf
			(
				stderr,
				"prismlab_editor: --tour-frames requires --tour and no other scripted mode, renderer, or --tour-steps\n"
			);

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
			const int fieldCount = std::sscanf
			(
				storage.m_Size.c_str(),
				"%dx%d%c",
				&options.m_Width,
				&options.m_Height,
				&trailing
			);

			if (fieldCount != 2 || options.m_Width <= 0 || options.m_Height <= 0)
			{
				const char* const sizeText = storage.m_Size.c_str();
				std::fprintf
				(
					stderr,
					"prismlab_editor: --size expects WIDTHxHEIGHT, got '%s'\n",
					sizeText
				);

				*exitCode = 2;

				return false;
			}
		}

		if (!storage.m_Scene.empty())
		{
			options.m_Workspace.m_Scene = storage.m_Scene.c_str();
			options.m_HasScene = true;
		}

		options.m_RendererName =
			storage.m_RendererName.empty() ? nullptr : storage.m_RendererName.c_str();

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

}
