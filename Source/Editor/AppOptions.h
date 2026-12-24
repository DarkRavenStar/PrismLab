// Source/Editor/AppOptions.h
// The editor's command-line options as one reflected struct: Source/Reflect turns the fields into flags
// (--app.screenshot-path=out.png, --app.worker-thread-count=4, --help). The short spellings (--screenshot out.png,
// --jobs 4, ...) are aliases listed in EditorArguments.cpp. Attributes read by reflect::ParseCommandLine: min, max, tooltip.

#pragma once

#include <string>

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"

namespace editor
{
	META_STRUCT(options)

	struct AppOptions
	{
		META_PROPERTY(tooltip = "Render a few frames headless and exit")
		bool m_IsSmokeRun = false;

		META_PROPERTY(tooltip = "Run the scripted self test headless and exit")
		bool m_IsSelfTest = false;

		META_PROPERTY(tooltip = "Record the self test to numbered PNG files using this path prefix")
		std::string m_SelfTestFramePrefix;

		META_PROPERTY(tooltip = "Start the Tracy profiler; connect tracy-profiler or tracy-capture to 127.0.0.1")
		bool m_ShouldStartProfiler = false;

		META_PROPERTY(tooltip = "Write a per-zone timing table of the run (count, total, median, p99) to this file")
		std::string m_ZoneSummaryPath;

		META_PROPERTY(tooltip = "Render headless and write the last frame as a PNG")
		std::string m_ScreenshotPath;

		META_PROPERTY(tooltip = "Record a headless tour to numbered PNG files using this path prefix")
		std::string m_TourFramePrefix;

		META_PROPERTY(tooltip = "Play the tour of --tour by itself, one step at a time, without recording")
		bool m_ShouldPlayTour = false;

		META_PROPERTY(min = 1, tooltip = "Frames rendered before the screenshot is taken")
		i32 m_ScreenshotAfterFrames = 8;

		META_PROPERTY(tooltip = "Window or screenshot size as WIDTHxHEIGHT")
		std::string m_Size;

		META_PROPERTY
		(
			tooltip =
				"UI scale from 0.5 to 4 (fonts, panels, node graph); 2 gives 3840x2160 the proportions of 1920x1080. Default: 1 headless, the display's scale in a window"
		)
		std::string m_UIScale;

		META_PROPERTY(tooltip = "Use a borderless window covering the display")
		bool m_IsFullscreen = false;

		META_PROPERTY(tooltip = "Print frame timings at exit")
		bool m_ShouldReportTiming = false;

		META_PROPERTY(tooltip = "Show the Performance HUD (frame time, CPU and GPU time, draws) from the first frame")
		bool m_ShouldShowPerformanceHUD = false;

		META_PROPERTY(tooltip = "Never rest between frames (benchmarks); by default frames are limited to save power")
		bool m_ShouldDisableFrameLimit = false;

		META_PROPERTY(min = 0, tooltip = "Debug: declare the graphics device lost after this many frames (0 = never)")
		i32 m_InjectDeviceLossFrame = 0;

		META_PROPERTY(tooltip = "Demo scene to open (pbr, pbr_error, material, stress, showcase, empty)")
		std::string m_Scene;

		META_PROPERTY(tooltip = "vulkan-native, auto (Vulkan, else SDL), gpu, software; unset = auto (headless: software)")
		std::string m_RendererName;

		META_PROPERTY
		(
			tooltip =
				"Culling of the editor's renderers (stress picture, material preview): auto (the device probe; GPU-driven from "
				"30000 instances on desktop, always on mobile), cpu, gpu"
		)
		std::string m_CullMode = "auto";

		META_PROPERTY(tooltip = "Name of a scripted demo to run")
		std::string m_DemoName;

		META_PROPERTY(tooltip = "Comma separated node indices to select on the first frame")
		std::string m_SelectNodes;

		META_PROPERTY
		(
			tooltip = "Open on the first frames, comma separated: framegraph, history, model-viewer, model-viewer-graph, "
					  "palette, performance, search, stress, stress-3d, stress-viewport"
		)
		std::string m_OpenPanel;

		META_PROPERTY(min = 0.0f, tooltip = "Canvas zoom on the first frame, 0 = default")
		f32 m_Zoom = 0.0f;

		META_PROPERTY(tooltip = "Node to centre the view on, -1 = none")
		i32 m_FocusNode = -1;

		META_PROPERTY(tooltip = "Rebuild the default dock layout even if imgui.ini has one")
		bool m_ShouldResetLayout = false;

		META_PROPERTY(min = -1, max = 1024, tooltip = "Job system worker threads, -1 = hardware threads minus one, 0 = inline")
		i32 m_WorkerThreadCount = -1;

		META_PROPERTY(tooltip = "Start this guided tour (a .tour.json file) on the first frame")
		std::string m_TourPath;

		META_PROPERTY(tooltip = "Import this MaterialX file (.mtlx) on the first frame")
		std::string m_ImportPath;

		META_PROPERTY(tooltip = "Open this editor document (.prismdoc) on the first frame")
		std::string m_DocumentPath;

		META_PROPERTY(tooltip = "Save the open editor document to this path after a headless run")
		std::string m_SaveDocumentPath;

		META_PROPERTY(min = 0, tooltip = "With --app.tour-path: press Next this many times at start")
		i32 m_TourStepCount = 0;
	};
} // namespace editor
