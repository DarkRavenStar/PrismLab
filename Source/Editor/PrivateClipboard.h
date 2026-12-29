// Source/Editor/PrivateClipboard.h
// The clipboard of a run that drives itself.
//
// Which runs:
//   - Tours, demos, screenshots, frame recordings, smoke runs and the self test.
//   - Runs on a video driver without a desktop (dummy, offscreen).
//
// Why:
//   - These runs copy and paste through ImGui as a user would.
//   - On the system clipboard they would replace what the user copied.
//
// How it works:
//   - Such a run points ImGui's clipboard hooks (ImGuiPlatformIO) at a string of the application instead.
//   - An interactive run keeps the hooks of the SDL platform backend.
//   - So the user's copy and paste reach other programs as before.
//
// USAGE: if (ChooseClipboardMode(options, SDL_GetCurrentVideoDriver()) == ClipboardMode::PRIVATE)
//            InstallPrivateClipboard(ImGui::GetPlatformIO(), clipboard);
//
// Tests: Source/Editor/Tests/PrivateClipboardTests.cpp.

#pragma once

#include <string>

struct ImGuiPlatformIO;

namespace editor_host
{
	struct HostArguments;
}

namespace editor
{
	inline constexpr const char* DUMMY_VIDEO_DRIVER = "dummy"; // SDL's video driver without a display
	inline constexpr const char* OFFSCREEN_VIDEO_DRIVER = "offscreen"; // SDL's video driver that draws to memory

	enum class ClipboardMode
	{
		REAL, // the system clipboard, through the hooks of the platform backend
		PRIVATE, // PrivateClipboard::m_Text; the system clipboard is neither read nor written
	};

	// The clipboard text of a ClipboardMode::PRIVATE run: what ImGui::SetClipboardText last wrote, what
	// ImGui::GetClipboardText reads.
	struct PrivateClipboard
	{
		std::string m_Text;
	};

	// PRIVATE when the command line drives the run (--smoke, --selftest, --screenshot, --tour-frames, --selftest-frames,
	// --demo, --tour, --tour-play, or a run WorkspaceOptions::m_IsScripted marks) or `videoDriverName` (the name
	// SDL_GetCurrentVideoDriver gives, nullptr before SDL_Init) has no desktop; REAL for a plain interactive run.
	[[nodiscard]] ClipboardMode ChooseClipboardMode(const editor_host::HostArguments& options, const char* videoDriverName);

	// Points the clipboard hooks of `platform` at `clipboard`, which must outlive the ImGui context or the next call. The
	// platform backend sets its own hooks when it starts (ImGui_ImplSDL3_Init...) and clears them when it shuts down, so
	// call this after every start of the backend.
	void InstallPrivateClipboard(ImGuiPlatformIO& platform, PrivateClipboard& clipboard);
} // namespace editor
