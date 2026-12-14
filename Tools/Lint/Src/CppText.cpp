// Tools/Lint/Src/CppText.cpp
// Blanking of comments, literals and directives, and the SIMD-gathered offset arrays of SourceFile (see CppText.h).

#include "CppText.h"

#include <algorithm>
#include <cstring>

#include "CppScan.h"
#include "SimdScan.h"

namespace prismlint
{
	namespace
	{
		constexpr std::string_view RAW_STRING_PREFIXES[] = { "R", "u8R", "uR", "UR", "LR" };
		// Bytes where something to blank can start: a comment, a string or a character literal.
		constexpr simdscan::ByteSet LITERAL_STARTS("/\"'");
		constexpr simdscan::ByteSet STRUCTURE_BYTES("{}();");
		constexpr simdscan::ByteSet BRACE_BYTES("{}");
		constexpr simdscan::ByteSet NEWLINE_BYTES("\n");

		// Python str.isalnum for one byte.
		bool IsAlphanumeric(unsigned char c)
		{
			return IsWord(c) && c != '_';
		}

		// Spaces over [start, stop), line breaks kept: one fill per line of the range, not one test per byte.
		void Blank(std::string& out, std::size_t start, std::size_t stop)
		{
			stop = std::min(stop, out.size());
			char* const data = out.data();

			while (start < stop)
			{
				const void* const newline = std::memchr(data + start, '\n', stop - start);
				const std::size_t lineEnd = newline == nullptr
					? stop
					: static_cast<std::size_t>(static_cast<const char*>(newline) - data);

				std::memset(data + start, ' ', lineEnd - start);
				start = lineEnd + 1;
			}
		}

		// Offset just past the closing quote of the literal opened at `start`, or at the newline that ends an unclosed one.
		// A backslash skips the next byte, a newline included (port of quoted_end).
		std::size_t QuotedEnd(std::string_view text, std::size_t start, char quote)
		{
			std::size_t j = start + 1;

			while (j < text.size() && text[j] != quote && text[j] != '\n')
			{
				j += text[j] == '\\' ? 2 : 1;
			}

			if (j < text.size() && text[j] == quote)
			{
				return std::min(j + 1, text.size());
			}

			return std::min(j, text.size());
		}

		// The end of a raw string whose opening quote is at `quote`, or npos when the text before the quote is no raw-string
		// prefix or the delimiter is invalid (then it is an ordinary string).
		std::size_t RawStringEnd(std::string_view text, std::size_t quote)
		{
			std::size_t start = quote;

			while (start > 0 && IsWord(static_cast<unsigned char>(text[start - 1])))
			{
				--start;
			}

			const std::string_view prefix = text.substr(start, quote - start);

			if (std::find(std::begin(RAW_STRING_PREFIXES), std::end(RAW_STRING_PREFIXES), prefix) ==
				std::end(RAW_STRING_PREFIXES))
			{
				return std::string_view::npos;
			}

			const std::size_t open = text.find('(', quote);

			if (open == std::string_view::npos)
			{
				return std::string_view::npos;
			}

			const std::string_view delimiter = text.substr(quote + 1, open - quote - 1);
			const bool isValid = delimiter.size() <=
					static_cast<std::size_t>(toolscommon::RAW_STRING_DELIMITER_MAX) &&
				delimiter.find_first_of(" \n\"") == std::string_view::npos;

			if (!isValid)
			{
				return std::string_view::npos;
			}

			const std::string closing = ")" + std::string(delimiter) + "\"";
			const std::size_t close = text.find(closing, open);

			return close == std::string_view::npos ? text.size() : close + delimiter.size() + 2;
		}

		// Blanks the element starting at `i` (a comment, a string or a character literal) and returns where scanning goes on.
		std::size_t BlankElementAt(std::string_view text, std::string& out, std::size_t i)
		{
			const char c = text[i];
			const char next = i + 1 < text.size() ? text[i + 1] : '\0';
			std::size_t end = i + 1;

			if (c == '/' && next == '/')
			{
				end = std::min(text.find('\n', i), text.size());
			}
			else if (c == '/' && next == '*')
			{
				const std::size_t close = text.find("*/", i + 2);
				end = close == std::string_view::npos ? text.size() : close + 2;
			}
			else if (c == '/')
			{
				return i + 1;
			}
			else if (c == '"')
			{
				const std::size_t raw = RawStringEnd(text, i);
				end = raw != std::string_view::npos ? raw : QuotedEnd(text, i, '"');
			}
			else if (i > 0 && IsAlphanumeric(static_cast<unsigned char>(text[i - 1])) &&
					 IsAlphanumeric(static_cast<unsigned char>(next)))
			{
				return i + 1; // a digit separator: 1'000
			}
			else
			{
				end = QuotedEnd(text, i, '\'');
			}

			Blank(out, i, end);

			return end;
		}

		// The end of the directive whose line starts at `lineStart` (its continuation lines included), or npos when the line
		// is no directive: [ \t]* then '#'; a line whose last byte is a backslash continues.
		std::size_t DirectiveEnd(std::string_view code, std::size_t lineStart)
		{
			std::size_t i = lineStart;

			while (i < code.size() && (code[i] == ' ' || code[i] == '\t'))
			{
				++i;
			}

			if (i >= code.size() || code[i] != '#')
			{
				return std::string_view::npos;
			}

			std::size_t end = code.find('\n', i);

			while (end != std::string_view::npos && end > i && code[end - 1] == '\\')
			{
				i = end + 1;
				end = code.find('\n', i);
			}

			return end == std::string_view::npos ? code.size() : end;
		}
	} // namespace

	std::uint32_t SourceFile::LineOf(std::size_t offset) const
	{
		return static_cast<std::uint32_t>(FirstAtOrAfter(m_Newlines, offset) + 1);
	}

	std::size_t FirstAtOrAfter(const std::vector<std::uint32_t>& offsets, std::size_t offset)
	{
		return static_cast<std::size_t>
		(
			std::lower_bound(offsets.begin(), offsets.end(), offset) - offsets.begin()
		);
	}

	std::string NormalizeSource(std::string_view bytes)
	{
		std::string out;
		out.reserve(bytes.size());
		std::size_t i = 0;

		if (bytes.starts_with(toolscommon::UTF8_BYTE_ORDER_MARK))
		{
			out += BYTE_ORDER_MARK_STAND_IN;
			i = toolscommon::UTF8_BYTE_ORDER_MARK.size();
		}

		while (i < bytes.size())
		{
			const std::size_t carriage = bytes.find('\r', i);
			const std::size_t stop = carriage == std::string_view::npos ? bytes.size() : carriage;
			out.append(bytes.substr(i, stop - i));

			if (carriage == std::string_view::npos)
			{
				break;
			}

			out += '\n';
			i = carriage + (carriage + 1 < bytes.size() && bytes[carriage + 1] == '\n' ? 2 : 1);
		}

		return out;
	}

	std::string BlankCommentsAndLiterals(std::string_view text)
	{
		std::string out(text);
		std::size_t i = simdscan::FindFirstOf(text, 0, LITERAL_STARTS);

		while (i < text.size())
		{
			i = BlankElementAt(text, out, i);
			i = simdscan::FindFirstOf(text, i, LITERAL_STARTS);
		}

		return out;
	}

	std::string StripPreprocessor(std::string_view code)
	{
		std::string out(code);
		std::size_t lineStart = 0;

		while (lineStart < code.size())
		{
			const std::size_t end = DirectiveEnd(code, lineStart);
			const std::size_t lineEnd =
				end != std::string_view::npos ? end : code.find('\n', lineStart);

			if (end != std::string_view::npos)
			{
				Blank(out, lineStart, end);
			}

			if (lineEnd == std::string_view::npos || lineEnd >= code.size())
			{
				break;
			}

			lineStart = lineEnd + 1;
		}

		return out;
	}

	void PrepareSource(SourceFile& file, bool needsStructure)
	{
		file.m_Code = BlankCommentsAndLiterals(file.m_Text);
		file.m_Newlines.clear();
		simdscan::CollectPositions(file.m_Text, NEWLINE_BYTES, file.m_Newlines);

		if (!needsStructure)
		{
			return;
		}

		file.m_Stripped = StripPreprocessor(file.m_Code);
		file.m_Structure.clear();
		file.m_Braces.clear();
		simdscan::CollectPositions(file.m_Stripped, STRUCTURE_BYTES, file.m_Structure);
		simdscan::CollectPositions(file.m_Stripped, BRACE_BYTES, file.m_Braces);
	}

	std::size_t MatchingBrace(const SourceFile& file, std::size_t open, std::size_t stop)
	{
		int depth = 0;

		for (std::size_t k = FirstAtOrAfter(file.m_Braces, open); k < file.m_Braces.size(); ++k)
		{
			const std::size_t at = file.m_Braces[k];

			if (at >= stop)
			{
				break;
			}

			depth += file.m_Stripped[at] == '{' ? 1 : -1;

			if (depth == 0)
			{
				return at;
			}
		}

		return stop - 1;
	}
} // namespace prismlint
