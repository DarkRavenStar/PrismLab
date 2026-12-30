// Tools/Metagen/Src/Lexer.cpp
// Tokenizer for headers and .meta tables. Skips comments with memchr / memmem-style searches so long comment blocks
// cost little; everything else is a byte loop (headers are small: a 20 KB header tokenizes in tens of microseconds).
#include "Lexer.h"

#include <algorithm>
#include <cstring>

#include "CppScan.h"

namespace metagen
{
	namespace
	{
		using toolscommon::IsDigit;
		using toolscommon::IsIdentifierCharacter;
		using toolscommon::IsIdentifierStart;

		struct Cursor
		{
			const char* m_Begin;
			const char* m_Position;
			const char* m_End;
			const char* m_LineStart;
			uint32_t m_Line = 1;

			// Advances to `to`, counting newlines on the way (memchr per line, not per byte).
			void SkipTo(const char* to)
			{
				while (true)
				{
					const void* newline = std::memchr(m_Position, '\n', static_cast<size_t>(to - m_Position));

					if (!newline)
					{
						break;
					}

					m_Position = static_cast<const char*>(newline) + 1;
					m_LineStart = m_Position;
					++m_Line;
				}

				m_Position = to;
			}
		};

	} // namespace

	bool HasCommentTags(std::string_view text)
	{
		const char* begin = text.data();
		const char* end = begin + text.size();
		const char* from = begin;

		while (from < end)
		{
			const void* found = std::memchr(from, '[', static_cast<size_t>(end - from));

			if (!found)
			{
				return false;
			}

			const char* bracket = static_cast<const char*>(found);

			if (bracket - begin >= 2 && bracket[-1] == '/' && bracket[-2] == '/' && bracket + 1 < end && bracket[1] == '[')
			{
				return true;
			}

			from = bracket + 1;
		}

		return false;
	}

	namespace
	{
		// Length of the comment-tag opener "//[[" and the smallest valid tag "//[[]]".
		constexpr ptrdiff_t COMMENT_TAG_OPENER_LENGTH = 4;
		constexpr ptrdiff_t COMMENT_TAG_MIN_LENGTH = 6;
		// what stands behind the opener, after spaces, in a tag of ours
		constexpr std::string_view COMMENT_TAG_NAMESPACE = "meta::";

		// True for the horizontal whitespace bytes a line may end with before its newline.
		bool IsLineTrailingSpace(char c)
		{
			return c == '\r' || c == ' ' || c == '\t';
		}

		// The end of [position, lineEnd) without its trailing horizontal whitespace.
		const char* TrimTrailingSpace(const char* position, const char* lineEnd)
		{
			const char* last = lineEnd;

			while (true)
			{
				const bool isEmpty = last <= position;

				if (isEmpty)
				{
					break;
				}

				const char previous = last[-1];
				const bool isTrailingSpace = IsLineTrailingSpace(previous);

				if (!isTrailingSpace)
				{
					break;
				}

				--last;
			}

			return last;
		}

		// True for whitespace bytes that are skipped without producing a token (newline is handled separately).
		bool IsSkippedWhitespace(char c)
		{
			return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
		}

		// True when a quote at `position` opens a literal: the apostrophe of a digit separator (1'000) does not.
		bool OpensLiteral(const char* begin, const char* position)
		{
			const bool isSeparator = *position == '\'' && position > begin && IsIdentifierCharacter(position[-1]);

			return !isSeparator && (*position == '"' || *position == '\'');
		}

		// The newline (or the end of the text) that ends the directive at `begin`: one that no backslash continues and no
		// /* */ comment holds. nullptr when such a comment has no end.
		const char* FindDirectiveEnd(const char* begin, const char* end)
		{
			const char* position = begin;
			bool isInLineComment = false;

			while (position < end)
			{
				const char next = position + 1 < end ? position[1] : '\0';
				const bool isLiteral = !isInLineComment && OpensLiteral(begin, position);
				const bool isComment = !isInLineComment && *position == '/' && next == '*';
				isInLineComment = isInLineComment || (*position == '/' && next == '/');

				if (*position == '\n')
				{
					const char* last = TrimTrailingSpace(begin, position);

					if (last[-1] != '\\') // the '#' stands before it
					{
						return position;
					}

					++position;
				}
				else if (isComment)
				{
					const toolscommon::ScanResult comment = toolscommon::ScanBlockComment(position + 2, end);

					if (!comment.m_IsTerminated)
					{
						return nullptr;
					}

					position = comment.m_End;
				}
				else
				{
					position = isLiteral ? toolscommon::ScanQuoted(position, end).m_End : position + 1;
				}
			}

			return end;
		}

		// Walks the text once, appending tokens to the result; each token class has its own scanning method.
		struct TokenScanner
		{
			Cursor m_Cursor;
			LexResult m_Result;
			bool m_HashIsPunctuation;
			bool m_CommentTags;
			bool m_HasTokenOnLine = false;

			// Appends a token spanning [begin, end) at the current line.
			void PushToken(TokenType type, const char* begin, const char* end)
			{
				Token token;
				token.m_Type = type;
				token.m_Text = std::string_view(begin, static_cast<size_t>(end - begin));
				token.m_Line = m_Cursor.m_Line;
				token.m_Column = static_cast<uint32_t>(begin - m_Cursor.m_LineStart) + 1;
				m_Result.m_Tokens.push_back(token);
				m_HasTokenOnLine = true;
			}

			// Records the first lexing error at the current line; scanning stops afterwards.
			void Fail(const char* message)
			{
				m_Result.m_ErrorMessage = message;
				m_Result.m_ErrorLine = m_Cursor.m_Line;
			}

			// True when the byte after the current one exists and equals `next`.
			bool NextIs(char next) const
			{
				return m_Cursor.m_Position + 1 < m_Cursor.m_End && m_Cursor.m_Position[1] == next;
			}

			// The byte after the current one, or '\0' when there is none (no token starts with '\0').
			char NextCharacter() const
			{
				const bool hasNext = m_Cursor.m_Position + 1 < m_Cursor.m_End;

				if (!hasNext)
				{
					return '\0';
				}

				return m_Cursor.m_Position[1];
			}

			// Consumes the newline at the cursor and starts a fresh line.
			void ScanNewline()
			{
				++m_Cursor.m_Position;
				m_Cursor.m_LineStart = m_Cursor.m_Position;
				++m_Cursor.m_Line;
				m_HasTokenOnLine = false;
			}

			// Skips a // comment; a //[[ ... ]] comment tag on a line of its own becomes a COMMENT_TAG token.
			void ScanLineComment()
			{
				const char* position = m_Cursor.m_Position;
				const void* newline = std::memchr(position, '\n', static_cast<size_t>(m_Cursor.m_End - position));

				const char* lineEnd = newline ? static_cast<const char*>(newline) : m_Cursor.m_End;
				const bool isCommentTagStart = m_CommentTags &&
					!m_HasTokenOnLine &&
					lineEnd - position >= COMMENT_TAG_OPENER_LENGTH &&
					position[2] == '[' &&
					position[3] == '[';

				m_Cursor.m_Position = lineEnd;

				if (isCommentTagStart)
				{
					PushCommentTag(position, lineEnd);
				}
			}

			// True for a //[[ comment that starts with `meta::`, closed or not; other tools and commented-out attributes such as
			// //[[nodiscard]] int Count(); may use the same opener.
			static bool IsTagOfOurs(const char* position, const char* lineEnd)
			{
				const char* first = position + COMMENT_TAG_OPENER_LENGTH;
				const std::string_view text(first, static_cast<size_t>(lineEnd - first));
				const size_t nameStart = std::min(text.find_first_not_of(" \t"), text.size());

				return text.substr(nameStart).starts_with(COMMENT_TAG_NAMESPACE);
			}

			// Emits the COMMENT_TAG token for a //[[ ... ]] line. Without the closing ]] a tag of ours is an error, and any other
			// comment is a plain one.
			void PushCommentTag(const char* position, const char* lineEnd)
			{
				const char* last = TrimTrailingSpace(position, lineEnd);

				if (last - position < COMMENT_TAG_MIN_LENGTH || last[-1] != ']' || last[-2] != ']')
				{
					if (!IsTagOfOurs(position, lineEnd))
					{
						return;
					}

					Fail("comment tag without a closing ]] on its line");
					m_Cursor.m_Position = position;

					return;
				}

				PushToken(TokenType::COMMENT_TAG, position + COMMENT_TAG_OPENER_LENGTH, last - 2);
				// PushToken set the flag, but a tag is a comment and does not count as a token on its line
				m_HasTokenOnLine = false;
			}

			// Skips a /* */ comment, counting the newlines inside it.
			void ScanBlockComment()
			{
				const toolscommon::ScanResult comment = toolscommon::ScanBlockComment(m_Cursor.m_Position + 2, m_Cursor.m_End);

				if (!comment.m_IsTerminated)
				{
					Fail("unterminated /* comment");

					return;
				}

				m_Cursor.SkipTo(comment.m_End);
			}

			// Emits one PREPROCESSOR token for a directive: to the end of the line, following backslash continuations and
			// /* */ comments that end on a later line.
			void ScanDirective()
			{
				const char* begin = m_Cursor.m_Position;
				const char* end = FindDirectiveEnd(begin, m_Cursor.m_End);

				if (end == nullptr)
				{
					Fail("unterminated /* comment");

					return;
				}

				PushToken(TokenType::PREPROCESSOR, begin, TrimTrailingSpace(begin, end));
				m_Cursor.SkipTo(end);
			}

			// Scans an identifier, or a string/char literal whose identifier-like prefix (R, u8, L, ...) it starts.
			void ScanIdentifier()
			{
				const char* begin = m_Cursor.m_Position;
				const char* position = begin + 1;

				while (true)
				{
					const bool isAtEnd = position >= m_Cursor.m_End;

					if (isAtEnd)
					{
						break;
					}

					const char character = *position;
					const bool isIdentifierCharacter = IsIdentifierCharacter(character);

					if (!isIdentifierCharacter)
					{
						break;
					}

					++position;
				}

				const bool isQuoteNext = position < m_Cursor.m_End && (*position == '"' || *position == '\'');

				if (isQuoteNext)
				{
					const bool isLiteral = ScanPrefixedLiteral(begin, position);

					if (isLiteral)
					{
						return;
					}
				}

				PushToken(TokenType::IDENTIFIER, begin, position);
				m_Cursor.m_Position = position;
			}

			// Scans a literal whose prefix is [begin, quote); returns false when the prefix is not a literal prefix.
			bool ScanPrefixedLiteral(const char* begin, const char* quote)
			{
				// Only the five raw-string prefixes of C++ open a raw string; any other identifier that ends in R
				// (VAR"x") is an identifier followed by an ordinary string.
				bool isRawPrefix = false;
				const bool isPrefix = toolscommon::IsStringPrefix(begin, static_cast<size_t>(quote - begin), isRawPrefix);

				if (!isPrefix)
				{
					return false;
				}

				if (!isRawPrefix)
				{
					ScanQuotedLiteral(begin, quote);

					return true;
				}

				if (*quote != '"')
				{
					return false;
				}

				const toolscommon::ScanResult rawString = toolscommon::ScanRawString(quote, m_Cursor.m_End);

				if (!rawString.m_IsTerminated)
				{
					Fail(rawString.m_IsMalformed
						? "malformed raw string literal"
						: "unterminated raw string literal");

					return true;
				}

				PushToken(TokenType::STRING, begin, rawString.m_End);
				m_Cursor.SkipTo(rawString.m_End);

				return true;
			}

			// Scans a quoted literal starting at `quote` and emits a STRING token that begins at `begin`.
			void ScanQuotedLiteral(const char* begin, const char* quote)
			{
				const toolscommon::ScanResult literal = toolscommon::ScanQuoted(quote, m_Cursor.m_End);

				if (!literal.m_IsTerminated)
				{
					Fail("unterminated literal");

					return;
				}

				PushToken(TokenType::STRING, begin, literal.m_End);
				m_Cursor.m_Position = literal.m_End;
			}

			// Scans a numeric literal.
			void ScanNumber()
			{
				const char* begin = m_Cursor.m_Position;
				const char* end = toolscommon::ScanNumber(begin, m_Cursor.m_End);
				PushToken(TokenType::NUMBER, begin, end);
				m_Cursor.m_Position = end;
			}

			// Emits `::` as one punctuation token, any other byte as a one-byte token.
			void ScanPunctuation()
			{
				const char* begin = m_Cursor.m_Position;
				const ptrdiff_t length = (*begin == ':' && NextIs(':')) ? 2 : 1;
				PushToken(TokenType::PUNCTUATION, begin, begin + length);
				m_Cursor.m_Position += length;
			}

			// Scans one token, comment, directive or whitespace run starting at the cursor.
			void ScanNext()
			{
				const char c = *m_Cursor.m_Position;
				const char nextCharacter = NextCharacter();
				const bool isLineCommentStart = c == '/' && nextCharacter == '/';
				const bool isBlockCommentStart = c == '/' && nextCharacter == '*';
				const bool isDigitStart = IsDigit(c);
				const bool isDigitNext = IsDigit(nextCharacter);
				const bool isNumberStart = isDigitStart || (c == '.' && isDigitNext);

				if (c == '\n')
				{
					ScanNewline();
				}
				else if (IsSkippedWhitespace(c))
				{
					++m_Cursor.m_Position;
				}
				else if (isLineCommentStart)
				{
					ScanLineComment();
				}
				else if (isBlockCommentStart)
				{
					ScanBlockComment();
				}
				else if (c == '#' && !m_HashIsPunctuation && !m_HasTokenOnLine)
				{
					ScanDirective();
				}
				else if (IsIdentifierStart(c))
				{
					ScanIdentifier();
				}
				else if (isNumberStart)
				{
					ScanNumber();
				}
				else if (c == '"' || c == '\'')
				{
					ScanQuotedLiteral(m_Cursor.m_Position, m_Cursor.m_Position);
				}
				else
				{
					ScanPunctuation();
				}
			}
		};
	} // namespace

	LexResult Tokenize(std::string_view text, bool hashIsPunctuation, bool commentTags)
	{
		text.remove_prefix(toolscommon::ByteOrderMarkLength(text));
		TokenScanner scanner
		{
			.m_Cursor = Cursor
			{
				.m_Begin = text.data(),
				.m_Position = text.data(),
				.m_End = text.data() + text.size(),
				.m_LineStart = text.data(),
			},
			.m_Result = LexResult{},
			.m_HashIsPunctuation = hashIsPunctuation,
			.m_CommentTags = commentTags,
		};

		scanner.m_Result.m_Tokens.reserve(text.size() / 6 + 8);
		Cursor& cursor = scanner.m_Cursor;

		while (cursor.m_Position < cursor.m_End && !scanner.m_Result.m_ErrorMessage)
		{
			scanner.ScanNext();
		}

		Token end;
		end.m_Type = TokenType::END_OF_TEXT;
		end.m_Line = cursor.m_Line;
		end.m_Text = std::string_view(cursor.m_End, 0);
		scanner.m_Result.m_Tokens.push_back(end);

		return std::move(scanner.m_Result);
	}
} // namespace metagen
