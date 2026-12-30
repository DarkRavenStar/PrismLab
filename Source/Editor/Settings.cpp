// Source/Editor/Settings.cpp

#include "Settings.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "Core/Log.h"
#include "Editor/FileHandling.h"
#include "Editor/UIScale.h"
#include "Editor/Workspace.h"
#include "Platform/FileLock.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Reflect/JSON.h"

namespace
{
	constexpr u32 SETTINGS_LOCK_WAIT_MILLISECONDS = 1000; // a save takes a few ms; closing the editor waits at most this long

	bool HasRecentFile(const std::vector<std::string>& recentFiles, const std::string& path)
	{
		return std::ranges::any_of
		(
			recentFiles,
			[&path](const std::string& entry) { return editor::IsSameFilePath(entry, path); }
		);
	}

	// How many files at the front of `current` were opened since `known`. An open moves a file to the front and a removal
	// takes one out, so what this run did not open is at the end, in the order of `known`.
	std::size_t CountOpenedFiles(const std::vector<std::string>& current, const std::vector<std::string>& known)
	{
		std::size_t openedCount = current.size();

		for (std::size_t knownCount = known.size(); knownCount > 0 && openedCount > 0; --knownCount)
		{
			const bool isUntouched = editor::IsSameFilePath(current[openedCount - 1], known[knownCount - 1]);
			openedCount -= isUntouched ? 1 : 0;
		}

		return openedCount;
	}

	// The files this run opened, then those of the file without the ones this run removed.
	std::vector<std::string> MergeRecentFiles
	(
		const std::vector<std::string>& current,
		const std::vector<std::string>& known,
		const std::vector<std::string>& saved
	)
	{
		const std::size_t openedCount = CountOpenedFiles(current, known);
		std::vector<std::string> merged(current.begin(), current.begin() + static_cast<std::ptrdiff_t>(openedCount));

		for (const std::string& entry : saved)
		{
			const bool isKnown = HasRecentFile(known, entry);
			const bool isListed = HasRecentFile(current, entry);

			if (isListed || !isKnown)
			{
				merged.push_back(entry);
			}
		}

		editor::CleanRecentFiles(merged); // an opened file is in the saved list too

		return merged;
	}

	// Puts what this run changed since `known` into `saved`, the settings another open copy may have written meanwhile.
	void MergeSettings
	(
		const reflect::TypeInfo& type,
		const editor::UserSettings& current,
		const editor::UserSettings& known,
		editor::UserSettings& saved
	)
	{
		for (const reflect::FieldInfo& field : reflect::Fields(type))
		{
			if (field.m_Container != reflect::ContainerType::NONE)
			{
				continue; // the recent files, below
			}

			const char* const currentField = reinterpret_cast<const char*>(&current) + field.m_Offset;
			const char* const knownField = reinterpret_cast<const char*>(&known) + field.m_Offset;
			char* const savedField = reinterpret_cast<char*>(&saved) + field.m_Offset;

			if (std::memcmp(currentField, knownField, field.m_ElementSize) != 0)
			{
				std::memcpy(savedField, currentField, field.m_ElementSize);
			}
		}

		saved.m_RecentFiles = MergeRecentFiles(current.m_RecentFiles, known.m_RecentFiles, saved.m_RecentFiles);
	}

	// Reads the file, puts the changes of this run into it and writes it (SaveSettingsOfRun).
	bool SaveChangedSettings
	(
		const reflect::Registry& registry,
		const char* path,
		const editor::UserSettings& current,
		editor::UserSettings& known
	)
	{
		const reflect::TypeInfo* const type = reflect::FindType(registry, "editor::UserSettings");
		editor::UserSettings saved;
		const editor::SettingsLoadStatus status = editor::LoadSettingsFile(registry, path, saved);

		if (type == nullptr || status == editor::SettingsLoadStatus::UNREADABLE)
		{
			return false;
		}

		if (status == editor::SettingsLoadStatus::ABSENT)
		{
			saved = current;
		}
		else
		{
			MergeSettings(*type, current, known, saved);
		}

		if (!editor::SaveSettingsFile(registry, path, saved))
		{
			return false;
		}

		known = current;

		return true;
	}
} // namespace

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

	const char* ChooseLayoutFile(const std::string& layoutFile, const char* workingFolderFile, bool isAppPackage)
	{
		if (!layoutFile.empty())
		{
			return layoutFile.c_str();
		}

		return isAppPackage ? nullptr : workingFolderFile;
	}

	SettingsLoadStatus LoadSettingsFile
	(
		const reflect::Registry& registry,
		const char* path,
		UserSettings& settings,
		std::string* error
	)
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
			if (error != nullptr)
			{
				*error = platform::GetPlatformStatusName(status);
			}

			return SettingsLoadStatus::UNREADABLE;
		}

		const bool isRead = ReadSettingsText(registry, text, loaded, error);

		if (!isRead)
		{
			return SettingsLoadStatus::UNREADABLE;
		}

		settings = loaded;

		return SettingsLoadStatus::LOADED;
	}

	bool SaveSettingsOfRun
	(
		const reflect::Registry& registry,
		const char* path,
		const UserSettings& current,
		UserSettings& known
	)
	{
		// Without the lock the settings are still saved: another copy has to save in the same few milliseconds to lose a change.
		platform::FileLock lock = platform::AcquireFileLock(path, SETTINGS_LOCK_WAIT_MILLISECONDS);
		const bool isSaved = SaveChangedSettings(registry, path, current, known);
		platform::ReleaseFileLock(lock);

		return isSaved;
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
			.m_ShowPerformanceHUD = workspace.m_PerformancePanel.m_IsHUDVisible &&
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

	bool LoadWorkspaceSettings(const reflect::Registry& registry, const char* path, Workspace& workspace)
	{
		UserSettings settings = ReadUserSettings(workspace);
		std::string error;
		const SettingsLoadStatus status = LoadSettingsFile(registry, path, settings, &error);

		if (status == SettingsLoadStatus::LOADED)
		{
			ApplyUserSettings(settings, workspace);
		}

		if (status != SettingsLoadStatus::UNREADABLE)
		{
			return true;
		}

		CORE_LOG_WARNING("settings not read, left as they are: %s (%s)", path, error.c_str());
		LogToWorkspace
		(
			workspace,
			LogLevel::WARN,
			"This run uses the default settings and saves none: %s cannot be read (%s). Correct or delete it.",
			path,
			error.c_str()
		);

		return false;
	}
} // namespace editor
