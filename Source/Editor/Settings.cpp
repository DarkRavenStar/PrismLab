// Source/Editor/Settings.cpp

#include "Settings.h"

#include <cstdio>
#include <vector>

#include "Editor/FileHandling.h"
#include "Editor/UIScale.h"
#include "Editor/Workspace.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Reflect/JSON.h"

namespace editor
{
	std::string WriteSettingsText(const reflect::Registry& registry, const UserSettings& settings)
	{
		const reflect::TypeInfo* fileType = reflect::FindType(registry, "editor::SettingsFile");

		if (fileType == nullptr)
		{
			return "";
		}

		SettingsFile file;
		file.m_Settings = settings;
		std::string text;
		reflect::WriteJSON(text, &file, *fileType, { .m_UsePrettyPrint = true });
		text += '\n';

		return text;
	}

	bool ReadSettingsText(const reflect::Registry& registry, std::string_view text, UserSettings& settings, std::string* error)
	{
		const reflect::TypeInfo* fileType = reflect::FindType(registry, "editor::SettingsFile");

		if (fileType == nullptr)
		{
			if (error != nullptr)
			{
				*error = "editor::SettingsFile is not registered";
			}

			return false;
		}

		SettingsFile file;
		file.m_Settings = settings;  // fields missing from the text keep the values of the caller
		const reflect::JSONResult result = reflect::ReadJSON(text, &file, *fileType);

		if (!result.m_IsOk)
		{
			if (error != nullptr)
			{
				*error = result.m_Message + " at offset " + std::to_string(result.m_Offset);
			}

			return false;
		}

		settings = file.m_Settings;

		return true;
	}

	bool SaveSettingsFile(const reflect::Registry& registry, const char* path, const UserSettings& settings)
	{
		const std::string text = WriteSettingsText(registry, settings);

		if (text.empty())
		{
			return false;
		}

		// Settings are written when the application exits: a crash or a full disk there must not leave an empty settings file.
		const std::vector<u8> bytes(text.begin(), text.end());

		return platform::WriteFileAtomically(path, bytes) == platform::PlatformStatus::OK;
	}

	std::string LayoutFilePath(const char* preferencesFolder, bool isAutomated)
	{
		if (preferencesFolder == nullptr || isAutomated)
		{
			return "";
		}

		return std::string(preferencesFolder) + "imgui.ini";
	}

	SettingsLoadStatus LoadSettingsFile(const reflect::Registry& registry, const char* path, UserSettings& settings)
	{
		std::string text;
		const platform::PlatformStatus status = platform::ReadWholeFile(path, text, MAXIMUM_SETTINGS_FILE_BYTES);

		if (status == platform::PlatformStatus::NOT_FOUND)
		{
			return SettingsLoadStatus::ABSENT;
		}

		UserSettings loaded = settings;

		if (status != platform::PlatformStatus::OK)
		{
			return SettingsLoadStatus::UNREADABLE;
		}

		const bool isRead = ReadSettingsText(registry, text, loaded, nullptr);

		if (!isRead)
		{
			return SettingsLoadStatus::UNREADABLE;
		}

		settings = loaded;

		return SettingsLoadStatus::LOADED;
	}

	UserSettings ReadUserSettings(const Workspace& workspace)
	{
		return
		{
			.m_ShowGrid = workspace.m_CanvasOptions.m_ShowGrid,
			.m_ShowMinimap = workspace.m_CanvasOptions.m_ShowMinimap,
			.m_ShowOverlays = workspace.m_CanvasOptions.m_ShowOverlays,
			.m_ShowTooltips = workspace.m_ShowTooltips,
			.m_IsIdlePowerSaveEnabled = workspace.m_IsIdlePowerSaveEnabled,
			.m_ShowPerformanceHUD =
				workspace.m_PerformancePanel.m_IsHUDVisible &&
			!workspace.m_PerformancePanel.m_IsHUDShownByFlagOnly,
			.m_UIScale = workspace.m_UIScaleSetting,
			.m_RecentFiles = workspace.m_RecentFiles,
			.m_AutosaveIntervalSeconds = workspace.m_AutosaveIntervalSeconds,
		};
	}

	void ApplyUserSettings(const UserSettings& settings, Workspace& workspace)
	{
		workspace.m_CanvasOptions.m_ShowGrid = settings.m_ShowGrid;
		workspace.m_CanvasOptions.m_ShowMinimap = settings.m_ShowMinimap;
		workspace.m_CanvasOptions.m_ShowOverlays = settings.m_ShowOverlays;
		workspace.m_ShowTooltips = settings.m_ShowTooltips;
		workspace.m_IsIdlePowerSaveEnabled = settings.m_IsIdlePowerSaveEnabled;
		// --perf-hud shows it for the run whatever the file says; a file that shows it too keeps it
		workspace.m_PerformancePanel.m_IsHUDShownByFlagOnly =
			workspace.m_PerformancePanel.m_IsHUDShownByFlagOnly && !settings.m_ShowPerformanceHUD;
		workspace.m_PerformancePanel.m_IsHUDVisible =
			workspace.m_PerformancePanel.m_IsHUDVisible || settings.m_ShowPerformanceHUD;
		workspace.m_UIScaleSetting = IsValidUIScale(settings.m_UIScale) ? settings.m_UIScale : 0.0f;
		workspace.m_RecentFiles = settings.m_RecentFiles;
		CleanRecentFiles(workspace.m_RecentFiles);
		workspace.m_AutosaveIntervalSeconds = ValidAutosaveInterval(settings.m_AutosaveIntervalSeconds);
	}
} // namespace editor
