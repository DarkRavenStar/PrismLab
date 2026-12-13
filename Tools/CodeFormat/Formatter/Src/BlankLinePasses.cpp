// BlankLinePasses.cpp - passes that put a blank line where the coding standard wants one:
//   blank-after-file-header      the comment block at the top of a header, then a blank line, then `#pragma once`
//   blank-between-meta-properties  every `META_PROPERTY(...)` + member pair of a struct stands apart from the pair before it
//   blank-between-declarations   adjacent function declarations in a header are separated
//   blank-before-final-return    the `return` that ends a block of two or more statements has a blank line above it
//   blank-before-blocks          an if/for/while/switch/try/do that follows a statement has a blank line above it
// Each pass only inserts a line break (in front of the line that holds the first token of the thing it separates, together
// with the comment lines directly above it), so a second run finds the blank line and changes nothing. All are off unless a
// .codeformat file or --passes enables them.
#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "CodeFormat.h"

namespace codeformat
{
	namespace
	{
		constexpr char NO_PUNCTUATION = '\0'; // PunctuationAt() for a token that is not punctuation

		bool IsComment(TokenType kind)
		{
			return kind == TokenType::LINE_COMMENT || kind == TokenType::BLOCK_COMMENT;
		}

		char PunctuationAt(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			return tokens.m_Types[i] == TokenType::PUNCTUATION ? source.m_Text[tokens.m_Offsets[i]]
															   : NO_PUNCTUATION;
		}

		std::string_view WordAt(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			return tokens.m_Types[i] == TokenType::IDENTIFIER
				? source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i])
				: std::string_view();
		}

		u32 LineStartOffset(const SourceText& source, u32 offset)
		{
			while (offset > 0 && source.m_Text[offset - 1] != '\n')
			{
				--offset;
			}

			return offset;
		}

		// Is token `i` the first thing on its line?
		bool StartsLine(const TokenTable& tokens, u32 i)
		{
			return i == 0 || tokens.m_EndLines[i - 1] < tokens.m_Lines[i];
		}

		// Is there at least one blank line between token `i - 1` and token `i`?
		bool HasBlankLineBefore(const TokenTable& tokens, u32 i)
		{
			return i > 0 && tokens.m_Lines[i] - tokens.m_EndLines[i - 1] >= 2;
		}

		// The first token of the comment block directly above token `statement`: every comment on a line of its own and on the
		// line right above the next token. A comment that trails the previous statement does not belong to it.
		u32 StartOfLeadingComments(const TokenTable& tokens, u32 statement)
		{
			u32 first = statement;

			while (first > 0 && IsComment(tokens.m_Types[first - 1]) &&
				   tokens.m_EndLines[first - 1] + 1 == tokens.m_Lines[first] &&
				   StartsLine(tokens, first - 1))
			{
				--first;
			}

			return first;
		}

		// A blank line in front of the line that holds token `first`.
		void AddBlankLineBefore(
			const SourceText& source,
			const TokenTable& tokens,
			u32 first,
			EditTable& edits
		)
		{
			edits.Add
			(
				LineStartOffset(source, tokens.m_Offsets[first]),
				0,
				tokens.m_Lines[first],
				source.m_LineEnding
			);
		}

		// Adds the blank line in front of the statement that starts at token `statement` (with its leading comments) unless
		// one is there already or the statement does not start its line.
		void SeparateStatement(
			const SourceText& source,
			const TokenTable& tokens,
			u32 statement,
			EditTable& edits
		)
		{
			const u32 first = StartOfLeadingComments(tokens, statement);

			if (first == 0 || !StartsLine(tokens, first) || HasBlankLineBefore(tokens, first))
			{
				return;
			}

			AddBlankLineBefore(source, tokens, first, edits);
		}

		u32 EndOfScope(const TokenRange& scope, const TokenTable& tokens)
		{
			return scope.last == INVALID_INDEX ? tokens.Count()
											   : std::min(scope.last, tokens.Count());
		}
	} // namespace

	// ---------------------------------------------------------------------------------------------------------------------
	// blank-after-file-header
	// ---------------------------------------------------------------------------------------------------------------------

	// `// Path/File.h` and its description, directly followed by `#pragma once`: a blank line goes between them.
	void
	BlankAfterFileHeaderPass(const SourceText& source, const TokenTable& tokens, const StructureQuery&, TokenRange, EditTable& edits, const FormatOptions&)
	{
		if (tokens.Count() < 2 || !IsComment(tokens.m_Types[0]) || tokens.m_Lines[0] != 1)
		{
			return;
		}

		u32 last = 0;

		while (last + 1 < tokens.Count() && IsComment(tokens.m_Types[last + 1]) &&
			   tokens.m_Lines[last + 1] == tokens.m_EndLines[last] + 1)
		{
			++last;
		}

		const u32 next = last + 1;

		if (next >= tokens.Count() || tokens.m_Types[next] != TokenType::PREPROCESSOR ||
			tokens.m_Lines[next] != tokens.m_EndLines[last] + 1)
		{
			return;
		}

		// `#pragma once`, with any spacing around the words.
		std::string_view directive =
			source.m_Text.substr(tokens.m_Offsets[next], tokens.m_Lengths[next]);

		const auto skipSpaces = [&]()
		{
			while (!directive.empty() && (directive.front() == ' ' || directive.front() == '\t'))
			{
				directive.remove_prefix(1);
			}
		};

		const auto skipWord = [&](std::string_view word)
		{
			if (directive.substr(0, word.size()) != word)
			{
				return false;
			}

			directive.remove_prefix(word.size());

			return true;
		};

		skipSpaces();

		if (!skipWord("#"))
		{
			return;
		}

		skipSpaces();

		if (!skipWord("pragma"))
		{
			return;
		}

		skipSpaces();

		if (!skipWord("once"))
		{
			return;
		}

		AddBlankLineBefore(source, tokens, next, edits);
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// blank-between-meta-properties
	// ---------------------------------------------------------------------------------------------------------------------

	// `META_PROPERTY(...)` followed by its member, then the next `META_PROPERTY(...)` and its member: a blank line (above
	// the comment lines that belong to the second pair) goes between two pairs. The first pair of a struct stays where it is.
	void
	BlankBetweenMetaPropertiesPass(const SourceText& source, const TokenTable& tokens, const StructureQuery&, TokenRange scope, EditTable& edits, const FormatOptions&)
	{
		const u32 count = EndOfScope(scope, tokens);

		for (u32 i = std::max(1u, scope.first); i < count; ++i)
		{
			if (WordAt(source, tokens, i) != "META_PROPERTY" || i + 1 >= tokens.Count() ||
				PunctuationAt(source, tokens, i + 1) != '(')
			{
				continue;
			}

			// The pair before ends with `;` (comments in between belong to one of the two pairs).
			u32 before = i;

			while (before > 0 && IsComment(tokens.m_Types[before - 1]))
			{
				--before;
			}

			if (before == 0 || PunctuationAt(source, tokens, before - 1) != ';')
			{
				continue;
			}

			SeparateStatement(source, tokens, i, edits);
		}
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// blank-between-declarations
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		struct DeclarationLevel
		{
			// a namespace, class or struct body (or the file): its statements are declarations
			bool m_IsScope = false;
			u32 m_StatementStart = 0; // first token of the statement being read
			// the `;` of the statement before, when it declared a function
			u32 m_PreviousDeclarationEnd = INVALID_INDEX;
		};

		bool IsConstantName(std::string_view word)
		{
			if (word.size() < 2)
			{
				return false;
			}

			for (const char c : word)
			{
				if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
				{
					return false;
				}
			}

			return true;
		}

		// The token index where the `template < ... >` argument list that starts at `angleOpen` ends (its closing `>`, or
		// `limit` when there is none before it).
		u32 SkipTemplateArguments(
			const SourceText& source,
			const TokenTable& tokens,
			u32 angleOpen,
			u32 limit
		)
		{
			u32 depth = 0;
			u32 i = angleOpen;

			for (; i < limit; ++i)
			{
				const char angle = PunctuationAt(source, tokens, i);
				depth += angle == '<' ? 1u : 0u;

				if (angle == '>' && --depth == 0)
				{
					break;
				}
			}

			return i;
		}

		// Is `word` a keyword that opens a scope whose statements are declarations?
		bool IsScopeKeyword(std::string_view word)
		{
			return word == "namespace" || word == "class" || word == "struct" || word == "union" ||
				word == "extern";
		}

		// Does the text in front of a `{` (from `statementStart`) open a namespace, class, struct, union or extern block?
		// Keywords inside `( )` (a parameter of type `struct X*`) and inside `template < >` do not count.
		bool IsScopeHead(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 statementStart,
			u32 open
		)
		{
			for (u32 i = statementStart; i < open; ++i)
			{
				const char c = PunctuationAt(source, tokens, i);

				if (c == '(' || c == '[')
				{
					const u32 match = query.FindPartnerBracket(i);

					if (match == INVALID_INDEX || match >= open)
					{
						return false;
					}

					i = match;
					continue;
				}

				const std::string_view word = WordAt(source, tokens, i);

				if (word == "template" && i + 1 < open &&
					PunctuationAt(source, tokens, i + 1) == '<')
				{
					i = SkipTemplateArguments(source, tokens, i + 1, open);
					continue;
				}

				if (IsScopeKeyword(word))
				{
					return true;
				}
			}

			return false;
		}

		// The `(` that opens the parameter list of the declaration `head .. semicolon`, or INVALID_INDEX when the statement
		// is an alias, an initialized variable or a block, or has no `(` at all.
		u32 FindParameterOpen(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 head,
			u32 semicolon
		)
		{
			bool hasOperator = false;

			for (u32 i = head; i < semicolon; ++i)
			{
				const char c = PunctuationAt(source, tokens, i);
				const std::string_view word = WordAt(source, tokens, i);

				if (word == "using" || word == "typedef")
				{
					return INVALID_INDEX;
				}

				hasOperator = hasOperator || word == "operator";

				if (c == '(')
				{
					return i;
				}

				if (c == '=' && !hasOperator)
				{
					return INVALID_INDEX; // an initializer: a variable
				}

				if (c == '[')
				{
					const u32 match = query.FindPartnerBracket(i);

					if (match == INVALID_INDEX || match >= semicolon)
					{
						return INVALID_INDEX;
					}

					i = match; // `[[nodiscard]]`
					continue;
				}

				if (c == '{')
				{
					return INVALID_INDEX;
				}
			}

			return INVALID_INDEX;
		}

		// Is everything between the `)` of the parameter list and the `;` something a declaration may carry: qualifiers,
		// `noexcept(...)`, `= 0` / `= default` / `= delete` or a trailing return type?
		bool IsDeclarationTail(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 close,
			u32 semicolon
		)
		{
			for (u32 i = close + 1; i < semicolon; ++i)
			{
				const char c = PunctuationAt(source, tokens, i);
				const std::string_view word = WordAt(source, tokens, i);

				if (c == '(')
				{
					const u32 match = query.FindPartnerBracket(i);

					if (match == INVALID_INDEX || match >= semicolon)
					{
						return false;
					}

					i = match; // `noexcept(...)`
					continue;
				}

				if (c == '-')
				{
					return true; // `-> type`: the rest is the return type
				}

				const bool isQualifier = word == "const" || word == "volatile" ||
					word == "noexcept" || word == "override" || word == "final" ||
					word == "default" || word == "delete";
				const bool isPure = c == '=' || c == '&' || tokens.m_Types[i] == TokenType::NUMBER;

				if (!isQualifier && !isPure)
				{
					return false;
				}
			}

			return true;
		}

		// Is the statement `head .. semicolon` the declaration of a function: `Name(...)` with only qualifiers, `= 0`,
		// `= default`, `= delete` or a trailing return type after the parameter list, and no initializer?
		bool IsFunctionDeclaration(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 head,
			u32 semicolon
		)
		{
			const std::string_view first = WordAt(source, tokens, head);

			if (first == "using" || first == "typedef" || first == "static_assert" ||
				first == "return" || first == "namespace")
			{
				return false;
			}

			if (IsConstantName(first) && head + 1 < semicolon &&
				PunctuationAt(source, tokens, head + 1) == '(')
			{
				return false; // a macro call such as `PROFILE_ZONE(name);`
			}

			const u32 open = FindParameterOpen(source, tokens, query, head, semicolon);

			if (open == INVALID_INDEX || open == head)
			{
				return false;
			}

			const u32 close = query.FindPartnerBracket(open);

			if (close == INVALID_INDEX || close >= semicolon)
			{
				return false;
			}

			return IsDeclarationTail(source, tokens, query, close, semicolon);
		}

		// The `;` at token `semicolon` ends a statement that started at `start` inside `level`: when it declares a function
		// directly after another declaration (or its comments) the blank line goes above it.
		void EndDeclarationStatement(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			DeclarationLevel& level,
			u32 start,
			u32 semicolon,
			EditTable& edits
		)
		{
			// Comments that trail the previous statement's line are not part of this one.
			u32 first = start;

			while (first < semicolon && first > 0 && IsComment(tokens.m_Types[first]) &&
				   tokens.m_Lines[first] == tokens.m_EndLines[first - 1])
			{
				++first;
			}

			u32 head = first;

			while (head < semicolon && IsComment(tokens.m_Types[head]))
			{
				++head;
			}

			if (!level.m_IsScope || head >= semicolon ||
				!IsFunctionDeclaration(source, tokens, query, head, semicolon))
			{
				level.m_PreviousDeclarationEnd = INVALID_INDEX;

				return;
			}

			const u32 previous = level.m_PreviousDeclarationEnd;
			level.m_PreviousDeclarationEnd = semicolon;

			if (previous == INVALID_INDEX ||
				tokens.m_Lines[first] > tokens.m_EndLines[previous] + 1)
			{
				return;
			}

			if (StartsLine(tokens, first) && !HasBlankLineBefore(tokens, first))
			{
				AddBlankLineBefore(source, tokens, first, edits);
			}
		}
	} // namespace

	// Two function declarations on consecutive lines (or with only their own comment lines between them) are separated by
	// a blank line, in headers only. Definitions, data members, aliases and anything between two declarations (a
	// preprocessor line, an access label, another kind of statement) break the run.
	void BlankBetweenDeclarationsPass(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange,
		EditTable& edits,
		const FormatOptions& options
	)
	{
		if (!options.m_IsHeaderFile)
		{
			return;
		}

		std::vector<DeclarationLevel> levels;
		levels.push_back({ true, 0, INVALID_INDEX });

		for (u32 i = 0; i < tokens.Count(); ++i)
		{
			DeclarationLevel& level = levels.back();

			if (tokens.m_Types[i] == TokenType::PREPROCESSOR)
			{
				level.m_StatementStart = i + 1;
				level.m_PreviousDeclarationEnd = INVALID_INDEX;
				continue;
			}

			const char c = PunctuationAt(source, tokens, i);

			if (c == '(' || c == '[')
			{
				const u32 match = query.FindPartnerBracket(i);

				if (match != INVALID_INDEX && match > i)
				{
					i = match;
				}

				continue;
			}

			if (c == '{')
			{
				const bool isScope = query.GetBraceType(i) == StructureTable::BRACE_BLOCK &&
					IsScopeHead(source, tokens, query, level.m_StatementStart, i);

				level.m_PreviousDeclarationEnd = INVALID_INDEX;
				levels.push_back({ isScope, i + 1, INVALID_INDEX });
				continue;
			}

			if (c == '}')
			{
				if (levels.size() > 1)
				{
					levels.pop_back();
				}

				levels.back().m_StatementStart = i + 1;
				levels.back().m_PreviousDeclarationEnd = INVALID_INDEX;
				continue;
			}

			if (c == ':' && i > 0)
			{
				const std::string_view label = WordAt(source, tokens, i - 1);

				if (label == "public" || label == "private" || label == "protected")
				{
					level.m_StatementStart = i + 1;
					level.m_PreviousDeclarationEnd = INVALID_INDEX;
				}

				continue;
			}

			if (c != ';')
			{
				continue;
			}

			const u32 start = level.m_StatementStart;
			level.m_StatementStart = i + 1;
			EndDeclarationStatement(source, tokens, query, level, start, i, edits);
		}
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// blank-before-final-return
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		// Is the `{` at `open` the body of an if/else/for/while/switch/do/try/catch (what blank-between-blocks separates)?
		bool IsControlBlock(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 open
		)
		{
			if (open == 0)
			{
				return false;
			}

			const u32 before = open - 1;
			const std::string_view word = WordAt(source, tokens, before);

			if (!word.empty())
			{
				return word == "else" || word == "do" || word == "try";
			}

			if (PunctuationAt(source, tokens, before) != ')')
			{
				return false;
			}

			const u32 paren = query.FindPartnerBracket(before);

			if (paren == INVALID_INDEX || paren == 0)
			{
				return false;
			}

			const std::string_view keyword = WordAt(source, tokens, paren - 1);

			return keyword == "if" || keyword == "for" || keyword == "while" ||
				keyword == "switch" || keyword == "catch";
		}

		// The `;` that ends the `return` statement at token `returnIndex`, skipping bracketed groups. Stops early on an
		// unmatched bracket (the returned index is then that bracket) and returns the token count when there is no `;`.
		u32 FindReturnSemicolon(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 returnIndex
		)
		{
			u32 semicolon = returnIndex + 1;

			while (semicolon < tokens.Count() && PunctuationAt(source, tokens, semicolon) != ';')
			{
				const char c = PunctuationAt(source, tokens, semicolon);

				if (c == '(' || c == '[' || c == '{')
				{
					const u32 match = query.FindPartnerBracket(semicolon);

					if (match == INVALID_INDEX)
					{
						break;
					}

					semicolon = match;
				}

				++semicolon;
			}

			return semicolon;
		}

		// Is the `}` at token `closeBrace` the end of a control block that blank-between-blocks separates?
		bool EndsControlBlock(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 closeBrace
		)
		{
			const u32 open = query.FindPartnerBracket(closeBrace);

			return open != INVALID_INDEX && IsControlBlock(source, tokens, query, open);
		}
	} // namespace

	// `return ...;` as the last statement of a block that has a statement before it: a blank line goes above it (and above
	// the comment lines that belong to it). A return that follows a control block is left to blank-between-blocks when that
	// pass is on; `case X: return y;`, a lone return and a return in a braceless body are never touched.
	void BlankBeforeFinalReturnPass(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	)
	{
		const u32 count = EndOfScope(scope, tokens);

		for (u32 i = std::max(1u, scope.first); i < count; ++i)
		{
			if (WordAt(source, tokens, i) != "return")
			{
				continue;
			}

			u32 before = i;

			while (before > 0 && IsComment(tokens.m_Types[before - 1]))
			{
				--before;
			}

			if (before == 0)
			{
				continue;
			}

			const char previous = PunctuationAt(source, tokens, before - 1);

			if (previous != ';' && previous != '}')
			{
				continue; // the first statement of the block, a case label, a braceless body
			}

			const u32 semicolon = FindReturnSemicolon(source, tokens, query, i);

			if (semicolon >= tokens.Count())
			{
				continue;
			}

			u32 next = semicolon + 1;

			while (next < tokens.Count() && IsComment(tokens.m_Types[next]) &&
				   tokens.m_Lines[next] == tokens.m_EndLines[semicolon])
			{
				++next;
			}

			if (next >= tokens.Count() || PunctuationAt(source, tokens, next) != '}')
			{
				continue;
			}

			const u32 open = query.FindPartnerBracket(next);

			if (open == INVALID_INDEX || query.GetBraceType(open) != StructureTable::BRACE_BLOCK)
			{
				continue;
			}

			if (previous == '}' && options.m_BlankBetweenBlocks &&
				EndsControlBlock(source, tokens, query, before - 1))
			{
				continue;
			}

			SeparateStatement(source, tokens, i, edits);
		}
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// blank-before-blocks
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		bool IsBlockStartKeyword(std::string_view word)
		{
			return word == "if" || word == "for" || word == "while" || word == "switch" ||
				word == "try" || word == "do";
		}

		// The offsets where an edit already inserts a line ending (no bytes removed), for the "already queued" test.
		class LineEndingInserts
		{
		public:
			// Records every insert of `lineEnding` among `edits` from edit `firstEdit` on.
			void Record(const EditTable& edits, u32 firstEdit, std::string_view lineEnding)
			{
				for (u32 e = firstEdit; e < edits.Count(); ++e)
				{
					if (edits.m_RemoveLengths[e] == 0 &&
						std::string_view(edits.m_TextPool)
								.substr(edits.m_TextOffsets[e], edits.m_TextLengths[e]) ==
							lineEnding)
					{
						m_Offsets.insert(edits.offset[e]);
					}
				}
			}

			bool Contains(u32 offset) const
			{
				return m_Offsets.count(offset) != 0;
			}

		private:
			std::unordered_set<u32> m_Offsets;
		};

		// The index of the next token that is not a comment, starting at `i`.
		u32 SkipComments(const TokenTable& tokens, u32 i)
		{
			while (i < tokens.Count() && IsComment(tokens.m_Types[i]))
			{
				++i;
			}

			return i;
		}

		// Is the `while` at token `i` the tail of a braceless `do x; while (c);` (its `)` is followed by `;`)? Comments
		// between the words and the brackets are skipped.
		bool IsDoWhileTail(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 i
		)
		{
			const u32 open = SkipComments(tokens, i + 1);

			if (open >= tokens.Count() || PunctuationAt(source, tokens, open) != '(')
			{
				return false;
			}

			const u32 close = query.FindPartnerBracket(open);

			if (close == INVALID_INDEX)
			{
				return false;
			}

			const u32 after = SkipComments(tokens, close + 1);

			return after < tokens.Count() && PunctuationAt(source, tokens, after) == ';';
		}
	} // namespace

	// A control statement (if/for/while/switch/try/do) whose previous statement ends in `;` on an earlier line gets a blank
	// line above it (and above the comment lines that belong to it). Never after `{`, a `case`/`default` label, `else`, the
	// `}` of a block (blank-between-blocks owns that) or a preprocessor line, and never for the `while` of a do-while.
	void
	BlankBeforeBlocksPass(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, TokenRange scope, EditTable& edits, const FormatOptions&)
	{
		const u32 count = EndOfScope(scope, tokens);
		LineEndingInserts queuedInserts;
		queuedInserts.Record(edits, 0, source.m_LineEnding);

		for (u32 i = std::max(1u, scope.first); i < count; ++i)
		{
			const std::string_view word = WordAt(source, tokens, i);

			if (!IsBlockStartKeyword(word) || !StartsLine(tokens, i))
			{
				continue;
			}

			u32 previous = i - 1;

			while (previous > 0 && IsComment(tokens.m_Types[previous]))
			{
				--previous;
			}

			if (PunctuationAt(source, tokens, previous) != ';')
			{
				// first statement of a block, a label, `else`, a block's `}`, a preprocessor line, a braceless body
				continue;
			}

			if (word == "while" && IsDoWhileTail(source, tokens, query, i))
			{
				continue;
			}

			// blank-line-groups may already add this blank line (after a multi-line `);`): add it only once.
			const u32 first = StartOfLeadingComments(tokens, i);

			if (queuedInserts.Contains(LineStartOffset(source, tokens.m_Offsets[first])))
			{
				continue;
			}

			const u32 editsBefore = edits.Count();
			SeparateStatement(source, tokens, i, edits);
			queuedInserts.Record(edits, editsBefore, source.m_LineEnding);
		}
	}
} // namespace codeformat
