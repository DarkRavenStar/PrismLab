// ConfigFile.cpp - strict parser for the intentionally small .codeformat YAML subset.
#include "ConfigFile.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <unordered_set>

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
			while (!value.empty())
			{
				const bool isLeadingBlank = IsBlank(value.front());

				if (!isLeadingBlank)
				{
					break;
				}

				value.remove_prefix(1);
			}

			while (!value.empty())
			{
				const bool isTrailingBlank = IsBlank(value.back());

				if (!isTrailingBlank)
				{
					break;
				}

				value.remove_suffix(1);
			}

			return value;
		}

		bool IsKey(std::string_view key)
		{
			if (key.empty())
			{
				return false;
			}

			const bool isLetter = std::isalpha(static_cast<unsigned char>(key.front())) != 0;

			if (!isLetter)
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

				const char previous = i > 0 ? line[i - 1] : ' '; // the line start counts as a blank
				const bool isAfterBlank = IsBlank(previous);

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
				else if (!quoted && c == '#' && isAfterBlank)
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
			const bool isTooShort = text.size() < 2;
			const char firstCharacter = isTooShort ? '\0' : text.front();
			const char lastCharacter = isTooShort ? '\0' : text.back();

			if (isTooShort || firstCharacter != '"' || lastCharacter != '"')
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
					default: reason = "unsupported escape sequence"; return false;
				}
			}

			return true;
		}

		bool ParseScalar(std::string_view text, ConfigValue& value, std::string& reason);

		// Parses the inside of `[a, b, c]` into value.list; every item must be a non-list scalar.
		bool ParseFlowList(std::string_view text, ConfigValue& value, std::string& reason)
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

				const bool hasItem = !item.empty();
				const char itemFirst = hasItem ? item.front() : '\0';
				bool isScalar = false;

				if (hasItem && itemFirst != '[')
				{
					isScalar = ParseScalar(item, itemValue, reason);
				}

				if (!isScalar || itemValue.kind == ConfigValueKind::LIST)
				{
					if (reason.empty())
					{
						reason = "flow list items must be scalars";
					}

					return false;
				}

				value.list.push_back(std::move(itemValue.text));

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
				return ParseFlowList(text, value, reason);
			}

			// A ':' inside is plain YAML (`X:/dir/.clang-format`); only a trailing one would read as a key.
			for (char c : text)
			{
				const bool isBlank = IsBlank(c);

				if (isBlank || c == '=' || c == ',' || c == '{' || c == '}' || c == ']' || c == '"')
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

		// Splits text on '\n' into views (a trailing newline yields a final empty line, as before).
		std::vector<std::string_view> SplitLines(std::string_view text)
		{
			std::vector<std::string_view> lines;
			lines.reserve(static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')) + 1);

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

			return lines;
		}

		// The first line that has an '=' or a ':' decides the form; a stray word line before it decides nothing (the old
		// reader skipped lines without '=').
		bool DetectLegacyForm(const std::vector<std::string_view>& lines)
		{
			for (std::string_view line : lines)
			{
				line = Trim(StripComment(line, false));
				const std::size_t equals = FindUnquoted(line, '=');
				const std::size_t colon = FindUnquoted(line, ':');

				if (equals == std::string_view::npos && colon == std::string_view::npos)
				{
					continue;
				}

				return equals != std::string_view::npos &&
					(colon == std::string_view::npos || equals < colon);
			}

			return false;
		}

		// As the old reader: a line without '=' is skipped, the value may be empty (`passes =` means no pass), any key
		// is kept and the caller warns about unknown ones.
		void ParseLegacyEntries(const std::vector<std::string_view>& lines, ParsedConfigFile& out)
		{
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
		}

		// Parsing state carried from line to line of the YAML form.
		struct YamlParseState
		{
			std::string parentKey;
			u32 parentLine = 0;
			std::size_t childIndent = 0;
			// `Key` or `Key.Child`: a repeated one is reported, not silently merged
			std::unordered_set<std::string> seenKeys;

			// True when the name was seen before; otherwise records it.
			bool IsRepeated(const std::string& name)
			{
				return !seenKeys.insert(name).second;
			}
		};

		// A line at indent 0: either a root `Key: scalar` entry or the start of a one-level `Key:` block.
		bool ParseRootLine(
			std::string_view key,
			std::string_view value,
			u32 lineNumber,
			YamlParseState& state,
			ParsedConfigFile& out,
			std::string& error
		)
		{
			state.parentKey.clear();
			state.childIndent = 0;

			if (state.IsRepeated(std::string(key)))
			{
				return Fail(lineNumber, "duplicate key `" + std::string(key) + "`", error);
			}

			if (value.empty())
			{
				state.parentKey.assign(key);
				state.parentLine = lineNumber;

				return true;
			}

			ConfigEntry entry;
			entry.key.assign(key);
			entry.line = lineNumber;
			std::string reason;

			if (!ParseScalar(value, entry.value, reason))
			{
				return Fail(entry.line, reason, error);
			}

			out.entries.push_back(std::move(entry));

			return true;
		}

		// An indented `Child: scalar` line under the current `Key:` block.
		bool ParseChildLine(
			std::size_t actualIndent,
			std::string_view key,
			std::string_view value,
			u32 lineNumber,
			YamlParseState& state,
			ParsedConfigFile& out,
			std::string& error
		)
		{
			if (state.parentKey.empty())
			{
				return Fail(lineNumber, "nested keys need a root key", error);
			}

			if (state.childIndent == 0)
			{
				state.childIndent = actualIndent;
			}

			const bool hasValue = !value.empty();

			if (actualIndent != state.childIndent || !hasValue)
			{
				return Fail(lineNumber, "only one indented `Key: scalar` level is supported", error);
			}

			if (state.IsRepeated(state.parentKey + "." + std::string(key)))
			{
				return Fail(lineNumber, "duplicate key `" + state.parentKey + "." + std::string(key) + "`", error);
			}

			ConfigEntry entry;
			entry.key = state.parentKey;
			entry.childKey.assign(key);
			entry.line = lineNumber;
			std::string reason;

			if (!ParseScalar(value, entry.value, reason))
			{
				return Fail(entry.line, reason, error);
			}

			out.entries.push_back(std::move(entry));

			return true;
		}

		// One YAML line: blank lines are skipped, anything else is a root key or an indented child key.
		bool ParseYamlLine(
			std::string_view rawLine,
			u32 lineNumber,
			YamlParseState& state,
			ParsedConfigFile& out,
			std::string& error
		)
		{
			const std::string_view withoutComment = StripComment(rawLine, false);
			const std::string_view line = Trim(withoutComment);

			if (line.empty())
			{
				return true;
			}

			// Only a tab in the indentation is wrong; between the colon and the value or inside a string it is just a blank.
			const std::size_t firstText = withoutComment.find_first_not_of(" \t");
			const std::size_t actualIndent = firstText == std::string_view::npos ? 0 : firstText;

			if (withoutComment.substr(0, actualIndent).find('\t') != std::string_view::npos)
			{
				return Fail(lineNumber, "tabs are not valid YAML indentation", error);
			}

			const bool hasParentKey = !state.parentKey.empty();

			if (actualIndent == 0 && hasParentKey && state.childIndent == 0)
			{
				return Fail(state.parentLine, "expected an indented key after `" + state.parentKey + ":`", error);
			}

			const std::size_t colon = FindUnquoted(line, ':');
			const std::string_view key = Trim(line.substr(0, colon));
			const std::string_view value = colon == std::string_view::npos ? std::string_view() : Trim(line.substr(colon + 1));

			const bool isKey = IsKey(key);

			if (colon == std::string_view::npos || !isKey)
			{
				return Fail(lineNumber, "expected `Key: value`", error);
			}

			if (actualIndent == 0)
			{
				return ParseRootLine(key, value, lineNumber, state, out, error);
			}

			return ParseChildLine(actualIndent, key, value, lineNumber, state, out, error);
		}
	} // namespace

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

		const std::vector<std::string_view> lines = SplitLines(text);
		out.m_UsesLegacyForm = DetectLegacyForm(lines);

		if (out.m_UsesLegacyForm)
		{
			ParseLegacyEntries(lines, out);

			return true;
		}

		YamlParseState state;

		for (std::size_t i = 0; i < lines.size(); ++i)
		{
			if (!ParseYamlLine(lines[i], static_cast<u32>(i + 1), state, out, error))
			{
				return false;
			}
		}

		const bool hasParentKey = !state.parentKey.empty();

		if (hasParentKey && state.childIndent == 0)
		{
			return Fail(state.parentLine, "expected an indented key after `" + state.parentKey + ":`", error);
		}

		return true;
	}

	namespace
	{
		std::vector<std::string_view> SplitSegments(std::string_view path)
		{
			std::vector<std::string_view> segments;
			std::size_t start = 0;

			const std::size_t pathLength = path.size();

			for (std::size_t i = 0; i <= pathLength; ++i)
			{
				const bool isEnd = i == pathLength;
				const char c = isEnd ? '\0' : path[i];

				if (isEnd || c == '/' || c == '\\')
				{
					const std::string_view segment = i > start ? path.substr(start, i - start) : std::string_view();

					if (i > start && segment != ".")
					{
						segments.push_back(segment);
					}

					start = i + 1;
				}
			}

			return segments;
		}
	} // namespace

	bool IsExcludedPath(std::string_view relativePath, const std::vector<std::string>& excludes)
	{
		const std::vector<std::string_view> path = SplitSegments(relativePath);

		for (const std::string& exclude : excludes)
		{
			const std::vector<std::string_view> wanted = SplitSegments(exclude);

			const bool hasNoSegments = wanted.empty();

			const bool isLongerThanPath = wanted.size() > path.size();

			if (hasNoSegments || isLongerThanPath)
			{
				continue;
			}

			for (std::size_t at = 0; at + wanted.size() <= path.size(); ++at)
			{
				if (std::equal(wanted.begin(), wanted.end(), path.begin() + static_cast<std::ptrdiff_t>(at)))
				{
					return true;
				}
			}
		}

		return false;
	}
} // namespace codeformat
