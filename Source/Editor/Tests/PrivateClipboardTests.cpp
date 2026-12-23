// Source/Editor/Tests/PrivateClipboardTests.cpp
// The clipboard of an automated run (Editor/PrivateClipboard.h), without a visible window: every option the command line
// drives a run with chooses the private clipboard and a plain interactive run the system one; with the private hooks
// installed ImGui's copy and paste round-trip in the application's string, each ImGui context in its own, and the clipboard
// of SDL (on the dummy video driver, which keeps it inside the process) is neither read nor written.

#include <cstring>
#include <string>

#include "SDL3/SDL.h"
#include "doctest/doctest.h"
#include "imgui.h"

#include "imgui_impl_sdl3.h"

#include "Editor/EditorHostSupport.h"
#include "Editor/PrivateClipboard.h"

namespace ed = editor;

namespace
{
	constexpr const char* SDL_SENTINEL_TEXT = "text the user copied in another program";
	constexpr const char* COPIED_TEXT = "nodes copied by an automated run";
	constexpr const char* OTHER_COPIED_TEXT = "nodes copied in a second context";
	constexpr const char* BACKEND_PROBE_TEXT = "written through the SDL backend";
	constexpr const char* DESKTOP_VIDEO_DRIVER = "windows";
	constexpr int TEST_WINDOW_SIZE = 64;

	// One command-line option that makes a run automated, set on default arguments.
	struct AutomatedOption
	{
		const char* m_Name = nullptr;
		void (*m_Apply)(editor_host::HostArguments& options) = nullptr;
	};

	// The options as the command line sets them (EditorArguments.cpp), each on its own.
	constexpr AutomatedOption AUTOMATED_OPTIONS[] =
	{
		{
			.m_Name = "--smoke",
			.m_Apply =
				[](editor_host::HostArguments& options) { options.m_IsSmokeRun = true; },
		},
		{
			.m_Name = "--selftest",
			.m_Apply =
				[](editor_host::HostArguments& options) { options.m_IsSelfTest = true; },
		},
		{
			.m_Name = "--screenshot",
			.m_Apply =
				[](editor_host::HostArguments& options) { options.m_ScreenshotPath = "shot.png"; },
		},
		{
			.m_Name = "--tour-frames",
			.m_Apply =
				[](editor_host::HostArguments& options) { options.m_TourFramePrefix = "frames/tour_"; },
		},
		{
			.m_Name = "--selftest-frames",
			.m_Apply =
				[](editor_host::HostArguments& options) { options.m_SelfTestFramePrefix = "frames/test_"; },
		},
		{
			.m_Name = "--demo",
			.m_Apply =
				[](editor_host::HostArguments& options) { options.m_DemoName = "link"; },
		},
		{
			.m_Name = "--tour",
			.m_Apply =
				[](editor_host::HostArguments& options) { options.m_Workspace.m_TourPath = "intro.tour.json"; },
		},
		{
			.m_Name = "--tour-play",
			.m_Apply =
				[](editor_host::HostArguments& options) { options.m_ShouldPlayTour = true; },
		},
		{
			.m_Name = "tour played by itself",
			.m_Apply =
				[](editor_host::HostArguments& options) { options.m_Workspace.m_IsTourAutoPlayed = true; },
		},
		{
			.m_Name = "scripted workspace",
			.m_Apply =
				[](editor_host::HostArguments& options) { options.m_Workspace.m_IsScripted = true; },
		},
	};

	// An ImGui context with no platform backend, made current, destroyed at the end of the scope.
	struct TestContext
	{
		TestContext()
		{
			m_ImGui = ImGui::CreateContext();
			ImGui::SetCurrentContext(m_ImGui);
			ImGui::GetIO().IniFilename = nullptr;
		}

		~TestContext()
		{
			ImGui::DestroyContext(m_ImGui);
		}

		TestContext(const TestContext&) = delete;
		TestContext& operator=(const TestContext&) = delete;

		ImGuiContext* m_ImGui = nullptr;
	};

	// SDL's clipboard text as a string ("" when it holds no text); SDL_GetClipboardText returns memory the caller frees.
	std::string ReadSDLClipboard()
	{
		char* const text = SDL_GetClipboardText();

		if (text == nullptr)
		{
			return "";
		}

		const std::string result = text;
		SDL_free(text);

		return result;
	}
} // namespace

TEST_CASE("ClipboardModeIsPrivateForEveryAutomatedRun")
{
	for (const AutomatedOption& option : AUTOMATED_OPTIONS)
	{
		CAPTURE(option.m_Name);
		editor_host::HostArguments options;
		option.m_Apply(options);

		CHECK(ed::ChooseClipboardMode(options, DESKTOP_VIDEO_DRIVER) == ed::ClipboardMode::PRIVATE);
	}

	// a plain run on a video driver without a desktop is automated too
	const editor_host::HostArguments interactive;

	CHECK(ed::ChooseClipboardMode(interactive, ed::DUMMY_VIDEO_DRIVER) == ed::ClipboardMode::PRIVATE);
	CHECK(ed::ChooseClipboardMode(interactive, ed::OFFSCREEN_VIDEO_DRIVER) == ed::ClipboardMode::PRIVATE);
}

TEST_CASE("ClipboardModeIsRealForAPlainInteractiveRun")
{
	const editor_host::HostArguments interactive;

	CHECK(ed::ChooseClipboardMode(interactive, DESKTOP_VIDEO_DRIVER) == ed::ClipboardMode::REAL);
	CHECK(ed::ChooseClipboardMode(interactive, "x11") == ed::ClipboardMode::REAL);
	CHECK(ed::ChooseClipboardMode(interactive, "wayland") == ed::ClipboardMode::REAL);
	// before SDL_Init there is no driver name: the options alone decide
	CHECK(ed::ChooseClipboardMode(interactive, nullptr) == ed::ClipboardMode::REAL);
}

TEST_CASE("PrivateClipboardRoundTripsThroughImGuiInEachContext")
{
	ed::PrivateClipboard first;
	ed::PrivateClipboard second;
	TestContext firstContext;
	ed::InstallPrivateClipboard(ImGui::GetPlatformIO(), first);
	ImGui::SetClipboardText(COPIED_TEXT);

	CHECK(first.m_Text == COPIED_TEXT);
	CHECK(std::strcmp(ImGui::GetClipboardText(), COPIED_TEXT) == 0);

	{
		TestContext secondContext;
		ed::InstallPrivateClipboard(ImGui::GetPlatformIO(), second);
		CHECK(std::strcmp(ImGui::GetClipboardText(), "") == 0); // a new private clipboard starts empty
		ImGui::SetClipboardText(OTHER_COPIED_TEXT);

		CHECK(second.m_Text == OTHER_COPIED_TEXT);
		CHECK(first.m_Text == COPIED_TEXT); // the hooks find the clipboard of the context ImGui passes them
	}

	ImGui::SetCurrentContext(firstContext.m_ImGui);
	// a paste reads what the application last copied
	first.m_Text = OTHER_COPIED_TEXT;

	CHECK(std::strcmp(ImGui::GetClipboardText(), OTHER_COPIED_TEXT) == 0);
}

TEST_CASE("PrivateClipboardLeavesTheSDLClipboardUntouched")
{
	// The dummy driver keeps SDL's clipboard inside this process, so the test never touches the system clipboard.
	SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, ed::DUMMY_VIDEO_DRIVER, SDL_HINT_OVERRIDE);
	const bool isVideoStarted = SDL_InitSubSystem(SDL_INIT_VIDEO);

	REQUIRE_MESSAGE(isVideoStarted, SDL_GetError());

	const char* const videoDriverName = SDL_GetCurrentVideoDriver();

	REQUIRE(videoDriverName != nullptr);
	REQUIRE(std::strcmp(videoDriverName, ed::DUMMY_VIDEO_DRIVER) == 0);

	SDL_Window* const window = SDL_CreateWindow("clipboard test", TEST_WINDOW_SIZE, TEST_WINDOW_SIZE, SDL_WINDOW_HIDDEN);

	REQUIRE_MESSAGE(window != nullptr, SDL_GetError());

	{
		TestContext context;
		const bool isBackendStarted = ImGui_ImplSDL3_InitForOther(window);

		REQUIRE(isBackendStarted);

		// The backend's own hooks reach SDL's clipboard: the check below would see a leak.
		ImGui::SetClipboardText(BACKEND_PROBE_TEXT);

		CHECK(ReadSDLClipboard() == BACKEND_PROBE_TEXT);

		const bool isSentinelSet = SDL_SetClipboardText(SDL_SENTINEL_TEXT);

		REQUIRE(isSentinelSet);

		// what ApplyClipboardMode does in a run on the dummy driver
		ed::PrivateClipboard clipboard;
		const editor_host::HostArguments interactive;

		REQUIRE(ed::ChooseClipboardMode(interactive, videoDriverName) == ed::ClipboardMode::PRIVATE);

		ed::InstallPrivateClipboard(ImGui::GetPlatformIO(), clipboard);
		ImGui::SetClipboardText(COPIED_TEXT);

		CHECK(clipboard.m_Text == COPIED_TEXT);
		CHECK(std::strcmp(ImGui::GetClipboardText(), COPIED_TEXT) == 0);
		CHECK(ReadSDLClipboard() == SDL_SENTINEL_TEXT);

		ImGui_ImplSDL3_Shutdown();
	}

	SDL_DestroyWindow(window);
	SDL_QuitSubSystem(SDL_INIT_VIDEO);
	SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
}

TEST_CASE("APlayingTourStopsSteppingOnceTheUserTakesTheWindowOver")
{
	editor_host::HostArguments playing;
	playing.m_ShouldPlayTour = true;
	playing.m_Workspace.m_IsTourAutoPlayed = true;
	editor::WorkspaceOptions running = playing.m_Workspace;
	CHECK(editor_host::IsTourSteppingAlone(playing, running));
	running.m_IsTourAutoPlayed = false; // what a key, a click or a touch does
	CHECK(!editor_host::IsTourSteppingAlone(playing, running));

	editor_host::HostArguments recording;
	recording.m_TourFramePrefix = "frames/tour_";
	CHECK(editor_host::IsTourSteppingAlone(recording, recording.m_Workspace));
	const editor_host::HostArguments plain;
	CHECK(!editor_host::IsTourSteppingAlone(plain, plain.m_Workspace));
}
