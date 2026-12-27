// Tools/Metagen/Src/Lexer.h
// Tiny C++-ish tokenizer shared by the header and table parsers: no preprocessor, no keywords, only what the parsers
// need (identifiers, numbers, string and char literals, punctuation, whole preprocessor lines). Comments are skipped.

#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

namespace metagen
{
	enum class TokenType : uint8_t
	{
		IDENTIFIER,
		NUMBER,
		STRING, // "..." 'x' R"(...)" with the quotes and any prefix
		PUNCTUATION, // one character, or "::"
		PREPROCESSOR, // a whole directive line, continuations included
		COMMENT_TAG, // Tokenize(..., commentTags = true): a `//[[ ... ]]` line; m_Text is what stands between `//[[` and `]]`
		END_OF_TEXT,
	};

	struct Token
	{
		TokenType m_Type = TokenType::END_OF_TEXT;
		std::string_view m_Text;
		uint32_t m_Line = 0;
		uint32_t m_Column = 0;

		bool Is(char c) const
		{
			const bool isPunctuation = m_Type == TokenType::PUNCTUATION;
			const size_t length = m_Text.size();

			if (!isPunctuation || length != 1)
			{
				return false;
			}

			const char first = m_Text[0];

			return first == c;
		}

		// A word or multi-character punctuation ("::"); never matches inside string literals.
		bool Is(std::string_view word) const
		{
			return m_Type != TokenType::STRING && m_Type != TokenType::COMMENT_TAG && m_Text == word;
		}
	};

	struct LexResult
	{
		std::vector<Token> m_Tokens; // always ends with an END_OF_TEXT token
		// 0 = no error; else an unterminated comment or literal starts here
		uint32_t m_ErrorLine = 0;
		const char* m_ErrorMessage = nullptr;
	};

	// `hashIsPunctuation`: true for table files ('@' and '#' are plain punctuation there, no preprocessor lines).
	// `commentTags` (ParseHeader sets it when HasCommentTags finds one): a `//[[...]]` comment that is the first thing on its
	// line becomes a COMMENT_TAG token. A `//[[meta::` comment without a closing `]]` on its line is an error.
	LexResult Tokenize(std::string_view text, bool hashIsPunctuation, bool commentTags = false);

	// True when the text may hold a `//[[` comment tag: a memchr-driven search for '[' (rare in headers) that checks the
	// characters around it. The warm path of untagged headers ends here, like HasHeaderTags for META_ tags.
	bool HasCommentTags(std::string_view text);
} // namespace metagen
