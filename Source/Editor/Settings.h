// Source/Editor/Settings.h
// The persistent editor settings of the user as reflected structs, saved and loaded with reflect::WriteJson / ReadJson.
// The file is a versioned top-level object: {"m_Version": 1, "m_Settings": {...}}. Reading skips unknown fields and keeps
// the defaults of missing ones, so a file written by an older or newer build still loads. Adding a setting is adding a field.
// Who calls it: Source/Editor/main.cpp (load at start-up, save at exit; headless runs never touch the file).
#pragma once

#include <string>
#include <string_view>

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"
#include "Reflect/Registry.h"
#include "Ui/Canvas.h"

namespace editor
{
	constexpr u32 SETTINGS_FILE_VERSION = 1;

	META_STRUCT(inspect, settings)
	struct UserSettings
	{
		META_PROPERTY(tooltip = "Draw the background grid of the node canvas")
		bool m_ShowGrid = true;

		META_PROPERTY(tooltip = "Draw the minimap of the node canvas")
		bool m_ShowMinimap = true;

		META_PROPERTY(tooltip = "Draw the zoom buttons and the status line over the canvas")
		bool m_ShowOverlays = true;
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
	bool ReadSettingsText(
		const reflect::Registry& registry,
		std::string_view text,
		UserSettings& settings,
		std::string* error
	);

	enum class SettingsLoadStatus : u8
	{
		LOADED,
		ABSENT, // there is no file: saving makes one
		UNREADABLE, // there is a file that cannot be read or parsed: the caller leaves it as it is
	};

	bool SaveSettingsFile(const reflect::Registry& registry, const char* path, const UserSettings& settings);
	// `settings` is changed only on LOADED.
	[[nodiscard]] SettingsLoadStatus LoadSettingsFile(
		const reflect::Registry& registry,
		const char* path,
		UserSettings& settings
	);

	UserSettings ReadUserSettings(const ui::CanvasOptions& options);
	void ApplyUserSettings(const UserSettings& settings, ui::CanvasOptions& options);
} // namespace editor
