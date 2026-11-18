// source/editor/Settings.cpp
#include "Settings.h"

#include <cstdio>
#include <vector>

#include <platform/FileWrite.h>
#include <reflect/Json.h>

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

bool LoadSettingsFile(const reflect::Registry& registry, const char* path, UserSettings& settings)
{
    std::FILE* file = std::fopen(path, "rb");
    if (file == nullptr)
    {
        return false;
    }
    std::string text;
    char buffer[4096];
    size_t count = 0;
    while ((count = std::fread(buffer, 1, sizeof buffer, file)) > 0)
    {
        text.append(buffer, count);
    }
    const bool isReadError = std::ferror(file) != 0;  // a short read is not a whole file
    std::fclose(file);
    if (isReadError)
    {
        return false;
    }
    UserSettings loaded = settings;
    if (!ReadSettingsText(registry, text, loaded, nullptr))
    {
        return false;
    }
    settings = loaded;
    return true;
}

UserSettings ReadUserSettings(const ui::CanvasOptions& options)
{
    return { .m_ShowGrid = options.m_ShowGrid, .m_ShowMinimap = options.m_ShowMinimap, .m_ShowOverlays = options.m_ShowOverlays };
}

void ApplyUserSettings(const UserSettings& settings, ui::CanvasOptions& options)
{
    options.m_ShowGrid = settings.m_ShowGrid;
    options.m_ShowMinimap = settings.m_ShowMinimap;
    options.m_ShowOverlays = settings.m_ShowOverlays;
}
}  // namespace editor
