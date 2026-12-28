// Source/Editor/EditorHostDevice.cpp
// Starting native Vulkan for the editor host, recovery from a lost device and the MSDF canvas text set-up.

#include <cstdlib>
#include <cstring>

#include "SDL3/SDL.h"
#include "imgui.h"

#include "imgui_impl_sdlrenderer3.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Core/MemoryContext.h"
#include "Editor/DocumentRecovery.h"
#include "Editor/EditorHostParts.h"
#include "Editor/VulkanDeviceLoss.h"
#include "Render/RenderSystems.h"

namespace
{
	// A test sets it: every attempt to make a lost device again fails, as when the driver does not come back. With the value
	// `crash` the process ends inside the recovery instead, as when the driver takes it down.
	constexpr const char* FAIL_DEVICE_RECOVERY_ENVIRONMENT = "PRISMLAB_FAIL_DEVICE_RECOVERY";
	constexpr const char* CRASH_IN_RECOVERY_VALUE = "crash";
	constexpr int CRASH_IN_RECOVERY_EXIT_CODE = 3;
	// A test's switch too: the folder a scripted run with --inject-device-loss writes its autosave into.
	constexpr const char* TEST_AUTOSAVE_FOLDER_ENVIRONMENT = "PRISMLAB_TEST_AUTOSAVE_FOLDER";
	// A lost device is rebuilt this many times in one run; a GPU that keeps going away ends the run.
	constexpr int MAX_DEVICE_RECOVERIES = 3;
	// Attempts at creating the new device after a loss (the driver may still be resetting) and the pause between them.
	constexpr int DEVICE_RECREATE_ATTEMPTS = 3;
	constexpr u64 DEVICE_RECREATE_PAUSE_NANOSECONDS = 250'000'000; // 250 ms, slept through the platform frame clock

	// The swapchain format or turn changed: the MSDF text pipeline is rebuilt for it
	// (VulkanUIHost::m_SwapchainChanged). When that fails the canvas goes back to the bitmap glyphs: its MSDF quads would
	// otherwise be drawn with ImGui's own pipeline.
	void RebuildMSDFTextForSwapchain(void* context, VkFormat format, editor::SurfaceRotation rotation)
	{
		editor_host::EditorApplication& application = *static_cast<editor_host::EditorApplication*>(context);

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
	core::Allocator MSDFAllocator(const editor_host::HostRun& host)
	{
		const bool hasMemory = host.m_Engine != nullptr && host.m_Engine->m_Memory != nullptr;

		return hasMemory ? core::GetPersistentAllocator(*host.m_Engine->m_Memory) : core::HeapAllocator();
	}

	// A window that is minimized while the editor starts has no size, so no swapchain can be made for it: waits until it is
	// shown again. The events stay queued for the frame loop. A request to quit ends the wait and brings the window back, as
	// a quit of a minimized window does later (the question about unsaved changes must be seen).
	void WaitForWindowToBeShown(const editor_host::HostRun& host)
	{
		SDL_Window* const window = host.m_Window.m_Window;
		SDL_PumpEvents();
		bool isMinimized = (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0;

		while (editor::IsStartWaitingForWindow(host.m_IsHeadless, isMinimized, SDL_HasEvent(SDL_EVENT_QUIT)))
		{
			editor_host::RestWithoutDrawing();
			SDL_PumpEvents();
			isMinimized = (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0;
		}

		if (isMinimized && !host.m_IsHeadless)
		{
			SDL_RestoreWindow(window);
			SDL_SyncWindow(window);
		}
	}

	// The panels name their pictures by the ids of descriptor sets of the old device (ReleaseVulkanPanelTexture freed them): none
	// is drawn until a new picture is made, and the counters that follow the renderers' picture counts start over with them.
	void ForgetPanelPictures(editor_host::EditorApplication& application, editor_host::FrameLoop& loop)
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
} // namespace

namespace editor_host
{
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
} // namespace editor_host
