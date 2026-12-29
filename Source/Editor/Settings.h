// Source/Editor/Settings.h
// The persistent editor settings of the user as reflected structs, saved and loaded with reflect::WriteJSON / ReadJSON.
// The file is a versioned top-level object: {"m_Version": 1, "m_Settings": {...}}. Reading skips unknown fields and keeps
// the defaults of missing ones, so a file written by an older or newer build still loads. Adding a setting is adding a field.
// Who calls it: Source/Editor/EditorHostWindow.cpp (load at start-up, save at exit; headless runs never touch the file).

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Core/BasicTypes.h"
#include "Editor/FileHandling.h"
#include "Reflect/MetaTags.h"
#include "Reflect/Registry.h"

namespace editor
{
	inline constexpr u32 SETTINGS_FILE_VERSION = 1;
	// A settings file is a few hundred bytes of JSON: one above this size is refused (UNREADABLE) before it is read into memory.
	inline constexpr u64 MAXIMUM_SETTINGS_FILE_BYTES = 4ull << 20;

	struct Workspace;

	META_STRUCT(inspect, settings)

	struct UserSettings
	{
		META_PROPERTY(tooltip = "Draw the background grid of the node canvas")
		bool m_ShowGrid = true;

		META_PROPERTY(tooltip = "Draw the minimap of the node canvas")
		bool m_ShowMinimap = true;

		META_PROPERTY(tooltip = "Draw the zoom buttons and the status line over the canvas")
		bool m_ShowOverlays = true;

		META_PROPERTY(tooltip = "Show a short explanation when the pointer rests on a control")
		bool m_ShowTooltips = true;

		META_PROPERTY
		(
			tooltip = "Draw fewer frames while nothing changes: 15 per second at first, then about 4, to save power and heat"
		)
		bool m_IsIdlePowerSaveEnabled = true;

		META_PROPERTY(tooltip = "Show the live frame numbers HUD over the node canvas")
		bool m_ShowPerformanceHUD = false;

		META_PROPERTY(tooltip = "UI scale, 0.5 to 4; 0 follows the display")
		f32 m_UIScale = 0.0f;

		META_PROPERTY(tooltip = "Documents opened or saved, newest first (File > Open recent)")
		std::vector<std::string> m_RecentFiles;

		META_PROPERTY(tooltip = "Seconds between autosaves of unsaved changes (at least 10); 0 turns the timed autosave off")
		u32 m_AutosaveIntervalSeconds = DEFAULT_AUTOSAVE_INTERVAL_SECONDS;
	};

	META_STRUCT(settings)

	struct SettingsFile
	{
		u32 m_Version = SETTINGS_FILE_VERSION;
		UserSettings m_Settings;
	};

	// Text of the settings file (pretty-printed). Empty when the registry has no editor::SettingsFile.
	std::string WriteSettingsText(const reflect::Registry& registry, const UserSettings& settings);

	// Parses `text` into `settings`. False with `error` set when the text is not valid JSON of this shape.
	bool ReadSettingsText(const reflect::Registry& registry, std::string_view text, UserSettings& settings, std::string* error);

	enum class SettingsLoadStatus : u8
	{
		LOADED,
		ABSENT, // there is no file: saving makes one
		UNREADABLE, // there is a file that cannot be read or parsed: the caller leaves it as it is
	};

	// Returns false if serialization or the atomic file write fails.
	bool SaveSettingsFile(const reflect::Registry& registry, const char* path, const UserSettings& settings);

	// `settings` is changed only on LOADED.
	[[nodiscard]] SettingsLoadStatus LoadSettingsFile
	(
		const reflect::Registry& registry,
		const char* path,
		UserSettings& settings,
		std::string* error = nullptr // why it is UNREADABLE
	);

	// Saves what this run changed.
	//
	// How it works:
	//   - Reads the file again and replaces only the fields that differ from `known`.
	//   - So a second open copy keeps its settings and its recent files.
	//   - `known` holds the settings of this run when it loaded or last saved the file, and becomes `current`.
	//
	// False when the file is not written, also when it is UNREADABLE by now.
	//
	// Limits:
	//   - The fields are numbers and flags, compared as bytes.
	//   - A further list needs a rule of its own, like the recent files.
	//   - A copy that saves at the same moment waits for this one (Platform/FileLock.h).
	bool SaveSettingsOfRun
	(
		const reflect::Registry& registry,
		const char* path,
		const UserSettings& current,
		UserSettings& known
	);

	// Where ImGui keeps the dock layout: "imgui.ini" in `preferencesFolder` (ending in a separator, as SDL_GetPrefPath gives
	// it), beside the settings. Empty when the run keeps the path ImGui has: `isAutomated` (the command line drives it, or a
	// test) or there is no preferences folder.
	std::string LayoutFilePath(const char* preferencesFolder, bool isAutomated);

	// What ImGui gets as its layout file: `layoutFile`, or `workingFolderFile` (ImGui's own default) when that is empty. An app
	// package has no working directory to keep a file in, so it gets nullptr there: nothing is read or written.
	const char* ChooseLayoutFile(const std::string& layoutFile, const char* workingFolderFile, bool isAppPackage);

	// The settings as the workspace holds them now, and the loaded ones put into it.
	UserSettings ReadUserSettings(const Workspace& workspace);

	// Preserves an already visible performance HUD; invalid UI scale and autosave interval values are normalized.
	void ApplyUserSettings(const UserSettings& settings, Workspace& workspace);

	// Loads the file into the workspace. False, with the reason in the workspace's log, for a file that cannot be read: this
	// run then keeps the defaults, and saving would replace what the user wrote.
	[[nodiscard]] bool LoadWorkspaceSettings(const reflect::Registry& registry, const char* path, Workspace& workspace);
} // namespace editor
