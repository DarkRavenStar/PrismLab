// Source/Editor/EditorHost.cpp
// PrismLab editor host: RunEditor, the start-up stages and the end of the run.
// `--smoke` renders 3 frames headless and exits. `--screenshot out.png --after N` renders N frames headless (dummy video
// driver, software renderer: no window, no input) and writes the last one as a PNG. `--scene` picks a demo scene.

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef __OHOS__
#include <unistd.h>
#endif
#include "SDL3/SDL.h"
#if defined(__OHOS__) && !defined(PRISMLAB_OHOS_APP)
// On OpenHarmony/HarmonyOS a plain executable keeps its own main: SDL must not replace it.
#define SDL_MAIN_HANDLED
#include "SDL3/SDL_main.h"
#endif
#include "imgui.h"

#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Core/MemoryContext.h"
#include "Core/TrackingAllocator.h"
#include "Editor/AppOptions.h"
#include "Editor/DocumentRecovery.h"
#include "Editor/DocumentSave.h"
#include "Editor/EditorHostParts.h"
#include "Editor/VulkanDeviceLoss.h"
#include "Material/NodeCatalog.h"
#include "Platform/Assets.h"
#ifdef __ANDROID__
#include "Platform/ContentURI.h"
#endif
#include "Platform/ThreadQos.h"
#include "Profile/Profile.h"
#include "Render/RenderReflection.h"

namespace
{
	constexpr u64 SCRATCH_RESERVE_PER_ARENA = 64ull
		<< 20; // address space per scratch arena; pages are committed as jobs use them
	// the main thread is job thread 0; workers fill the other hardware threads
	constexpr u32 RESERVED_THREAD_COUNT = 1;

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

#ifdef __ANDROID__
	// Registers the handler for its own lifetime, so every way out of main clears it.
	struct ContentURIRegistration
	{
		ContentURIRegistration()
		{
			platform::SetContentURIHandler
			(
				{
					.m_Read = editor_host::ReadContentURI,
					.m_Write = editor_host::WriteContentURI,
				}
			);
		}

		~ContentURIRegistration()
		{
			platform::SetContentURIHandler({});
		}

		ContentURIRegistration(const ContentURIRegistration&) = delete;
		ContentURIRegistration& operator=(const ContentURIRegistration&) = delete;
	};
#endif

	void StartEditorBlockingThread(void* userData, u32 scratchSlot)
	{
		MARK_UNUSED(scratchSlot);
		editor_host::WorkerStartContext& context = *static_cast<editor_host::WorkerStartContext*>(userData);

		if (context.m_CrashHandler != nullptr)
		{
			MARK_UNUSED(platform::RegisterThreadForCrashHandling(*context.m_CrashHandler));
		}
	}

	void StartEditorWorker(void* userData, u32 workerIndex)
	{
		editor_host::WorkerStartContext& context = *static_cast<editor_host::WorkerStartContext*>(userData);
		platform::ApplyJobWorkerRoleCallback(context.m_Platform, workerIndex);

		if (context.m_CrashHandler != nullptr)
		{
			// Registration can fail; the worker still reports crashes other than stack overflows.
			MARK_UNUSED(platform::RegisterThreadForCrashHandling(*context.m_CrashHandler));
		}

		context.m_StartedCount.fetch_add(1, std::memory_order_relaxed);
	}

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

		isHeadless = options.m_IsSmokeRun ||
			options.m_IsSelfTest ||
			options.m_ScreenshotPath != nullptr ||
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

	// True when native Vulkan failed to start by default: this run ends and the window starts again on an SDL renderer.
	bool IsFallingBackToSDL(const editor_host::HostRun& host)
	{
		return host.m_HasNativeVulkanFailed && host.m_Window.m_MayFallBackToSDL;
	}

	// Tells the user why a window run ends and where to see more: an editor started by a double click has no console that
	// shows the log.
	void ShowFailure
	(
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
	void EndFrameLoop(editor_host::HostRun& host, editor_host::FrameLoop& loop)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		const editor::EditorGPU& editorGpu = host.m_Application->m_EditorGpu;
		editor_host::FormatCullingPaths(*host.m_Application, loop.m_CullingText, static_cast<u32>(sizeof(loop.m_CullingText)));
		loop.m_EditorRendererCount = editorGpu.m_RendererCount;
		loop.m_GpuCullerCount = editorGpu.m_GpuCullerCount;
		loop.m_GpuCullerFailureCount = editorGpu.m_GpuCullerFailureCount;
		loop.m_IsIndirectDrawMissing = editorGpu.m_IsIndirectDrawMissing;
		loop.m_GpuCulledFrameCount = editorGpu.m_GpuCulledFrameCount;
		loop.m_CpuCulledFrameCount = editorGpu.m_CpuCulledFrameCount;

		editor::EndDocumentSession(workspace);

		editor_host::FileDialogResult& fileDialog = *loop.m_FileDialogOwner;
		const std::lock_guard<std::mutex> lock(fileDialog.m_Mutex);

		if (fileDialog.m_IsOpen)
		{
			// Never freed: SDL has no way to close the dialog, and its callback writes here whenever it is answered.
			MARK_UNUSED(loop.m_FileDialogOwner.release());
		}
	}

	// Destroys the GPU state, the backends, the context, the window and SDL (in that order), saves the settings and writes
	// the zone summary.
	void ShutdownEditor(editor_host::HostRun& host, editor_host::FrameLoop& loop)
	{
		editor_host::EditorApplication& application = *host.m_Application;
		editor::Workspace& workspace = application.m_Workspace;
		editor::EditorGPU& editorGpu = application.m_EditorGpu;

		editor::RestoreSelfTestClipboard(loop.m_SelfTest);
		loop.m_IsEndedByDeviceLoss = host.m_Window.m_IsNativeVulkan && application.m_VulkanUi.m_IsDeviceLost;

		if (host.m_Window.m_IsNativeVulkan)
		{
			editor_host::DestroyNativeVulkanGPU(application, loop.m_LoadJobs);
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

		editor_host::SaveHostSettings(host);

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
	int CheckCullRequest(const editor_host::FrameLoop& loop, const char* cullRequest)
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
	int FinishRun(const editor_host::HostRun& host, const editor_host::FrameLoop& loop, const std::string& videoDriver)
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
	int RunWithEngine(editor_host::HostRun& host)
	{
		CORE_ASSERT_MESSAGE
		(
			host.m_Application != nullptr && host.m_Engine != nullptr && host.m_Platform != nullptr,
			"the earlier stages fill in the application, the engine context and the platform"
		);

		editor_host::HostArguments& options = host.m_Options;
		editor_host::InitializeCanvasMSDFText(host);
		editor::Workspace& workspace = host.m_Application->m_Workspace;
		// series names of the plotted statistics, alive until the trace is written
		reflect::PlotNames plotNames;
		// Bundled tours sit next to the executable (copied by the build), like the fonts.
		const std::string tourFolder = std::string(host.m_BasePath ? host.m_BasePath : "") + "Tours/";
		options.m_Workspace.m_TourFolder = tourFolder.c_str();
		// The bundled examples are copied beside the executable too. Android (BundledFile maps the path to the APK assets) and
		// OpenHarmony/HarmonyOS read the relative path "Examples/" directly.
#if defined(__ANDROID__) || defined(__OHOS__)
		const std::string exampleFolder = "Examples/";
#else
		const std::string exampleFolder = std::string(host.m_BasePath ? host.m_BasePath : "") + "Examples/";
#endif
		options.m_Workspace.m_ExampleFolder = exampleFolder.c_str();
		options.m_Workspace.m_ShouldShowWholeGraph = editor_host::IS_APP_PACKAGE;
		options.m_Workspace.m_IsWithoutWindow = host.m_IsHeadless;
		editor::InitializeWorkspace(workspace, options.m_Workspace, *host.m_Engine);
		workspace.m_ShouldShowFramesPerSecond = !host.m_IsHeadless;
		workspace.m_SystemConsole = platform::ReadSystemConsole();
		std::string settingsPath;
		editor_host::LoadHostSettings(host, settingsPath);
		editor_host::EnableTestAutosave(host);
		host.m_SettingsPath = &settingsPath;
		editor_host::FrameLoop loop;

		if (!editor_host::InitializeFrameLoop(host, loop, plotNames))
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
			editor_host::InitializeCanvasMSDFTextVulkan(host);
		}

		editor::InitializeFrameSequenceWriter(loop.m_FrameSequence, host.m_Jobs);
		editor_host::RunFrameLoop(host, loop);
		editor_host::FinishVulkanSequencePictures(host, loop);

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

		editor_host::ReportTiming(host, loop);
		ShutdownEditor(host, loop);

		return FinishRun(host, loop, videoDriver);
	}

	// The stage that owns the crash handler, the job system, the scratch memory and the engine context.
	int RunWithApplication(editor_host::HostRun& host)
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
		editor_host::InstallHostCrashHandler
		(
			crashHandler,
			crashFolder,
			static_cast<u32>(std::min<u64>(crashThreadLimit, UINT32_MAX))
		);

		editor_host::WorkerStartContext workerStart
		{
			.m_Platform = host.m_Platform,
			.m_CrashHandler = crashHandler.m_State != nullptr ? &crashHandler : nullptr,
		};

		jobs::JobSystem jobSystem
		(
			{
				.m_WorkerThreadCount = workerCount,
				.m_WorkerStartCallback = StartEditorWorker,
				.m_WorkerStartUserData = &workerStart,
				.m_BlockingThreadStartCallback = StartEditorBlockingThread,
				.m_BlockingThreadStartUserData = &workerStart,
			}
		);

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
	int RunWithPlatform(editor_host::HostRun& host)
	{
		platform::PlatformContext platformContext;
		host.m_BasePath = editor_host::CreateHostPlatform(platformContext);
		editor_host::BundledFonts fonts;
		editor_host::LoadBundledFonts(platformContext, fonts);
		const std::unique_ptr<editor_host::EditorApplication> application = std::make_unique<editor_host::EditorApplication>();

		editor_host::LoadUIFonts(*application, fonts);
		editor_host::ApplyHostUIScale(*application, host);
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
	int RunHostWindow
	(
		editor_host::HostArguments& options,
		const editor::AppOptions& appOptions,
		reflect::Registry& registry,
		const core::Allocator& editorAllocator,
		const core::AllocationTracker* allocationTracker,
		bool isHeadless,
		bool isNativeRefused
	)
	{
		editor_host::HostWindow window;

		if (!editor_host::CreateHostWindow(options, appOptions, isHeadless, isNativeRefused, window))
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

		if (!editor_host::InitializeImGui(window, options, isHeadless, layoutFile))
		{
			ShowFailure(options, isHeadless, "PrismLab could not start its user interface.");
			SDL_DestroyRenderer(window.m_Renderer);
			SDL_DestroyWindow(window.m_Window);
			SDL_Quit();

			return 1;
		}

		editor_host::HostRun host
		{
			.m_Options = options,
			.m_Registry = registry,
			.m_Allocator = editorAllocator,
			.m_Window = window,
			.m_IsHeadless = isHeadless,
		};

		host.m_AllocationTracker = allocationTracker;

		return RunWithPlatform(host);
	}

	// The stage that owns the SDL window with its ImGui backends. Failures before the window exists need
	// no teardown beyond what the failing helper does; a backend failure leaves the renderer, the window and SDL to close.
	int RunWithVideo
	(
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
	int RunWithProfiler
	(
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
	int RunWithAllocator
	(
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
