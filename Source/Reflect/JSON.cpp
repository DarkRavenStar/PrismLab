// Source/Reflect/JSON.cpp
// JSON writer and reader over reflected type tables. No DOM, no exceptions: errors are reader.m_Error.

#include "Reflect/JSON.h"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <type_traits>

namespace reflect
{
	struct JSONWriter
	{
		std::string* m_Output;
		JSONOptions m_Options;
		u32 m_Depth = 0;
		bool m_IsFirstItem = true;
		bool m_IsAfterKey = false;
	};

} // namespace reflect

namespace
{

	constexpr u32 JSON_MAX_NESTING_DEPTH = 256;
	constexpr u32 PRETTY_INDENT_SPACES = 2;
	constexpr std::string_view UTF8_BYTE_ORDER_MARK = "\xEF\xBB\xBF";
	// Characters below this one (the ASCII control characters) appear in a JSON string only as escapes.
	constexpr u8 FIRST_UNESCAPED_CHARACTER = 0x20;
	// A number up to this length is parsed from the stack; longer ones are copied to the heap.
	constexpr size_t SHORT_NUMBER_BYTES = 64;

	void WriteNewline(reflect::JSONWriter& writer)
	{
		if (writer.m_Options.m_UsePrettyPrint)
		{
			writer.m_Output->push_back('\n');
			writer.m_Output->append(static_cast<size_t>(writer.m_Depth) * PRETTY_INDENT_SPACES, ' ');
		}
	}

	// Comma and line break before an array element, a key or a top-level value; nothing right after a key.
	void WriteValueSeparator(reflect::JSONWriter& w)
	{
		if (w.m_IsAfterKey)
		{
			w.m_IsAfterKey = false;

			return;
		}

		if (!w.m_IsFirstItem)
		{
			w.m_Output->push_back(',');
		}

		if (w.m_Depth > 0)
		{
			WriteNewline(w);
		}

		w.m_IsFirstItem = false;
	}

	template <typename T>
	void WriteNumber(reflect::JSONWriter& w, T value)
	{
		WriteValueSeparator(w);
		char buffer[64];
		const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
		w.m_Output->append(buffer, result.ptr);
	}

	template <typename T>
	void WriteFloat(reflect::JSONWriter& w, T value)
	{
		if (!std::isfinite(value))
		{
			WriteValueSeparator(w);
			w.m_Output->append("null"); // JSON has no NaN or infinity; read back as NaN

			return;
		}

		WriteNumber(w, value); // shortest form that round-trips
	}

	bool Fail(reflect::JSONReader& reader, const char* message)
	{
		if (!reader.m_Error)
		{
			reader.m_Error = message;
		}

		return false;
	}

	bool IsJSONWhitespace(char c)
	{
		return c == ' ' || c == '\n' || c == '\r' || c == '\t';
	}

	void AppendUTF8(std::string& out, u32 codePoint)
	{
		if (codePoint < 0x80)
		{
			out.push_back(static_cast<char>(codePoint));
		}
		else if (codePoint < 0x800)
		{
			out.push_back(static_cast<char>(0xC0 | (codePoint >> 6)));
			out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
		}
		else if (codePoint < 0x10000)
		{
			out.push_back(static_cast<char>(0xE0 | (codePoint >> 12)));
			out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
			out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
		}
		else
		{
			out.push_back(static_cast<char>(0xF0 | (codePoint >> 18)));
			out.push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F)));
			out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
			out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
		}
	}

	bool ReadFourHexDigits(reflect::JSONReader& r, u32& value)
	{
		if (r.m_Position + 4 > r.m_Text.size())
		{
			return Fail(r, "truncated \\u escape");
		}

		value = 0;

		for (int i = 0; i < 4; ++i)
		{
			const char character = r.m_Text[r.m_Position++];
			value <<= 4;

			if (character >= '0' && character <= '9')
			{
				value |= static_cast<u32>(character - '0');
			}
			else if (character >= 'a' && character <= 'f')
			{
				value |= static_cast<u32>(character - 'a' + 10);
			}
			else if (character >= 'A' && character <= 'F')
			{
				value |= static_cast<u32>(character - 'A' + 10);
			}
			else
			{
				return Fail(r, "bad \\u escape");
			}
		}

		return true;
	}

	// The span of a JSON number at the current position.
	std::string_view FindNumberSpan(reflect::JSONReader& r)
	{
		const size_t begin = r.m_Position;
		size_t end = begin;

		while (end < r.m_Text.size())
		{
			const char c = r.m_Text[end];

			if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E')
			{
				++end;
			}
			else
			{
				break;
			}
		}

		const std::string_view span = r.m_Text.substr(begin, end - begin);
		const size_t spanSize = span.size();
		size_t i = 0;

		if (i < spanSize && span[i] == '-')
		{
			++i;
		}

		if (i == spanSize || span[i] < '0' || span[i] > '9')
		{
			return span.substr(0, 0);
		}

		if (span[i++] != '0')
		{
			while (i < spanSize && span[i] >= '0' && span[i] <= '9')
			{
				++i;
			}
		}

		if (i < spanSize && span[i] == '.')
		{
			const size_t digits = ++i;

			while (i < spanSize && span[i] >= '0' && span[i] <= '9')
			{
				++i;
			}

			if (i == digits)
			{
				return span.substr(0, 0);
			}
		}

		if (i < spanSize && (span[i] == 'e' || span[i] == 'E'))
		{
			++i;

			if (i < spanSize && (span[i] == '+' || span[i] == '-'))
			{
				++i;
			}

			const size_t digits = i;

			while (i < spanSize && span[i] >= '0' && span[i] <= '9')
			{
				++i;
			}

			if (i == digits)
			{
				return span.substr(0, 0);
			}
		}

		return i == spanSize ? span : span.substr(0, 0);
	}

	// Reads the number at the current position. A magnitude beyond the f64 range comes back as infinity: a skipped
	// value is still valid JSON, so only ReadJSONF64 refuses it.
	bool ParseNumber(reflect::JSONReader& r, f64& value)
	{
		const std::string_view span = FindNumberSpan(r);

		if (span.empty())
		{
			return Fail(r, "expected a number");
		}

		// strtod, not from_chars: libc++ before 20 (zig 0.13 ships 18) has no floating-point from_chars. strtod uses the
		// C locale unless the program calls setlocale, which the engine never does. It needs a terminated copy.
		char shortText[SHORT_NUMBER_BYTES];
		std::string longText;
		const char* text = shortText;

		if (span.size() < sizeof(shortText))
		{
			std::memcpy(shortText, span.data(), span.size());
			shortText[span.size()] = '\0';
		}
		else
		{
			longText.assign(span);
			text = longText.c_str();
		}

		char* end = nullptr;
		value = std::strtod(text, &end);

		if (end != text + span.size())
		{
			return Fail(r, "expected a number");
		}

		r.m_Position += span.size();

		return true;
	}

	bool ReadLiteral(reflect::JSONReader& r, std::string_view word)
	{
		if (r.m_Text.substr(r.m_Position, word.size()) == word)
		{
			r.m_Position += word.size();

			return true;
		}

		return false;
	}

	template <typename T>
	bool StoreInteger(reflect::JSONReader& r, void* value, i64 number, i64 minimum, i64 maximum)
	{
		if (number < minimum || number > maximum)
		{
			return Fail(r, "integer out of range");
		}

		const T converted = static_cast<T>(number);
		std::memcpy(value, &converted, sizeof(T));

		return true;
	}

	template <typename T>
	bool StoreUnsignedInteger(reflect::JSONReader& r, void* value, u64 number, u64 high)
	{
		if (number > high)
		{
			return Fail(r, "integer out of range");
		}

		const T v = static_cast<T>(number);
		std::memcpy(value, &v, sizeof(T));

		return true;
	}
} // namespace

namespace reflect
{

	// ---------------------------------------------------------------- writer

	static void WriteJSONString(reflect::JSONWriter& writer, std::string_view value);
	static void WriteJSONField(reflect::JSONWriter& writer, const void* object, const FieldInfo& field);

	static void BeginJSONObject(reflect::JSONWriter& w)
	{
		WriteValueSeparator(w);
		w.m_Output->push_back('{');
		++w.m_Depth;
		w.m_IsFirstItem = true;
	}

	static void EndJSONObject(reflect::JSONWriter& w)
	{
		--w.m_Depth;

		if (!w.m_IsFirstItem)
		{
			WriteNewline(w);
		}

		w.m_Output->push_back('}');
		w.m_IsFirstItem = false;
	}

	static void BeginJSONArray(reflect::JSONWriter& w)
	{
		WriteValueSeparator(w);
		w.m_Output->push_back('[');
		++w.m_Depth;
		w.m_IsFirstItem = true;
	}

	static void EndJSONArray(reflect::JSONWriter& w)
	{
		--w.m_Depth;

		if (!w.m_IsFirstItem)
		{
			WriteNewline(w);
		}

		w.m_Output->push_back(']');
		w.m_IsFirstItem = false;
	}

	static void WriteJSONKey(reflect::JSONWriter& w, std::string_view key)
	{
		WriteJSONString(w, key);
		w.m_Output->append(w.m_Options.m_UsePrettyPrint ? ": " : ":");
		w.m_IsAfterKey = true;
	}

	static void WriteJSONBool(reflect::JSONWriter& w, bool value)
	{
		WriteValueSeparator(w);
		w.m_Output->append(value ? "true" : "false");
	}

	static void WriteJSONI64(reflect::JSONWriter& w, i64 value)
	{
		WriteNumber(w, value);
	}

	static void WriteJSONU64(reflect::JSONWriter& w, u64 value)
	{
		WriteNumber(w, value);
	}

	static void WriteJSONF32(reflect::JSONWriter& w, f32 value)
	{
		WriteFloat(w, value);
	}

	static void WriteJSONF64(reflect::JSONWriter& w, f64 value)
	{
		WriteFloat(w, value);
	}

	static void WriteJSONString(reflect::JSONWriter& w, std::string_view value)
	{
		WriteValueSeparator(w);
		std::string& out = *w.m_Output;
		out.push_back('"');
		size_t runStart = 0; // start of the current run of characters that need no escape

		for (size_t i = 0; i < value.size(); ++i)
		{
			const u8 c = static_cast<u8>(value[i]);

			if (c >= FIRST_UNESCAPED_CHARACTER && c != '"' && c != '\\')
			{
				continue;
			}

			out.append(value.data() + runStart, i - runStart);
			runStart = i + 1;

			switch (c)
			{
				case '"': out.append("\\\""); break;
				case '\\': out.append("\\\\"); break;
				case '\n': out.append("\\n"); break;
				case '\r': out.append("\\r"); break;
				case '\t': out.append("\\t"); break;
				default:
				{
					static const char HEX_DIGITS[] = "0123456789abcdef";
					const char escape[] =
					{
						'\\',
						'u',
						'0',
						'0',
						HEX_DIGITS[c >> 4],
						HEX_DIGITS[c & 15],
					};

					out.append(escape, sizeof(escape));
				}
			}
		}

		out.append(value.data() + runStart, value.size() - runStart);
		out.push_back('"');
	}

	static void WriteJSONStruct(reflect::JSONWriter& w, const void* value, const TypeInfo& type)
	{
		BeginJSONObject(w);

		for (u32 i = 0; i < type.m_FieldCount; ++i)
		{
			const FieldInfo& field = type.m_Fields[i];

			if (field.m_Flags & field_flags::TRANSIENT)
			{
				continue;
			}

			WriteJSONKey(w, field.m_Name);
			WriteJSONField(w, value, field);
		}

		EndJSONObject(w);
	}

	static void WriteJSONValue(reflect::JSONWriter& w, const void* value, const TypeInfo& type)
	{
		switch (type.m_Type)
		{
			case TypeCode::BOOL: WriteJSONBool(w, *static_cast<const bool*>(value)); break;
			case TypeCode::I8: WriteJSONI64(w, *static_cast<const i8*>(value)); break;
			case TypeCode::I16: WriteJSONI64(w, *static_cast<const i16*>(value)); break;
			case TypeCode::I32: WriteJSONI64(w, *static_cast<const i32*>(value)); break;
			case TypeCode::I64: WriteJSONI64(w, *static_cast<const i64*>(value)); break;
			case TypeCode::U8: WriteJSONU64(w, *static_cast<const u8*>(value)); break;
			case TypeCode::U16: WriteJSONU64(w, *static_cast<const u16*>(value)); break;
			case TypeCode::U32: WriteJSONU64(w, *static_cast<const u32*>(value)); break;
			case TypeCode::U64: WriteJSONU64(w, *static_cast<const u64*>(value)); break;
			case TypeCode::F32: WriteJSONF32(w, *static_cast<const f32*>(value)); break;
			case TypeCode::F64: WriteJSONF64(w, *static_cast<const f64*>(value)); break;
			case TypeCode::STRING: WriteJSONString(w, *static_cast<const std::string*>(value)); break;
			case TypeCode::ENUM:
			{
				const i64 number = ReadEnum(value, type);

				if (const EnumValue* namedValue = FindEnumValue(type, number))
				{
					WriteJSONString(w, namedValue->m_Name);
				}
				else
				{
					WriteJSONI64(w, number);
				}

				break;
			}
			case TypeCode::STRUCT: WriteJSONStruct(w, value, type); break;
			case TypeCode::NONE:
				WriteValueSeparator(w);
				w.m_Output->append("null");
				break;
		}
	}

	static void WriteJSONField(reflect::JSONWriter& w, const void* object, const FieldInfo& field)
	{
		const char* fieldAddress = static_cast<const char*>(object) + field.m_Offset;

		switch (field.m_Container)
		{
			case ContainerType::NONE: WriteJSONValue(w, fieldAddress, *field.m_Type); break;
			case ContainerType::ARRAY:
				BeginJSONArray(w);

				for (u32 i = 0; i < field.m_Count; ++i)
				{
					WriteJSONValue(w, fieldAddress + static_cast<size_t>(i) * field.m_ElementSize, *field.m_Type);
				}

				EndJSONArray(w);
				break;
			case ContainerType::VECTOR:
			{
				// m_Data needs a non-const vector; nothing is modified
				void* vector = const_cast<char*>(fieldAddress);

				const u64 count = field.m_VectorOperations->m_ElementCount(vector);
				const char* data = static_cast<const char*>(field.m_VectorOperations->m_Data(vector));
				BeginJSONArray(w);

				for (u64 i = 0; i < count; ++i)
				{
					WriteJSONValue(w, data + i * field.m_ElementSize, *field.m_Type);
				}

				EndJSONArray(w);
				break;
			}
		}
	}

	void WriteJSON(std::string& out, const void* object, const TypeInfo& type, const JSONOptions& options)
	{
		out.clear();
		reflect::JSONWriter writer{ .m_Output = &out, .m_Options = options };
		WriteJSONValue(writer, object, type);
	}

	// ---------------------------------------------------------------- reader

	static bool ReadJSONF64(reflect::JSONReader& reader, f64& value);
	static bool ReadJSONField(reflect::JSONReader& reader, void* object, const FieldInfo& field);

	static bool SkipJSONWhitespace(reflect::JSONReader& r)
	{
		const size_t textSize = r.m_Text.size();

		while (r.m_Position < textSize)
		{
			const bool isWhitespace = IsJSONWhitespace(r.m_Text[r.m_Position]);

			if (!isWhitespace)
			{
				break;
			}

			++r.m_Position;
		}

		return r.m_Position < textSize;
	}

	bool ExpectJSONCharacter(reflect::JSONReader& r, char c)
	{
		const bool hasCharacter = SkipJSONWhitespace(r);

		if (hasCharacter && r.m_Text[r.m_Position] == c)
		{
			++r.m_Position;

			return true;
		}

		switch (c)
		{
			case '{': return Fail(r, "expected '{'");
			case '[': return Fail(r, "expected '['");
			case ':': return Fail(r, "expected ':'");
			case ',': return Fail(r, "expected ','");
			default: return Fail(r, "unexpected character");
		}
	}

	bool PeekJSONCharacter(reflect::JSONReader& r, char c)
	{
		const bool hasCharacter = SkipJSONWhitespace(r);

		return hasCharacter && r.m_Text[r.m_Position] == c;
	}

	// Reads the four hex digits after "\u" (plus the low surrogate of a pair) and appends the code point as UTF-8.
	static bool ReadUnicodeEscape(reflect::JSONReader& r, std::string& value)
	{
		u32 codePoint = 0;

		if (!ReadFourHexDigits(r, codePoint))
		{
			return false;
		}

		if (codePoint >= 0xDC00 &&
			codePoint < 0xE000) // a low surrogate with no high one before it
		{
			return Fail(r, "lone surrogate in \\u escape");
		}
		if (codePoint >= 0xD800 && codePoint < 0xDC00)
		{
			u32 lowSurrogate = 0;

			if (r.m_Text.substr(r.m_Position, 2) != "\\u")
			{
				return Fail(r, "lone surrogate in \\u escape");
			}

			r.m_Position += 2;

			const bool hasDigits = ReadFourHexDigits(r, lowSurrogate);

			if (!hasDigits || lowSurrogate < 0xDC00 || lowSurrogate >= 0xE000)
			{
				return Fail(r, "bad surrogate pair");
			}

			codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (lowSurrogate - 0xDC00);
		}

		AppendUTF8(value, codePoint);

		return true;
	}

	// Appends the character an escape sequence stands for; `escapeCharacter` is the one after the backslash.
	static bool AppendEscape(reflect::JSONReader& r, char escapeCharacter, std::string& value)
	{
		switch (escapeCharacter)
		{
			case '"':
			case '\\':
			case '/': value.push_back(escapeCharacter); return true;
			case 'n': value.push_back('\n'); return true;
			case 'r': value.push_back('\r'); return true;
			case 't': value.push_back('\t'); return true;
			case 'b': value.push_back('\b'); return true;
			case 'f': value.push_back('\f'); return true;
			case 'u': return ReadUnicodeEscape(r, value);
			default: return Fail(r, "bad escape in string");
		}
	}

	static bool ReadJSONString(reflect::JSONReader& r, std::string& value)
	{
		const bool hasCharacter = SkipJSONWhitespace(r);

		if (!hasCharacter || r.m_Text[r.m_Position] != '"')
		{
			return Fail(r, "expected a string");
		}

		++r.m_Position;
		value.clear();
		const size_t textSize = r.m_Text.size();

		while (true)
		{
			// Copy the run up to the next quote, backslash or control character in one append.
			size_t runEnd = r.m_Position;

			while (runEnd < textSize)
			{
				const char current = r.m_Text[runEnd];
				const u8 currentByte = static_cast<u8>(current);
				const bool isPlain = current != '"' && current != '\\' && currentByte >= FIRST_UNESCAPED_CHARACTER;

				if (!isPlain)
				{
					break;
				}

				++runEnd;
			}

			value.append(r.m_Text.data() + r.m_Position, runEnd - r.m_Position);
			r.m_Position = runEnd;

			if (r.m_Position >= r.m_Text.size())
			{
				return Fail(r, "unterminated string");
			}

			if (r.m_Text[r.m_Position] == '"')
			{
				++r.m_Position;

				return true;
			}

			if (r.m_Text[r.m_Position] != '\\')
			{
				return Fail(r, "unescaped control character in string");
			}

			++r.m_Position; // backslash

			if (r.m_Position >= r.m_Text.size())
			{
				return Fail(r, "unterminated string");
			}

			const char escapeCharacter = r.m_Text[r.m_Position++];

			const bool isEscapeRead = AppendEscape(r, escapeCharacter, value);

			if (!isEscapeRead)
			{
				return false;
			}
		}
	}

	bool ReadJSONKey(reflect::JSONReader& r, std::string& key)
	{
		const bool hasKey = ReadJSONString(r, key);

		if (!hasKey)
		{
			return false;
		}

		const bool hasColon = ExpectJSONCharacter(r, ':');

		return hasColon;
	}

	static bool ReadJSONBool(reflect::JSONReader& r, bool& value)
	{
		SkipJSONWhitespace(r);

		if (ReadLiteral(r, "true"))
		{
			value = true;

			return true;
		}

		if (ReadLiteral(r, "false"))
		{
			value = false;

			return true;
		}

		return Fail(r, "expected true or false");
	}

	// A JSON integer that fits T (i64 or u64); `value` is unchanged on failure.
	template <typename T>
	static bool ReadJSONInteger(reflect::JSONReader& r, T& value)
	{
		SkipJSONWhitespace(r);
		const std::string_view span = FindNumberSpan(r);
		const char* spanEnd = span.data() + span.size();
		const auto result = std::from_chars(span.data(), spanEnd, value);
		const bool isEmpty = span.empty();
		const bool isParseFailed = result.ec != std::errc();

		if (isParseFailed || result.ptr != spanEnd || isEmpty)
		{
			const bool isOutOfRange = result.ec == std::errc::result_out_of_range;
			const char* const expected = std::is_signed_v<T> ? "expected an integer" : "expected an unsigned integer";

			return Fail(r, isOutOfRange ? "integer out of range" : expected);
		}

		r.m_Position += span.size();

		return true;
	}

	static bool ReadJSONF32(reflect::JSONReader& r, f32& value)
	{
		f64 number = 0;

		if (!ReadJSONF64(r, number))
		{
			return false;
		}

		if (!DoesNumberFitF32(number))
		{
			return Fail(r, "number out of range for f32");
		}

		value = static_cast<f32>(number);

		return true;
	}

	static bool ReadJSONF64(reflect::JSONReader& r, f64& value)
	{
		SkipJSONWhitespace(r);

		if (ReadLiteral(r, "null"))
		{
			value = std::nan("");

			return true;
		}

		f64 number = 0;

		if (!ParseNumber(r, number))
		{
			return false;
		}

		if (std::isinf(number))
		{
			return Fail(r, "number out of range for f64");
		}

		value = number;

		return true;
	}

	// Skips one member of an object (comma, key, value) or one element of an array (comma, value).
	static bool SkipJSONMember(reflect::JSONReader& r, char openingCharacter, bool isFirst)
	{
		if (!isFirst)
		{
			const bool hasComma = ExpectJSONCharacter(r, ',');

			if (!hasComma)
			{
				return false;
			}
		}

		if (openingCharacter == '{')
		{
			const bool hasKey = ReadJSONKey(r, r.m_KeyBuffer);

			if (!hasKey)
			{
				return false;
			}
		}

		return SkipJSONValue(r);
	}

	// Skips an object or an array that starts at the current position; `openingCharacter` is its '{' or '['.
	static bool SkipJSONContainer(reflect::JSONReader& r, char openingCharacter)
	{
		if (++r.m_Depth > JSON_MAX_NESTING_DEPTH)
		{
			return Fail(r, "nesting too deep");
		}

		const char closingCharacter = openingCharacter == '{' ? '}' : ']';
		++r.m_Position;
		bool isFirst = true;

		while (true)
		{
			if (PeekJSONCharacter(r, closingCharacter))
			{
				++r.m_Position;
				--r.m_Depth;

				return true;
			}

			const bool isMemberSkipped = SkipJSONMember(r, openingCharacter, isFirst);

			if (!isMemberSkipped)
			{
				return false;
			}

			isFirst = false;
		}
	}

	bool SkipJSONValue(reflect::JSONReader& r)
	{
		if (!SkipJSONWhitespace(r))
		{
			return Fail(r, "expected a value");
		}

		const char c = r.m_Text[r.m_Position];

		if (c == '"')
		{
			return ReadJSONString(r, r.m_KeyBuffer);
		}

		if (c == '{' || c == '[')
		{
			return SkipJSONContainer(r, c);
		}

		const bool isTrueLiteral = ReadLiteral(r, "true");

		if (isTrueLiteral)
		{
			return true;
		}

		const bool isFalseLiteral = ReadLiteral(r, "false");

		if (isFalseLiteral)
		{
			return true;
		}

		const bool isNullLiteral = ReadLiteral(r, "null");

		if (isNullLiteral)
		{
			return true;
		}

		f64 ignored = 0;

		return ParseNumber(r, ignored);
	}

	bool AdvanceToNextJSONMember(reflect::JSONReader& r, bool first)
	{
		if (!SkipJSONWhitespace(r))
		{
			return Fail(r, "unterminated object");
		}

		if (r.m_Text[r.m_Position] == '}')
		{
			++r.m_Position;

			return false;
		}

		if (!first)
		{
			return ExpectJSONCharacter(r, ',');
		}

		return true;
	}

	static bool ReadSignedInteger(reflect::JSONReader& r, void* value, const TypeInfo& type)
	{
		i64 number = 0;

		if (!ReadJSONInteger(r, number))
		{
			return false;
		}

		switch (type.m_Type)
		{
			case TypeCode::I8: return StoreInteger<i8>(r, value, number, INT8_MIN, INT8_MAX);
			case TypeCode::I16: return StoreInteger<i16>(r, value, number, INT16_MIN, INT16_MAX);
			case TypeCode::I32: return StoreInteger<i32>(r, value, number, INT32_MIN, INT32_MAX);
			default: return StoreInteger<i64>(r, value, number, INT64_MIN, INT64_MAX);
		}
	}

	static bool ReadUnsignedInteger(reflect::JSONReader& r, void* value, const TypeInfo& type)
	{
		u64 number = 0;

		if (!ReadJSONInteger(r, number))
		{
			return false;
		}

		switch (type.m_Type)
		{
			case TypeCode::U8: return StoreUnsignedInteger<u8>(r, value, number, UINT8_MAX);
			case TypeCode::U16: return StoreUnsignedInteger<u16>(r, value, number, UINT16_MAX);
			case TypeCode::U32: return StoreUnsignedInteger<u32>(r, value, number, UINT32_MAX);
			default: return StoreUnsignedInteger<u64>(r, value, number, UINT64_MAX);
		}
	}

	// An enum is a value name (a string) or its integer.
	static bool ReadEnumValue(reflect::JSONReader& r, void* value, const TypeInfo& type)
	{
		if (PeekJSONCharacter(r, '"'))
		{
			if (!ReadJSONString(r, r.m_KeyBuffer))
			{
				return false;
			}

			const EnumValue* named = FindEnumValue(type, r.m_KeyBuffer);

			if (!named)
			{
				return Fail(r, "unknown enum value name");
			}

			WriteEnum(value, type, named->m_Value);

			return true;
		}

		i64 number = 0;

		if (!ReadJSONInteger(r, number))
		{
			return false;
		}

		if (!DoesNumberFitEnum(type, number))
		{
			return Fail(r, "integer out of range");
		}

		WriteEnum(value, type, number);

		return true;
	}

	// A struct is an object; unknown and transient members are skipped.
	static bool ReadStructObject(reflect::JSONReader& r, void* value, const TypeInfo& type)
	{
		if (++r.m_Depth > JSON_MAX_NESTING_DEPTH)
		{
			return Fail(r, "nesting too deep");
		}

		bool isOk = ExpectJSONCharacter(r, '{');
		bool first = true;

		while (isOk)
		{
			const bool hasMember = AdvanceToNextJSONMember(r, first);

			if (!hasMember)
			{
				break;
			}

			first = false;

			if (!ReadJSONKey(r, r.m_KeyBuffer))
			{
				isOk = false;
				break;
			}

			const FieldInfo* field = FindField(type, r.m_KeyBuffer);
			isOk = (!field || (field->m_Flags & field_flags::TRANSIENT))
				? SkipJSONValue(r)
				: ReadJSONField(r, value, *field);
		}

		isOk = isOk && !r.m_Error;
		--r.m_Depth;

		return isOk;
	}

	static bool ReadJSONValue(reflect::JSONReader& r, void* value, const TypeInfo& type)
	{
		switch (type.m_Type)
		{
			case TypeCode::BOOL: return ReadJSONBool(r, *static_cast<bool*>(value));
			case TypeCode::I8:
			case TypeCode::I16:
			case TypeCode::I32:
			case TypeCode::I64: return ReadSignedInteger(r, value, type);
			case TypeCode::U8:
			case TypeCode::U16:
			case TypeCode::U32:
			case TypeCode::U64: return ReadUnsignedInteger(r, value, type);
			case TypeCode::F32: return ReadJSONF32(r, *static_cast<f32*>(value));
			case TypeCode::F64: return ReadJSONF64(r, *static_cast<f64*>(value));
			case TypeCode::STRING: return ReadJSONString(r, *static_cast<std::string*>(value));
			case TypeCode::ENUM: return ReadEnumValue(r, value, type);
			case TypeCode::STRUCT: return ReadStructObject(r, value, type);
			case TypeCode::NONE: return SkipJSONValue(r);
		}

		return Fail(r, "unknown type kind");
	}

	// Reads element `index` of an array field (after a comma when it is not the first); elements past the end of a fixed
	// array are skipped.
	static bool ReadJSONArrayElement(reflect::JSONReader& r, char* base, const FieldInfo& field, u64 index)
	{
		if (index > 0)
		{
			const bool hasComma = ExpectJSONCharacter(r, ',');

			if (!hasComma)
			{
				return false;
			}
		}

		if (field.m_Container == ContainerType::VECTOR)
		{
			if (index >= r.m_Options.m_MaximumElementCount)
			{
				return Fail(r, "an array has too many elements");
			}

			// geometric growth inside std::vector keeps this amortised
			field.m_VectorOperations->m_Resize(base, index + 1);
			char* data = static_cast<char*>(field.m_VectorOperations->m_Data(base));

			return ReadJSONValue(r, data + index * field.m_ElementSize, *field.m_Type);
		}

		if (index < field.m_Count)
		{
			return ReadJSONValue(r, base + index * field.m_ElementSize, *field.m_Type);
		}

		return SkipJSONValue(r); // extra elements of a fixed array are ignored
	}

	static bool ReadJSONField(reflect::JSONReader& r, void* object, const FieldInfo& field)
	{
		char* base = static_cast<char*>(object) + field.m_Offset;

		if (field.m_Container == ContainerType::NONE)
		{
			return ReadJSONValue(r, base, *field.m_Type);
		}

		if (!ExpectJSONCharacter(r, '['))
		{
			return false;
		}

		if (field.m_Container == ContainerType::VECTOR)
		{
			field.m_VectorOperations->m_Resize(base, 0);
		}

		u64 index = 0;

		while (true)
		{
			if (PeekJSONCharacter(r, ']'))
			{
				++r.m_Position;

				return true;
			}

			const bool isElementRead = ReadJSONArrayElement(r, base, field, index);

			if (!isElementRead)
			{
				return false;
			}

			++index;
		}
	}

	JSONResult ReadJSON(std::string_view text, void* object, const TypeInfo& type, const JSONOptions& options)
	{
		reflect::JSONReader reader;
		reader.m_Text = text;
		reader.m_Options = options;
		JSONResult result;

		// editors on Windows write a UTF-8 byte order mark; offsets still count from the start of the text
		if (text.starts_with(UTF8_BYTE_ORDER_MARK))
		{
			reader.m_Position = UTF8_BYTE_ORDER_MARK.size();
		}

		const bool hasValue = ReadJSONValue(reader, object, type);

		if (hasValue)
		{
			const bool hasTrailing = SkipJSONWhitespace(reader);

			if (hasTrailing)
			{
				Fail(reader, "trailing characters after the value");
			}
		}

		if (reader.m_Error)
		{
			result.m_IsOk = false;
			result.m_Message = reader.m_Error;
		}

		result.m_Offset = static_cast<u32>(reader.m_Position);

		return result;
	}
} // namespace reflect
