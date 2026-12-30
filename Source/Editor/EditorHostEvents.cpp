// Source/Editor/EditorHostEvents.cpp
// The editor host's SDL events: lifecycle, back key, touchpad wheel, and Android's system bars and content URIs.

#include <algorithm> // IWYU pragma: keep, used on Android and OpenHarmony/HarmonyOS
#include <span> // IWYU pragma: keep, used on Android

#include "SDL3/SDL.h"
#include "imgui.h"

#include "imgui_impl_sdl3.h"

#include "Core/Log.h" // IWYU pragma: keep, used on Android
#include "Editor/DocumentRecovery.h"
#include "Editor/EditorHostParts.h"
#include "Editor/UIScale.h"
#ifdef __ANDROID__
#include "Platform/ContentURI.h"
#endif

namespace
{
#ifdef __ANDROID__
	constexpr std::size_t CONTENT_URI_CHUNK_BYTES = 1 << 14; // one read from a content:// stream
#endif

#ifdef _WIN32
	// A marker event from the touchpad hook says how the next wheel event arrives; true when `event` was one.
	bool TakeWheelMarker(editor_host::FrameLoop& loop, const SDL_Event& event)
	{
		const bool isMarker =
			loop.m_WheelMarkerEvent != 0 && event.type >= loop.m_WheelMarkerEvent && event.type - loop.m_WheelMarkerEvent < 4u;

		if (!isMarker)
		{
			return false;
		}

		const u32 markerFlags = event.type - loop.m_WheelMarkerEvent;
		loop.m_IsNextWheelPan = (markerFlags & 1u) != 0;
		loop.m_IsNextWheelHorizontal = (markerFlags & 2u) != 0;
		loop.m_NextWheelDelta = event.user.code;

		return true;
	}

	// Remembers a wheel event that the touchpad hook announced as a pan, once ImGui has queued it.
	void RecordWheelPanEvent(editor_host::FrameLoop& loop, const SDL_Event& event, int previousInputCount)
	{
		const f32 expectedDelta = static_cast<f32>(loop.m_NextWheelDelta) / static_cast<f32>(editor::WHEEL_NOTCH_DELTA);

		const bool matchesMarker = loop.m_IsNextWheelHorizontal
			? (event.wheel.x == expectedDelta && event.wheel.y == 0.0f)
			: (event.wheel.x == 0.0f && event.wheel.y == expectedDelta);

		if (loop.m_IsNextWheelPan && matchesMarker)
		{
			editor::RecordQueuedWheelPan(loop.m_WheelInput, previousInputCount);
		}

		loop.m_IsNextWheelPan = false;
		loop.m_NextWheelDelta = 0;
	}
#endif

#if defined(__ANDROID__) || defined(__OHOS__)
	// The system back key (GoBack); true when `event` was that key.
	bool HandleBackKey(editor_host::BackKeyState& state, const SDL_Event& event, editor::Workspace& workspace)
	{
		if (!editor_host::IsBackKeyPress(state, event))
		{
			return false;
		}

		editor::GoBack(workspace);

		return true;
	}
#endif

	// Gives the event to ImGui; on Windows it also notes a wheel event that the touchpad hook announced as a pan.
	void ForwardToImGui(editor_host::FrameLoop& loop, const SDL_Event& event)
	{
#ifdef _WIN32
		const int previousInputCount = editor::QueuedInputEventCount();
#endif
		ImGui_ImplSDL3_ProcessEvent(&event);

		if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat)
		{
			const SDL_Keycode typed = SDL_GetKeyFromScancode(event.key.scancode, event.key.mod, false);
			editor_host::AddTypedPeriod(event.key.key, typed, ImGui::GetIO());
		}

#ifdef _WIN32
		if (event.type == SDL_EVENT_MOUSE_WHEEL)
		{
			RecordWheelPanEvent(loop, event, previousInputCount);
		}
#else
		MARK_UNUSED(loop);
#endif
	}

	// The window close request.
	void HandleQuitEvent(editor_host::HostRun& host, editor_host::FrameLoop& loop)
	{
#ifdef __ANDROID__
		// the activity is going away and waits for this thread: nothing can be asked, so keep the unsaved changes
		editor::WriteRecoveryFilesNow(host.m_Application->m_Workspace);
		loop.m_IsRunning = false;
#else
		// With unsaved changes the editor asks first and quits later through m_IsQuitRequested; a minimized window comes back
		// so that the question can be seen.
		MARK_UNUSED(loop);

		const bool isDiscarded = editor::RequestDiscard(host.m_Application->m_Workspace, editor::DiscardAction::QUIT, "");

		if (isDiscarded)
		{
			return;
		}

		const bool isMinimized = (SDL_GetWindowFlags(host.m_Window.m_Window) & SDL_WINDOW_MINIMIZED) != 0;

		if (isMinimized)
		{
			SDL_RestoreWindow(host.m_Window.m_Window);
		}
#endif
	}

	// Writes the dock layout now. ImGui writes it some seconds after a change, and a stopped app may not run that long.
	void SaveDockLayout()
	{
		if (ImGui::GetCurrentContext() == nullptr)
		{
			return;
		}

		const char* const layoutFile = ImGui::GetIO().IniFilename;
		// before the first frame ImGui has not read the file yet, and saving would empty it
		const bool isLayoutRead = ImGui::GetFrameCount() > 0;

		if (layoutFile != nullptr && isLayoutRead)
		{
			ImGui::SaveIniSettingsToDisk(layoutFile);
		}
	}

	void RunLifecycleStep(editor_host::HostRun& host, editor::LifecycleStep step)
	{
		if (step == editor::LifecycleStep::SAVE_UNSAVED_WORK)
		{
			editor::WriteRecoveryFilesNow(host.m_Application->m_Workspace);
		}
		else if (step == editor::LifecycleStep::SAVE_SETTINGS)
		{
			editor_host::SaveHostSettings(host);
			SaveDockLayout();
		}
		else if (step == editor::LifecycleStep::RELEASE_SURFACE)
		{
			// Android destroys the window's surface in the background: the swapchain and the surface go now (both events,
			// because a paused app may see them only after it is back) and the next frame makes them again.
			editor::ReleaseVulkanUISurface(host.m_Application->m_VulkanUi);
		}
	}

	// A key, button, wheel, finger, text or dropped file that came through the window; the tour's pointer makes none.
	bool IsUserPress(u32 eventType)
	{
		switch (eventType)
		{
			case SDL_EVENT_KEY_DOWN:
			case SDL_EVENT_TEXT_INPUT:
			case SDL_EVENT_MOUSE_BUTTON_DOWN:
			case SDL_EVENT_MOUSE_WHEEL:
			case SDL_EVENT_FINGER_DOWN:
			case SDL_EVENT_DROP_FILE: return true;

			default: return false;
		}
	}

	// One SDL event: the lifecycle steps, the system back key, touch gestures, then ImGui.
	void HandleEvent(editor_host::HostRun& host, editor_host::FrameLoop& loop, const SDL_Event& event, bool& hasInputEvent)
	{
		editor::Workspace& workspace = host.m_Application->m_Workspace;
#ifdef _WIN32
		if (TakeWheelMarker(loop, event))
		{
			return;
		}
#endif
		// The saves and the surface release for the lifecycle events, in the order LifecycleActionsFor gives (the save first:
		// the release waits for the GPU without a limit and must not hold the save back).
		const editor::LifecycleEvent lifecycleEvent = editor_host::ClassifyLifecycleEvent(event.type);
		const editor::LifecycleActions lifecycleActions =
			editor::LifecycleActionsFor(lifecycleEvent, host.m_Window.m_IsNativeVulkan);

		for (const editor::LifecycleStep step : lifecycleActions.m_Steps)
		{
			RunLifecycleStep(host, step);
		}

		// The tour's pointer feeds Dear ImGui directly, so a press that arrives here comes from the user: questions and
		// autosaves are allowed again.
		if (IsUserPress(event.type))
		{
			workspace.m_Options.m_IsTourAutoPlayed = false;
		}

		if (event.type == SDL_EVENT_WILL_ENTER_BACKGROUND)
		{
			loop.m_IsBackgrounded = true;
		}
		else if (event.type == SDL_EVENT_DID_ENTER_FOREGROUND)
		{
			loop.m_IsBackgrounded = false;
			loop.m_PreviousMicros = 0;
		}
#if defined(__ANDROID__) || defined(__OHOS__)
		if (HandleBackKey(loop.m_BackKey, event, workspace))
		{
			return;
		}
#endif
		hasInputEvent = true;

		if (editor_host::HandleTouch(loop.m_Touch, event, ImGui::GetIO(), workspace))
		{
			return; // consumed by a two-finger gesture
		}

		ForwardToImGui(loop, event);

		if (event.type == SDL_EVENT_QUIT)
		{
			HandleQuitEvent(host, loop);
		}

		// The window moved to a display with another scale: without --ui-scale the UI follows it (from the unscaled style
		// again, so the scales never multiply).
		const f32 userScale = host.m_Application->m_Workspace.m_UIScaleSetting;

		const bool isHostScaleValid = editor::IsValidUIScale(host.m_Options.m_UIScale);
		// a setting of an earlier run does not take the place of --ui-scale
		const bool isUserScaleValid =
			editor::IsValidUIScale(userScale) && (!isHostScaleValid || loop.m_IsUIScaleSettingChanged);

		// On a phone the system bars are known only after the window exists, and they can move: the scale must fit the area
		// they leave.
		const bool isScaleSourceChanged = event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED ||
			(editor_host::IS_APP_PACKAGE && event.type == SDL_EVENT_WINDOW_SAFE_AREA_CHANGED);

		if (isScaleSourceChanged && !host.m_IsHeadless && (!isHostScaleValid || isUserScaleValid))
		{
			editor_host::ApplyHostUIScale(*host.m_Application, host, userScale);
		}

		if (event.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED ||
			event.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED)
		{
			editor_host::RefreshFrameLimiterTarget(host, loop);
		}

		if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED && host.m_Window.m_IsNativeVulkan)
		{
			editor::MarkVulkanSwapchainDirty(host.m_Application->m_VulkanUi);
		}

		if (editor_host::AreRendererTexturesLost(event))
		{
			editor_host::RemakeRendererTextures(host, loop);
		}
	}
} // namespace

namespace editor_host
{
#ifdef __ANDROID__
	// Keeps the menu bar and the dock space out from under the status and navigation bars. Call after ImGui::NewFrame
	// and before the first window of the frame. SDL reports the safe area in window coordinates and keeps it current
	// through rotation.
	void ReserveSystemBars(SDL_Window* window)
	{
		SDL_Rect safeArea;

		// A minimized or zero-sized window has an empty safe area, which would collapse the work area.
		const bool hasSafeArea = SDL_GetWindowSafeArea(window, &safeArea);

		if (!hasSafeArea || safeArea.w <= 0 || safeArea.h <= 0)
		{
			return;
		}

		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		const ImVec2 insetMin(std::max(static_cast<float>(safeArea.x), 0.0f), std::max(static_cast<float>(safeArea.y), 0.0f));

		const ImVec2 insetMax
		(
			std::max(viewport->Size.x - static_cast<float>(safeArea.x + safeArea.w), 0.0f),
			std::max(viewport->Size.y - static_cast<float>(safeArea.y + safeArea.h), 0.0f)
		);

		editor_host::ReserveWindowEdges(insetMin, insetMax);
	}
#endif

#ifdef __ANDROID__
	// content:// I/O for engine::platform (Platform/ContentURI.h): SDL_IOFromFile opens such a URI through the
	// activity's ContentResolver.
	platform::PlatformStatus ReadContentURI
	(
		const char* uri,
		void* userData,
		platform::ContentURIAppendFn append,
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
		const SDL_IOStatus streamStatus = SDL_GetIOStatus(stream);

		if (status == platform::PlatformStatus::OK && streamStatus != SDL_IO_STATUS_EOF)
		{
			status = platform::PlatformStatus::IO_ERROR;
		}

		SDL_CloseIO(stream);

		return status;
	}

	platform::PlatformStatus WriteContentURI(const char* uri, std::span<const u8> bytes, void* userData)
	{
		MARK_UNUSED(userData);
		SDL_IOStream* stream = SDL_IOFromFile(uri, "wb");

		if (stream == nullptr)
		{
			CORE_LOG_ERROR("cannot open %s for writing: %s", uri, SDL_GetError());

			return platform::PlatformStatus::IO_ERROR;
		}

		const bool hasBytes = !bytes.empty();
		bool isWritten = true; // no bytes: nothing to write

		if (hasBytes)
		{
			isWritten = SDL_WriteIO(stream, bytes.data(), bytes.size()) == bytes.size();
		}

		bool isFlushed = false;

		if (isWritten)
		{
			isFlushed = SDL_FlushIO(stream);
		}

		const bool isClosed = SDL_CloseIO(stream); // always, also after a failure

		return isFlushed && isClosed ? platform::PlatformStatus::OK : platform::PlatformStatus::IO_ERROR;
	}
#endif

	// The saves of a lifecycle event (the unsaved work and the settings), run from the event watch (Editor/LifecycleWatch.h).
	// The surface release is not among them: it stays with HandleEvent.
	void SaveForLifecycleEvent(editor::LifecycleEvent lifecycleEvent, void* userData)
	{
		HostRun& host = *static_cast<HostRun*>(userData);
		const editor::LifecycleActions lifecycleActions = editor::LifecycleActionsFor(lifecycleEvent, false);

		for (const editor::LifecycleStep step : lifecycleActions.m_Steps)
		{
			RunLifecycleStep(host, step);
		}
	}

	// Handles every event SDL has queued; `hasInputEvent` says whether the user did anything.
	void PumpEvents(HostRun& host, FrameLoop& loop, bool& hasInputEvent)
	{
		SDL_Event event;

		while (SDL_PollEvent(&event))
		{
			HandleEvent(host, loop, event, hasInputEvent);
		}
	}
} // namespace editor_host
