// ConfigFile.cpp - strict parser for the intentionally small .codeformat YAML subset.
#include "ConfigFile.h"

#include <cctype>
#include <limits>

namespace codeformat
{
namespace
{
bool IsBlank(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

std::string_view Trim(std::string_view value)
{
    while (!value.empty() && IsBlank(value.front()))
    {
        value.remove_prefix(1);
    }
    while (!value.empty() && IsBlank(value.back()))
    {
        value.remove_suffix(1);
    }
    return value;
}

bool IsKey(std::string_view key)
{
    if (key.empty() || !std::isalpha(static_cast<unsigned char>(key.front())))
    {
        return false;
    }
    for (char c : key)
    {
        if (!std::isalnum(static_cast<unsigned char>(c)))
        {
            return false;
        }
    }
    return true;
}

// YAML: a '#' starts a comment only at the line start or after a blank, so `a#b` is a value. The old `key = value` form
// cut at every '#' and knew no quotes; `isLegacy` keeps that, so an old file reads as it always did.
std::string_view StripComment(std::string_view line, bool isLegacy)
{
    bool quoted = false;
    bool escaped = false;
    for (std::size_t i = 0; i < line.size(); ++i)
    {
        const char c = line[i];
        if (isLegacy)
        {
            if (c == '#')
            {
                return line.substr(0, i);
            }
            continue;
        }
        if (quoted && escaped)
        {
            escaped = false;
        }
        else if (quoted && c == '\\')
        {
            escaped = true;
        }
        else if (c == '"')
        {
            quoted = !quoted;
        }
        else if (!quoted && c == '#' && (i == 0 || IsBlank(line[i - 1])))
        {
            return line.substr(0, i);
        }
    }
    return line;
}

std::size_t FindUnquoted(std::string_view text, char wanted)
{
    bool quoted = false;
    bool escaped = false;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        const char c = text[i];
        if (quoted && escaped)
        {
            escaped = false;
        }
        else if (quoted && c == '\\')
        {
            escaped = true;
        }
        else if (c == '"')
        {
            quoted = !quoted;
        }
        else if (!quoted && c == wanted)
        {
            return i;
        }
    }
    return std::string_view::npos;
}

bool ParseQuotedString(std::string_view text, std::string& out, std::string& reason)
{
    if (text.size() < 2 || text.front() != '"' || text.back() != '"')
    {
        reason = "unterminated double-quoted string";
        return false;
    }
    out.clear();
    for (std::size_t i = 1; i + 1 < text.size(); ++i)
    {
        const char c = text[i];
        if (c == '"')
        {
            reason = "unexpected double quote in string";
            return false;
        }
        if (c != '\\')
        {
            out += c;
            continue;
        }
        if (++i + 1 >= text.size())
        {
            reason = "unterminated escape sequence";
            return false;
        }
        switch (text[i])
        {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        default:
            reason = "unsupported escape sequence";
            return false;
        }
    }
    return true;
}

bool ParseScalar(std::string_view text, ConfigValue& value, std::string& reason)
{
    text = Trim(text);
    if (text.empty())
    {
        reason = "expected a scalar value";
        return false;
    }
    if (text.front() == '"')
    {
        value.kind = ConfigValueKind::STRING;
        return ParseQuotedString(text, value.text, reason);
    }
    if (text.front() == '[')
    {
        if (text.back() != ']')
        {
            reason = "unterminated flow list";
            return false;
        }
        value.kind = ConfigValueKind::LIST;
        value.list.clear();
        std::string_view rest = Trim(text.substr(1, text.size() - 2));
        while (!rest.empty())
        {
            const std::size_t comma = FindUnquoted(rest, ',');
            const std::string_view item = Trim(rest.substr(0, comma));
            ConfigValue itemValue;
            if (item.empty() || item.front() == '[' || !ParseScalar(item, itemValue, reason) ||
                itemValue.kind == ConfigValueKind::LIST)
            {
                if (reason.empty())
                {
                    reason = "flow list items must be scalars";
                }
                return false;
            }
            value.list.push_back(itemValue.text);
            if (comma == std::string_view::npos)
            {
                break;
            }
            rest = Trim(rest.substr(comma + 1));
            if (rest.empty())
            {
                reason = "flow list has a trailing comma";
                return false;
            }
        }
        return true;
    }
    // A ':' inside is plain YAML (`X:/dir/.clang-format`); only a trailing one would read as a key.
    for (char c : text)
    {
        if (IsBlank(c) || c == '=' || c == ',' || c == '{' || c == '}' || c == ']' || c == '"')
        {
            reason = "invalid bare scalar";
            return false;
        }
    }
    if (text.back() == ':')
    {
        reason = "invalid bare scalar";
        return false;
    }
    value.text.assign(text);
    if (text == "true" || text == "false")
    {
        value.kind = ConfigValueKind::BOOLEAN;
        return true;
    }
    bool digits = true;
    for (char c : text)
    {
        digits = digits && std::isdigit(static_cast<unsigned char>(c));
    }
    value.kind = digits ? ConfigValueKind::INTEGER : ConfigValueKind::STRING;
    return true;
}

bool Fail(u32 line, const std::string& reason, std::string& error)
{
    error = "line " + std::to_string(line) + ": " + reason;
    return false;
}
}  // namespace

bool ParseConfigFile(std::string_view text, ParsedConfigFile& out, std::string& error)
{
    out = {};
    error.clear();
    // A UTF-8 byte order mark (Notepad, PowerShell 5 Out-File) would end up in the first key.
    constexpr std::string_view BYTE_ORDER_MARK = "\xEF\xBB\xBF";
    if (text.substr(0, BYTE_ORDER_MARK.size()) == BYTE_ORDER_MARK)
    {
        text.remove_prefix(BYTE_ORDER_MARK.size());
    }
    std::vector<std::string_view> lines;
    for (std::size_t start = 0; start <= text.size();)
    {
        const std::size_t end = text.find('\n', start);
        lines.push_back(text.substr(start, end == std::string_view::npos ? text.size() - start : end - start));
        if (end == std::string_view::npos)
        {
            break;
        }
        start = end + 1;
    }

    // The first line that has an '=' or a ':' decides the form; a stray word line before it decides nothing (the old
    // reader skipped lines without '=').
    for (std::string_view line : lines)
    {
        line = Trim(StripComment(line, false));
        const std::size_t equals = FindUnquoted(line, '=');
        const std::size_t colon = FindUnquoted(line, ':');
        if (equals != std::string_view::npos || colon != std::string_view::npos)
        {
            out.m_UsesLegacyForm = equals != std::string_view::npos && (colon == std::string_view::npos || equals < colon);
            break;
        }
    }

    if (out.m_UsesLegacyForm)
    {
        // As the old reader: a line without '=' is skipped, the value may be empty (`passes =` means no pass), any key
        // is kept and the caller warns about unknown ones.
        for (std::size_t i = 0; i < lines.size(); ++i)
        {
            const std::string_view line = Trim(StripComment(lines[i], true));
            const std::size_t equals = line.find('=');
            if (equals == std::string_view::npos)
            {
                continue;
            }
            ConfigEntry entry;
            entry.key.assign(Trim(line.substr(0, equals)));
            entry.value.text.assign(Trim(line.substr(equals + 1)));
            entry.line = static_cast<u32>(i + 1);
            out.entries.push_back(std::move(entry));
        }
        return true;
    }

    std::string parentKey;
    u32 parentLine = 0;
    std::size_t childIndent = 0;
    std::vector<std::string> seenKeys;  // `Key` or `Key.Child`: a repeated one is reported, not silently merged
    auto isRepeated = [&seenKeys](const std::string& name)
    {
        for (const std::string& seen : seenKeys)
        {
            if (seen == name)
            {
                return true;
            }
        }
        seenKeys.push_back(name);
        return false;
    };
    for (std::size_t i = 0; i < lines.size(); ++i)
    {
        const std::string_view withoutComment = StripComment(lines[i], false);
        const std::string_view line = Trim(withoutComment);
        if (line.empty())
        {
            continue;
        }
        // Only a tab in the indentation is wrong; between the colon and the value or inside a string it is just a blank.
        const std::size_t firstText = withoutComment.find_first_not_of(" \t");
        const std::size_t actualIndent = firstText == std::string_view::npos ? 0 : firstText;
        if (withoutComment.substr(0, actualIndent).find('\t') != std::string_view::npos)
        {
            return Fail(static_cast<u32>(i + 1), "tabs are not valid YAML indentation", error);
        }
        if (actualIndent == 0 && !parentKey.empty() && childIndent == 0)
        {
            return Fail(parentLine, "expected an indented key after `" + parentKey + ":`", error);
        }
        const std::size_t colon = FindUnquoted(line, ':');
        const std::string_view key = Trim(line.substr(0, colon));
        const std::string_view value = colon == std::string_view::npos ? std::string_view() : Trim(line.substr(colon + 1));
        if (colon == std::string_view::npos || !IsKey(key))
        {
            return Fail(static_cast<u32>(i + 1), "expected `Key: value`", error);
        }
        if (actualIndent == 0)
        {
            parentKey.clear();
            childIndent = 0;
            if (isRepeated(std::string(key)))
            {
                return Fail(static_cast<u32>(i + 1), "duplicate key `" + std::string(key) + "`", error);
            }
            if (value.empty())
            {
                parentKey.assign(key);
                parentLine = static_cast<u32>(i + 1);
                continue;
            }
            ConfigEntry entry;
            entry.key.assign(key);
            entry.line = static_cast<u32>(i + 1);
            std::string reason;
            if (!ParseScalar(value, entry.value, reason))
            {
                return Fail(entry.line, reason, error);
            }
            out.entries.push_back(std::move(entry));
            continue;
        }
        if (parentKey.empty())
        {
            return Fail(static_cast<u32>(i + 1), "nested keys need a root key", error);
        }
        if (childIndent == 0)
        {
            childIndent = actualIndent;
        }
        if (actualIndent != childIndent || value.empty())
        {
            return Fail(static_cast<u32>(i + 1), "only one indented `Key: scalar` level is supported", error);
        }
        if (isRepeated(parentKey + "." + std::string(key)))
        {
            return Fail(static_cast<u32>(i + 1), "duplicate key `" + parentKey + "." + std::string(key) + "`", error);
        }
        ConfigEntry entry;
        entry.key = parentKey;
        entry.childKey.assign(key);
        entry.line = static_cast<u32>(i + 1);
        std::string reason;
        if (!ParseScalar(value, entry.value, reason))
        {
            return Fail(entry.line, reason, error);
        }
        out.entries.push_back(std::move(entry));
    }
    if (!parentKey.empty() && childIndent == 0)
    {
        return Fail(parentLine, "expected an indented key after `" + parentKey + ":`", error);
    }
    return true;
}
}  // namespace codeformat
