// Source/Editor/Settings.cpp
#include "Settings.h"

#include <cstdio>
#include <vector>

#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Reflect/Json.h"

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
		reflect::WriteJson(text, &file, *fileType, { .m_UsePrettyPrint = true });
		text += '\n';
		return text;
	}

	bool ReadSettingsText(
		const reflect::Registry& registry,
		std::string_view text,
		UserSettings& settings,
		std::string* error
	)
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
		const reflect::JsonResult result = reflect::ReadJson(text, &file, *fileType);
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

	SettingsLoadStatus LoadSettingsFile(
		const reflect::Registry& registry,
		const char* path,
		UserSettings& settings
	)
	{
		std::string text;
		const platform::PlatformStatus status = platform::ReadWholeFile(path, text);
		if (status == platform::PlatformStatus::NOT_FOUND)
		{
			return SettingsLoadStatus::ABSENT;
		}
		UserSettings loaded = settings;
		if (status != platform::PlatformStatus::OK || !ReadSettingsText(registry, text, loaded, nullptr))
		{
			return SettingsLoadStatus::UNREADABLE;
		}
		settings = loaded;
		return SettingsLoadStatus::LOADED;
	}

	UserSettings ReadUserSettings(const ui::CanvasOptions& options)
	{
		return
		{ .m_ShowGrid = options.m_ShowGrid,
				 .m_ShowMinimap = options.m_ShowMinimap,
				 .m_ShowOverlays = options.m_ShowOverlays };
	}

	void ApplyUserSettings(const UserSettings& settings, ui::CanvasOptions& options)
	{
		options.m_ShowGrid = settings.m_ShowGrid;
		options.m_ShowMinimap = settings.m_ShowMinimap;
		options.m_ShowOverlays = settings.m_ShowOverlays;
	}
} // namespace editor
