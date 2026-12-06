// ConfigFile.h - the deliberately small .codeformat syntax shared by the command line and tests.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "CodeFormat.h"

namespace codeformat
{
enum class ConfigValueKind : u8
{
    STRING,
    BOOLEAN,
    INTEGER,
    LIST,
};

struct ConfigValue
{
    ConfigValueKind kind = ConfigValueKind::STRING;
    std::string text;
    std::vector<std::string> list;
};

// A child key is empty for a root-level scalar. Legacy `key = value` entries always have a string value.
struct ConfigEntry
{
    std::string key;
    std::string childKey;
    ConfigValue value;
    u32 line = 0;
};

struct ParsedConfigFile
{
    bool m_UsesLegacyForm = false;
    std::vector<ConfigEntry> entries;
};

// Parses the .codeformat YAML subset, or the legacy `key = value` form selected by its first non-comment line.
// `error` is empty on success; otherwise it starts with the 1-based source line that caused the rejection.
bool ParseConfigFile(std::string_view text, ParsedConfigFile& out, std::string& error);
}  // namespace codeformat
