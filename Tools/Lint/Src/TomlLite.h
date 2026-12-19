// Tools/Lint/Src/TomlLite.h
// A small, strict TOML reader for Tools/lint_rules.toml: tables, arrays of tables, bare and quoted keys, basic and literal
// strings, integers, booleans, arrays (over several lines, comments and a trailing comma allowed) and inline tables. Anything
// else (floats, dates, multi-line strings, dotted keys, a key or table defined twice) is an error naming its line, never a
// silent guess. No dependency beyond the standard library.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ToolTypes.h"

namespace prismlint
{
	enum class TomlType : u8
	{
		String,
		Integer,
		Boolean,
		Array,
		Table,
	};

	// One TOML value. A table keeps its keys in file order (m_Keys[i] names m_Items[i]); an array keeps its items in m_Items.
	struct TomlValue
	{
		TomlType m_Type = TomlType::Table;
		std::string m_String;
		i64 m_Integer = 0;
		bool m_Boolean = false;
		// an array written as [[name]] tables (TOML forbids mixing the two forms)
		bool m_IsArrayOfTables = false;
		// a [name] header defined this table (a second header for it is an error)
		bool m_IsDefinedByHeader = false;
		std::vector<std::string> m_Keys;
		std::vector<TomlValue> m_Items;

		// The value of `key` in this table, or nullptr.
		const TomlValue* Find(std::string_view key) const;

		TomlValue* Find(std::string_view key);

		bool IsInteger() const
		{
			return m_Type == TomlType::Integer;
		}
	};

	// Parses `text` into `root` (a table). On a syntax error returns false and sets `error` to "line N: what".
	bool ParseToml(std::string_view text, TomlValue& root, std::string& error);

	// "a string", "an integer", ... for messages.
	const char* TomlTypeName(TomlType type);
} // namespace prismlint
