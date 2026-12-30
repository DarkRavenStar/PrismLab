// LayoutPasses.cpp - the layout passes of the PrismLab coding standard (Docs/Style/CodingStandard.h/.cpp) that clang-format
// cannot express, such as brace-own-line, expand-initializer (with matrix rows), blank-between-blocks and
// move-anonymous-namespace. All are off unless a .codeformat file or --passes enables them (they change many lines).
// Like every pass they read tokens and append edits; they never touch the text.
#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "CodeFormat.h"
#include "CppScan.h"

namespace codeformat
{
	namespace
	{
		// the standard's indentation (Docs/Style/README.md, indentation)
		constexpr u32 INDENT_WIDTH = 4;

		bool IsCommentType(TokenType kind)
		{
			return kind == TokenType::LINE_COMMENT || kind == TokenType::BLOCK_COMMENT;
		}

		char PunctuationAt(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			return tokens.m_Types[i] == TokenType::PUNCTUATION
				? source.m_Text[tokens.m_Offsets[i]]
				: '\0';
		}

		std::string_view WordAt(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			return tokens.m_Types[i] == TokenType::IDENTIFIER
				? source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i])
				: std::string_view();
		}

		u32 EndOf(const TokenTable& tokens, u32 i)
		{
			return tokens.m_Offsets[i] + tokens.m_Lengths[i];
		}

		std::string_view LineIndent(const SourceText& source, u32 at)
		{
			std::size_t begin = at;

			while (begin > 0 && source.m_Text[begin - 1] != '\n')
			{
				--begin;
			}

			std::size_t end = begin;
			const std::size_t textSize = source.m_Text.size();

			while (end < textSize && (source.m_Text[end] == ' ' || source.m_Text[end] == '\t'))
			{
				++end;
			}

			return source.m_Text.substr(begin, end - begin);
		}

		// ---------------------------------------------------------------------------------------------------------------------
		// brace-own-line
		// ---------------------------------------------------------------------------------------------------------------------
	} // namespace

	// `X x = {` / `return {` followed by a multi-line list  ->  the `{` moves to its own line at the statement's indentation
	// (Allman for initializers, see Docs/Style, long designated initializers). One-line lists stay where they are.
	void BraceOwnLinePass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		[[maybe_unused]] const FormatOptions& options
	)
	{
		const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
		std::string text;

		for (u32 m_Open = std::max(1u, scope.first); m_Open < count && m_Open < tokens.Count(); ++m_Open)
		{
			if (PunctuationAt(source, tokens, m_Open) != '{')
			{
				continue;
			}

			if (query.GetBraceType(m_Open) != StructureTable::BRACE_LIST)
			{
				continue;
			}

			const u32 before = m_Open - 1;
			const char punctuationBefore = PunctuationAt(source, tokens, before);
			const char punctuationBeforeThat = before > 0 ? PunctuationAt(source, tokens, before - 1) : '\0';
			const bool isComparison = punctuationBeforeThat == '=' ||
				punctuationBeforeThat == '!' ||
				punctuationBeforeThat == '<' ||
				punctuationBeforeThat == '>';
			const bool isAfterEquals = punctuationBefore == '=' && !isComparison;

			const bool isAfterReturn = WordAt(source, tokens, before) == "return";

			if (!isAfterEquals && !isAfterReturn)
			{
				continue;
			}

			const u32 m_Close = query.FindPartnerBracket(m_Open);

			if (m_Close == INVALID_INDEX ||
				tokens.m_Lines[m_Close] == tokens.m_Lines[m_Open] ||
				tokens.m_EndLines[before] != tokens.m_Lines[m_Open])
			{
				continue; // one-line list, or the brace is already on its own line (idempotent)
			}

			const u32 gapBegin = EndOf(tokens, before);
			text.assign(source.m_LineEnding);
			text.append(LineIndent(source, tokens.m_Offsets[m_Open]));
			edits.Add(gapBegin, tokens.m_Offsets[m_Open] - gapBegin, tokens.m_Lines[m_Open], text);
		}
	}

	namespace
	{
		constexpr char NO_PUNCTUATION = '\0'; // PunctuationAt() for a token that is not punctuation
		// Punctuation that can stand right before a requires-expression (`= requires`, `(requires`, `&& requires`, ...).
		constexpr std::string_view REQUIRES_EXPRESSION_PREFIXES = "=(,&|!?:";

		// `requires(T t) { a; b; }` on one line: `{` goes on its own line at the indentation of the line that holds `requires`,
		// each statement on its own line one indent in, `}` on its own line (a `;` after it stays). A body with a comment, a
		// directive or a last token other than `;` is left alone, so nothing is moved that this pass cannot lay out safely.
		void ExpandOneLineRequiresBody
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 keyword,
			u32 open,
			u32 bodyClose,
			const std::string& unit,
			EditTable& edits
		)
		{
			const char lastBodyPunctuation = PunctuationAt(source, tokens, bodyClose - 1);

			if (bodyClose == open + 1 || lastBodyPunctuation != ';')
			{
				return; // empty body, or a body whose last statement has no `;`
			}

			for (u32 i = open + 1; i < bodyClose; ++i)
			{
				const bool isComment = IsCommentType(tokens.m_Types[i]);

				if (isComment || tokens.m_Types[i] == TokenType::PREPROCESSOR)
				{
					return;
				}
			}

			const std::string indent(LineIndent(source, tokens.m_Offsets[keyword]));
			const std::string inner = std::string(source.m_LineEnding) + indent + unit;
			const std::string outer = std::string(source.m_LineEnding) + indent;
			const u32 line = tokens.m_Lines[open];
			// The gap before `{`, then the gap after `{` and after each statement-ending `;` of the body's top level.
			edits.Add(EndOf(tokens, open - 1), tokens.m_Offsets[open] - EndOf(tokens, open - 1), line, outer);

			edits.Add(EndOf(tokens, open), tokens.m_Offsets[open + 1] - EndOf(tokens, open), line, inner);

			u32 depth = 0;

			for (u32 i = open + 1; i < bodyClose; ++i)
			{
				const char c = PunctuationAt(source, tokens, i);

				if (c == '(' || c == '[' || c == '{')
				{
					++depth;
				}
				else if (c == ')' || c == ']' || c == '}')
				{
					depth = depth > 0 ? depth - 1 : 0;
				}
				else if (c == ';' && depth == 0)
				{
					edits.Add
					(
						EndOf(tokens, i),
						tokens.m_Offsets[i + 1] - EndOf(tokens, i),
						line,
						i + 1 == bodyClose ? outer : inner
					);
				}
			}
		}
	} // namespace

	// The `{` of a requires-expression's body goes on its own line, like every block of the standard (Allman); clang-format has
	// no option for this brace. Only the `requires(...) {` form is changed: a body written on one line is also expanded to one
	// statement per line. Macros, strings and ordinary requires clauses are left alone.
	void RequiresBraceOwnLinePass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		[[maybe_unused]] const FormatOptions& options
	)
	{
		const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
		const std::string unit = DetectIndentUnit(source);
		std::string text;

		for (u32 keyword = scope.first; keyword + 2 < count && keyword + 2 < tokens.Count(); ++keyword)
		{
			if (WordAt(source, tokens, keyword) != "requires")
			{
				continue;
			}

			if (PunctuationAt(source, tokens, keyword + 1) != '(')
			{
				continue;
			}

			// A requires-expression stands where a value stands. After `)` or `>` it is a requires-clause and the `{`
			// is the function body, which clang-format already puts on its own line.
			// An ad-hoc constraint `requires requires(T t) {` is a requires-expression after the clause keyword.
			const char beforeKeyword = keyword > 0 ? PunctuationAt(source, tokens, keyword - 1) : NO_PUNCTUATION;
			const bool isPrefixCharacter = REQUIRES_EXPRESSION_PREFIXES.find(beforeKeyword) != std::string_view::npos;
			const std::string_view wordBefore = keyword > 0 ? WordAt(source, tokens, keyword - 1) : std::string_view();
			// `requires requires(...) {`
			const bool isAfterKeyword = wordBefore == "return" || wordBefore == "requires";
			const bool isExpression = (beforeKeyword != NO_PUNCTUATION && isPrefixCharacter) || isAfterKeyword;

			if (!isExpression)
			{
				continue;
			}

			const u32 close = query.FindPartnerBracket(keyword + 1);

			const u32 tokenCount = tokens.Count();

			if (close == INVALID_INDEX || close + 1 >= tokenCount)
			{
				continue;
			}

			if (PunctuationAt(source, tokens, close + 1) != '{')
			{
				continue;
			}

			if (tokens.m_EndLines[close] != tokens.m_Lines[close + 1])
			{
				continue;
			}

			// A body written on one line (`requires(T t) { t.f(); }`) is expanded too: one statement per line.
			const u32 bodyClose = query.FindPartnerBracket(close + 1);

			if (bodyClose == INVALID_INDEX)
			{
				continue;
			}

			if (tokens.m_Lines[bodyClose] == tokens.m_Lines[close + 1])
			{
				ExpandOneLineRequiresBody(source, tokens, keyword, close + 1, bodyClose, unit, edits);

				continue;
			}

			text.assign(source.m_LineEnding);
			text.append(LineIndent(source, tokens.m_Offsets[keyword]));
			edits
				.Add(EndOf(tokens, close), tokens.m_Offsets[close + 1] - EndOf(tokens, close), tokens.m_Lines[close + 1], text);
		}
	}

	namespace
	{
		// ---------------------------------------------------------------------------------------------------------------------
		// expand-initializer
		// ---------------------------------------------------------------------------------------------------------------------
		struct ContainerTraits
		{
			u32 first; // token indexes, inclusive
			u32 last;
		};

		struct ParsedList
		{
			u32 open = INVALID_INDEX;
			u32 close = INVALID_INDEX;
			std::vector<ContainerTraits> m_Elements;
			bool m_HasTrailingComma = false;
			// false: comments inside, template angle brackets, or unbalanced: leave the list alone
			bool m_IsUnderstood = false;
		};

		class InitializerExpander
		{
		public:
			InitializerExpander
			(
				const SourceText& source,
				const TokenTable& tokens,
				const StructureQuery& query,
				const FormatOptions& options,
				EditTable& edits
			)
				: m_Source(source)
				, m_Tokens(tokens)
				, m_Query(query)
				, m_Options(options)
				, m_Edits(edits)
			{
			}

			// Looks at a one-line list; edits it (and the lists inside it) when the rules say it must be multi-line.
			void ExpandIfNeeded(u32 open, std::string_view baseIndent)
			{
				std::vector<u32> listsToExpand;

				if (CollectListsToExpand(open, listsToExpand))
				{
					WriteExpandedList(open, std::string(baseIndent), listsToExpand);
				}
			}

			// A list that is multi-line already and whose elements are all braced lists (`{ a, 1 }, { b, 2 },`): an element
			// that shares its line with the one before it moves to a line of its own, one `{ ... }` per line.
			void SplitPackedElements(u32 open)
			{
				const ParsedList list = Parse(open);

				const std::size_t elementCount = list.m_Elements.size();

				if (!list.m_IsUnderstood || elementCount < 2)
				{
					return;
				}

				for (const ContainerTraits& e : list.m_Elements)
				{
					if (FindChildListOpen(e) == INVALID_INDEX)
					{
						return;
					}
				}

				for (std::size_t k = 1; k < list.m_Elements.size(); ++k)
				{
					const u32 comma = list.m_Elements[k - 1].last + 1;
					const u32 next = list.m_Elements[k].first;

					if (m_Tokens.m_EndLines[comma] != m_Tokens.m_Lines[next])
					{
						continue;
					}

					const std::string lineBreak =
						std::string(m_Source.m_LineEnding) +
						std::string(LineIndent(m_Source, m_Tokens.m_Offsets[comma]));

					ReplaceGap(EndOf(m_Tokens, comma), m_Tokens.m_Offsets[next], m_Tokens.m_Lines[next], lineBreak);
				}
			}

		private:
			const SourceText& m_Source;
			const TokenTable& m_Tokens;
			const StructureQuery& m_Query;
			const FormatOptions& m_Options;
			EditTable& m_Edits;

			bool IsPunct(u32 i, char c) const
			{
				return PunctuationAt(m_Source, m_Tokens, i) == c;
			}

			// Moves `i` to the comma (or the closing bracket at `close`) that ends the element starting at `i`, stepping over
			// bracketed groups. false when the element holds a comment, a directive, a `<`, or an unbalanced bracket.
			bool SkipElement(u32 close, u32& i) const
			{
				while (i < close)
				{
					const char c = PunctuationAt(m_Source, m_Tokens, i);

					if (c == ',')
					{
						break;
					}

					const bool isComment = IsCommentType(m_Tokens.m_Types[i]);

					if (isComment || m_Tokens.m_Types[i] == TokenType::PREPROCESSOR || c == '<')
					{
						return false;
					}

					if (c == '(' || c == '[' || c == '{')
					{
						const u32 match = m_Query.FindPartnerBracket(i);

						if (match == INVALID_INDEX || match >= close)
						{
							return false;
						}

						i = match;
					}

					++i;
				}

				return true;
			}

			ParsedList Parse(u32 open) const
			{
				ParsedList list;
				list.open = open;
				list.close = m_Query.FindPartnerBracket(open);

				if (list.close == INVALID_INDEX || list.close <= open + 1)
				{
					return list; // unbalanced or empty
				}

				u32 i = open + 1;

				while (i < list.close)
				{
					const u32 first = i;

					if (!SkipElement(list.close, i))
					{
						return list; // fail closed
					}

					if (i == first)
					{
						return list; // empty element: `{ , }`
					}

					list.m_Elements.push_back({ first, i - 1 });

					if (i < list.close)
					{
						++i; // the comma
						list.m_HasTrailingComma = i == list.close;
					}
				}

				list.m_IsUnderstood = !list.m_Elements.empty();

				return list;
			}

			bool IsDesignated(const ContainerTraits& element) const
			{
				if (element.last <= element.first)
				{
					return false;
				}

				const bool isDot = IsPunct(element.first, '.');

				return isDot && m_Tokens.m_Types[element.first + 1] == TokenType::IDENTIFIER;
			}

			// The `{` that starts an element's value: `{ ... }` or `.name = { ... }`; INVALID_INDEX when the value is something
			// else.
			u32 FindChildListOpen(const ContainerTraits& e) const
			{
				u32 at = e.first;

				if (IsDesignated(e))
				{
					at = e.first + 2;

					const bool isAtEquals = at <= e.last ? IsPunct(at, '=') : false;

					if (isAtEquals)
					{
						++at;
					}
				}

				if (at > e.last)
				{
					return INVALID_INDEX;
				}

				if (!IsPunct(at, '{'))
				{
					return INVALID_INDEX;
				}

				const u32 partner = m_Query.FindPartnerBracket(at);

				return partner == e.last ? at : INVALID_INDEX;
			}

			// A matrix cell is a plain value: no braces and no designator.
			bool IsPlainCell(const ContainerTraits& cell) const
			{
				if (IsDesignated(cell))
				{
					return false;
				}

				for (u32 t = cell.first; t <= cell.last; ++t)
				{
					if (IsPunct(t, '{'))
					{
						return false;
					}
				}

				return true;
			}

			// A matrix row: a braced list of matrixSize plain cells.
			bool IsMatrixRow(const ContainerTraits& row) const
			{
				const u32 child = IsDesignated(row) ? INVALID_INDEX : FindChildListOpen(row);

				if (child == INVALID_INDEX)
				{
					return false;
				}

				const ParsedList cells = Parse(child);

				const std::size_t cellCount = cells.m_Elements.size();

				if (!cells.m_IsUnderstood || cellCount != m_Options.matrixSize)
				{
					return false;
				}

				for (const ContainerTraits& cell : cells.m_Elements)
				{
					if (!IsPlainCell(cell))
					{
						return false;
					}
				}

				return true;
			}

			// A matrix: matrixSize rows, each a braced list of matrixSize plain values.
			bool IsMatrix(const ParsedList& list) const
			{
				const std::size_t rowCount = list.m_Elements.size();

				if (m_Options.matrixSize < 2 || rowCount != m_Options.matrixSize)
				{
					return false;
				}

				for (const ContainerTraits& row : list.m_Elements)
				{
					if (!IsMatrixRow(row))
					{
						return false;
					}
				}

				return true;
			}

			// Post-order: children first, so a list that holds a list that must expand expands too. Fills `expand` with the
			// '{' of every list that becomes multi-line.
			bool CollectListsToExpand(u32 open, std::vector<u32>& expand) const
			{
				const ParsedList list = Parse(open);

				if (!list.m_IsUnderstood ||
					m_Tokens.m_Lines[list.open] != m_Tokens.m_EndLines[list.close])
				{
					return false; // already multi-line (or not understood)
				}

				if (IsMatrix(list))
				{
					expand.push_back(open);

					return true;
				}

				bool childExpands = false;
				bool hasChild = false;

				for (const ContainerTraits& e : list.m_Elements)
				{
					const u32 child = FindChildListOpen(e);

					if (child != INVALID_INDEX)
					{
						hasChild = true;
						childExpands = CollectListsToExpand(child, expand) || childExpands;
					}
				}

				const bool designated = IsDesignated(list.m_Elements.front());
				const bool hasEnoughFields = list.m_Elements.size() >= m_Options.m_ExpandMinFieldCount;
				const bool isExpandedByShape =
					(designated && (hasEnoughFields || hasChild)) ||
					(m_Options.m_ExpandNestedLists && hasChild);

				if (isExpandedByShape || childExpands)
				{
					expand.push_back(open);

					return true;
				}

				return false;
			}

			void ReplaceGap(u32 begin, u32 end, u32 line, std::string_view replacement)
			{
				m_Edits.Add(begin, end - begin, line, replacement);
			}

			void WriteExpandedList(u32 open, const std::string& base, const std::vector<u32>& expand)
			{
				const ParsedList list = Parse(open);
				const std::string inner = base + std::string(INDENT_WIDTH, ' ');
				const std::string newlineInner = std::string(m_Source.m_LineEnding) + inner;
				const std::string newlineBase = std::string(m_Source.m_LineEnding) + base;
				const u32 line = m_Tokens.m_Lines[open];
				ReplaceGap(EndOf(m_Tokens, open), m_Tokens.m_Offsets[list.m_Elements.front().first], line, newlineInner);

				for (std::size_t k = 0; k + 1 < list.m_Elements.size(); ++k)
				{
					const u32 comma = list.m_Elements[k].last + 1;
					ReplaceGap(EndOf(m_Tokens, comma), m_Tokens.m_Offsets[list.m_Elements[k + 1].first], line, newlineInner);
				}

				const u32 last = list.m_Elements.back().last;
				const u32 from = list.m_HasTrailingComma ? EndOf(m_Tokens, last + 1) : EndOf(m_Tokens, last);

				ReplaceGap(from, m_Tokens.m_Offsets[list.close], line, (list.m_HasTrailingComma ? "" : ",") + newlineBase);

				for (const ContainerTraits& e : list.m_Elements)
				{
					const u32 child = FindChildListOpen(e);

					if (child == INVALID_INDEX)
					{
						continue;
					}

					const bool isExpanding = std::find(expand.begin(), expand.end(), child) != expand.end();

					if (isExpanding)
					{
						WriteExpandedList(child, inner, expand);
					}
				}
			}
		};
	} // namespace

	// A single-line designated initializer with m_ExpandMinFieldCount or more fields, or with a nested list, becomes one field
	// per line with a trailing comma; with m_ExpandNestedLists, so does any list that has a braced list as an element. A
	// matrixSize x matrixSize matrix becomes one row per line; a list that holds a list that expands is expanded too. Nested
	// short lists stay on their field's line (see Docs/Style).
	void ExpandInitializerPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	)
	{
		InitializerExpander expander(source, tokens, query, options, edits);
		const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
		u32 skipUntil = 0;

		for (u32 open = std::max(1u, scope.first); open < count && open < tokens.Count(); ++open)
		{
			if (open < skipUntil)
			{
				continue;
			}

			if (PunctuationAt(source, tokens, open) != '{')
			{
				continue;
			}

			if (query.GetBraceType(open) != StructureTable::BRACE_LIST)
			{
				continue;
			}

			const u32 close = query.FindPartnerBracket(open);

			if (close == INVALID_INDEX)
			{
				continue;
			}

			if (tokens.m_Lines[open] == tokens.m_EndLines[close])
			{
				expander.ExpandIfNeeded(open, LineIndent(source, tokens.m_Offsets[open]));
				skipUntil = close; // everything inside was decided together with this list
			}
			else if (options.m_ExpandNestedLists)
			{
				expander.SplitPackedElements(open);
			}
		}
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// blank-between-blocks
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		bool IsBlockControlKeyword(std::string_view word)
		{
			return word == "if" || word == "for" || word == "while" || word == "switch" || word == "catch";
		}

		// Is the '{' at `open` the body of an if/else/for/while/switch/do/try/catch?
		bool IsControlBody(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, u32 open)
		{
			if (open == 0)
			{
				return false;
			}

			const u32 before = open - 1;

			if (tokens.m_Types[before] == TokenType::IDENTIFIER)
			{
				const std::string_view w = WordAt(source, tokens, before);

				return w == "else" || w == "do" || w == "try";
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

			return IsBlockControlKeyword(WordAt(source, tokens, paren - 1));
		}
	} // namespace

	// A blank line after the closing brace of an if/else/for/while/switch/try block when another statement follows in the
	// same scope. "Unrelated" cannot be known from tokens, so every control block counts.
	void BlankBetweenBlocksPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		[[maybe_unused]] const FormatOptions& options
	)
	{
		const u32 tokenCount = tokens.Count();
		const u32 count = scope.last == INVALID_INDEX ? tokenCount : scope.last;

		for (u32 close = std::max(1u, scope.first); close < count && close < tokenCount; ++close)
		{
			if (PunctuationAt(source, tokens, close) != '}')
			{
				continue;
			}

			const u32 open = query.FindPartnerBracket(close);

			if (open == INVALID_INDEX)
			{
				continue;
			}

			if (query.GetBraceType(open) != StructureTable::BRACE_BLOCK)
			{
				continue;
			}

			if (!IsControlBody(source, tokens, query, open))
			{
				continue;
			}

			// The next token that is not a comment on the same line as the brace.
			u32 lastOnLine = close;
			u32 next = close + 1;

			while (next < tokenCount)
			{
				const bool isComment = IsCommentType(tokens.m_Types[next]);

				if (!isComment || tokens.m_Lines[next] != tokens.m_EndLines[lastOnLine])
				{
					break;
				}

				lastOnLine = next;
				++next;
			}

			if (next >= tokenCount)
			{
				continue;
			}

			if (tokens.m_Lines[next] <= tokens.m_EndLines[lastOnLine])
			{
				continue; // `} else`, `} while`, `});`: same line
			}

			if (tokens.m_Lines[next] - tokens.m_EndLines[lastOnLine] >= 2)
			{
				continue; // a blank line is already there
			}

			const char c = PunctuationAt(source, tokens, next);
			const std::string_view w = WordAt(source, tokens, next);

			if (c == '}' ||
				c == ')' ||
				c == ']' ||
				c == ',' ||
				c == ';' ||
				w == "else" ||
				w == "catch" ||
				w == "case" ||
				w == "default" ||
				tokens.m_Types[next] == TokenType::PREPROCESSOR)
			{
				continue; // end of scope, a continuation, or a label
			}

			// Insert after the line break that ends the brace's line.
			std::size_t at = EndOf(tokens, lastOnLine);
			const std::size_t textSize = source.m_Text.size();

			while (at < textSize && source.m_Text[at] != '\n')
			{
				++at;
			}

			if (at >= textSize)
			{
				continue;
			}

			edits.Add(static_cast<u32>(at + 1), 0, tokens.m_EndLines[lastOnLine], source.m_LineEnding);
		}
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// constructor-empty-body
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		// A control keyword before `(` is never the name of a member initializer.
		bool IsControlWord(std::string_view word)
		{
			return word == "if" || word == "for" || word == "while" || word == "switch" || word == "catch" || word == "return";
		}

		// `Base<int>(x)`: walks back from the `>` at `name` to the matching `<` and moves `name` to the token before it.
		// false when something that is not part of an argument list ends the walk.
		bool SkipTemplateArgumentsBackwards(const SourceText& source, const TokenTable& tokens, u32& name)
		{
			u32 depth = 0;
			u32 walk = name;

			for (;;)
			{
				const char c = PunctuationAt(source, tokens, walk);
				depth += c == '>' ? 1 : 0;
				depth -= c == '<' ? 1 : 0;

				if (depth == 0)
				{
					break;
				}

				if (walk == 0 || c == ';' || c == '{' || c == '}' || c == '(' || c == ')')
				{
					return false;
				}

				--walk;
			}

			if (walk == 0)
			{
				return false;
			}

			name = walk - 1;

			return true;
		}

		// Finds the first token of the initializer name whose `)` or `}` is at `end` (`ns::Base<int>(x)` gives `ns`). false when
		// the tokens there are not an initializer.
		bool FindInitializerName
		(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 end,
			u32& name
		)
		{
			const char closeChar = PunctuationAt(source, tokens, end);

			if (closeChar != ')' && closeChar != '}')
			{
				return false;
			}

			const u32 partner = query.FindPartnerBracket(end);

			if (partner == INVALID_INDEX || partner < 2)
			{
				return false;
			}

			name = partner - 1;

			if (PunctuationAt(source, tokens, name) == '>')
			{
				const bool isSkipped = SkipTemplateArgumentsBackwards(source, tokens, name);

				if (!isSkipped)
				{
					return false;
				}
			}

			if (tokens.m_Types[name] != TokenType::IDENTIFIER)
			{
				return false;
			}

			if (IsControlWord(WordAt(source, tokens, name)))
			{
				return false;
			}

			while (name >= 2)
			{
				const char colonBefore = PunctuationAt(source, tokens, name - 1);
				const char colonBeforeThat = PunctuationAt(source, tokens, name - 2);

				if (colonBefore != ':' || colonBeforeThat != ':')
				{
					break;
				}

				name -= 2; // `ns::Name`

				if (name > 0 && tokens.m_Types[name - 1] == TokenType::IDENTIFIER)
				{
					--name;
				}
			}

			return name >= 2;
		}

		// How many member or base initializers end right before the `{` at `open` (`: a(1), b(2) {`)? 0 when the tokens in front
		// of the brace are not a constructor initializer list. Each initializer is `Name(...)` or `Name{...}`, possibly
		// qualified or with template arguments, and the list starts with a single `:` after the `)` of the parameter list.
		// `colon` receives the token index of that `:`.
		u32 CountInitializers
		(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 open,
			u32& colon
		)
		{
			u32 count = 0;
			u32 end = open - 1;

			for (;;)
			{
				u32 name = 0;

				if (!FindInitializerName(source, tokens, query, end, name))
				{
					return 0;
				}

				++count;
				const u32 separator = name - 1;
				const char c = PunctuationAt(source, tokens, separator);

				if (c == ',')
				{
					end = separator - 1;
					continue;
				}

				if (c != ':')
				{
					return 0;
				}

				if (PunctuationAt(source, tokens, separator - 1) == ':')
				{
					return 0;
				}

				// The `)` of the parameter list (or `noexcept`) stands before the colon; `public:`, `case 1:` and `?:` do not qualify.
				const u32 beforeColon = separator - 1;
				const char punctuationBeforeColon = PunctuationAt(source, tokens, beforeColon);
				const std::string_view wordBeforeColon = WordAt(source, tokens, beforeColon);

				if (punctuationBeforeColon != ')' && wordBeforeColon != "noexcept")
				{
					return 0;
				}

				colon = separator;

				return count;
			}
		}

		// Rewrites the text between two tokens when it is not `wanted` already.
		void SetGap
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 left,
			u32 right,
			std::string_view wanted,
			EditTable& edits
		)
		{
			const u32 begin = EndOf(tokens, left);

			if (source.m_Text.substr(begin, tokens.m_Offsets[right] - begin) != wanted)
			{
				edits.Add(begin, tokens.m_Offsets[right] - begin, tokens.m_Lines[right], wanted);
			}
		}
	} // namespace

	// A constructor with an initializer list and an empty body: two or more initializers put `{` and `}` on lines of their
	// own at the constructor's indentation, exactly one initializer puts ` {}` on the initializer's line.
	// A body with anything inside, a comment included, is left alone, and so is an `{}` that does not follow an initializer list.
	void ConstructorEmptyBodyPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		[[maybe_unused]] const FormatOptions& options
	)
	{
		const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
		std::string lineStart;

		for (u32 open = std::max(3u, scope.first); open + 1 < count && open + 1 < tokens.Count(); ++open)
		{
			if (PunctuationAt(source, tokens, open) != '{')
			{
				continue;
			}

			if (PunctuationAt(source, tokens, open + 1) != '}')
			{
				continue;
			}

			u32 colon = INVALID_INDEX;
			const u32 initializers = CountInitializers(source, tokens, query, open, colon);

			if (initializers == 0)
			{
				continue;
			}

			if (initializers == 1)
			{
				SetGap(source, tokens, open - 1, open, " ", edits);
				SetGap(source, tokens, open, open + 1, "", edits);
				continue;
			}

			lineStart.assign(source.m_LineEnding);
			lineStart.append(LineIndent(source, tokens.m_Offsets[colon - 1]));
			SetGap(source, tokens, open - 1, open, lineStart, edits);
			SetGap(source, tokens, open, open + 1, lineStart, edits);
		}
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// token-paste-spaces
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		bool IsBlank(char c)
		{
			return c == ' ' || c == '\t';
		}

		// Index just past the quoted literal that starts at `at` (a `"` or `'`); the end of the text when it is not closed.
		std::size_t SkipQuotedLiteral(std::string_view text, std::size_t at)
		{
			const char quote = text[at];

			for (std::size_t i = at + 1; i < text.size(); ++i)
			{
				if (text[i] == '\\')
				{
					++i; // an escaped character, including a quote
				}
				else if (text[i] == quote)
				{
					return i + 1;
				}
				else if (text[i] == '\n')
				{
					return i; // an unclosed literal ends at the line
				}
			}

			return text.size();
		}

		// Index just past the `//` comment that starts at `at`; a backslash before the line break continues it.
		std::size_t SkipLineComment(std::string_view text, std::size_t at)
		{
			for (std::size_t i = at; i < text.size(); ++i)
			{
				if (text[i] == '\n')
				{
					std::size_t before = i;

					if (before > at && text[before - 1] == '\r')
					{
						--before;
					}

					if (before == at || text[before - 1] != '\\')
					{
						return i;
					}
				}
			}

			return text.size();
		}

		// A directive that names a file, not a macro: a `##` in its text is part of a path.
		bool IsIncludeDirective(std::string_view directive)
		{
			std::size_t at = 1; // after the `#`
			const std::size_t directiveSize = directive.size();

			while (at < directiveSize)
			{
				const bool isBlank = IsBlank(directive[at]);

				if (!isBlank)
				{
					break;
				}

				++at;
			}

			const bool isInclude = directive.compare(at, 7, "include") == 0;
			const bool isImport = directive.compare(at, 6, "import") == 0;

			return isInclude || isImport;
		}

		// Fixes the spaces around the `##` at `at` in the directive held by token `index`; returns the position of the last
		// blank after it, so the caller continues behind the operator.
		std::size_t SpaceTokenPaste
		(
			const TokenTable& tokens,
			u32 index,
			std::string_view directive,
			std::size_t at,
			EditTable& edits
		)
		{
			std::size_t left = at;

			while (left > 0)
			{
				const bool isBlank = IsBlank(directive[left - 1]);

				if (!isBlank)
				{
					break;
				}

				--left;
			}

			std::size_t right = at + 2;
			const std::size_t directiveSize = directive.size();

			while (right < directiveSize)
			{
				const bool isBlank = IsBlank(directive[right]);

				if (!isBlank)
				{
					break;
				}

				++right;
			}

			const bool startsLine = left == 0 || directive[left - 1] == '\n';
			const bool endsLine =
				right >= directiveSize || directive[right] == '\n' || directive[right] == '\r' || directive[right] == '\\';
			const bool isSingleSpaceBefore = directive.substr(left, at - left) == " ";
			const bool isSingleSpaceAfter = directive.substr(at + 2, right - at - 2) == " ";

			if (!startsLine && !isSingleSpaceBefore)
			{
				edits.Add
				(
					tokens.m_Offsets[index] + static_cast<u32>(left),
					static_cast<u32>(at - left),
					tokens.m_Lines[index],
					" "
				);
			}

			if (!endsLine && !isSingleSpaceAfter)
			{
				edits.Add
				(
					tokens.m_Offsets[index] + static_cast<u32>(at + 2),
					static_cast<u32>(right - at - 2),
					tokens.m_Lines[index],
					" "
				);
			}

			return right - 1;
		}

		// Walks one directive and spaces every `##` that is outside strings, character literals and comments.
		void SpaceTokenPastesInDirective(const TokenTable& tokens, u32 index, std::string_view directive, EditTable& edits)
		{
			const std::size_t directiveSize = directive.size();

			for (std::size_t at = 1; at < directiveSize; ++at)
			{
				const char c = directive[at];
				const char next = at + 1 < directiveSize ? directive[at + 1] : '\0';

				if (c == '"' || c == '\'')
				{
					at = SkipQuotedLiteral(directive, at) - 1;
				}
				else if (c == '/' && next == '/')
				{
					at = SkipLineComment(directive, at) - 1;
				}
				else if (c == '/' && next == '*')
				{
					const std::size_t end = directive.find("*/", at + 2);
					at = end == std::string_view::npos ? directive.size() : end + 1;
				}
				else if (c == '#' && next == '#')
				{
					at = SpaceTokenPaste(tokens, index, directive, at, edits);
				}
			}
		}
	} // namespace

	// `left##right` and `left ##  right` in a preprocessor line become `left ## right`: clang-format writes
	// the operator without spaces. Strings, character literals and comments are skipped; `#` (stringify) is not touched; a
	// `##` that starts or ends a continuation line keeps the line break and only the other side gets its space.
	void TokenPasteSpacesPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		[[maybe_unused]] const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		[[maybe_unused]] const FormatOptions& options
	)
	{
		const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;

		for (u32 i = scope.first; i < count && i < tokens.Count(); ++i)
		{
			if (tokens.m_Types[i] != TokenType::PREPROCESSOR)
			{
				continue;
			}

			const std::string_view directive = source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]);

			if (IsIncludeDirective(directive))
			{
				continue;
			}

			SpaceTokenPastesInDirective(tokens, i, directive, edits);
		}
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// move-anonymous-namespace
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		enum class BraceScope : u8
		{
			OTHER, // function, class, initializer, control block ...
			NAMED_NAMESPACE,
			ANONYMOUS_NAMESPACE,
		};

		// What the '{' at token `open` opens: `namespace {`, `namespace a::b {` or anything else. Returns the index of the
		// `namespace` keyword through `keyword` when it is a namespace.
		BraceScope ClassifyBrace(const SourceText& source, const TokenTable& tokens, u32 open, u32& keyword)
		{
			if (open == 0)
			{
				return BraceScope::OTHER;
			}

			u32 i = open - 1;

			if (WordAt(source, tokens, i) == "namespace")
			{
				keyword = i;

				return BraceScope::ANONYMOUS_NAMESPACE;
			}

			// namespace a::b::c  -> identifiers and ':' back to the keyword.
			for (;;)
			{
				const char punctuation = PunctuationAt(source, tokens, i);

				if (tokens.m_Types[i] != TokenType::IDENTIFIER && punctuation != ':')
				{
					break;
				}

				if (WordAt(source, tokens, i) == "namespace")
				{
					keyword = i;

					return BraceScope::NAMED_NAMESPACE;
				}

				if (i == 0)
				{
					break;
				}

				--i;
			}

			return BraceScope::OTHER;
		}

		// Where the code of the line holding `at` may begin: on the first line, after a byte order mark.
		std::size_t LineStart(const SourceText& source, std::size_t at)
		{
			while (at > 0 && source.m_Text[at - 1] != '\n')
			{
				--at;
			}

			return std::max(at, toolscommon::ByteOrderMarkLength(source.m_Text));
		}

		// Start of the line holding `at`, moved up over the `//` comment lines directly above it (a comment that describes the block).
		std::size_t StartWithLeadingComments(const SourceText& source, std::size_t at)
		{
			std::size_t start = LineStart(source, at);

			while (start > toolscommon::ByteOrderMarkLength(source.m_Text))
			{
				const std::size_t above = LineStart(source, start - 1);
				std::size_t first = above;

				while (first < start &&
					(source.m_Text[first] == ' ' || source.m_Text[first] == '\t'))
				{
					++first;
				}

				if (source.m_Text.compare(first, 2, "//") != 0)
				{
					break;
				}

				start = above;
			}

			return start;
		}

		bool OnlyIndentBefore(const SourceText& source, std::size_t at)
		{
			for (std::size_t i = LineStart(source, at); i < at; ++i)
			{
				if (source.m_Text[i] != ' ' && source.m_Text[i] != '\t')
				{
					return false;
				}
			}

			return true;
		}

		// Whether the line that starts at `lineStart` begins inside a token (a raw string, a block comment, a directive) or
		// continues the line before it: its leading blanks then belong to the text and stay.
		bool KeepsLeadingBlanks(const SourceText& source, const TokenTable& tokens, std::size_t lineStart)
		{
			const u32* offsets = tokens.m_Offsets.begin();
			const std::size_t after =
				static_cast<std::size_t>(std::lower_bound(offsets, offsets + tokens.Count(), lineStart) - offsets);

			const std::size_t endOfPrevious = after > 0 ? EndOf(tokens, static_cast<u32>(after - 1)) : 0;

			if (after > 0 && endOfPrevious > lineStart)
			{
				return true;
			}

			// the line break before this line
			std::size_t previousEnd = lineStart > 0 ? lineStart - 1 : 0;

			if (previousEnd > 0 && source.m_Text[previousEnd - 1] == '\r')
			{
				--previousEnd;
			}

			return previousEnd > 0 && source.m_Text[previousEnd - 1] == '\\';
		}

		// The source from `begin` to `end` with up to `width` leading blanks taken off every line whose blanks are only layout.
		std::string Dedent
		(
			const SourceText& source,
			const TokenTable& tokens,
			std::size_t begin,
			std::size_t end,
			std::size_t width
		)
		{
			const std::string_view text = source.m_Text;
			std::string out;
			out.reserve(end - begin);
			std::size_t i = begin;

			while (i < end)
			{
				const std::size_t toSkip = KeepsLeadingBlanks(source, tokens, i) ? 0 : width;
				std::size_t skipped = 0;

				while (skipped < toSkip && i < end && (text[i] == ' ' || text[i] == '\t'))
				{
					++i;
					++skipped;
				}

				while (i < end && text[i] != '\n')
				{
					out += text[i++];
				}

				if (i < end)
				{
					out += text[i++];
				}
			}

			return out;
		}

		// The nearest token before `i` that is not a comment, or INVALID_INDEX.
		u32 PreviousCodeToken(const TokenTable& tokens, u32 i)
		{
			while (i != INVALID_INDEX && i > 0)
			{
				--i;

				if (!IsCommentType(tokens.m_Types[i]))
				{
					return i;
				}
			}

			return INVALID_INDEX;
		}

		// The nearest token after `i` that is not a comment, or INVALID_INDEX.
		u32 NextCodeToken(const TokenTable& tokens, u32 i)
		{
			for (++i; i < tokens.Count(); ++i)
			{
				if (!IsCommentType(tokens.m_Types[i]))
				{
					return i;
				}
			}

			return INVALID_INDEX;
		}

		char PunctuationOrNone(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			return i == INVALID_INDEX ? '\0' : PunctuationAt(source, tokens, i);
		}

		std::string_view WordOrNone(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			return i == INVALID_INDEX ? std::string_view() : WordAt(source, tokens, i);
		}

		// Whether the name at `i` is looked up where it is written: not a member (`.x`, `->x`) and not qualified (`a::x`).
		bool IsUnqualifiedName(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			const u32 previous = PreviousCodeToken(tokens, i);
			const char before = PunctuationOrNone(source, tokens, previous);

			if (before == '.')
			{
				return false;
			}

			if (before != ':' && before != '>')
			{
				return true;
			}

			const char first = PunctuationOrNone(source, tokens, PreviousCodeToken(tokens, previous));

			return !(before == ':' && first == ':') && !(before == '>' && first == '-');
		}

		// Words that stand where a declared name could, without naming anything a namespace declares.
		constexpr std::string_view NEVER_DECLARED_NAMES[] =
		{
			"__attribute__",
			"__declspec",
			"alignas",
			"alignof",
			"auto",
			"bool",
			"char",
			"class",
			"concept",
			"const",
			"constexpr",
			"decltype",
			"double",
			"enum",
			"explicit",
			"extern",
			"final",
			"float",
			"friend",
			"inline",
			"int",
			"long",
			"namespace",
			"noexcept",
			"operator",
			"requires",
			"short",
			"signed",
			"sizeof",
			"static",
			"static_assert",
			"struct",
			"template",
			"typedef",
			"typename",
			"union",
			"unsigned",
			"using",
			"virtual",
			"void",
		};

		// What the walk knows about the statement it is in, written directly in a namespace body.
		struct NamespaceStatement
		{
			u32 m_ParenDepth = 0;
			bool m_IsUsing = false; // `using ...;`
		};

		// Whether the identifier at `i`, written directly in a namespace body, looks like a name that body declares. There is no
		// parser here, so a doubtful case counts as declared: the cost is a block that stays where it is.
		bool LooksLikeDeclaredName
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 i,
			const NamespaceStatement& statement
		)
		{
			const std::string_view word = WordAt(source, tokens, i);

			if (std::find(std::begin(NEVER_DECLARED_NAMES), std::end(NEVER_DECLARED_NAMES), word) !=
				std::end(NEVER_DECLARED_NAMES))
			{
				return false;
			}

			const u32 previous = PreviousCodeToken(tokens, i);
			const u32 next = NextCodeToken(tokens, i);
			const char before = PunctuationOrNone(source, tokens, previous);
			const char after = PunctuationOrNone(source, tokens, next);
			const char afterThat = after == ':' ? PunctuationOrNone(source, tokens, NextCodeToken(tokens, next)) : '\0';
			const bool isQualifier = after == ':' && afterThat == ':';

			if (before == '*' && after == ')')
			{
				return true; // `typedef void (*Callback)(int);`
			}

			if (statement.m_ParenDepth > 0 || isQualifier)
			{
				return false;
			}

			if (statement.m_IsUsing && after == ';')
			{
				return true; // `using other::Name;`
			}

			const std::string_view previousWord = WordOrNone(source, tokens, previous);

			if (previousWord == "struct" ||
				previousWord == "class" ||
				previousWord == "union" ||
				previousWord == "enum" ||
				previousWord == "concept" ||
				previousWord == "namespace")
			{
				return true;
			}

			if (before == '=')
			{
				return false;
			}

			if (!IsUnqualifiedName(source, tokens, i))
			{
				return false;
			}

			return after == '(' || after == ';' || after == '=' || after == '{' || after == '[' || after == ':';
		}

		// Whether the '{' at `open` is the body of an unscoped enum, whose enumerators belong to the namespace around it.
		bool OpensUnscopedEnum(const SourceText& source, const TokenTable& tokens, u32 open)
		{
			for (u32 i = PreviousCodeToken(tokens, open); i != INVALID_INDEX; i = PreviousCodeToken(tokens, i))
			{
				const char c = PunctuationAt(source, tokens, i);

				if (c == ';' || c == '{' || c == '}' || c == ')')
				{
					break;
				}

				if (WordAt(source, tokens, i) == "enum")
				{
					const std::string_view next = WordOrNone(source, tokens, NextCodeToken(tokens, i));

					return next != "class" && next != "struct";
				}
			}

			return false;
		}

		// The word of a preprocessor line: "if", "ifdef", "endif", "include", ...
		std::string_view DirectiveName(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			const std::string_view line = source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]);

			const std::size_t begin = line.find_first_not_of(" \t", 1);

			if (begin == std::string_view::npos)
			{
				return {};
			}

			std::size_t end = begin;

			const std::size_t lineSize = line.size();

			while (end < lineSize && line[end] >= 'a' && line[end] <= 'z')
			{
				++end;
			}

			return line.substr(begin, end - begin);
		}

		// Whether the block can leave its place without leaving an `#if` branch: no directive between the outer namespace and
		// the block (it could be a guard, or a macro the block needs), and every conditional inside the block closes inside it.
		bool IsFreeOfOutsideDirectives
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 outerKeyword,
			u32 blockKeyword,
			u32 close
		)
		{
			for (u32 i = outerKeyword; i < blockKeyword; ++i)
			{
				if (tokens.m_Types[i] == TokenType::PREPROCESSOR)
				{
					return false;
				}
			}

			u32 depth = 0;

			for (u32 i = blockKeyword; i < close; ++i)
			{
				if (tokens.m_Types[i] != TokenType::PREPROCESSOR)
				{
					continue;
				}

				const std::string_view name = DirectiveName(source, tokens, i);

				const bool isIfDirective = name.starts_with("if");
				const bool isElseDirective = name.starts_with("el");

				if (isIfDirective)
				{
					++depth;
				}
				else if (name == "endif" || isElseDirective)
				{
					if (depth == 0)
					{
						return false;
					}

					depth -= name == "endif" ? 1 : 0;
				}
			}

			return depth == 0;
		}

		// Whether the block between the tokens `blockKeyword` and `close` looks up one of `names` where it is written.
		bool UsesAnyName
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 blockKeyword,
			u32 close,
			const std::set<std::string_view>& names
		)
		{
			for (u32 i = blockKeyword + 1; i < close; ++i)
			{
				if (tokens.m_Types[i] != TokenType::IDENTIFIER)
				{
					continue;
				}

				if (!names.contains(WordAt(source, tokens, i)))
				{
					continue;
				}

				if (IsUnqualifiedName(source, tokens, i))
				{
					return true;
				}
			}

			return false;
		}

		struct NamespaceFrame
		{
			BraceScope m_Scope = BraceScope::OTHER;
			u32 m_Keyword = INVALID_INDEX; // the `namespace` token
			bool m_IsUnscopedEnum = false;
			// anonymous namespace: what it declares, visible only there if it stays
			std::vector<std::string_view> m_HeldNames;
		};
	} // namespace

	namespace
	{
		// The end of the block that closes at the `}` at token `close`: after a trailing `// namespace` comment, the line break
		// included.
		std::size_t BlockEndOffset(const SourceText& source, const TokenTable& tokens, u32 close)
		{
			u32 last = close;

			const u32 tokenCount = tokens.Count();

			while (last + 1 < tokenCount &&
				tokens.m_Types[last + 1] == TokenType::LINE_COMMENT &&
				tokens.m_Lines[last + 1] == tokens.m_EndLines[close])
			{
				++last;
			}

			std::size_t blockEnd = EndOf(tokens, last);
			const std::size_t textSize = source.m_Text.size();

			while (blockEnd < textSize && source.m_Text[blockEnd] != '\n')
			{
				++blockEnd;
			}

			return std::min(blockEnd + 1, textSize);
		}

		// Where the removal of a block that ends at `blockEnd` stops: one blank line after the block goes with it.
		std::size_t RemovalEndOffset(const SourceText& source, std::size_t blockEnd)
		{
			const bool isInText = blockEnd < source.m_Text.size();
			const bool isCrLf = isInText ? source.m_Text.compare(blockEnd, 2, "\r\n") == 0 : false;

			if (isInText && (source.m_Text[blockEnd] == '\n' || isCrLf))
			{
				return blockEnd + (source.m_Text[blockEnd] == '\r' ? 2 : 1);
			}

			return blockEnd;
		}

		// Walks the tokens once, tracks which braces are namespace bodies, and moves each anonymous namespace that sits inside a
		// named one in front of the outermost named namespace.
		class AnonymousNamespaceMover
		{
		public:
			AnonymousNamespaceMover(const SourceText& source, const TokenTable& tokens, TokenRange scope, EditTable& edits)
				: m_Source(source)
				, m_Tokens(tokens)
				, m_ScopeFirst(scope.first)
				, m_Count(std::min(scope.last == INVALID_INDEX ? tokens.Count() : scope.last, tokens.Count()))
				, m_Edits(edits)
			{
			}

			void Run()
			{
				for (u32 i = 0; i < m_Tokens.Count(); ++i)
				{
					const char c = PunctuationAt(m_Source, m_Tokens, i);
					const bool hasFrames = !m_Stack.empty();
					const bool isInUnscopedEnum = IsInUnscopedEnum();

					if (c == '{')
					{
						OpenBrace(i);
					}
					else if (c == '}' && hasFrames)
					{
						CloseBrace(i);
					}
					else if (IsInNamespaceBody())
					{
						ScanNamespaceBodyToken(i, c);
					}
					else if (isInUnscopedEnum && m_Tokens.m_Types[i] == TokenType::IDENTIFIER)
					{
						ScanEnumerator(i);
					}
				}
			}

		private:
			const SourceText& m_Source;
			const TokenTable& m_Tokens;
			u32 m_ScopeFirst;
			u32 m_Count;
			EditTable& m_Edits;
			std::vector<NamespaceFrame> m_Stack;
			// how many open braces are not namespace bodies
			u32 m_OtherDepth = 0;
			// declared in a named namespace so far, and staying there
			std::set<std::string_view> m_NamespaceNames;
			// `using namespace` in a named namespace: any name could come from it
			bool m_HasUsingDirective = false;
			NamespaceStatement m_Statement;

			// Directly inside namespaces only (and inside at least one).
			bool IsInNamespaceBody() const
			{
				const bool hasFrames = !m_Stack.empty();

				return hasFrames && m_OtherDepth == 0;
			}

			// Directly inside the braces of an unscoped enum that stands in namespaces only.
			bool IsInUnscopedEnum() const
			{
				if (m_Stack.empty())
				{
					return false;
				}

				const bool isUnscopedEnum = m_Stack.back().m_IsUnscopedEnum;

				return isUnscopedEnum && m_OtherDepth == 1;
			}

			// Where a name declared at the current position goes: the nearest anonymous namespace holds it, else a named one
			// keeps it; at file scope it stays visible wherever a block moves.
			void Declare(std::string_view name)
			{
				for (std::size_t k = m_Stack.size(); k-- > 0;)
				{
					if (m_Stack[k].m_Scope == BraceScope::ANONYMOUS_NAMESPACE)
					{
						m_Stack[k].m_HeldNames.push_back(name);

						return;
					}

					if (m_Stack[k].m_Scope == BraceScope::NAMED_NAMESPACE)
					{
						m_NamespaceNames.insert(name);

						return;
					}
				}
			}

			void OpenBrace(u32 i)
			{
				NamespaceFrame frame;
				frame.m_Scope = ClassifyBrace(m_Source, m_Tokens, i, frame.m_Keyword);
				frame.m_IsUnscopedEnum = frame.m_Scope == BraceScope::OTHER && OpensUnscopedEnum(m_Source, m_Tokens, i);

				m_OtherDepth += frame.m_Scope == BraceScope::OTHER ? 1 : 0;

				m_Stack.push_back(std::move(frame));
				m_Statement = {};
			}

			// The `namespace` keyword of the outermost named namespace around the current position, or INVALID_INDEX.
			u32 OutermostNamedKeyword() const
			{
				for (const NamespaceFrame& frame : m_Stack)
				{
					if (frame.m_Scope == BraceScope::NAMED_NAMESPACE)
					{
						return frame.m_Keyword;
					}
				}

				return INVALID_INDEX;
			}

			bool IsInsideAnonymousNamespace() const
			{
				return std::any_of
				(
					m_Stack.begin(),
					m_Stack.end(),
					[](const NamespaceFrame& f) { return f.m_Scope == BraceScope::ANONYMOUS_NAMESPACE; }
				);
			}

			// Whether the anonymous namespace `frame`, closed by the `}` at `close`, may move to the front of the namespace whose
			// keyword is `outerKeyword`: the outermost anonymous block that sits inside a named namespace and in namespaces
			// only (a nested one moves with it).
			bool CanMove(const NamespaceFrame& frame, u32 outerKeyword, u32 close) const
			{
				if (outerKeyword == INVALID_INDEX)
				{
					return false;
				}

				if (m_OtherDepth != 0)
				{
					return false;
				}

				if (IsInsideAnonymousNamespace())
				{
					return false;
				}

				if (frame.m_Keyword < m_ScopeFirst || frame.m_Keyword >= m_Count)
				{
					return false;
				}

				if (!OnlyIndentBefore(m_Source, m_Tokens.m_Offsets[frame.m_Keyword]))
				{
					return false;
				}

				if (!IsFreeOfOutsideDirectives(m_Source, m_Tokens, outerKeyword, frame.m_Keyword, close))
				{
					return false;
				}

				if (m_HasUsingDirective)
				{
					return false;
				}

				return !UsesAnyName(m_Source, m_Tokens, frame.m_Keyword, close, m_NamespaceNames);
			}

			// Cuts the block (leading comment lines, the namespace up to its closing brace at `close`, a trailing comment and the
			// line break) and pastes it, dedented, in front of the outer namespace.
			void MoveBlock(u32 keyword, u32 outerKeyword, u32 close)
			{
				const std::size_t keywordOffset = m_Tokens.m_Offsets[keyword];
				const std::size_t blockStart = StartWithLeadingComments(m_Source, keywordOffset);
				const std::size_t blockEnd = BlockEndOffset(m_Source, m_Tokens, close);
				const std::size_t removeEnd = RemovalEndOffset(m_Source, blockEnd);
				const std::size_t indent = keywordOffset - LineStart(m_Source, keywordOffset);
				std::string moved = Dedent(m_Source, m_Tokens, blockStart, blockEnd, indent);
				// a blank line between the moved block and what follows
				moved += m_Source.m_LineEnding;
				const u32 line = m_Tokens.m_Lines[keyword];
				m_Edits.Add(static_cast<u32>(blockStart), static_cast<u32>(removeEnd - blockStart), line, "");

				m_Edits.Add
				(
					static_cast<u32>(StartWithLeadingComments(m_Source, m_Tokens.m_Offsets[outerKeyword])),
					0,
					line,
					moved
				);
			}

			void CloseBrace(u32 i)
			{
				const NamespaceFrame frame = std::move(m_Stack.back());
				m_Stack.pop_back();
				m_OtherDepth -= frame.m_Scope == BraceScope::OTHER ? 1 : 0;
				m_Statement = {};

				if (frame.m_Scope != BraceScope::ANONYMOUS_NAMESPACE)
				{
					return;
				}

				const u32 outerKeyword = OutermostNamedKeyword();

				if (!CanMove(frame, outerKeyword, i))
				{
					for (const std::string_view name : frame.m_HeldNames)
					{
						Declare(name);
					}

					return;
				}

				MoveBlock(frame.m_Keyword, outerKeyword, i);
			}

			// A `using` in a statement of a namespace body; `using namespace` inside a named namespace could bring in any name.
			void NoteUsing(u32 i)
			{
				m_Statement.m_IsUsing = true;
				const bool isInNamed = std::any_of
				(
					m_Stack.begin(),
					m_Stack.end(),
					[](const NamespaceFrame& f) { return f.m_Scope == BraceScope::NAMED_NAMESPACE; }
				);

				m_HasUsingDirective = m_HasUsingDirective ||
					(isInNamed &&
						WordOrNone(m_Source, m_Tokens, NextCodeToken(m_Tokens, i)) == "namespace");
			}

			// A token written directly in a namespace body: tracks the statement and records the names it declares.
			void ScanNamespaceBodyToken(u32 i, char c)
			{
				if (c == '(')
				{
					++m_Statement.m_ParenDepth;
				}
				else if (c == ')' && m_Statement.m_ParenDepth > 0)
				{
					--m_Statement.m_ParenDepth;
				}
				else if (c == ';' && m_Statement.m_ParenDepth == 0)
				{
					m_Statement = {};
				}
				else if (WordAt(m_Source, m_Tokens, i) == "using")
				{
					NoteUsing(i);
				}
				else if (m_Tokens.m_Types[i] == TokenType::IDENTIFIER)
				{
					const bool isDeclaredName = LooksLikeDeclaredName(m_Source, m_Tokens, i, m_Statement);

					if (isDeclaredName)
					{
						Declare(WordAt(m_Source, m_Tokens, i));
					}
				}
			}

			// An identifier directly inside an unscoped enum: an enumerator belongs to the namespace around it.
			void ScanEnumerator(u32 i)
			{
				const char before = PunctuationOrNone(m_Source, m_Tokens, PreviousCodeToken(m_Tokens, i));

				if (before == '{' || before == ',')
				{
					Declare(WordAt(m_Source, m_Tokens, i));
				}
			}
		};
	} // namespace

	// A `namespace { ... }` inside a named namespace moves in front of the outermost named namespace.
	// Why: the standard keeps the anonymous namespace at the top of a .cpp, outside the named one (see Docs/Style).
	//
	// Nothing moves:
	//   - When the file has no named namespace around the block.
	//   - After the move the block is at file scope, so a second run finds nothing.
	//
	// A block stays when moving it could change the program:
	//   - A preprocessor line lies between it and the outer namespace, or a conditional crosses its braces.
	//   - It looks up a name that this file declares in a named namespace before it.
	//
	// Limits:
	//   - Names a header declares in that namespace cannot be seen here: the compiler reports those.
	void MoveAnonymousNamespacePass
	(
		const SourceText& source,
		const TokenTable& tokens,
		[[maybe_unused]] const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		[[maybe_unused]] const FormatOptions& options
	)
	{
		AnonymousNamespaceMover(source, tokens, scope, edits).Run();
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// template-args-own-line
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		// The `>` that closes the template argument list opened by the `<` at `open`, or INVALID_INDEX when the tokens do not
		// look like one (a statement end, a closing bracket or a preprocessor line comes first).
		u32 FindTemplateClose(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, u32 open)
		{
			u32 depth = 1;

			for (u32 i = open + 1; i < tokens.Count(); ++i)
			{
				if (IsCommentType(tokens.m_Types[i]))
				{
					continue;
				}

				if (tokens.m_Types[i] == TokenType::PREPROCESSOR)
				{
					return INVALID_INDEX;
				}

				const char c = PunctuationAt(source, tokens, i);
				const char previousPunctuation = c == '>' ? PunctuationAt(source, tokens, i - 1) : '\0';

				if (c == '(' || c == '[' || c == '{')
				{
					const u32 match = query.FindPartnerBracket(i);

					if (match == INVALID_INDEX)
					{
						return INVALID_INDEX;
					}

					i = match;
				}
				else if (c == '<')
				{
					++depth;
				}
				else if (c == '>' && previousPunctuation != '-')
				{
					if (--depth == 0)
					{
						return i;
					}
				}
				else if (c == ';' || c == ')' || c == ']' || c == '}')
				{
					return INVALID_INDEX;
				}
			}

			return INVALID_INDEX;
		}
	} // namespace

	namespace
	{
		// How many indents a template argument list stands in from its statement: `<` and `>` two, the arguments three.
		constexpr u32 TEMPLATE_BRACKET_INDENTS = 2;
		constexpr u32 TEMPLATE_ARGUMENT_INDENTS = 3;

		std::string Repeat(const std::string& unit, u32 times)
		{
			std::string out;

			for (u32 i = 0; i < times; ++i)
			{
				out += unit;
			}

			return out;
		}

		// Does the range [first, last] hold a comment or a directive? Such an argument list is left alone.
		bool HasCommentOrDirective(const TokenTable& tokens, u32 first, u32 last)
		{
			for (u32 i = first; i <= last; ++i)
			{
				const bool isComment = IsCommentType(tokens.m_Types[i]);

				if (isComment || tokens.m_Types[i] == TokenType::PREPROCESSOR)
				{
					return true;
				}
			}

			return false;
		}

		// The first token of the qualified name that ends at `name` (`std::tuple` -> `std`).
		u32 QualifiedNameStart(const SourceText& source, const TokenTable& tokens, u32 name)
		{
			u32 first = name;

			while (first >= 3)
			{
				const char colonBefore = PunctuationAt(source, tokens, first - 1);
				const char colonBeforeThat = PunctuationAt(source, tokens, first - 2);

				if (colonBefore != ':' || colonBeforeThat != ':' || tokens.m_Types[first - 3] != TokenType::IDENTIFIER)
				{
					break;
				}

				first -= 3;
			}

			return first;
		}

		// Is the token a plain `=` (not `==`, `<=`, `+=` ...)?
		bool IsPlainAssign(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			const char punctuation = PunctuationAt(source, tokens, i);

			if (punctuation != '=' || i == 0)
			{
				return false;
			}

			const char before = PunctuationAt(source, tokens, i - 1);
			const bool isCompoundCharacter = std::string_view("=!<>+-*/%&|^").find(before) != std::string_view::npos;
			const bool isCompound = before != '\0' && isCompoundCharacter;

			if (isCompound)
			{
				return false;
			}

			const char after = i + 1 < tokens.Count() ? PunctuationAt(source, tokens, i + 1) : '\0';

			return after != '=';
		}

		// The top-level commas between `open` (`<`) and `close` (`>`): not inside brackets and not inside a nested argument list.
		std::vector<u32> TopLevelCommas
		(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 open,
			u32 close
		)
		{
			std::vector<u32> commas;
			u32 angleDepth = 0;

			for (u32 i = open + 1; i < close; ++i)
			{
				const char c = PunctuationAt(source, tokens, i);
				const char previousPunctuation = c == '>' ? PunctuationAt(source, tokens, i - 1) : '\0';

				if (c == '(' || c == '[' || c == '{')
				{
					const u32 match = query.FindPartnerBracket(i);
					i = match == INVALID_INDEX ? close : match;
				}
				else if (c == '<' && tokens.m_Types[i - 1] == TokenType::IDENTIFIER)
				{
					++angleDepth;
				}
				else if (c == '>' && angleDepth > 0 && previousPunctuation != '-')
				{
					--angleDepth;
				}
				else if (c == ',' && angleDepth == 0)
				{
					commas.push_back(i);
				}
			}

			return commas;
		}
	} // namespace

	namespace
	{
		// One `Name<...>` argument list the pass is looking at.
		struct TemplateList
		{
			u32 m_Name = INVALID_INDEX; // the identifier before the `<`
			// first token of the qualified name (`std` in `std::tuple`)
			u32 m_First = INVALID_INDEX;
			u32 m_Open = INVALID_INDEX; // the `<`
			u32 m_Close = INVALID_INDEX; // the matching `>`
			// the name starts a line that follows a line ending in `=`
			bool m_IsAfterAssign = false;
		};

		// Lays template argument lists out one argument per line (see TemplateArgsOwnLinePass for the shapes).
		class TemplateArgsLayout
		{
		public:
			TemplateArgsLayout
			(
				const SourceText& source,
				const TokenTable& tokens,
				const StructureQuery& query,
				EditTable& edits
			)
				: m_Source(source)
				, m_Tokens(tokens)
				, m_Query(query)
				, m_Edits(edits)
			{
				const std::string unit = DetectIndentUnit(source);
				m_BracketIndentUnit = Repeat(unit, TEMPLATE_BRACKET_INDENTS);
				m_ArgumentIndentUnit = Repeat(unit, TEMPLATE_ARGUMENT_INDENTS);
			}

			// Lays out the list opened by the `<` at `open`, when it has one of the shapes.
			void ProcessOpenAngle(u32 open)
			{
				const u32 name = open - 1;
				const std::string_view word = WordAt(m_Source, m_Tokens, name);

				const bool isEmptyWord = word.empty();

				if (isEmptyWord ||
					word == "template" ||
					word == "operator" ||
					word == "return" ||
					word == "case" ||
					m_Tokens.m_EndLines[name] != m_Tokens.m_Lines[open])
				{
					// not directly after a name on its line (also true once the pass has run: idempotent)
					return;
				}

				TemplateList list;
				list.m_Name = name;
				list.m_Open = open;
				list.m_First = QualifiedNameStart(m_Source, m_Tokens, name);
				list.m_IsAfterAssign = list.m_First > 0 &&
					IsPlainAssign(m_Source, m_Tokens, list.m_First - 1) &&
					m_Tokens.m_EndLines[list.m_First - 1] < m_Tokens.m_Lines[list.m_First];

				const bool isLastOnLine = m_Tokens.m_Lines[open + 1] > m_Tokens.m_EndLines[open];
				list.m_Close = FindTemplateClose(m_Source, m_Tokens, m_Query, open);

				if (list.m_Close == INVALID_INDEX || list.m_Close == open + 1)
				{
					return;
				}

				const bool hasCommentOrDirective = HasCommentOrDirective(m_Tokens, open, list.m_Close);

				if (hasCommentOrDirective)
				{
					return;
				}

				if (isLastOnLine)
				{
					LayOutWrappedList(list);

					return;
				}

				LayOutBrokenList(list);
			}

		private:
			const SourceText& m_Source;
			const TokenTable& m_Tokens;
			const StructureQuery& m_Query;
			EditTable& m_Edits;
			std::string m_BracketIndentUnit; // the indent of `<` and `>` below the statement's own
			// the indent of the arguments below the statement's own
			std::string m_ArgumentIndentUnit;

			// Replaces the text between the end of token `left` and the start of token `right`.
			void ReplaceBetween(u32 left, u32 right, std::string_view replacement)
			{
				const u32 begin = EndOf(m_Tokens, left);
				m_Edits.Add(begin, m_Tokens.m_Offsets[right] - begin, m_Tokens.m_Lines[right], replacement);
			}

			// Shape A, the lines after the `<`: every line from the first argument to the `>` keeps the part of its indent past
			// the `>` line's indent and takes `bracketIndent` as its base. false when a line is indented less than the `>`.
			bool CollectShiftedLines
			(
				const TemplateList& list,
				std::string_view closeIndent,
				const std::string& bracketIndent,
				std::vector<std::pair<u32, std::string>>& lineEdits
			) const
			{
				for (u32 i = list.m_Open + 1; i <= list.m_Close; ++i)
				{
					if (m_Tokens.m_Lines[i] <= m_Tokens.m_EndLines[i - 1])
					{
						continue; // not first on its line
					}

					const std::string_view indent = LineIndent(m_Source, m_Tokens.m_Offsets[i]);

					if (indent.compare(0, closeIndent.size(), closeIndent) != 0)
					{
						return false;
					}

					lineEdits.push_back
					(
						{
							i,
							i == list.m_Close
								? bracketIndent
								: bracketIndent +
									std::string(indent.substr(closeIndent.size())),
						}
					);
				}

				return true;
			}

			// Shape A: `Name<` with the arguments on the following lines and the `>` first on its line: the `<` moves to a line of
			// its own.
			void LayOutWrappedList(const TemplateList& list)
			{
				const u32 open = list.m_Open;
				const u32 close = list.m_Close;

				if (m_Tokens.m_EndLines[close - 1] >= m_Tokens.m_Lines[close])
				{
					return;
				}

				if (LineIndent(m_Source, m_Tokens.m_Offsets[open]) != LineIndent(m_Source, m_Tokens.m_Offsets[close]))
				{
					return;
				}

				const std::string_view closeIndent = LineIndent(m_Source, m_Tokens.m_Offsets[close]);

				const std::string base
				(
					list.m_IsAfterAssign
						? LineIndent(m_Source, m_Tokens.m_Offsets[list.m_First - 1])
						: LineIndent(m_Source, m_Tokens.m_Offsets[open])
				);

				const std::string bracketIndent = base + m_BracketIndentUnit;
				std::vector<std::pair<u32, std::string>> lineEdits;

				if (!CollectShiftedLines(list, closeIndent, bracketIndent, lineEdits))
				{
					return;
				}

				if (list.m_IsAfterAssign)
				{
					ReplaceBetween(list.m_First - 1, list.m_First, " ");
				}

				ReplaceBetween(list.m_Name, open, std::string(m_Source.m_LineEnding) + bracketIndent);

				for (const auto& lineEdit : lineEdits)
				{
					const u32 token = lineEdit.first;
					const u32 lineBegin =
						m_Tokens.m_Offsets[token] - static_cast<u32>(LineIndent(m_Source, m_Tokens.m_Offsets[token]).size());

					m_Edits.Add(lineBegin, m_Tokens.m_Offsets[token] - lineBegin, m_Tokens.m_Lines[token], lineEdit.second);
				}
			}

			// Whether a line break splits the qualified name `std::` / `tuple`.
			bool IsQualifierSplit(const TemplateList& list) const
			{
				for (u32 i = list.m_First; i < list.m_Name; ++i)
				{
					if (m_Tokens.m_Lines[i + 1] > m_Tokens.m_EndLines[i])
					{
						return true;
					}
				}

				return false;
			}

			// Whether the qualified name starts a declaration or follows an `=`.
			bool IsDeclarationStart(u32 first) const
			{
				const char beforeFirst = first > 0 ? PunctuationAt(m_Source, m_Tokens, first - 1) : ';';

				if (first == 0)
				{
					return true;
				}

				const bool isIdentifierBefore = m_Tokens.m_Types[first - 1] == TokenType::IDENTIFIER;
				const bool isReturnBefore = WordAt(m_Source, m_Tokens, first - 1) == "return";

				if (beforeFirst == ';' || beforeFirst == '{' || beforeFirst == '}' || (isIdentifierBefore && !isReturnBefore))
				{
					return true;
				}

				return IsPlainAssign(m_Source, m_Tokens, first - 1);
			}

			// Shape B: `=` ends its line, then `Name<args>;`.
			// Shape C: clang-format split a qualified name at `::` (`std::` / `tuple<...>`) in a declaration or after `=`.
			// The whole `Name<args>` moves onto one line with `<`, one argument per line, and `>`.
			void LayOutBrokenList(const TemplateList& list)
			{
				const u32 open = list.m_Open;
				const u32 close = list.m_Close;
				const u32 first = list.m_First;
				const char punctuationAfterClose =
					close + 1 < m_Tokens.Count() ? PunctuationAt(m_Source, m_Tokens, close + 1) : '\0';
				const bool isShapeB = list.m_IsAfterAssign && punctuationAfterClose == ';';
				const bool isQualifierSplit = IsQualifierSplit(list);
				const bool isDeclarationStart = IsDeclarationStart(first);
				const bool isShapeC = isQualifierSplit && isDeclarationStart;

				if ((!isShapeB && !isShapeC) ||
					m_Tokens.m_Lines[open] != m_Tokens.m_EndLines[close])
				{
					return;
				}

				const bool isAssigned = first > 0 ? IsPlainAssign(m_Source, m_Tokens, first - 1) : false;
				const std::string base(LineIndent(m_Source, m_Tokens.m_Offsets[isAssigned ? first - 1 : first]));

				const std::string bracketIndent = base + m_BracketIndentUnit;
				const std::string argumentIndent = base + m_ArgumentIndentUnit;
				const std::string lineBreak(m_Source.m_LineEnding);

				if (isAssigned && m_Tokens.m_Lines[first] > m_Tokens.m_EndLines[first - 1])
				{
					ReplaceBetween(first - 1, first, " ");
				}

				for (u32 i = first; i < list.m_Name; ++i)
				{
					if (m_Tokens.m_Lines[i + 1] > m_Tokens.m_EndLines[i])
					{
						// `std::` + break + `tuple`
						m_Edits
							.Add(EndOf(m_Tokens, i), m_Tokens.m_Offsets[i + 1] - EndOf(m_Tokens, i), m_Tokens.m_Lines[i], "");
					}
				}

				ReplaceBetween(list.m_Name, open, lineBreak + bracketIndent);
				m_Edits.Add
				(
					EndOf(m_Tokens, open),
					m_Tokens.m_Offsets[open + 1] - EndOf(m_Tokens, open),
					m_Tokens.m_Lines[open],
					lineBreak + argumentIndent
				);

				for (const u32 comma : TopLevelCommas(m_Source, m_Tokens, m_Query, open, close))
				{
					m_Edits.Add
					(
						EndOf(m_Tokens, comma),
						m_Tokens.m_Offsets[comma + 1] - EndOf(m_Tokens, comma),
						m_Tokens.m_Lines[comma],
						lineBreak + argumentIndent
					);
				}

				ReplaceBetween(close - 1, close, lineBreak + bracketIndent);
			}
		};
	} // namespace

	// Two shapes, both ending as `Name` / `<` / one argument per line / `>`:
	//   A: `Name<` + arguments on the following lines + `>` first on its line (a wrapped list): `<` moves to its own line. A `<` that is a
	//      comparison (its `>` is not first on a line at the indentation of the line that holds the `<`) stays as it is.
	//   B: `= Name<...>;` where clang-format broke the line after `=` (`using Alias =` / `Name<...>;`): the name joins the `=` line and
	//      the arguments are laid out one per line.
	// In both, `<` and `>` stand TEMPLATE_BRACKET_INDENTS indents in from the statement and the arguments TEMPLATE_ARGUMENT_INDENTS.
	// A list that fits on one line elsewhere, and any list with a comment inside, stay as they are.
	void TemplateArgsOwnLinePass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		[[maybe_unused]] const FormatOptions& options
	)
	{
		const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
		TemplateArgsLayout layout(source, tokens, query, edits);

		for (u32 open = std::max(1u, scope.first); open + 1 < count && open + 1 < tokens.Count(); ++open)
		{
			if (PunctuationAt(source, tokens, open) == '<')
			{
				layout.ProcessOpenAngle(open);
			}
		}
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// statement scanner (shared by blank-line-groups and assignment-rhs-own-line)
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		// One statement that ends in `;` at its own bracket level. Tokens first..semicolon are contiguous in the token table.
		struct StatementSpan
		{
			u32 m_First = INVALID_INDEX;
			u32 m_Semicolon = INVALID_INDEX;
			// `{` of the block the statement stands in; INVALID_INDEX at file scope
			u32 m_Open = INVALID_INDEX;
		};

		// What a `{` interrupts: the statement it stands in, to be resumed after the matching `}`.
		struct StatementFrame
		{
			u32 m_Start;
			u32 m_ParenDepth;
			u32 m_Open;
		};

		// `}` that is followed by one of these continues the statement around it: `};`, `})`, `},`, `}.Call()`, `}()`.
		bool ContinuesStatementAfterBrace(char next)
		{
			return next == ';' || next == ')' || next == ',' || next == '.' || next == '(' || next == ']';
		}

		bool IsLabelStart(const SourceText& source, const TokenTable& tokens, u32 start, u32 colon)
		{
			const std::string_view word = WordAt(source, tokens, start);

			return word == "case" ||
				word == "default" ||
				word == "public" ||
				word == "private" ||
				word == "protected" ||
				(colon == start + 1 && tokens.m_Types[start] == TokenType::IDENTIFIER);
		}

		// Walks the whole file once and lists every statement. A `{` saves the statement it interrupts, so a lambda body or a
		// braced list inside a call does not end the call's statement, and statements inside the body are listed on their own.
		std::vector<StatementSpan> CollectStatements(const SourceText& source, const TokenTable& tokens)
		{
			std::vector<StatementSpan> spans;
			std::vector<StatementFrame> frames;
			u32 start = INVALID_INDEX;
			u32 parenDepth = 0;
			const u32 tokenCount = tokens.Count();

			for (u32 i = 0; i < tokenCount; ++i)
			{
				const TokenType kind = tokens.m_Types[i];

				if (IsCommentType(kind))
				{
					continue;
				}

				if (kind == TokenType::PREPROCESSOR)
				{
					start = INVALID_INDEX;
					continue;
				}

				if (start == INVALID_INDEX)
				{
					start = i;
				}

				const char c = PunctuationAt(source, tokens, i);
				const bool hasFrames = !frames.empty();

				if (c == '(' || c == '[')
				{
					++parenDepth;
				}
				else if ((c == ')' || c == ']') && parenDepth > 0)
				{
					--parenDepth;
				}
				else if (c == '{')
				{
					frames.push_back({ start, parenDepth, i });
					start = INVALID_INDEX;
					parenDepth = 0;
				}
				else if (c == '}' && hasFrames)
				{
					const StatementFrame frame = frames.back();
					frames.pop_back();
					parenDepth = frame.m_ParenDepth;
					u32 next = i + 1;

					while (next < tokenCount)
					{
						const bool isComment = IsCommentType(tokens.m_Types[next]);

						if (!isComment)
						{
							break;
						}

						++next;
					}

					const char punctuationAfter = next < tokenCount ? PunctuationAt(source, tokens, next) : '\0';
					const bool continues = ContinuesStatementAfterBrace(punctuationAfter);

					start = continues ? frame.m_Start : INVALID_INDEX;
				}
				else if (c == ';' && parenDepth == 0)
				{
					spans.push_back({ start, i, frames.empty() ? INVALID_INDEX : frames.back().m_Open });

					start = INVALID_INDEX;
				}
				else if (c == ':' && parenDepth == 0 && i > 0)
				{
					const char punctuationBefore = PunctuationAt(source, tokens, i - 1);
					const char punctuationNext = i + 1 < tokenCount ? PunctuationAt(source, tokens, i + 1) : '\0';

					if (punctuationBefore == ':' || punctuationNext == ':')
					{
						continue;
					}

					const bool isLabelStart = IsLabelStart(source, tokens, start, i);

					if (isLabelStart)
					{
						// `case 1:`, `default:`, `public:`, `label:` end before the next statement
						start = INVALID_INDEX;
					}
				}
			}

			return spans;
		}
	} // namespace

	// ---------------------------------------------------------------------------------------------------------------------
	// blank-line-groups
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		bool IsTypeDefinitionWord(std::string_view word)
		{
			return word == "struct" ||
				word == "class" ||
				word == "union" ||
				word == "enum" ||
				word == "typedef" ||
				word == "template" ||
				word == "namespace" ||
				word == "using" ||
				word == "extern" ||
				word == "static_assert";
		}

		// Is the `{` at `open` the body of a class, struct, union, enum or namespace (so its statements are declarations)?
		// Walks back to the start of the head; a `)` first means a function or control body.
		bool IsRecordOrNamespaceBody(const SourceText& source, const TokenTable& tokens, u32 open)
		{
			for (u32 i = open; i-- > 0;)
			{
				const char c = PunctuationAt(source, tokens, i);

				if (c == ')' || c == ';' || c == '{' || c == '}' || tokens.m_Types[i] == TokenType::PREPROCESSOR)
				{
					return false;
				}

				const std::string_view word = WordAt(source, tokens, i);

				if (word == "class" || word == "struct" || word == "union" || word == "namespace" || word == "enum")
				{
					return true;
				}
			}

			return false;
		}

		// The first token at or after `next` that is not a comment glued to what follows it: a comment followed by a blank line
		// is not attached to the next statement, so the walk stops there.
		u32 SkipAttachedComments(const TokenTable& tokens, u32 next)
		{
			const u32 tokenCount = tokens.Count();
			u32 following = next;

			while (following + 1 < tokenCount)
			{
				const bool isFollowingComment = IsCommentType(tokens.m_Types[following]);

				if (!isFollowingComment)
				{
					break;
				}

				if (tokens.m_Lines[following + 1] - tokens.m_EndLines[following] >= 2)
				{
					// a blank line after the comment: the comment is not attached to what follows
					break;
				}

				++following;
			}

			return following;
		}
	} // namespace

	// A statement that spans lines and ends in `);`, `};` or `}();` (a wrapped call, a lambda definition, a multi-line
	// initializer) gets a blank line after it when another statement follows in the same block. A blank line that is
	// already there stays, none is ever removed, none is added before `}`. Declarations in a class or
	// namespace, and type definitions, are not statements in this sense.
	void BlankLineGroupsPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		[[maybe_unused]] const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		[[maybe_unused]] const FormatOptions& options
	)
	{
		const u32 tokenCount = tokens.Count();
		const u32 count = scope.last == INVALID_INDEX ? tokenCount : scope.last;

		for (const StatementSpan& span : CollectStatements(source, tokens))
		{
			if (span.m_Semicolon < scope.first || span.m_Semicolon >= count || span.m_Open == INVALID_INDEX)
			{
				continue;
			}

			if (IsRecordOrNamespaceBody(source, tokens, span.m_Open))
			{
				continue;
			}

			if (span.m_Semicolon == span.m_First)
			{
				continue;
			}

			const char lastBeforeSemicolon = PunctuationAt(source, tokens, span.m_Semicolon - 1);
			const bool isTypeDefinition = IsTypeDefinitionWord(WordAt(source, tokens, span.m_First));

			if ((lastBeforeSemicolon != ')' && lastBeforeSemicolon != '}') ||
				isTypeDefinition ||
				tokens.m_Lines[span.m_First] == tokens.m_EndLines[span.m_Semicolon])
			{
				continue;
			}

			// Trailing comments on the line of the `;` belong to the statement.
			u32 lastOnLine = span.m_Semicolon;
			u32 next = lastOnLine + 1;

			while (next < tokenCount)
			{
				const bool isTrailingComment = IsCommentType(tokens.m_Types[next]);

				if (!isTrailingComment || tokens.m_Lines[next] != tokens.m_EndLines[lastOnLine])
				{
					break;
				}

				lastOnLine = next;
				++next;
			}

			if (next >= tokenCount ||
				tokens.m_Lines[next] <= tokens.m_EndLines[lastOnLine] ||
				tokens.m_Lines[next] - tokens.m_EndLines[lastOnLine] >= 2)
			{
				// end of file, another statement on the same line, or a blank line is already there
				continue;
			}

			// Comment lines glued to the next statement stay with it; the blank line goes above them.
			const u32 following = SkipAttachedComments(tokens, next);
			const bool isCommentFollowing = IsCommentType(tokens.m_Types[following]);

			if (isCommentFollowing || tokens.m_Types[following] == TokenType::PREPROCESSOR)
			{
				continue;
			}

			const char c = PunctuationAt(source, tokens, following);
			const std::string_view word = WordAt(source, tokens, following);
			const bool isLabel =
				word == "case" || word == "default" || word == "public" || word == "private" || word == "protected";
			// `else` and `catch` belong to the statement above them; a blank line would cut a braceless `if` from its `else`.
			const bool isContinuation = word == "else" || word == "catch";

			if (c == '}' || c == ')' || c == ']' || c == ',' || c == ';' || isLabel || isContinuation)
			{
				continue; // end of the block, or not a statement
			}

			std::size_t at = EndOf(tokens, lastOnLine);
			const std::size_t textSize = source.m_Text.size();

			while (at < textSize && source.m_Text[at] != '\n')
			{
				++at;
			}

			if (at >= textSize)
			{
				continue;
			}

			edits.Add(static_cast<u32>(at + 1), 0, tokens.m_EndLines[lastOnLine], source.m_LineEnding);
		}
	}

	// True when the `'` at `at` is a digit separator (`1'000`, `0xFF'FF`): the word in front of it (letters, digits, `_`, `.`
	// and earlier separators) starts with a digit, after any leading `.` (`.5'0`). A prefixed character literal (`u8'x'`,
	// `L'x'`) starts with a letter.
	static bool IsDigitSeparator(std::string_view line, std::size_t at)
	{
		std::size_t start = at;

		while (start > 0)
		{
			const unsigned char before = static_cast<unsigned char>(line[start - 1]);

			const bool isAlphanumeric = std::isalnum(before) != 0;

			if (!isAlphanumeric && before != '_' && before != '.' && before != '\'')
			{
				break;
			}

			--start;
		}

		while (start < at && line[start] == '.')
		{
			++start;
		}

		if (start >= at)
		{
			return false;
		}

		return std::isdigit(static_cast<unsigned char>(line[start])) != 0;
	}

	// The closing `quote` of a literal on `line`, searched from `from`; npos when the line ends first. The `\` at `lastText` of
	// a line that ends in a backslash is the line splice, not an escape; when the backslash before it is left unpaired
	// (`"abc\\` + newline), it escapes the next line's first character after splicing, which `escapeFirst` reports.
	static std::size_t FindClosingQuote
	(
		std::string_view line,
		std::size_t from,
		char quote,
		std::size_t lastText,
		bool endsInBackslash,
		bool& escapeFirst
	)
	{
		escapeFirst = false;

		for (std::size_t k = from; k < line.size(); ++k)
		{
			if (line[k] == quote)
			{
				return k;
			}

			if (line[k] != '\\')
			{
				continue;
			}

			if (endsInBackslash && k == lastText)
			{
				return std::string_view::npos; // the line splice
			}

			if (endsInBackslash && k + 1 == lastText)
			{
				escapeFirst = true; // this backslash escapes what follows the splice

				return std::string_view::npos;
			}

			++k; // an escaped character
		}

		return std::string_view::npos;
	}

	namespace
	{
		// What the scan of the file's lines carries from one line to the next.
		struct IndentScanState
		{
			bool m_InBlockComment = false;
			bool m_InDirective = false; // the previous line was a preprocessor line ending in `\`
			// the previous line was a `//` comment ending in `\`
			bool m_InLineComment = false;
			std::string m_RawEnd; // `)delim"` while inside a raw string literal, else empty
			// the quote of a string or character literal continued with `\` onto the next line
			char m_OpenQuote = '\0';
			// `"abc\\` + splice: the backslash left after splicing escaping the next line's first character
			bool m_EscapeFirst = false;
		};

		// The text of one line, with where its last non-blank character is.
		struct IndentScanLine
		{
			std::string_view m_Text;
			std::size_t m_LastText = std::string_view::npos;
			bool m_EndsInBackslash = false;
		};

		// Inside a string or character literal continued from the line before: moves `k` to its closing quote. false when the
		// rest of the line holds nothing to scan.
		bool ContinueQuotedLiteral(IndentScanState& state, const IndentScanLine& line, std::size_t& k)
		{
			if (state.m_EscapeFirst && line.m_EndsInBackslash && k == line.m_LastText)
			{
				// a line that is only a splice: the pending escape waits for the next line
				return false;
			}

			const std::size_t from = state.m_EscapeFirst ? k + 1 : k;
			const std::size_t close = FindClosingQuote
			(
				line.m_Text,
				from,
				state.m_OpenQuote,
				line.m_LastText,
				line.m_EndsInBackslash,
				state.m_EscapeFirst
			);

			if (close == std::string_view::npos)
			{
				return false;
			}

			k = close;
			state.m_OpenQuote = '\0';

			return true;
		}

		// Inside a raw string literal: moves `k` to the end of its closing delimiter. false when it goes on past the line.
		bool ContinueRawString(IndentScanState& state, std::string_view line, std::size_t& k)
		{
			const std::size_t found = line.find(state.m_RawEnd, k);

			if (found == std::string_view::npos)
			{
				return false;
			}

			k = found + state.m_RawEnd.size() - 1;
			state.m_RawEnd.clear();

			return true;
		}

		// The `"` at `k` opens a raw string literal (`R"delim(`): remembers its closing delimiter. false when the line ends first.
		bool StartRawString(IndentScanState& state, std::string_view line, std::size_t& k)
		{
			const std::size_t open = line.find('(', k);

			if (open == std::string_view::npos)
			{
				return false;
			}

			state.m_RawEnd = ")" + std::string(line.substr(k + 1, open - k - 1)) + "\"";
			k = open;

			return true;
		}

		// The quote `quote` at `k` opens a string or character literal: moves `k` to its closing quote. false when the literal
		// does not close on this line.
		bool StartQuotedLiteral(IndentScanState& state, const IndentScanLine& line, std::size_t& k, char quote)
		{
			const std::size_t close =
				FindClosingQuote(line.m_Text, k + 1, quote, line.m_LastText, line.m_EndsInBackslash, state.m_EscapeFirst);

			if (close == std::string_view::npos)
			{
				// `"text \` goes on to the next line
				state.m_OpenQuote = line.m_EndsInBackslash ? quote : '\0';

				return false;
			}

			k = close;

			return true;
		}

		// Scans one line for the start and end of comments and literals, updating `state`. true when the line holds a `//` comment
		// (or continues one).
		bool ScanLineForComments(IndentScanState& state, const IndentScanLine& line)
		{
			const std::string_view text = line.m_Text;
			// a continued `//` comment line is all comment: not scanned
			bool hasLineComment = state.m_InLineComment;

			for (std::size_t k = 0; k < text.size() && !state.m_InLineComment; ++k)
			{
				const char c = text[k];
				const char next = k + 1 < text.size() ? text[k + 1] : '\0';
				const bool isDigitSeparator = c == '\'' ? IsDigitSeparator(text, k) : false;
				bool keepScanning = true;

				if (state.m_OpenQuote != '\0')
				{
					keepScanning = ContinueQuotedLiteral(state, line, k);
				}
				else if (!state.m_RawEnd.empty())
				{
					keepScanning = ContinueRawString(state, text, k);
				}
				else if (state.m_InBlockComment)
				{
					state.m_InBlockComment = !(c == '*' && next == '/');
					k += state.m_InBlockComment ? 0 : 1;
				}
				else if (c == '/' && next == '/')
				{
					hasLineComment = true;
					keepScanning = false;
				}
				else if (c == '/' && next == '*')
				{
					state.m_InBlockComment = true;
					++k;
				}
				else if (c == '"' && k > 0 && text[k - 1] == 'R')
				{
					keepScanning = StartRawString(state, text, k);
				}
				else if (c == '\'' && isDigitSeparator)
				{
					// `1'000`: part of a number, not a character literal
				}
				else if (c == '"' || c == '\'')
				{
					keepScanning = StartQuotedLiteral(state, line, k, c);
				}

				if (!keepScanning)
				{
					break;
				}
			}

			return hasLineComment;
		}
	} // namespace

	// What the file indents with: a tab when the first indented code line starts with one, else INDENT_WIDTH spaces.
	// Lines that are not code never decide: the lines of a block comment (` * text`, ` */` start with a space even in a tab file),
	// `//` comments, preprocessor lines and their `\` continuation lines and the lines inside a raw
	// string literal. String and character literals are skipped while looking for `/*`, so `"/*"` does not open a comment;
	// a digit separator (`1'000`) is not a character literal.
	std::string DetectIndentUnit(const SourceText& source)
	{
		const std::string_view text = source.m_Text;
		IndentScanState state;

		for (std::size_t at = 0; at < text.size();)
		{
			std::size_t lineEnd = text.find('\n', at);

			if (lineEnd == std::string_view::npos)
			{
				lineEnd = text.size();
			}

			IndentScanLine scanLine;
			scanLine.m_Text = text.substr(at, lineEnd - at);
			const std::string_view line = scanLine.m_Text;
			const std::size_t firstText = line.find_first_not_of(" \t\r");
			const bool isInRawString = !state.m_RawEnd.empty();
			const bool startsInComment =
				state.m_InBlockComment || isInRawString || state.m_InLineComment || state.m_OpenQuote != '\0';

			const bool startsInside = startsInComment || state.m_InDirective;
			// A `#` inside a comment or a literal is not a directive.
			const bool isDirective =
				state.m_InDirective || (!startsInComment && firstText != std::string_view::npos && line[firstText] == '#');

			scanLine.m_LastText = line.find_last_not_of(" \t\r");
			scanLine.m_EndsInBackslash = scanLine.m_LastText != std::string_view::npos && line[scanLine.m_LastText] == '\\';
			state.m_InDirective = isDirective && scanLine.m_EndsInBackslash;
			const bool hasLineComment = ScanLineForComments(state, scanLine);

			// an unclosed literal ends with its line
			state.m_OpenQuote = scanLine.m_EndsInBackslash ? state.m_OpenQuote : '\0';
			state.m_EscapeFirst = state.m_EscapeFirst && state.m_OpenQuote != '\0';
			// `// text \` continues the comment on the next line
			state.m_InLineComment = hasLineComment && scanLine.m_EndsInBackslash;
			// A line starting with `*` counts: inside a block comment `startsInside` already excludes it, outside it is a dereference.
			const std::string_view lineStartText =
				firstText != std::string_view::npos ? line.substr(firstText, 2) : std::string_view();

			const bool isNotCode = startsInside ||
				(firstText != std::string_view::npos &&
					(line[firstText] == '#' || lineStartText == "//" || lineStartText == "/*"));

			if (firstText != std::string_view::npos && firstText > 0 && !isNotCode)
			{
				return line[0] == '\t' ? "\t" : std::string(INDENT_WIDTH, ' ');
			}

			at = lineEnd + 1;
		}

		return std::string(INDENT_WIDTH, ' ');
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// assignment-rhs-own-line
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		// A line that ends in one of these continues the expression on the next line (an operator at the end of the line).
		bool IsContinuationOperator(char c)
		{
			if (c == '\0')
			{
				return false;
			}

			return std::string_view("+-*/%&|^?:").find(c) != std::string_view::npos;
		}

		// The first plain `=` of the statement at bracket depth 0 (not `==`, `<=`, `+=`, `operator=`), or INVALID_INDEX.
		u32 FindAssignment(const SourceText& source, const TokenTable& tokens, const StatementSpan& span)
		{
			u32 depth = 0;

			for (u32 i = span.m_First; i < span.m_Semicolon; ++i)
			{
				const char c = PunctuationAt(source, tokens, i);

				if (c == '(' || c == '[' || c == '{')
				{
					++depth;
				}
				else if (c == ')' || c == ']' || c == '}')
				{
					depth = depth > 0 ? depth - 1 : 0;
				}
				else if (c == '=' && depth == 0 && i > span.m_First && i + 1 < span.m_Semicolon)
				{
					const char before = PunctuationAt(source, tokens, i - 1);
					const char after = PunctuationAt(source, tokens, i + 1);
					const bool isOperatorName = WordAt(source, tokens, i - 1) == "operator";
					const bool isCompoundCharacter = std::string_view("=!<>+-*/%&|^").find(before) != std::string_view::npos;
					const bool isCompound = before != '\0' && isCompoundCharacter;

					if (!isOperatorName && !isCompound && after != '=')
					{
						return i;
					}
				}
			}

			return INVALID_INDEX;
		}

		// Does the right-hand side (tokens `first`..`last`) break after an operator at bracket depth 0? A break inside
		// brackets (a wrapped call, a braced list) or before a `{` (Allman lambda) is not a wrapped right-hand side.
		bool IsWrappedRightHandSide(const SourceText& source, const TokenTable& tokens, u32 first, u32 last)
		{
			u32 depth = 0;

			for (u32 i = first; i < last; ++i)
			{
				if (IsCommentType(tokens.m_Types[i]))
				{
					return false; // comments inside the expression: leave it alone
				}

				const char c = PunctuationAt(source, tokens, i);
				const bool isContinuationOperator = IsContinuationOperator(c);

				if (c == '(' || c == '[' || c == '{')
				{
					++depth;
				}
				else if (c == ')' || c == ']' || c == '}')
				{
					depth = depth > 0 ? depth - 1 : 0;
				}
				else if (depth == 0 && isContinuationOperator && tokens.m_Lines[i + 1] > tokens.m_EndLines[i])
				{
					if (PunctuationAt(source, tokens, i + 1) != '{')
					{
						return true;
					}
				}
			}

			return false;
		}
	} // namespace

	// `name = a +` / `b +` / `c;`  ->  `name =` / `a +` / `b +` / `c;` with the operands one indent in. Only a right
	// hand side that wraps at an operator moves; a call, list or lambda that opens on the `=` line keeps its place.
	void AssignmentRhsOwnLinePass
	(
		const SourceText& source,
		const TokenTable& tokens,
		[[maybe_unused]] const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		[[maybe_unused]] const FormatOptions& options
	)
	{
		const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
		const std::string unit = DetectIndentUnit(source);
		std::string text;

		for (const StatementSpan& span : CollectStatements(source, tokens))
		{
			const std::string_view firstWord = WordAt(source, tokens, span.m_First);

			if (span.m_Semicolon < scope.first || span.m_Semicolon >= count || firstWord == "template")
			{
				continue;
			}

			const u32 assign = FindAssignment(source, tokens, span);

			if (assign == INVALID_INDEX)
			{
				continue;
			}

			const u32 rhs = assign + 1;

			const bool isComment = IsCommentType(tokens.m_Types[rhs]);

			if (isComment || tokens.m_Lines[rhs] > tokens.m_EndLines[assign])
			{
				continue; // already on the next line (idempotent)
			}

			if (!IsWrappedRightHandSide(source, tokens, rhs, span.m_Semicolon))
			{
				continue; // the right-hand side does not wrap
			}

			text.assign(source.m_LineEnding);
			text.append(LineIndent(source, tokens.m_Offsets[assign]));
			text.append(unit);
			edits.Add(EndOf(tokens, assign), tokens.m_Offsets[rhs] - EndOf(tokens, assign), tokens.m_Lines[assign], text);
		}
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// trailing-comment-above
	// ---------------------------------------------------------------------------------------------------------------------
	namespace
	{
		// Is the `{` or `}` at `brace` a brace of a braced list of plain values (`{ 0.0f, -1.0f, 0.0f }`: no nested list, no
		// `.field = ` designator, no comment)? Such a list may be joined onto one line; the lists expand-initializer opens up
		// (designated, nested, matrices) must not be, or the two passes would undo each other.
		bool IsPlainValueListBrace(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, u32 brace)
		{
			const bool isOpen = PunctuationAt(source, tokens, brace) == '{';
			const u32 open = isOpen ? brace : query.FindPartnerBracket(brace);
			const u32 close = isOpen ? query.FindPartnerBracket(brace) : brace;

			if (open == INVALID_INDEX || close == INVALID_INDEX)
			{
				return false;
			}

			if (query.GetBraceType(open) != StructureTable::BRACE_LIST)
			{
				return false;
			}

			for (u32 i = open + 1; i < close; ++i)
			{
				const char c = PunctuationAt(source, tokens, i);
				const char before = PunctuationAt(source, tokens, i - 1);

				const bool isComment = IsCommentType(tokens.m_Types[i]);

				if (c == '{' || isComment || (c == '.' && (before == '{' || before == ',')))
				{
					return false;
				}
			}

			return true;
		}

		// `NAME(` with NAME in capitals and underscores: a macro that annotates the declaration after it (`META_PROPERTY(skip)`).
		bool IsAnnotationMacro(const SourceText& source, const TokenTable& tokens, u32 i)
		{
			const std::string_view word = WordAt(source, tokens, i);

			const std::size_t wordLength = word.size();
			const u32 tokenCount = tokens.Count();

			if (wordLength < 2 || i + 1 >= tokenCount)
			{
				return false;
			}

			if (PunctuationAt(source, tokens, i + 1) != '(')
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

		constexpr unsigned UTF8_CONTINUATION_MASK = 0xC0; // a UTF-8 continuation byte is 10xxxxxx
		constexpr unsigned UTF8_CONTINUATION_BITS = 0x80;
	} // namespace

	// The column after `text` written from `column` on: a tab (also one inside a string literal or comment) advances to the
	// next multiple of `tabWidth`, a UTF-8 continuation byte adds nothing, so every other code point counts once. A wide
	// East Asian character also counts as one column (a simplification: no width table).
	u32 AdvanceColumns(u32 column, std::string_view text, u32 tabWidth)
	{
		for (const char c : text)
		{
			if (c == '\t')
			{
				column += tabWidth - column % tabWidth;
			}
			else if ((static_cast<unsigned char>(c) & UTF8_CONTINUATION_MASK) != UTF8_CONTINUATION_BITS)
			{
				++column;
			}
		}

		return column;
	}

	// Columns a line indent takes.
	u32 IndentColumns(std::string_view indent, u32 tabWidth)
	{
		return AdvanceColumns(0, indent, tabWidth);
	}

	// The text that replaces a line break between two tokens when a statement is joined onto one line: nothing after an
	// opening bracket and before a closing bracket, comma or member access, else one space.
	std::string_view JoinedGap(char before, char after)
	{
		const bool isTight = before == '(' ||
			before == '[' ||
			before == '.' ||
			after == ')' ||
			after == ']' ||
			after == ',' ||
			after == ';' ||
			after == '.' ||
			(before == '{' && after == '}');

		return isTight ? std::string_view() : std::string_view(" ");
	}

	namespace
	{
		// The `//` comment on the line of the statement's `;`, or INVALID_INDEX when the statement has none, or ends outside the scope.
		u32 FindTrailingComment(const TokenTable& tokens, const StatementSpan& span, u32 scopeFirst, u32 scopeEnd)
		{
			const u32 comment = span.m_Semicolon + 1;
			const u32 tokenCount = tokens.Count();

			if (span.m_Semicolon < scopeFirst ||
				span.m_Semicolon >= scopeEnd ||
				comment >= tokenCount ||
				tokens.m_Types[comment] != TokenType::LINE_COMMENT ||
				tokens.m_Lines[comment] != tokens.m_EndLines[span.m_Semicolon])
			{
				return INVALID_INDEX;
			}

			return comment;
		}

		// A braceless `if (x)` / `else` / `while (x)` with its body: the body is the statement, but the comment could not go
		// above it without cutting the head from its body, and above the head it would join them.
		bool IsBracelessControlHead(const SourceText& source, const TokenTable& tokens, u32 first)
		{
			if (tokens.m_Types[first] != TokenType::IDENTIFIER)
			{
				return false;
			}

			const std::string_view head = WordAt(source, tokens, first);

			return head == "if" || head == "else" || head == "for" || head == "while" || head == "do" || head == "switch";
		}

		// An annotation macro in front of the declaration (`META_PROPERTY(skip)` on its own line) stays on its own line: only
		// what follows it is joined, but the comment goes above the annotation. Returns the first token that is joined.
		u32 SkipAnnotationMacros
		(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			const StatementSpan& span
		)
		{
			u32 joinFirst = span.m_First;

			while (IsAnnotationMacro(source, tokens, joinFirst))
			{
				const u32 close = query.FindPartnerBracket(joinFirst + 1);

				if (close == INVALID_INDEX ||
					close + 1 >= span.m_Semicolon ||
					tokens.m_Lines[close + 1] <= tokens.m_EndLines[close])
				{
					break;
				}

				joinFirst = close + 1;
			}

			return joinFirst;
		}

		// Adds the width of the gap behind token `i` as it would be after joining the statement. false when the gap is a line break
		// that must stay: a template angle or a comparison (`<`, `>`) next to it.
		bool AddJoinedGapColumns
		(
			const SourceText& source,
			const TokenTable& tokens,
			const FormatOptions& options,
			u32 joinFirst,
			u32 i,
			u32& columns
		)
		{
			if (tokens.m_Lines[i + 1] <= tokens.m_EndLines[i])
			{
				const u32 gapBegin = EndOf(tokens, i);
				columns = AdvanceColumns
				(
					columns,
					source.m_Text.substr(gapBegin, tokens.m_Offsets[i + 1] - gapBegin),
					options.m_TabWidth
				);

				return true;
			}

			const char c = PunctuationAt(source, tokens, i);
			const char next = PunctuationAt(source, tokens, i + 1);
			// A template type on one line (`std::vector<f32>`) wrapped before its variable name may rejoin;
			// an own-line template angle or comparison (`<`, `>`) stays untouched.
			const bool isTemplateTypeBreak = c == '>' &&
				i > joinFirst &&
				tokens.m_Lines[i - 1] == tokens.m_Lines[i] &&
				tokens.m_Types[i + 1] == TokenType::IDENTIFIER;
			columns += static_cast<u32>(JoinedGap(c, next).size());

			return c != '<' && (c != '>' || isTemplateTypeBreak) && next != '<' && next != '>';
		}

		// Measures the statement joined onto one line, from `columns` (its indent): tokens and their gaps, a line break counting
		// as the joined gap. false when the statement holds a comment, a directive, a brace that is not a plain list, a token that
		// spans lines or a break that must stay.
		bool MeasureJoinedStatement
		(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			const FormatOptions& options,
			const StatementSpan& span,
			u32 joinFirst,
			u32& columns
		)
		{
			bool isSimple = true;

			for (u32 i = joinFirst; i <= span.m_Semicolon && isSimple; ++i)
			{
				const char c = PunctuationAt(source, tokens, i);
				isSimple = !IsCommentType(tokens.m_Types[i]) &&
					tokens.m_Types[i] != TokenType::PREPROCESSOR &&
					(!(c == '{' || c == '}') || IsPlainValueListBrace(source, tokens, query, i)) &&
					tokens.m_Lines[i] == tokens.m_EndLines[i];
				columns =
					AdvanceColumns(columns, source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]), options.m_TabWidth);

				if (i < span.m_Semicolon)
				{
					const bool isGapKept = AddJoinedGapColumns(source, tokens, options, joinFirst, i, columns);

					isSimple = isSimple && isGapKept;
				}
			}

			return isSimple;
		}

		// The text of a `//` comment token without the blanks (and `\r`) at its end.
		std::string_view TrimmedCommentText(const SourceText& source, const TokenTable& tokens, u32 comment)
		{
			std::string_view commentText = source.m_Text.substr(tokens.m_Offsets[comment], tokens.m_Lengths[comment]);

			while (!commentText.empty())
			{
				const char last = commentText.back();

				if (last != ' ' && last != '\t' && last != '\r')
				{
					break;
				}

				commentText.remove_suffix(1);
			}

			return commentText;
		}

		// Puts `commentText` on a line above the statement, joins the lines of the statement from `joinFirst` and drops the old
		// trailing comment.
		void WriteCommentAbove
		(
			const SourceText& source,
			const TokenTable& tokens,
			const StatementSpan& span,
			u32 joinFirst,
			u32 comment,
			std::string_view commentText,
			EditTable& edits
		)
		{
			const u32 first = span.m_First;
			const std::string_view indent = LineIndent(source, tokens.m_Offsets[first]);
			const u32 line = tokens.m_Lines[first];
			const u32 lineBegin = tokens.m_Offsets[first] - static_cast<u32>(indent.size());
			std::string above(indent);
			above.append(commentText);
			above.append(source.m_LineEnding);
			edits.Add(lineBegin, 0, line, above);

			for (u32 i = joinFirst; i < span.m_Semicolon; ++i)
			{
				if (tokens.m_Lines[i + 1] > tokens.m_EndLines[i])
				{
					edits.Add
					(
						EndOf(tokens, i),
						tokens.m_Offsets[i + 1] - EndOf(tokens, i),
						line,
						JoinedGap(PunctuationAt(source, tokens, i), PunctuationAt(source, tokens, i + 1))
					);
				}
			}

			const u32 commentEnd = tokens.m_Offsets[comment] + static_cast<u32>(commentText.size());
			edits.Add(EndOf(tokens, span.m_Semicolon), commentEnd - EndOf(tokens, span.m_Semicolon), line, "");
		}

		// Moves the trailing `//` comment of one statement above it when the comment makes the line too long and the joined
		// statement alone fits.
		void MoveCommentAbove
		(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			const FormatOptions& options,
			const StatementSpan& span,
			u32 comment,
			EditTable& edits
		)
		{
			const u32 first = span.m_First;

			if (first > 0 && tokens.m_EndLines[first - 1] >= tokens.m_Lines[first])
			{
				return; // the statement does not start its line (`else Call();`, a label)
			}

			if (IsBracelessControlHead(source, tokens, first))
			{
				return;
			}

			const u32 joinFirst = SkipAnnotationMacros(source, tokens, query, span);
			// The joined statement measured from its indent.
			u32 statementColumns = IndentColumns(LineIndent(source, tokens.m_Offsets[first]), options.m_TabWidth);

			if (!MeasureJoinedStatement(source, tokens, query, options, span, joinFirst, statementColumns))
			{
				return;
			}

			const std::string_view commentText = TrimmedCommentText(source, tokens, comment);

			if (commentText.ends_with('\\'))
			{
				// above the statement, the `\` at its end would splice the statement into the comment
				return;
			}

			// The gap before the comment as written (clang-format's SpacesBeforeTrailingComments, which differs
			// between styles), then the comment, both from where the joined statement ends.
			const u32 gapBegin = EndOf(tokens, span.m_Semicolon);
			u32 withCommentColumns = AdvanceColumns
			(
				statementColumns,
				source.m_Text.substr(gapBegin, tokens.m_Offsets[comment] - gapBegin),
				options.m_TabWidth
			);

			withCommentColumns = AdvanceColumns(withCommentColumns, commentText, options.m_TabWidth);

			if (statementColumns > options.m_ColumnLimit ||
				withCommentColumns <= options.m_ColumnLimit)
			{
				// the statement alone is too long to join, or the comment does not make it too long
				return;
			}

			WriteCommentAbove(source, tokens, span, joinFirst, comment, commentText, edits);
		}
	} // namespace

	// A statement whose trailing `//` comment makes it longer than the column limit.
	//
	// What it does:
	//   - The comment moves to its own line above the statement, at the statement's indentation.
	//   - A statement clang-format wrapped joins back onto one line when it fits.
	//
	// Not touched:
	//   - A comment alone on its line, `/* */` comments and comments inside the statement.
	//   - Statements with braces (lambdas, lists).
	//   - A braceless `if` / `else` / `for` / `while` with its body on the next line.
	//   - A statement that does not fit one line even without the comment.
	//   - Anything inside a macro.
	void TrailingCommentAbovePass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		const FormatOptions& options
	)
	{
		const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;

		for (const StatementSpan& span : CollectStatements(source, tokens))
		{
			const u32 comment = FindTrailingComment(tokens, span, scope.first, count);

			if (comment != INVALID_INDEX)
			{
				MoveCommentAbove(source, tokens, query, options, span, comment, edits);
			}
		}
	}

} // namespace codeformat
