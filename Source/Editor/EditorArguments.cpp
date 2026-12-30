// Source/Editor/EditorArguments.cpp

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <string>
#include <system_error>

#include "Editor/AppOptions.h"
#include "Editor/EditorGPU.h"
#include "Editor/EditorHostSupport.h"
#include "Editor/UIScale.h"
#include "Reflect/CommandLine.h"
#include "UI/Canvas.h"

namespace
{
	// Largest --size width or height in pixels: the common GPU texture limit, so a typo cannot ask for a multi-gigabyte window or
	// screenshot surface before SDL_CreateWindow.
	constexpr int MAX_WINDOW_DIMENSION = 16384;

	// Reads one decimal number at `cursor` and moves `cursor` past it. False when there is no number or it does not fit an int;
	// from_chars reports that instead of the undefined behaviour sscanf has for an overflowing %d.
	bool ReadWindowDimension(const char*& cursor, const char* end, int& value)
	{
		const std::from_chars_result result = std::from_chars(cursor, end, value);

		if (result.ec != std::errc())
		{
			return false;
		}

		cursor = result.ptr;

		return true;
	}

	// "WIDTHxHEIGHT" with nothing before or after it. False when the text has another shape or a number does not fit an int;
	// the range of the numbers is checked by the caller.
	bool ParseWindowSizeText(const std::string& text, int& width, int& height)
	{
		const char* cursor = text.data();
		const char* const end = cursor + text.size();

		if (!ReadWindowDimension(cursor, end, width))
		{
			return false;
		}

		const bool hasSeparator = cursor != end && *cursor == 'x';

		if (!hasSeparator)
		{
			return false;
		}

		++cursor;

		if (!ReadWindowDimension(cursor, end, height))
		{
			return false;
		}

		return cursor == end;
	}

	// The short spellings of the flags (used by Tools/SceneScreenshots.py, Tools/Check.py and the Android launcher).
	const reflect::CommandLineAlias COMMAND_LINE_ALIASES[] =
	{
		{ .m_Flag = "smoke", .m_Target = "app.is-smoke-run" },
		{ .m_Flag = "selftest", .m_Target = "app.is-self-test" },
		{ .m_Flag = "selftest-frames", .m_Target = "app.self-test-frame-prefix" },
		{ .m_Flag = "profile", .m_Target = "app.should-start-profiler" },
		{ .m_Flag = "zone-summary", .m_Target = "app.zone-summary-path" },
		{ .m_Flag = "screenshot", .m_Target = "app.screenshot-path" },
		{ .m_Flag = "tour-frames", .m_Target = "app.tour-frame-prefix" },
		{ .m_Flag = "tour-play", .m_Target = "app.should-play-tour" },
		{ .m_Flag = "after", .m_Target = "app.screenshot-after-frames" },
		{ .m_Flag = "size", .m_Target = "app.size" },
		{ .m_Flag = "ui-scale", .m_Target = "app.ui-scale" },
		{ .m_Flag = "fullscreen", .m_Target = "app.is-fullscreen" },
		{ .m_Flag = "report-timing", .m_Target = "app.should-report-timing" },
		{ .m_Flag = "perf-hud", .m_Target = "app.should-show-performance-hud" },
		{ .m_Flag = "no-frame-limit", .m_Target = "app.should-disable-frame-limit" },
		{ .m_Flag = "inject-device-loss", .m_Target = "app.inject-device-loss-frame" },
		{ .m_Flag = "scene", .m_Target = "app.scene" },
		{ .m_Flag = "renderer", .m_Target = "app.renderer-name" },
		{ .m_Flag = "cull", .m_Target = "app.cull-mode" },
		{ .m_Flag = "demo", .m_Target = "app.demo-name" },
		{ .m_Flag = "select", .m_Target = "app.select-nodes" },
		{ .m_Flag = "open", .m_Target = "app.open-panel" },
		{ .m_Flag = "zoom", .m_Target = "app.zoom" },
		{ .m_Flag = "focus", .m_Target = "app.focus-node" },
		{ .m_Flag = "reset-layout", .m_Target = "app.should-reset-layout" },
		{ .m_Flag = "jobs", .m_Target = "app.worker-thread-count" },
		{ .m_Flag = "tour", .m_Target = "app.tour-path" },
		{ .m_Flag = "tour-steps", .m_Target = "app.tour-step-count" },
		{ .m_Flag = "import", .m_Target = "app.import-path" },
		{ .m_Flag = "document", .m_Target = "app.document-path" },
		{ .m_Flag = "save-document", .m_Target = "app.save-document-path" },
	};

	// --document does not mix with another way to fill the first frame, and --save-document needs a run that ends by itself.
	// False (with *exitCode 2) after the reason on stderr.
	bool IsDocumentUseAllowed(const editor::AppOptions& storage, bool hasScreenshotPath, bool hasTourPath, int* exitCode)
	{
		const bool hasDocumentPath = !storage.m_DocumentPath.empty();
		const bool hasImportPath = !storage.m_ImportPath.empty();
		const bool hasSaveDocumentPath = !storage.m_SaveDocumentPath.empty();
		const char* reason = nullptr;

		if (hasDocumentPath && hasImportPath)
		{
			reason = "--document and --import cannot be combined";
		}
		else if (hasDocumentPath && hasTourPath)
		{
			reason = "--document and --tour cannot be combined";
		}
		else if (hasSaveDocumentPath && !storage.m_IsSmokeRun && !hasScreenshotPath)
		{
			reason = "--save-document requires --smoke or --screenshot";
		}

		if (reason == nullptr)
		{
			return true;
		}

		std::fprintf(stderr, "PrismLabEditor: %s\n", reason);
		*exitCode = 2;

		return false;
	}
} // namespace

namespace editor_host
{
	// The first-frame view and the startup tour or import; the strings stay owned by `storage`.
	void CopyWorkspaceOptions(const editor::AppOptions& storage, editor::WorkspaceOptions& workspace)
	{
		workspace.m_SelectNodes = storage.m_SelectNodes.c_str();
		workspace.m_OpenPanel = storage.m_OpenPanel.c_str();

		if (storage.m_Zoom > 0.0f)
		{
			workspace.m_HasZoom = true;
			workspace.m_Zoom = storage.m_Zoom;
		}

		workspace.m_FocusNode = storage.m_FocusNode;
		workspace.m_ShouldResetLayout = storage.m_ShouldResetLayout;
		workspace.m_TourPath = storage.m_TourPath.c_str();
		workspace.m_TourStepCount = storage.m_TourStepCount;
		workspace.m_ImportPath = storage.m_ImportPath.c_str();
		workspace.m_DocumentPath = storage.m_DocumentPath.c_str();
		workspace.m_ShouldShowPerformanceHUD = storage.m_ShouldShowPerformanceHUD;
	}

	// A build without the self test (ENGINE_EDITOR_SELFTEST=OFF, release packages) refuses --selftest: false with *exitCode 2.
	bool IsSelfTestAllowed(bool isSelfTestRequested, int* exitCode)
	{
		if (isSelfTestRequested && !PRISMLAB_EDITOR_SELFTEST)
		{
			std::fprintf
			(
				stderr,
				"PrismLabEditor: --selftest is not built into this binary (configured with ENGINE_EDITOR_SELFTEST=OFF)\n"
			);

			*exitCode = 2;

			return false;
		}

		return true;
	}

	// --size, --fullscreen and --ui-scale: the window and the scale of its contents; also refuses --selftest in a build without it.
	// False (with *exitCode 2) for a bad value.
	bool ParseWindowOptions(const editor::AppOptions& storage, HostArguments& options, int* exitCode)
	{
		if (!IsSelfTestAllowed(storage.m_IsSelfTest, exitCode))
		{
			return false;
		}

		const bool hasSize = !storage.m_Size.empty();

		if (storage.m_IsFullscreen && hasSize)
		{
			std::fprintf(stderr, "PrismLabEditor: --size and --fullscreen cannot be combined\n");
			*exitCode = 2;

			return false;
		}

		if (hasSize)
		{
			const bool isSizeParsed = ParseWindowSizeText(storage.m_Size, options.m_Width, options.m_Height);
			const bool isSizeInRange = options.m_Width > 0 &&
				options.m_Width <= MAX_WINDOW_DIMENSION &&
				options.m_Height > 0 &&
				options.m_Height <= MAX_WINDOW_DIMENSION;

			if (!isSizeParsed || !isSizeInRange)
			{
				const char* const sizeText = storage.m_Size.c_str();
				std::fprintf
				(
					stderr,
					"PrismLabEditor: --size expects WIDTHxHEIGHT of 1 to %d, got '%s'\n",
					MAX_WINDOW_DIMENSION,
					sizeText
				);

				*exitCode = 2;

				return false;
			}
		}

		const bool hasUIScale = !storage.m_UIScale.empty();
		bool isUIScaleValid = true;

		if (hasUIScale)
		{
			isUIScaleValid = editor::ParseUIScale(storage.m_UIScale.c_str(), options.m_UIScale);
		}

		if (!isUIScaleValid)
		{
			const char* const scaleText = storage.m_UIScale.c_str();
			std::fprintf
			(
				stderr,
				"PrismLabEditor: --ui-scale expects a number from %.1f to %.1f, got '%s'\n",
				static_cast<double>(editor::MIN_UI_SCALE),
				static_cast<double>(editor::MAX_UI_SCALE),
				scaleText
			);

			*exitCode = 2;

			return false;
		}

		return true;
	}

	// --renderer and --cull: the SDL renderer's name and the culling path of the editor's renderers (EditorGPU.h). False (with
	// *exitCode 2) for a --cull other than cpu, gpu or auto.
	bool ParseRendererOptions(const editor::AppOptions& storage, HostArguments& options, int* exitCode)
	{
		options.m_RendererName = storage.m_RendererName.empty() ? nullptr : storage.m_RendererName.c_str();

		if (!editor::IsCullRequest(storage.m_CullMode.c_str()))
		{
			const char* const cullText = storage.m_CullMode.c_str();
			std::fprintf(stderr, "PrismLabEditor: --cull expects cpu, gpu or auto, got '%s'\n", cullText);
			*exitCode = 2;

			return false;
		}

		options.m_CullRequest = storage.m_CullMode.c_str();

		return true;
	}

	// --tour-frames and --tour-play: both play the tour of --tour; false (printed) for a combination that cannot run.
	bool ParseTourOptions(const editor::AppOptions& storage, HostArguments& options, int* exitCode)
	{
		const bool hasTourPath = !storage.m_TourPath.empty();
		const bool hasOtherScript = storage.m_IsSelfTest ||
			storage.m_IsSmokeRun ||
			!storage.m_ScreenshotPath.empty() ||
			storage.m_TourStepCount != 0 ||
			!storage.m_DemoName.empty();

		options.m_TourFramePrefix = storage.m_TourFramePrefix.empty() ? nullptr : storage.m_TourFramePrefix.c_str();

		if (options.m_TourFramePrefix && (!hasTourPath || hasOtherScript))
		{
			std::fprintf(stderr, "PrismLabEditor: --tour-frames requires --tour and no other scripted mode or --tour-steps\n");

			*exitCode = 2;

			return false;
		}

		options.m_ShouldPlayTour = storage.m_ShouldPlayTour;

		if (options.m_ShouldPlayTour && !hasTourPath)
		{
			std::fprintf(stderr, "PrismLabEditor: --tour-play requires --tour\n");

			*exitCode = 2;

			return false;
		}

		return true;
	}

	// False, with the reason on stderr, for a command line the parser refuses or would only follow in part.
	bool IsCommandLineAccepted(const reflect::CommandLineResult& result)
	{
		if (!result.m_IsOk)
		{
			std::fprintf(stderr, "PrismLabEditor: %s (try --help)\n", result.m_Error.c_str());

			return false;
		}

		// A flag typed with one dash is no flag for the parser: going on without it would open a window or draw another picture.
		const auto stray = std::ranges::find_if
		(
			result.m_Positional,
			[](const std::string& argument)
			{
				return argument.starts_with('-');
			}
		);

		if (stray != result.m_Positional.end())
		{
			std::fprintf(stderr, "PrismLabEditor: unknown flag %s (try --help)\n", stray->c_str());

			return false;
		}

		// An empty path or name reads as a flag that was not given: a script would get an interactive window.
		if (!result.m_FlagWithoutValue.empty())
		{
			std::fprintf(stderr, "PrismLabEditor: %s needs a value\n", result.m_FlagWithoutValue.c_str());

			return false;
		}

		return true;
	}

	// Flags generated from editor::AppOptions (Source/Reflect/CommandLine.h), plus COMMAND_LINE_ALIASES. `storage` owns the strings that
	// `options` points into. Returns false when the program should exit now with *exitCode (--help or a bad flag).
	bool ParseOptionsReflected
	(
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
			{
				.m_Prefix = "app",
				.m_TypeName = "editor::AppOptions",
				.m_Object = &storage,
			},
		};

		const reflect::CommandLineResult result =
			reflect::ParseCommandLine(registry, argc, argv, targets, COMMAND_LINE_ALIASES);

		if (result.m_WantsHelp)
		{
			std::printf("%s", reflect::CommandLineHelp(registry, targets).c_str());
			*exitCode = 0;

			return false;
		}

		if (!IsCommandLineAccepted(result))
		{
			*exitCode = 2;

			return false;
		}

		options.m_IsSmokeRun = storage.m_IsSmokeRun;
		options.m_IsSelfTest = storage.m_IsSelfTest;
		options.m_ShouldReportTiming = storage.m_ShouldReportTiming;
		options.m_ShouldDisableFrameLimit = storage.m_ShouldDisableFrameLimit;
		options.m_InjectDeviceLossFrame = storage.m_InjectDeviceLossFrame;
		options.m_ShouldStartProfiler = storage.m_ShouldStartProfiler;
		options.m_ZoneSummaryPath = storage.m_ZoneSummaryPath.empty() ? nullptr : storage.m_ZoneSummaryPath.c_str();

		options.m_ScreenshotPath = storage.m_ScreenshotPath.empty() ? nullptr : storage.m_ScreenshotPath.c_str();

		options.m_SelfTestFramePrefix = storage.m_SelfTestFramePrefix.empty() ? nullptr : storage.m_SelfTestFramePrefix.c_str();

		const bool hasScreenshotPath = !storage.m_ScreenshotPath.empty();
		const bool hasTourPath = !storage.m_TourPath.empty();
		const bool hasTourFramePrefix = !storage.m_TourFramePrefix.empty();
		const bool hasDemoName = !storage.m_DemoName.empty();

		if (!IsDocumentUseAllowed(storage, hasScreenshotPath, hasTourPath, exitCode))
		{
			return false;
		}

		if (options.m_SelfTestFramePrefix &&
			(!storage.m_IsSelfTest ||
				storage.m_IsSmokeRun ||
				hasScreenshotPath ||
				hasTourPath ||
				hasTourFramePrefix ||
				hasDemoName))
		{
			std::fprintf(stderr, "PrismLabEditor: --selftest-frames requires --selftest and no other scripted mode\n");

			*exitCode = 2;

			return false;
		}

		if (!ParseTourOptions(storage, options, exitCode))
		{
			return false;
		}

		options.m_ScreenshotAfterFrames = std::max(storage.m_ScreenshotAfterFrames, 1);

		if (!ParseWindowOptions(storage, options, exitCode))
		{
			return false;
		}

		if (!storage.m_Scene.empty())
		{
			options.m_Workspace.m_Scene = storage.m_Scene.c_str();
			options.m_HasScene = true;
		}

		if (!ParseRendererOptions(storage, options, exitCode))
		{
			return false;
		}

		options.m_DemoName = storage.m_DemoName.c_str();
		options.m_SaveDocumentPath = storage.m_SaveDocumentPath.empty() ? nullptr : storage.m_SaveDocumentPath.c_str();
		CopyWorkspaceOptions(storage, options.m_Workspace);
		options.m_WorkerThreadCount = storage.m_WorkerThreadCount;

		return true;
	}

} // namespace editor_host
