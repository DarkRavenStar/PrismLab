// Source/Editor/EditorHostWindow.cpp
// The editor host's window, Dear ImGui set-up, fonts, UI scale, crash handler, settings and preferences.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#ifdef __OHOS__
#include <unistd.h>
#endif
#include "SDL3/SDL.h"
#include "imgui.h"

#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Editor/AppOptions.h"
#include "Editor/DocumentRecovery.h"
#include "Editor/EditorHostParts.h"
#include "Editor/RendererChoice.h"
#include "Editor/UIScale.h"
#include "Platform/Assets.h"

namespace
{
	// Keep polling lifecycle events without rendering.
	constexpr u32 BACKGROUND_WAIT_MILLISECONDS = 50;
	constexpr int WINDOW_WIDTH = 1280;
	constexpr int WINDOW_HEIGHT = 720;
	constexpr int SCREENSHOT_WIDTH = 1920;
	constexpr int SCREENSHOT_HEIGHT = 1080;
#if defined(__OHOS__) && !defined(PRISMLAB_OHOS_APP)
	constexpr std::size_t PROGRAM_PATH_BYTES = 512;
#endif
	// crash files land in the preferences folder
	constexpr const char* CRASH_FILE_PREFIX = "PrismLabEditor-Crash";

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
	void PickHostWindowSize(const editor_host::HostArguments& options, bool isHeadless, editor_host::HostWindow& result)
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
	void QuitAfterWindowFailure(editor_host::HostWindow& window)
	{
		const char* const videoDriver = SDL_GetCurrentVideoDriver();
		window.m_Error = SDL_GetError();
		window.m_VideoDriver = videoDriver != nullptr ? videoDriver : "";
		SDL_Quit();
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

		io.IniFilename = editor::ChooseLayoutFile(layoutFile, io.IniFilename, editor_host::IS_APP_PACKAGE);
	}
} // namespace

namespace editor_host
{
	// Creates the window and its renderer. On failure it logs, destroys the window if there is one, quits SDL and
	// returns false.
	// `isNativeRefused`: native Vulkan already failed to start by default, so the window takes an SDL renderer.
	bool CreateHostWindow
	(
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

	// Creates the ImGui context and starts its two SDL backends. A backend that fails is logged and what did start is shut
	// down again (the context included), so the caller has only the renderer, the window and SDL left to tear down.
	// `layoutFile` outlives the context.
	bool InitializeImGui
	(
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
	void ApplyHostUIScale(EditorApplication& application, const HostRun& host, f32 userScale)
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
			editor::IsValidUIScale(userScale)                      ? "preferences"
				: editor::IsValidUIScale(host.m_Options.m_UIScale) ? "--ui-scale"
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
		workspace.m_IsIdleThrottled = isPowerSave &&
			loop.m_FrameLimiterConfig.m_IsEnabled &&
			!hasInputEvent &&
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
} // namespace editor_host
