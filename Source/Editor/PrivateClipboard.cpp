// Source/Editor/PrivateClipboard.cpp

#include "Editor/PrivateClipboard.h"

#include <cstring>

#include "imgui.h"

#include "imgui_internal.h"

#include "Core/Assert.h"
#include "Editor/EditorHostSupport.h"

namespace
{
	// A path or a name of the command line that was given (the options default to nullptr or "").
	bool IsGiven(const char* text)
	{
		return text != nullptr && text[0] != '\0';
	}

	// True when SDL's video driver `name` (nullptr before SDL_Init) is `driver`.
	bool IsVideoDriver(const char* name, const char* driver)
	{
		if (name == nullptr)
		{
			return false;
		}

		return std::strcmp(name, driver) == 0;
	}

	// The private clipboard of `context`: InstallPrivateClipboard stored it as the clipboard user data. The callbacks read it
	// from the context ImGui passes, not from the current one, so every context keeps its own.
	std::string& PrivateClipboardText(ImGuiContext* context)
	{
		CORE_ASSERT_MESSAGE(context != nullptr, "ImGui passes its context to the clipboard hooks");
		void* const userData = context->PlatformIO.Platform_ClipboardUserData;
		CORE_ASSERT_MESSAGE(userData != nullptr, "InstallPrivateClipboard set the clipboard user data");

		return static_cast<editor::PrivateClipboard*>(userData)->m_Text;
	}

	const char* ReadPrivateClipboard(ImGuiContext* context)
	{
		return PrivateClipboardText(context).c_str();
	}

	void WritePrivateClipboard(ImGuiContext* context, const char* text)
	{
		PrivateClipboardText(context) = text != nullptr ? text : "";
	}
} // namespace

namespace editor
{
	ClipboardMode ChooseClipboardMode(const editor_host::HostArguments& options, const char* videoDriverName)
	{
		const bool isScripted = options.m_Workspace.m_IsScripted || options.m_IsSmokeRun || options.m_IsSelfTest;
		const bool isDemo = IsGiven(options.m_DemoName);
		const bool hasTourPath = IsGiven(options.m_Workspace.m_TourPath);
		const bool isTourPlayed = options.m_ShouldPlayTour || options.m_Workspace.m_IsTourAutoPlayed;
		const bool isTour = hasTourPath || isTourPlayed;
		const bool isScreenshot = IsGiven(options.m_ScreenshotPath);
		const bool isTourRecording = IsGiven(options.m_TourFramePrefix);
		const bool isSelfTestRecording = IsGiven(options.m_SelfTestFramePrefix);
		const bool isCapture = isScreenshot || isTourRecording || isSelfTestRecording;
		const bool isDummyDriver = IsVideoDriver(videoDriverName, DUMMY_VIDEO_DRIVER);
		const bool isOffscreenDriver = IsVideoDriver(videoDriverName, OFFSCREEN_VIDEO_DRIVER);
		const bool hasNoDesktop = isDummyDriver || isOffscreenDriver;
		const bool isAutomated = isScripted || isDemo || isTour || isCapture || hasNoDesktop;

		return isAutomated ? ClipboardMode::PRIVATE : ClipboardMode::REAL;
	}

	void InstallPrivateClipboard(ImGuiPlatformIO& platform, PrivateClipboard& clipboard)
	{
		platform.Platform_GetClipboardTextFn = ReadPrivateClipboard;
		platform.Platform_SetClipboardTextFn = WritePrivateClipboard;
		platform.Platform_ClipboardUserData = &clipboard;
	}
} // namespace editor
