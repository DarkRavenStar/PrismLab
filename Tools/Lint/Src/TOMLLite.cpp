// Tools/Lint/Src/TOMLLite.cpp
// The strict TOML subset reader (see TOMLLite.h). A recursive-descent parser over the text with CR LF folded to LF; every
// error names its line.

#include "TOMLLite.h"

#include <cstddef>
#include <limits>
#include <utility>

#include "ToolTypes.h"

namespace prismlint
{
	namespace
	{
		constexpr int HEX_DIGITS_SHORT = 4; // \uXXXX
		constexpr int HEX_DIGITS_LONG = 8; // \UXXXXXXXX
		constexpr u32 UNICODE_MAX = 0x10FFFF;
		// UTF-16 surrogate halves: code points but not Unicode scalar values, which TOML escapes must be
		constexpr u32 SURROGATE_FIRST = 0xD800;
		constexpr u32 SURROGATE_LAST = 0xDFFF;
		constexpr u8 FIRST_PRINTABLE = 0x20; // bytes below it are control characters
		constexpr int DECIMAL_BASE = 10;

		bool IsBareKeyCharacter(char c)
		{
			return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
		}

		bool IsDigit(char c)
		{
			return c >= '0' && c <= '9';
		}

		int HexValue(char c)
		{
			if (IsDigit(c))
			{
				return c - '0';
			}

			if (c >= 'a' && c <= 'f')
			{
				return c - 'a' + DECIMAL_BASE;
			}

			if (c >= 'A' && c <= 'F')
			{
				return c - 'A' + DECIMAL_BASE;
			}

			return -1;
		}

		void AppendUTF8(std::string& out, u32 code)
		{
			if (code < 0x80)
			{
				out += static_cast<char>(code);
			}
			else if (code < 0x800)
			{
				out += static_cast<char>(0xC0 | (code >> 6));
				out += static_cast<char>(0x80 | (code & 0x3F));
			}
			else if (code < 0x10000)
			{
				out += static_cast<char>(0xE0 | (code >> 12));
				out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
				out += static_cast<char>(0x80 | (code & 0x3F));
			}
			else
			{
				out += static_cast<char>(0xF0 | (code >> 18));
				out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
				out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
				out += static_cast<char>(0x80 | (code & 0x3F));
			}
		}

		std::string FoldCarriageReturns(std::string_view text)
		{
			std::string out;
			out.reserve(text.size());

			const std::size_t textSize = text.size();

			for (std::size_t i = 0; i < textSize; ++i)
			{
				if (!(text[i] == '\r' && i + 1 < textSize && text[i + 1] == '\n'))
				{
					out += text[i];
				}
			}

			return out;
		}

		class TOMLParser
		{
		public:
			explicit TOMLParser(std::string_view text)
				: m_Text(text) {}

			bool Parse(TOMLValue& root);

			std::string m_Error;

		private:
			std::string_view m_Text;
			std::size_t m_Pos = 0;
			int m_Line = 1;

			bool Fail(const std::string& message)
			{
				if (m_Error.empty())
				{
					m_Error = "line " + std::to_string(m_Line) + ": " + message;
				}

				return false;
			}

			bool AtEnd() const
			{
				return m_Pos >= m_Text.size();
			}

			char Peek(std::size_t ahead = 0) const
			{
				return m_Pos + ahead < m_Text.size() ? m_Text[m_Pos + ahead] : '\0';
			}

			bool LooksAt(std::string_view word) const
			{
				return m_Text.substr(m_Pos).starts_with(word);
			}

			void SkipBlanks();
			void SkipComment();
			void SkipBlankLines();
			bool SkipLineEnd();
			bool ParseKey(std::string& key);
			bool ParseValue(TOMLValue& value);
			bool ParseBasicString(std::string& out);
			bool ParseEscape(std::string& out);
			bool ParseLiteralString(std::string& out);
			bool ParseKeyword(TOMLValue& value);
			bool ParseInteger(TOMLValue& value);
			bool ParseArray(TOMLValue& value);
			bool ParseInlineTable(TOMLValue& value);
			bool ParseInlineEntry(TOMLValue& table);
			bool ParseHeader(TOMLValue& root, TOMLValue*& current);
			bool ParseKeyValue(TOMLValue& table);
			bool AddKey(TOMLValue& table, std::string key, TOMLValue value);
		};

		void TOMLParser::SkipBlanks()
		{
			for (;;)
			{
				const char c = Peek();

				if (c != ' ' && c != '\t')
				{
					break;
				}

				++m_Pos;
			}
		}

		void TOMLParser::SkipComment()
		{
			if (Peek() != '#')
			{
				return;
			}

			while (!AtEnd())
			{
				if (Peek() == '\n')
				{
					break;
				}

				++m_Pos;
			}
		}

		// Blanks, newlines and comments (between statements and inside arrays).
		void TOMLParser::SkipBlankLines()
		{
			while (!AtEnd())
			{
				SkipBlanks();
				SkipComment();

				if (Peek() != '\n')
				{
					return;
				}

				++m_Pos;
				++m_Line;
			}
		}

		// The rest of a statement line: blanks, an optional comment, then a newline or the end of the text.
		bool TOMLParser::SkipLineEnd()
		{
			SkipBlanks();
			SkipComment();

			if (AtEnd())
			{
				return true;
			}

			if (Peek() != '\n')
			{
				return Fail(std::string("unexpected '") + Peek() + "' after a value (one key = value per line)");
			}

			++m_Pos;
			++m_Line;

			return true;
		}

		bool TOMLParser::ParseKey(std::string& key)
		{
			key.clear();

			if (Peek() == '"')
			{
				return ParseBasicString(key);
			}

			if (Peek() == '\'')
			{
				return ParseLiteralString(key);
			}

			while (IsBareKeyCharacter(Peek()))
			{
				key += Peek();
				++m_Pos;
			}

			if (key.empty())
			{
				return Fail("expected a key");
			}

			SkipBlanks();

			if (Peek() == '.')
			{
				return Fail("dotted keys are not supported: write a table");
			}

			return true;
		}

		bool TOMLParser::ParseEscape(std::string& out)
		{
			const char c = Peek();
			++m_Pos;

			switch (c)
			{
				case 'b': out += '\b'; return true;
				case 't': out += '\t'; return true;
				case 'n': out += '\n'; return true;
				case 'f': out += '\f'; return true;
				case 'r': out += '\r'; return true;
				case '"': out += '"'; return true;
				case '\\': out += '\\'; return true;
				case 'u':
				case 'U': break;
				default: return Fail(std::string("unknown escape \\") + c);
			}

			const int digits = c == 'u' ? HEX_DIGITS_SHORT : HEX_DIGITS_LONG;
			u32 code = 0;

			for (int i = 0; i < digits; ++i)
			{
				const int value = HexValue(Peek());

				if (value < 0)
				{
					return Fail("bad unicode escape");
				}

				code = code * 16 + static_cast<u32>(value);
				++m_Pos;
			}

			if (code > UNICODE_MAX)
			{
				return Fail("unicode escape out of range");
			}

			if (SURROGATE_FIRST <= code && code <= SURROGATE_LAST)
			{
				return Fail("unicode escape is a surrogate, not a scalar value");
			}

			AppendUTF8(out, code);

			return true;
		}

		bool TOMLParser::ParseBasicString(std::string& out)
		{
			if (LooksAt("\"\"\""))
			{
				return Fail("multi-line strings are not supported");
			}

			++m_Pos;

			while (!AtEnd())
			{
				const char c = Peek();

				if (c == '"')
				{
					break;
				}

				if (c == '\n' || (static_cast<u8>(c) < FIRST_PRINTABLE && c != '\t'))
				{
					return Fail("unterminated string");
				}

				++m_Pos;

				if (c != '\\')
				{
					out += c;
				}
				else if (!ParseEscape(out))
				{
					return false;
				}
			}

			if (AtEnd())
			{
				return Fail("unterminated string");
			}

			++m_Pos;

			return true;
		}

		bool TOMLParser::ParseLiteralString(std::string& out)
		{
			if (LooksAt("'''"))
			{
				return Fail("multi-line strings are not supported");
			}

			++m_Pos;

			while (!AtEnd())
			{
				const char c = Peek();

				if (c == '\'' || c == '\n')
				{
					break;
				}

				out += c;
				++m_Pos;
			}

			if (Peek() != '\'')
			{
				return Fail("unterminated literal string");
			}

			++m_Pos;

			return true;
		}

		bool TOMLParser::ParseKeyword(TOMLValue& value)
		{
			const bool isTrue = LooksAt("true");

			const bool isFalse = LooksAt("false");

			if (!isTrue && !isFalse)
			{
				return Fail(std::string("unexpected '") + Peek() + "' (expected a value)");
			}

			m_Pos += isTrue ? 4 : 5;

			if (IsBareKeyCharacter(Peek()))
			{
				return Fail("unexpected text after a boolean");
			}

			value.m_Type = TOMLType::Boolean;
			value.m_Boolean = isTrue;

			return true;
		}

		bool TOMLParser::ParseInteger(TOMLValue& value)
		{
			const char signCharacter = Peek();
			const bool isNegative = signCharacter == '-';

			if (signCharacter == '+' || signCharacter == '-')
			{
				++m_Pos;
			}

			const std::size_t first = m_Pos;
			i64 number = 0;

			for (char c = Peek(); IsDigit(c) || (c == '_' && IsDigit(Peek(1))); c = Peek())
			{
				++m_Pos;

				if (c == '_')
				{
					continue;
				}

				if (number > (std::numeric_limits<i64>::max() - (c - '0')) / DECIMAL_BASE)
				{
					return Fail("integer out of range");
				}

				number = number * DECIMAL_BASE + (c - '0');
			}

			if (m_Pos == first || (m_Text[first] == '0' && m_Pos - first > 1))
			{
				return Fail("bad integer (no digits, or a leading zero)");
			}

			const char following = Peek();
			const bool isBareKey = IsBareKeyCharacter(following);

			if (isBareKey || following == '.' || following == ':')
			{
				return Fail("floats, dates and non-decimal integers are not supported");
			}

			value.m_Type = TOMLType::Integer;
			value.m_Integer = isNegative ? -number : number;

			return true;
		}

		bool TOMLParser::ParseArray(TOMLValue& value)
		{
			value.m_Type = TOMLType::Array;
			++m_Pos;

			while (true)
			{
				SkipBlankLines();

				if (Peek() == ']')
				{
					++m_Pos;

					return true;
				}

				TOMLValue item;

				if (!ParseValue(item))
				{
					return false;
				}

				value.m_Items.push_back(std::move(item));
				SkipBlankLines();

				if (Peek() == ',')
				{
					++m_Pos;
					continue;
				}

				if (Peek() != ']')
				{
					return Fail("expected ',' or ']' in an array");
				}
			}
		}

		bool TOMLParser::ParseInlineEntry(TOMLValue& table)
		{
			std::string key;

			if (!ParseKey(key))
			{
				return false;
			}

			SkipBlanks();

			if (Peek() != '=')
			{
				return Fail("expected '=' after the key " + key);
			}

			++m_Pos;
			SkipBlanks();
			TOMLValue item;

			const bool isValueParsed = ParseValue(item);

			if (!isValueParsed)
			{
				return false;
			}

			return AddKey(table, std::move(key), std::move(item));
		}

		bool TOMLParser::ParseInlineTable(TOMLValue& value)
		{
			value.m_Type = TOMLType::Table;
			++m_Pos;
			SkipBlanks();

			if (Peek() == '}')
			{
				++m_Pos;

				return true;
			}

			while (true)
			{
				if (!ParseInlineEntry(value))
				{
					return false;
				}

				SkipBlanks();

				if (Peek() == '}')
				{
					++m_Pos;

					return true;
				}

				if (Peek() != ',')
				{
					return Fail("expected ',' or '}' in an inline table (it must fit on one line)");
				}

				++m_Pos;
				SkipBlanks();
			}
		}

		bool TOMLParser::ParseValue(TOMLValue& value)
		{
			const char c = Peek();

			if (c == '"' || c == '\'')
			{
				value.m_Type = TOMLType::String;

				return c == '"'
					? ParseBasicString(value.m_String)
					: ParseLiteralString(value.m_String);
			}

			if (c == '[')
			{
				return ParseArray(value);
			}

			if (c == '{')
			{
				return ParseInlineTable(value);
			}

			const bool isDigit = IsDigit(c);

			if (isDigit || c == '+' || c == '-')
			{
				return ParseInteger(value);
			}

			return ParseKeyword(value);
		}

		bool TOMLParser::AddKey(TOMLValue& table, std::string key, TOMLValue value)
		{
			if (table.Find(key) != nullptr)
			{
				return Fail("key " + key + " is defined twice");
			}

			table.m_Keys.push_back(std::move(key));
			table.m_Items.push_back(std::move(value));

			return true;
		}

		bool TOMLParser::ParseKeyValue(TOMLValue& table)
		{
			std::string key;

			if (!ParseKey(key))
			{
				return false;
			}

			SkipBlanks();

			if (Peek() != '=')
			{
				return Fail("expected '=' after the key " + key);
			}

			++m_Pos;
			SkipBlanks();
			TOMLValue value;

			const bool isValueParsed = ParseValue(value);

			if (!isValueParsed)
			{
				return false;
			}

			const bool isKeyAdded = AddKey(table, std::move(key), std::move(value));

			if (!isKeyAdded)
			{
				return false;
			}

			return SkipLineEnd();
		}

		bool TOMLParser::ParseHeader(TOMLValue& root, TOMLValue*& current)
		{
			const bool isArray = LooksAt("[[");
			m_Pos += isArray ? 2 : 1;
			SkipBlanks();
			std::string name;

			if (!ParseKey(name))
			{
				return false;
			}

			SkipBlanks();

			if (!LooksAt(isArray ? "]]" : "]"))
			{
				return Fail("expected '" + std::string(isArray ? "]]" : "]") + "' after [" + name);
			}

			m_Pos += isArray ? 2 : 1;
			TOMLValue* existing = root.Find(name);

			if (!isArray && existing != nullptr)
			{
				return Fail("table [" + name + "] is defined twice");
			}

			if (isArray && existing != nullptr && !existing->m_IsArrayOfTables)
			{
				return Fail("[[" + name + "]] reuses the name of another key");
			}

			if (existing == nullptr)
			{
				TOMLValue fresh;
				fresh.m_Type = isArray ? TOMLType::Array : TOMLType::Table;
				fresh.m_IsArrayOfTables = isArray;
				fresh.m_IsDefinedByHeader = !isArray;
				AddKey(root, name, std::move(fresh));
				existing = &root.m_Items.back();
			}

			if (isArray)
			{
				existing->m_Items.emplace_back();
				existing = &existing->m_Items.back();
			}

			current = existing;

			return SkipLineEnd();
		}

		bool TOMLParser::Parse(TOMLValue& root)
		{
			root = TOMLValue{};
			TOMLValue* current = &root;

			while (true)
			{
				SkipBlankLines();

				if (AtEnd())
				{
					return true;
				}

				const bool isParsed = Peek() == '[' ? ParseHeader(root, current) : ParseKeyValue(*current);

				if (!isParsed)
				{
					return false;
				}
			}
		}
	} // namespace

	const TOMLValue* TOMLValue::Find(std::string_view key) const
	{
		for (std::size_t i = 0; i < m_Keys.size(); ++i)
		{
			if (m_Keys[i] == key)
			{
				return &m_Items[i];
			}
		}

		return nullptr;
	}

	TOMLValue* TOMLValue::Find(std::string_view key)
	{
		return const_cast<TOMLValue*>(static_cast<const TOMLValue&>(*this).Find(key));
	}

	bool ParseTOML(std::string_view text, TOMLValue& root, std::string& error)
	{
		const std::string folded = FoldCarriageReturns(text);
		TOMLParser parser(folded);

		if (parser.Parse(root))
		{
			return true;
		}

		error = parser.m_Error;

		return false;
	}

	const char* TOMLTypeName(TOMLType type)
	{
		switch (type)
		{
			case TOMLType::String: return "a string";
			case TOMLType::Integer: return "an integer";
			case TOMLType::Boolean: return "a boolean";
			case TOMLType::Array: return "an array";
			case TOMLType::Table: return "a table";
		}

		return "a value";
	}
} // namespace prismlint
