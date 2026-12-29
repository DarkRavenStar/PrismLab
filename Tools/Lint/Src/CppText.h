// Tools/Lint/Src/CppText.h
// One C++ source file as the lint rules read it, structure-of-arrays style.
//
// What it holds:
//   - The text.
//   - The text with comments and literals blanked.
//   - The same with preprocessor directives blanked.
//   - Sorted offset arrays of its newlines and of its structural bytes ({ } ( ) ;), gathered once with SIMDScan.
//
// Blanking:
//   - It keeps every byte offset and newline, so offsets and line numbers agree between the three texts.
//
// Character classes:
//   - They are Python's str.isspace and \w for ASCII, with any byte >= 0x80 taken as a word character.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ToolTypes.h"

namespace prismlint
{
	// Python whitespace (str.isspace, \s) for ASCII: space, \t \n \v \f \r and the separators 0x1C-0x1F.
	inline bool IsSpace(u8 c)
	{
		return c == ' ' || (c >= '\t' && c <= '\r') || (c >= 0x1C && c <= 0x1F);
	}

	// Python \w: letters, digits, underscore; any byte of a multi-byte UTF-8 character counts as a letter.
	inline bool IsWord(u8 c)
	{
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c >= 0x80;
	}

	// [A-Za-z_]: the first character of an identifier.
	inline bool IsIdentifierStart(u8 c)
	{
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
	}

	// Byte that stands in for a UTF-8 byte order mark: it is neither a word character nor whitespace.
	constexpr char BYTE_ORDER_MARK_STAND_IN = '\x7F';

	struct SourceFile
	{
		// the file as NormalizeSource gives it: LF line ends, a byte order mark as one character
		std::string m_Text;
		std::string m_Code; // m_Text with comments, string and character literals blanked to spaces
		// m_Code with preprocessor directives (and their continuation lines) blanked
		std::string m_Stripped;
		std::vector<u32> m_Newlines; // offsets of every '\n'
		std::vector<u32> m_Structure; // offsets of every { } ( ) ; of m_Stripped
		std::vector<u32> m_Braces; // offsets of every { } of m_Stripped

		// 1-based line of a byte offset.
		u32 LineOf(std::size_t offset) const;
	};

	// The bytes of a file with CR LF and lone CR turned into LF and a leading byte order mark into BYTE_ORDER_MARK_STAND_IN.
	std::string NormalizeSource(std::string_view bytes);

	// text with comments, string literals (raw ones too) and character literals blanked to spaces, newlines kept. A ' between
	// two alphanumerics (1'000) is a digit separator.
	std::string BlankCommentsAndLiterals(std::string_view text);

	// code with every preprocessor directive (continuation lines included) blanked.
	std::string StripPreprocessor(std::string_view code);

	// Fills m_Code and m_Newlines from m_Text, and when `needsStructure` also m_Stripped, m_Structure and m_Braces.
	void PrepareSource(SourceFile& file, bool needsStructure);

	// Fills m_Structure and m_Braces from m_Stripped.
	void CollectStructure(SourceFile& file);

	// A copy of m_Stripped in which, between the lines after offset `from` and `to`, the code of every #elif and #else branch
	// is blanked (line breaks kept), so the text holds the first branch of each conditional, nested ones included. Empty when
	// the range has no such code, meaning m_Stripped itself stands. A branch still open at `to` is blanked on to its #endif.
	std::string KeepFirstConditionalBranches(const SourceFile& file, std::size_t from, std::size_t to);

	// Offset of the brace closing the '{' at `open`, counting only braces before `stop`; stop - 1 when it never closes.
	std::size_t MatchingBrace(const SourceFile& file, std::size_t open, std::size_t stop);

	// Index of the first entry of a sorted offset array that is >= offset.
	std::size_t FirstAtOrAfter(const std::vector<u32>& offsets, std::size_t offset);
} // namespace prismlint
