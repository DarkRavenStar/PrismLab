// Tools/Common/CppScan.h
// The byte-level scanning rules of C++ source that metagen's Lexer and codeformat's lexer share.
//
// The rules:
//   - Which bytes start and continue an identifier.
//   - Where a string / character literal, a raw string, a number or a block comment ends.
//
// Why:
//   - Only the rules about WHERE a lexical element ends live here.
//   - So a fix to one (a new literal prefix, a digit separator) reaches both.
//
// The two lexers keep their own token models:
//   - metagen skips comments and builds an array of structs.
//   - codeformat keeps every token in columns and can resume mid-file.
//
// Memory: header-only, no allocation.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace toolscommon
{
	// Longest delimiter of a raw string literal, R"delimiter( ... )delimiter" (the C++ limit).
	constexpr std::ptrdiff_t RAW_STRING_DELIMITER_MAX = 16;

	constexpr std::string_view UTF8_BYTE_ORDER_MARK = "\xEF\xBB\xBF";

	// Bytes of a byte order mark at the start of a source text (0 without one). The mark is no part of the code: taken as
	// identifier bytes it would merge with the first word and hide a leading `namespace` or `#`.
	inline std::size_t ByteOrderMarkLength(std::string_view text)
	{
		return text.starts_with(UTF8_BYTE_ORDER_MARK) ? UTF8_BYTE_ORDER_MARK.size() : 0;
	}

	namespace cppscan_detail
	{
		constexpr std::uint8_t CLASS_IDENTIFIER_START = 1;
		constexpr std::uint8_t CLASS_DIGIT = 2;

		struct CharacterClassTable
		{
			std::uint8_t m_Values[256] = {};

			constexpr CharacterClassTable()
			{
				for (int c = 0; c < 256; ++c)
				{
					// Bytes >= 0x80 are UTF-8 continuation or lead bytes: part of an identifier, like every real compiler accepts.
					const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
					const bool isDigit = c >= '0' && c <= '9';
					m_Values[c] = letter ? CLASS_IDENTIFIER_START : (isDigit ? CLASS_DIGIT : 0);
				}
			}
		};

		inline constexpr CharacterClassTable CHARACTER_CLASSES;
	} // namespace cppscan_detail

	inline bool IsIdentifierStart(unsigned char c)
	{
		return (cppscan_detail::CHARACTER_CLASSES.m_Values[c] & cppscan_detail::CLASS_IDENTIFIER_START) != 0;
	}

	inline bool IsDigit(unsigned char c)
	{
		return (cppscan_detail::CHARACTER_CLASSES.m_Values[c] & cppscan_detail::CLASS_DIGIT) != 0;
	}

	inline bool IsIdentifierCharacter(unsigned char c)
	{
		return cppscan_detail::CHARACTER_CLASSES.m_Values[c] != 0;
	}

	// Encoding prefixes that may precede a string or character literal: u8 u U L, each optionally followed by R (raw string).
	// A bare R is a raw-string prefix too. Any other identifier ending in R (VAR"x") is an identifier followed by a string.
	inline bool IsStringPrefix(const char* text, std::size_t length, bool& isRaw)
	{
		isRaw = length > 0 && text[length - 1] == 'R';
		const std::size_t encodingLength = isRaw ? length - 1 : length;

		if (encodingLength == 0)
		{
			return isRaw;
		}

		if (encodingLength == 1)
		{
			return text[0] == 'u' || text[0] == 'U' || text[0] == 'L';
		}

		return encodingLength == 2 && text[0] == 'u' && text[1] == '8';
	}

	// A scan result: where the element ends, and whether it was closed properly. An unterminated element ends where the scan
	// had to stop (before the newline of a quoted literal, at the end of the text for comments and raw strings), so a tolerant
	// caller (the formatter) can still emit a token and a strict one (metagen) can report an error.
	struct ScanResult
	{
		const char* m_End = nullptr;
		bool m_IsTerminated = false;
		// a raw string whose delimiter is too long or never reaches '(' (ScanRawString only)
		bool m_IsMalformed = false;
	};

	// `position` is at the opening quote of a "..." or '...' literal. Ends after the closing quote, or before an unescaped newline.
	inline ScanResult ScanQuoted(const char* position, const char* end)
	{
		const char quote = *position++;

		while (position < end && *position != quote && *position != '\n')
		{
			if (*position == '\\' && position + 1 < end && position[1] != '\n' && position[1] != '\r')
			{
				++position; // an escape: the next byte is part of the literal, a quote included
			}

			++position;
		}

		if (position < end && *position == quote)
		{
			return { position + 1, true };
		}

		return { position, false };
	}

	// `position` is at the opening quote of R"delimiter( ... )delimiter". A delimiter that is too long or has no '(' on its line
	// is malformed: the scan stops there, not terminated. A missing closing sequence runs to the end of the text, not terminated.
	inline ScanResult ScanRawString(const char* position, const char* end)
	{
		const char* delimiter = ++position;

		while (position < end && *position != '(' && *position != '\n' && position - delimiter < RAW_STRING_DELIMITER_MAX)
		{
			++position;
		}

		if (position >= end || *position != '(')
		{
			return { position, false, true };
		}

		const std::size_t delimiterLength = static_cast<std::size_t>(position - delimiter);
		++position;

		while (position < end)
		{
			// memchr to the next ')' : raw strings are long (embedded shaders), the closing sequence starts with it.
			const void* paren = std::memchr(position, ')', static_cast<std::size_t>(end - position));

			if (paren == nullptr)
			{
				break;
			}

			position = static_cast<const char*>(paren);

			const bool hasRoomForDelimiter = static_cast<std::size_t>(end - position) > delimiterLength + 1;

			if (!hasRoomForDelimiter)
			{
				++position;

				continue;
			}

			const bool isDelimiterMatch = std::memcmp(position + 1, delimiter, delimiterLength) == 0;

			if (isDelimiterMatch && position[1 + delimiterLength] == '"')
			{
				return { position + delimiterLength + 2, true };
			}

			++position;
		}

		return { end, false };
	}

	// `position` is just after the opening "/*". Ends after the closing "*/", or at the end of the text when there is none.
	inline ScanResult ScanBlockComment(const char* position, const char* end)
	{
		while (position < end)
		{
			const void* star = std::memchr(position, '*', static_cast<std::size_t>(end - position));

			if (star == nullptr)
			{
				break;
			}

			const char* at = static_cast<const char*>(star);

			if (at + 1 < end && at[1] == '/')
			{
				return { at + 2, true };
			}

			position = at + 1;
		}

		return { end, false };
	}

	// `position` is at the first byte of a number (a digit, or a '.' followed by a digit). Covers 0x1F, 1'000 (a digit separator
	// only before an identifier character), 1.5e+3f, 0x1p-2 and suffixes.
	inline const char* ScanNumber(const char* position, const char* end)
	{
		while (position < end)
		{
			const unsigned char c = static_cast<unsigned char>(*position);

			const bool isIdentifierByte = IsIdentifierCharacter(c);

			if (isIdentifierByte || c == '.')
			{
				// exponent signs: 1e+3, 0x1p-2
				if ((c == 'e' || c == 'E' || c == 'p' || c == 'P') &&
					position + 1 < end &&
					(position[1] == '+' || position[1] == '-'))
				{
					++position;
				}

				++position;

				continue;
			}

			const bool isSeparatorCandidate = c == '\'' && position + 1 < end;

			if (!isSeparatorCandidate)
			{
				break;
			}

			const bool isNextIdentifierByte = IsIdentifierCharacter(static_cast<unsigned char>(position[1]));

			if (!isNextIdentifierByte)
			{
				break;
			}

			position += 2;
		}

		return position;
	}

	// Number of '\n' bytes in [begin, end): the line counter of a lexer jumps over a skipped element with this.
	inline std::uint32_t CountNewlines(const char* begin, const char* end)
	{
		std::uint32_t count = 0;

		while (begin < end)
		{
			const void* newline = std::memchr(begin, '\n', static_cast<std::size_t>(end - begin));

			if (newline == nullptr)
			{
				break;
			}

			++count;
			begin = static_cast<const char*>(newline) + 1;
		}

		return count;
	}
} // namespace toolscommon
