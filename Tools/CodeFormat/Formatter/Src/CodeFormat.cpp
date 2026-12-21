// CodeFormat.cpp - lexer, annotate pass, emit pass and the pass table. The passes themselves are in Passes.cpp.
#include "CodeFormat.h"

#include <algorithm>
#include <cstring>

#include "CppScan.h"

namespace codeformat
{
	void StructureTable::Clear()
	{
		m_PartnerTokens.clear();
		m_BraceTypes.clear();
	}

	void EditTable::Add(u32 at, u32 removeBytes, u32 atLine, std::string_view text)
	{
		offset.push_back(at);
		m_RemoveLengths.push_back(removeBytes);
		line.push_back(atLine);
		m_TextOffsets.push_back(static_cast<u32>(m_TextPool.size()));
		m_TextLengths.push_back(static_cast<u32>(text.size()));
		m_TextPool.append(text);
	}

	void EditTable::Clear()
	{
		offset.clear();
		m_RemoveLengths.clear();
		line.clear();
		m_TextOffsets.clear();
		m_TextLengths.clear();
		m_TextPool.clear();
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Lexer
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		constexpr u32 AVERAGE_BYTES_PER_TOKEN = 3;

		// The byte-level rules (identifier bytes, where a literal / raw string / comment / number ends) are shared with metagen's lexer.
		using toolscommon::CountNewlines;
		using toolscommon::IsDigit;
		using toolscommon::IsIdentifierCharacter;
		using toolscommon::IsIdentifierStart;
		using toolscommon::IsStringPrefix;

		struct Lexer
		{
			const char* m_Begin;
			const char* m_End;
			const char* m_Position;
			u32 line;
			TokenTable& m_Tokens;
			bool m_IsAtLineStart = true;

			void PushToken(TokenType kind, const char* start, u32 startLine)
			{
				if (m_Tokens.m_Count == m_Tokens.m_Types.m_Capacity)
				{
					m_Tokens.Reserve(m_Tokens.m_Types.m_Capacity * 2);
				}

				const u32 i = m_Tokens.m_Count++;
				m_Tokens.m_Types[i] = kind;
				m_Tokens.m_Offsets[i] = static_cast<u32>(start - m_Begin);
				m_Tokens.m_Lengths[i] = static_cast<u32>(m_Position - start);
				m_Tokens.m_Lines[i] = startLine;
				m_Tokens.m_EndLines[i] = line;
			}

			// Skips line splices (`\` + newline, or `\` + CRLF) at m_Position and counts their lines.
			void SkipSplices()
			{
				while (m_Position < m_End && *m_Position == '\\')
				{
					const char* next = m_Position + 1;
					next += next < m_End && *next == '\r' ? 1 : 0;

					if (next >= m_End || *next != '\n')
					{
						return;
					}

					m_Position = next + 1;
					++line;
				}
			}

			// Skips a quoted literal starting at the opening quote; stops after the closing quote or before a newline. Line splices
			// are removed first, as in C++ (translation phase 2), so a literal continued with `\` goes on to the next line (toolscommon::ScanQuoted
			// stops there, which made the rest of the file look like a comment after `"a \` + `/* b"`).
			// The shared scanner keeps its behaviour for metagen.
			void SkipQuoted()
			{
				const char quote = *m_Position++;

				for (;;)
				{
					SkipSplices();

					if (m_Position >= m_End || *m_Position == '\n')
					{
						return; // unterminated: ends before the newline
					}

					const char c = *m_Position++;

					if (c == quote)
					{
						return;
					}

					if (c == '\\')
					{
						// `"a\\` + newline: the splice comes before the escaped character
						SkipSplices();

						m_Position += m_Position < m_End && *m_Position != '\n' ? 1 : 0;
					}
				}
			}

			// m_Position is at the opening quote of R"delim( ... )delim".
			void SkipRawString()
			{
				const char* start = m_Position;
				m_Position = toolscommon::ScanRawString(m_Position, m_End).m_End;
				line += CountNewlines(start, m_Position);
			}

			void SkipBlockComment()
			{
				const char* start = m_Position;
				m_Position = toolscommon::ScanBlockComment(m_Position + 2, m_End).m_End;
				line += CountNewlines(start, m_Position);
			}

			void SkipDirective()
			{
				while (m_Position < m_End && *m_Position != '\n')
				{
					if (*m_Position == '\\' && m_Position + 1 < m_End &&
						(m_Position[1] == '\n' ||
							(m_Position[1] == '\r' && m_Position + 2 < m_End && m_Position[2] == '\n')))
					{
						m_Position += m_Position[1] == '\n' ? 2 : 3;
						++line;
					}
					else if (*m_Position == '/' && m_Position + 1 < m_End && m_Position[1] == '/')
					{
						while (m_Position < m_End && *m_Position != '\n')
						{
							++m_Position;
						}
					}
					else if (*m_Position == '/' && m_Position + 1 < m_End && m_Position[1] == '*')
					{
						SkipBlockComment();
					}
					else if (*m_Position == '"')
					{
						SkipQuoted();
					}
					else
					{
						++m_Position;
					}
				}
			}

			void SkipNumber()
			{
				m_Position = toolscommon::ScanNumber(m_Position, m_End);
			}

			// Does a number start at m_Position, whose byte is `c`: a digit, or a `.` followed by a digit?
			bool StartsNumber(unsigned char c) const
			{
				if (IsDigit(c))
				{
					return true;
				}

				if (c != '.' || m_Position + 1 >= m_End)
				{
					return false;
				}

				return IsDigit(static_cast<unsigned char>(m_Position[1]));
			}

			TokenType LexWord(const char* start)
			{
				while (m_Position < m_End)
				{
					const bool isWordCharacter = IsIdentifierCharacter(static_cast<unsigned char>(*m_Position));

					if (!isWordCharacter)
					{
						break;
					}

					++m_Position;
				}

				bool raw = false;
				const std::size_t n = static_cast<std::size_t>(m_Position - start);
				const char nextCharacter = m_Position < m_End ? *m_Position : '\0';

				if (nextCharacter == '"')
				{
					const bool isStringPrefix = IsStringPrefix(start, n, raw);

					if (isStringPrefix)
					{
						if (raw)
						{
							SkipRawString();
						}
						else
						{
							SkipQuoted();
						}

						return TokenType::STRING;
					}
				}

				if (nextCharacter == '\'')
				{
					const bool isCharacterPrefix = IsStringPrefix(start, n, raw);

					if (isCharacterPrefix && !raw)
					{
						SkipQuoted();

						return TokenType::CHARACTER;
					}
				}

				return TokenType::IDENTIFIER;
			}

			// Lexes the next token and returns true, or returns false at the end of the text.
			bool LexNextToken()
			{
				if (m_Position == m_Begin)
				{
					// Skipped, not lexed: the first line still starts here, so a `#` after the mark opens a directive.
					m_Position += toolscommon::ByteOrderMarkLength({ m_Begin, static_cast<std::size_t>(m_End - m_Begin) });
				}

				while (m_Position < m_End)
				{
					const unsigned char c = static_cast<unsigned char>(*m_Position);

					if (c == '\n')
					{
						++line;
						++m_Position;
						m_IsAtLineStart = true;
						continue;
					}

					if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v')
					{
						++m_Position;
						continue;
					}

					const char* start = m_Position;
					const u32 startLine = line;
					TokenType kind = TokenType::PUNCTUATION;

					if (c == '#' && m_IsAtLineStart)
					{
						SkipDirective();
						kind = TokenType::PREPROCESSOR;
					}
					else if (c == '/' && m_Position + 1 < m_End && m_Position[1] == '/')
					{
						while (m_Position < m_End && *m_Position != '\n')
						{
							++m_Position;
						}

						kind = TokenType::LINE_COMMENT;
					}
					else if (c == '/' && m_Position + 1 < m_End && m_Position[1] == '*')
					{
						SkipBlockComment();
						kind = TokenType::BLOCK_COMMENT;
					}
					else if (IsIdentifierStart(c))
					{
						kind = LexWord(start);
					}
					else if (c == '"')
					{
						SkipQuoted();
						kind = TokenType::STRING;
					}
					else if (c == '\'')
					{
						SkipQuoted();
						kind = TokenType::CHARACTER;
					}
					else if (StartsNumber(c))
					{
						SkipNumber();
						kind = TokenType::NUMBER;
					}
					else
					{
						++m_Position;
					}

					PushToken(kind, start, startLine);
					m_IsAtLineStart = false;

					return true;
				}

				return false;
			}

			void LexAll()
			{
				while (LexNextToken())
				{
				}
			}
		};
	} // namespace

	bool TokenizeFrom(
		std::string_view text,
		u32 startOffset,
		u32 startLine,
		bool atLineStart,
		TokenTable& out,
		bool (*stop)(void* context, const TokenTable& tokens, u32 index),
		void* context
	)
	{
		const char* begin = text.data();
		Lexer lexer{ begin, begin + text.size(), begin + startOffset, startLine, out, atLineStart };

		while (lexer.LexNextToken())
		{
			if (stop == nullptr)
			{
				continue;
			}

			if (stop(context, out, out.m_Count - 1))
			{
				return true;
			}
		}

		return false;
	}

	void Tokenize(std::string_view text, TokenTable& out)
	{
		out.Clear();
		out.Reserve(text.size() / AVERAGE_BYTES_PER_TOKEN + 16);
		Lexer lexer{ text.data(), text.data() + text.size(), text.data(), 1, out };
		lexer.LexAll();
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Annotate: bracket matching and brace classification in one forward walk.
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		// Statement state packed into a frame word: kind(8) | flags(8) | parenDepth(16).
		constexpr u32 BRACE_TYPE_MASK = 0xFF;
		constexpr u32 FLAG_TYPE_KEYWORD = 1u << 8; // struct/class/union/enum/namespace/extern seen in this statement
		constexpr u32 FLAG_ENUM_KEYWORD = 1u << 9;
		constexpr u32 FLAG_PAREN_CLOSED = 1u << 10; // a ( ... ) at depth 0 closed in this statement (function-like)
		constexpr u32 DEPTH_SHIFT = 16;
		constexpr u32 PAREN_DEPTH_UNIT = 1u << DEPTH_SHIFT;
		constexpr u32 DEPTH_MAX = 0xFFFF;

		bool IsBlockLeadKeyword(std::string_view s)
		{
			return s == "else" || s == "do" || s == "try" || s == "const" || s == "override" || s == "final" ||
				s == "noexcept" || s == "mutable" || s == "volatile" || s == "consteval" || s == "__try" || s == "__finally";
		}

		// Called for every identifier, so it dispatches on the length before comparing.
		bool IsTypeKeyword(std::string_view s)
		{
			switch (s.size())
			{
				case 5: return s == "class" || s == "union";
				case 6: return s == "struct" || s == "extern";
				case 9: return s == "namespace";
				default: return false;
			}
		}

		char PunctuationAt(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			return tokens.m_Types[i] == TokenType::PUNCTUATION ? source.m_Text[tokens.m_Offsets[i]]
				: '\0';
		}

		bool IsCommentType(TokenType kind)
		{
			return kind == TokenType::LINE_COMMENT || kind == TokenType::BLOCK_COMMENT;
		}

		// Whether the '>' at `closing` ends the template parameter list of a lambda, `[captures]<...>`.
		bool EndsLambdaTemplateList(const SourceText& source, const TokenTable& tokens, u32 closing)
		{
			u32 depth = 0;

			for (u32 i = closing + 1; i-- > 0;)
			{
				const char c = PunctuationAt(source, tokens, i);

				if (c == ';' || c == '{' || c == '}')
				{
					return false;
				}

				const char previousPunctuation = (c == '>' && i > 0) ? PunctuationAt(source, tokens, i - 1) : '\0';

				if (c == '>' && previousPunctuation != '-') // not the '>' of `->`
				{
					++depth;
				}
				else if (c == '<' && depth > 0 && --depth == 0)
				{
					u32 before = i;

					while (before > 0)
					{
						const TokenType previousType = tokens.m_Types[before - 1];
						const bool isComment = IsCommentType(previousType);

						if (!isComment && previousType != TokenType::PREPROCESSOR)
						{
							break;
						}

						--before;
					}

					if (before == 0)
					{
						return false;
					}

					return PunctuationAt(source, tokens, before - 1) == ']';
				}
			}

			return false;
		}

		u8 ClassifyBrace(
			const SourceText& source,
			const TokenTable& tokens,
			u32 previousToken,
			u32 tokenBeforePrevious,
			u32 statementState,
			u32 parentBraceType
		)
		{
			char previousPunctuation = '\0';
			bool isIdentifierLike = false;
			std::string_view previousWord;

			if (previousToken != INVALID_INDEX)
			{
				previousPunctuation = PunctuationAt(source, tokens, previousToken);

				if (tokens.m_Types[previousToken] == TokenType::IDENTIFIER)
				{
					isIdentifierLike = true;
					previousWord = source.m_Text.substr(tokens.m_Offsets[previousToken], tokens.m_Lengths[previousToken]);
				}
				else if (previousPunctuation == '>')
				{
					isIdentifierLike = true;
				}
			}

			if (previousPunctuation == '=' || previousPunctuation == '(' || previousPunctuation == ',')
			{
				return StructureTable::BRACE_LIST;
			}

			if (previousPunctuation == '{')
			{
				return parentBraceType == StructureTable::BRACE_LIST ? StructureTable::BRACE_LIST
					: StructureTable::BRACE_BLOCK;
			}

			if (!isIdentifierLike)
			{
				return StructureTable::BRACE_BLOCK;
			}

			if (previousWord == "return")
			{
				return StructureTable::BRACE_LIST;
			}

			if (IsBlockLeadKeyword(previousWord))
			{
				return StructureTable::BRACE_BLOCK;
			}

			if (previousPunctuation == '>')
			{
				const bool endsTemplateList = EndsLambdaTemplateList(source, tokens, previousToken);

				if (endsTemplateList)
				{
					return StructureTable::BRACE_BLOCK;
				}
			}

			if (statementState & FLAG_ENUM_KEYWORD)
			{
				return StructureTable::BRACE_ENUM;
			}

			const bool hasPreviousWord = previousWord.size() > 0;

			if (!(statementState & FLAG_TYPE_KEYWORD) && (statementState & FLAG_PAREN_CLOSED) && hasPreviousWord &&
				tokenBeforePrevious != INVALID_INDEX)
			{
				// `Foo() : m_A{ ... }, m_B{ ... }`: a member initializer, not the function body.
				const char before = PunctuationAt(source, tokens, tokenBeforePrevious);

				if (before == ':' || before == ',')
				{
					return StructureTable::BRACE_LIST;
				}
			}

			if (statementState & (FLAG_TYPE_KEYWORD | FLAG_PAREN_CLOSED))
			{
				return StructureTable::BRACE_BLOCK;
			}

			return StructureTable::BRACE_LIST;
		}

		// The statement flags a word sets: `class`, `struct`, `union`, `namespace`... mark a type, `enum` marks an enum too.
		u32 StatementFlagsForWord(std::string_view word)
		{
			if (IsTypeKeyword(word))
			{
				return FLAG_TYPE_KEYWORD;
			}

			const std::size_t wordLength = word.size();

			if (wordLength == 4 && word == "enum")
			{
				return FLAG_TYPE_KEYWORD | FLAG_ENUM_KEYWORD;
			}

			return 0;
		}

		// A ')' or ']' at `i`: pairs it with the innermost open bracket when that is its opener; a ')' also leaves one paren level.
		void CloseParenOrSquare(
			const SourceText& source,
			const TokenTable& tokens,
			u32 i,
			StructureTable& out,
			Workspace& work,
			u32& state
		)
		{
			const char c = source.m_Text[tokens.m_Offsets[i]];
			const u32 depth = state >> DEPTH_SHIFT;
			const char opener = c == ')' ? '(' : '[';

			const bool hasOpenBracket = !work.m_BracketStack.empty();
			const char innermost = hasOpenBracket ? PunctuationAt(source, tokens, work.m_BracketStack.back()) : '\0';

			if (hasOpenBracket && innermost == opener)
			{
				out.m_PartnerTokens[i] = work.m_BracketStack.back();
				out.m_PartnerTokens[work.m_BracketStack.back()] = i;
				work.m_BracketStack.pop_back();
			}

			if (c != ')' || depth == 0)
			{
				return;
			}

			state -= PAREN_DEPTH_UNIT;

			if (depth == 1)
			{
				state |= FLAG_PAREN_CLOSED;
			}
		}

		// A '{' at `i`: classifies it from the statement so far and opens a frame that remembers that statement.
		void OpenBrace(
			const SourceText& source,
			const TokenTable& tokens,
			u32 i,
			u32 prev,
			u32 beforePrev,
			StructureTable& out,
			Workspace& work,
			u32& state
		)
		{
			const u32 parent =
				work.m_BraceFrames.empty()
				? u32(StructureTable::BRACE_BLOCK)
				: (work.m_BraceFrames.back() & BRACE_TYPE_MASK);

			const u8 brace = ClassifyBrace(source, tokens, prev, beforePrev, state, parent);
			out.m_BraceTypes[i] = brace;
			work.m_BracketStack.push_back(i);
			work.m_BraceFrames.push_back((state & ~BRACE_TYPE_MASK) | brace);
			state = 0;
		}

		// A '}' at `i`: pairs it with the innermost open '{' and restores the statement state around a list.
		void CloseBrace(
			const SourceText& source,
			const TokenTable& tokens,
			u32 i,
			StructureTable& out,
			Workspace& work,
			u32& state
		)
		{
			if (work.m_BracketStack.empty())
			{
				return;
			}

			if (PunctuationAt(source, tokens, work.m_BracketStack.back()) != '{')
			{
				return;
			}

			const u32 open = work.m_BracketStack.back();
			out.m_PartnerTokens[i] = open;
			out.m_PartnerTokens[open] = i;
			work.m_BracketStack.pop_back();
			const u32 frame = work.m_BraceFrames.back();
			work.m_BraceFrames.pop_back();
			// A list is part of the statement around it; blocks and enum bodies end the statement.
			state = (out.m_BraceTypes[open] == StructureTable::BRACE_LIST) ? (frame & ~BRACE_TYPE_MASK) : 0;
		}

		// A punctuation token at `i` of the forward scan: tracks brackets, paren depth, statement ends and brace types.
		void AnalyzePunctuation(
			const SourceText& source,
			const TokenTable& tokens,
			u32 i,
			u32 prev,
			u32 beforePrev,
			StructureTable& out,
			Workspace& work,
			u32& state
		)
		{
			const char c = source.m_Text[tokens.m_Offsets[i]];

			switch (c)
			{
				case '(':
				case '[':
					work.m_BracketStack.push_back(i);

					if (c == '(' && (state >> DEPTH_SHIFT) < DEPTH_MAX)
					{
						state += PAREN_DEPTH_UNIT;
					}

					break;
				case ')':
				case ']': CloseParenOrSquare(source, tokens, i, out, work, state); break;
				case ';':
					if ((state >> DEPTH_SHIFT) == 0)
					{
						state = 0;
					}

					break;
				case '{': OpenBrace(source, tokens, i, prev, beforePrev, out, work, state); break;
				case '}': CloseBrace(source, tokens, i, out, work, state); break;
				default: break;
			}
		}
	} // namespace

	void AnalyzeStructure(const SourceText& source, const TokenTable& tokens, StructureTable& out, Workspace& work)
	{
		const u32 count = tokens.Count();
		out.m_PartnerTokens.assign(count, INVALID_INDEX);
		out.m_BraceTypes.assign(count, StructureTable::BRACE_NONE);
		work.m_BracketStack.clear();
		work.m_BraceFrames.clear();

		u32 state = 0; // flags | depth << DEPTH_SHIFT
		u32 prev = INVALID_INDEX; // previous token that is neither comment nor directive
		u32 beforePrev = INVALID_INDEX;

		for (u32 i = 0; i < count; ++i)
		{
			const TokenType kind = tokens.m_Types[i];

			const bool isComment = IsCommentType(kind);

			if (isComment || kind == TokenType::PREPROCESSOR)
			{
				continue;
			}

			if (kind == TokenType::IDENTIFIER)
			{
				state |= StatementFlagsForWord(source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]));
			}
			else if (kind == TokenType::PUNCTUATION)
			{
				AnalyzePunctuation(source, tokens, i, prev, beforePrev, out, work, state);
			}

			beforePrev = prev;
			prev = i;
		}
	}

#include "LocalStructureQuery.inl"

	// ---------------------------------------------------------------------------------------------------------------------
	// Pass table
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		const PassInfo RADIX_PASS_COUNT[] =
		{
			{
				"paren-own-line",
				"long call layout: move '(' of a BlockIndent call onto its own line",
				&FormatOptions::m_ParenOwnLine,
				&ParenOwnLinePass,
			},
			{
				"trailing-comma",
				"add a trailing comma to multi-line braced lists and enums",
				&FormatOptions::m_TrailingComma,
				&TrailingCommaPass,
			},
			{
				"brace-own-line",
				"standard: '{' of a multi-line initializer after '=' or 'return' goes on its own line",
				&FormatOptions::m_BraceOwnLine,
				&BraceOwnLinePass,
			},
			{
				"requires-brace-own-line",
				"standard: a requires-expression body starts on its own line",
				&FormatOptions::m_RequiresBraceOwnLine,
				&RequiresBraceOwnLinePass,
			},
			{
				"assignment-rhs-own-line",
				"standard: a right-hand side that wraps after '=' starts on the next line, one indent in",
				&FormatOptions::m_AssignmentRhsOwnLine,
				&AssignmentRhsOwnLinePass,
			},
			{
				"blank-line-groups",
				"standard: a blank line after a multi-line statement (wrapped call, lambda, multi-line initializer) when another statement follows",
				&FormatOptions::m_BlankLineGroupsAroundMultiLineStatements,
				&BlankLineGroupsPass,
			},
			{
				"template-args-own-line",
				"standard: a wrapped template argument list becomes Name / < / one argument per line / >",
				&FormatOptions::m_TemplateArgsOwnLine,
				&TemplateArgsOwnLinePass,
			},
			{
				"wrapped-list",
				"put wrapped initializer lists on separate lines",
				&FormatOptions::m_WrappedList,
				&WrappedListPass,
			},
			{
				"expand-initializer",
				"standard: designated initializers with many fields or nested lists, and NxN matrices, one element per line",
				&FormatOptions::m_ExpandInitializer,
				&ExpandInitializerPass,
			},
			{
				"blank-between-blocks",
				"standard: a blank line after an if/for/while/switch block when another statement follows",
				&FormatOptions::m_BlankBetweenBlocks,
				&BlankBetweenBlocksPass,
			},
			{
				"blank-after-file-header",
				"standard: a blank line between the header comment at the top of a file and #pragma once",
				&FormatOptions::m_BlankAfterFileHeader,
				&BlankAfterFileHeaderPass,
			},
			{
				"blank-between-meta-properties",
				"standard: a blank line between two META_PROPERTY(...) + member pairs",
				&FormatOptions::m_BlankBetweenMetaProperties,
				&BlankBetweenMetaPropertiesPass,
			},
			{
				"blank-between-declarations",
				"standard: a blank line between adjacent function declarations in a header",
				&FormatOptions::m_BlankBetweenDeclarations,
				&BlankBetweenDeclarationsPass,
			},
			{
				"blank-before-final-return",
				"standard: a blank line above the return that ends a block of two or more statements",
				&FormatOptions::m_BlankBeforeFinalReturn,
				&BlankBeforeFinalReturnPass,
			},
			{
				"blank-before-blocks",
				"standard: a blank line above an if/for/while/switch/try/do that follows a statement in the same block",
				&FormatOptions::m_BlankBeforeBlocks,
				&BlankBeforeBlocksPass,
			},
			{
				"constructor-empty-body",
				"standard: an empty constructor body is { and } on two lines after two or more initializers, ' {}' on the initializer line after one",
				&FormatOptions::m_ConstructorEmptyBody,
				&ConstructorEmptyBodyPass,
			},
			{
				"token-paste-spaces",
				"standard: exactly one space on each side of ## in a preprocessor line",
				&FormatOptions::m_TokenPasteSpaces,
				&TokenPasteSpacesPass,
			},
			{
				"trailing-comment-above",
				"standard: a trailing // comment that makes its statement longer than ColumnLimit moves to its own line above the statement",
				&FormatOptions::m_TrailingCommentAbove,
				&TrailingCommentAbovePass,
			},
			{
				"move-anonymous-namespace",
				"standard: an anonymous namespace inside a named one moves in front of it (top of the .cpp)",
				&FormatOptions::m_MoveAnonymousNamespace,
				&MoveAnonymousNamespacePass,
			},
		};
	} // namespace

	std::size_t PassCount()
	{
		return sizeof(RADIX_PASS_COUNT) / sizeof(RADIX_PASS_COUNT[0]);
	}

	const PassInfo& PassAt(std::size_t index)
	{
		return RADIX_PASS_COUNT[index];
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Emit
	// ---------------------------------------------------------------------------------------------------------------------
	bool ApplyEdits(
		const SourceText& source,
		const EditTable& edits,
		const FormatOptions& options,
		Workspace& work,
		std::string& out
	)
	{
		auto& order = work.m_EditOrder;
		order.clear();

		for (u32 e = 0; e < edits.Count(); ++e)
		{
			bool inRange = options.ranges.empty();

			for (const LineRange& range : options.ranges)
			{
				inRange = inRange || (edits.line[e] >= range.first && edits.line[e] <= range.last);
			}

			if (inRange)
			{
				order.push_back(e);
			}
		}

		std::stable_sort
		(
			order.begin(),
			order.end(),
			[&](u32 a, u32 b)
			{
				return edits.offset[a] < edits.offset[b];
			}
		);

		out.clear();
		out.reserve(source.m_Text.size() + order.size() * 16);
		u32 cursor = 0;
		bool hasSkippedEdits = false;

		for (const u32 e : order)
		{
			if (edits.offset[e] < cursor)
			{
				hasSkippedEdits = true; // overlaps an earlier edit: the next round makes it again
				continue;
			}

			out.append(source.m_Text.data() + cursor, edits.offset[e] - cursor);
			out.append(edits.m_TextPool, edits.m_TextOffsets[e], edits.m_TextLengths[e]);
			cursor = edits.offset[e] + edits.m_RemoveLengths[e];
		}

		out.append(source.m_Text.data() + cursor, source.m_Text.size() - cursor);

		return hasSkippedEdits;
	}

	// Lines past the end of a range that a pass may still need to see (a comment between the last element and '}').
	namespace
	{
		constexpr u32 RANGE_SLACK_LINES = 16;
		// Runs of the passes one Format call may take while edits keep overlapping (the first run included).
		constexpr u32 MAX_OVERLAP_ROUNDS = 4;
	} // namespace

	// Narrows the passes to the tokens on the requested lines; the token arrays are sorted by line, so two binary searches.
	TokenRange TokenRangeForLines(const TokenTable& tokens, const FormatOptions& options)
	{
		TokenRange scope;

		if (options.ranges.empty())
		{
			return scope;
		}

		u32 firstLine = INVALID_INDEX;
		u32 lastLine = 0;

		for (const LineRange& range : options.ranges)
		{
			firstLine = std::min(firstLine, range.first);
			// A range end close to the largest line number stays "to the end": adding the slack must not wrap around.
			const bool reachesTheEnd = range.last >= INVALID_INDEX - RANGE_SLACK_LINES;
			lastLine = std::max(lastLine, reachesTheEnd ? INVALID_INDEX : range.last + RANGE_SLACK_LINES);
		}

		const u32* lines = tokens.m_Lines.begin();
		scope.first = static_cast<u32>(std::lower_bound(lines, lines + tokens.Count(), firstLine) - lines);

		scope.last = static_cast<u32>(std::upper_bound(lines, lines + tokens.Count(), lastLine) - lines);

		return scope;
	}

	namespace
	{
		// Lexes `text` and lets every enabled pass append its edits to `edits`; returns the text with its line ending.
		SourceText CollectEdits(std::string_view text, const FormatOptions& options, Workspace& work, EditTable& edits)
		{
			SourceText source{ text, "\n" };
			const std::size_t firstBreak = text.find('\n');

			if (firstBreak != std::string_view::npos && firstBreak > 0 && text[firstBreak - 1] == '\r')
			{
				source.m_LineEnding = "\r\n";
			}

			Tokenize(text, work.tokens);
			edits.Clear();
			const TokenRange scope = TokenRangeForLines(work.tokens, options);
			// A range run asks the local query; only whole-file runs need the annotation arrays.
			const bool hasRanges = !options.ranges.empty();
			const bool local = hasRanges && !options.forceFullAnnotate;

			if (!local)
			{
				AnalyzeStructure(source, work.tokens, work.m_Structure, work);
			}

			const StructureQuery query = local
				? MakeLocalQuery(source, work.tokens, work.m_LocalMemo)
											   : MakeFullQuery(source, work.tokens, work.m_Structure);

			for (std::size_t i = 0; i < PassCount(); ++i)
			{
				const PassInfo& pass = PassAt(i);

				if (options.*(pass.m_EnabledFlag))
				{
					pass.run(source, work.tokens, query, scope, edits, options);
				}
			}

			return source;
		}
	} // namespace

	bool Format(std::string_view text, const FormatOptions& options, Workspace& work, std::string& out)
	{
		const SourceText source = CollectEdits(text, options, work, work.m_Edits);

		if (work.m_Edits.Count() == 0)
		{
			return false;
		}

		bool hasSkippedEdits = ApplyEdits(source, work.m_Edits, options, work, out);

		// An edit that overlapped another one is made again from the new text, so one call leaves nothing for a second run.
		// Only for whole files: ranges are line numbers of the input. m_Edits keeps the first round (--report counts it).
		for (u32 round = 1; hasSkippedEdits && options.ranges.empty() && round < MAX_OVERLAP_ROUNDS; ++round)
		{
			work.m_RoundText = out;
			const SourceText roundSource = CollectEdits(work.m_RoundText, options, work, work.m_RoundEdits);

			hasSkippedEdits = ApplyEdits(roundSource, work.m_RoundEdits, options, work, out);
		}

		return out != text;
	}
} // namespace codeformat
