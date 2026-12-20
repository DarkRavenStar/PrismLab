// Tools/Lint/Src/TOMLLite.h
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
	enum class TOMLType : u8
	{
		String,
		Integer,
		Boolean,
		Array,
		Table,
	};

	// One TOML value. A table keeps its keys in file order (m_Keys[i] names m_Items[i]); an array keeps its items in m_Items.
	struct TOMLValue
	{
		TOMLType m_Type = TOMLType::Table;
		std::string m_String;
		i64 m_Integer = 0;
		bool m_Boolean = false;
		// an array written as [[name]] tables (TOML forbids mixing the two forms)
		bool m_IsArrayOfTables = false;
		// a [name] header defined this table (a second header for it is an error)
		bool m_IsDefinedByHeader = false;
		std::vector<std::string> m_Keys;
		std::vector<TOMLValue> m_Items;

		// The value of `key` in this table, or nullptr.
		const TOMLValue* Find(std::string_view key) const;

		TOMLValue* Find(std::string_view key);

		bool IsInteger() const
		{
			return m_Type == TOMLType::Integer;
		}
	};

	// Parses `text` into `root` (a table). On a syntax error returns false and sets `error` to "line N: what".
	bool ParseTOML(std::string_view text, TOMLValue& root, std::string& error);

	// "a string", "an integer", ... for messages.
	const char* TOMLTypeName(TOMLType type);
} // namespace prismlint
