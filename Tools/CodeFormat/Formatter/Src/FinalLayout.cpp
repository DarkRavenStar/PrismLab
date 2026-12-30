// FinalLayout.cpp - FinalLayout: the last step after clang-format, the passes and KeepAuthorBreaks. It gives constructs that span
// lines one fixed layout, whatever clang-format made of them:
//   calls:       the name, `(`, one argument per line one indent in, `)`; also for a single `{ }` argument and for a list that
//                clang-format aligned below its first argument
//   lists:       `{`, one element per line one indent in with a trailing comma, `}`
//   fields:      the value of `.m_Name =` stays on that line when it fits the column limit
//   conditions:  a wrapped `&&` / `||` chain has one operand per line
//   comments:    a `//` comment that opens a block stands level with the code below it
//   ternaries:   `?` and `:` lead their lines one indent in; in a chain (`a ? b : c ? d : e`) only every `:` does
// Constructs on one line stay as they are. The step changes whitespace between tokens and adds the trailing comma, nothing else.
//
// It works on a table with one row per token (does it start a line, and in which column); each rule changes rows, and the text
// is written once at the end.
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "CodeFormat.h"

namespace codeformat
{
	namespace
	{
		constexpr char NO_PUNCTUATION = '\0'; // PunctuationAt() for a token that is not punctuation
		constexpr u32 MAX_LAYOUT_ROUNDS = 12; // an inner construct can need another round after an outer one moved

		// First and last token of a group.
		struct TokenGroup
		{
			u32 m_First;
			u32 m_Last;
		};

		// The layout of the text while the rules change it. Rows of the three columns are tokens.
		struct LayoutTable
		{
			const SourceText& m_Source;
			const TokenTable& m_Tokens;
			const StructureQuery& m_Query;
			const FormatOptions& m_Options;
			std::vector<u8> m_StartsLine;
			std::vector<u32> m_Indents; // column of a token that starts a line
			std::vector<u8> m_NeedsComma; // a trailing comma goes after this token
			bool m_IsChanged = false;
		};

		char PunctuationAt(const LayoutTable& layout, u32 i)
		{
			const TokenTable& tokens = layout.m_Tokens;
			const u32 count = tokens.Count();

			if (i >= count || tokens.m_Types[i] != TokenType::PUNCTUATION)
			{
				return NO_PUNCTUATION;
			}

			return layout.m_Source.m_Text[tokens.m_Offsets[i]];
		}

		std::string_view TextOf(const LayoutTable& layout, u32 i)
		{
			return layout.m_Source.m_Text.substr(layout.m_Tokens.m_Offsets[i], layout.m_Tokens.m_Lengths[i]);
		}

		u32 EndOf(const TokenTable& tokens, u32 i)
		{
			return tokens.m_Offsets[i] + tokens.m_Lengths[i];
		}

		bool IsComment(const LayoutTable& layout, u32 i)
		{
			const TokenType type = layout.m_Tokens.m_Types[i];

			return type == TokenType::LINE_COMMENT || type == TokenType::BLOCK_COMMENT;
		}

		// Is token i a comment that stands behind other text on its line?
		bool IsTrailingComment(const LayoutTable& layout, u32 i)
		{
			const u32 count = layout.m_Tokens.Count();

			if (i >= count || layout.m_StartsLine[i] != 0)
			{
				return false;
			}

			return IsComment(layout, i);
		}

		bool IsOpenBracket(char c)
		{
			return c == '(' || c == '[' || c == '{';
		}

		bool IsCloseBracket(char c)
		{
			return c == ')' || c == ']' || c == '}';
		}

		// Do the tokens i and i + 1 stand directly next to each other and spell `first``second` (`&&`, `::`)?
		bool IsPair(const LayoutTable& layout, u32 i, char first, char second)
		{
			const char firstPunctuation = PunctuationAt(layout, i);
			const char secondPunctuation = PunctuationAt(layout, i + 1);

			if (firstPunctuation != first || secondPunctuation != second)
			{
				return false;
			}

			return EndOf(layout.m_Tokens, i) == layout.m_Tokens.m_Offsets[i + 1];
		}

		bool IsLogicalOperator(const LayoutTable& layout, u32 i)
		{
			const bool isAnd = IsPair(layout, i, '&', '&');
			const bool isOr = IsPair(layout, i, '|', '|');

			return isAnd || isOr;
		}

		// A single `=` that assigns: not a part of `==`, `!=`, `<=`, `>=`.
		bool IsAssignment(const LayoutTable& layout, u32 i)
		{
			const char punctuation = PunctuationAt(layout, i);

			if (punctuation != '=' || i == 0)
			{
				return false;
			}

			const bool isFirstOfPair = IsPair(layout, i, '=', '=');
			bool isSecondOfPair = false;

			for (const char before : { '=', '!', '<', '>' })
			{
				isSecondOfPair = isSecondOfPair || IsPair(layout, i - 1, before, '=');
			}

			return !isFirstOfPair && !isSecondOfPair;
		}

		// A `:` that is not a half of `::`.
		bool IsSingleColon(const LayoutTable& layout, u32 i)
		{
			const char punctuation = PunctuationAt(layout, i);

			if (punctuation != ':')
			{
				return false;
			}

			const bool isFirstHalf = IsPair(layout, i, ':', ':');
			const bool isSecondHalf = i > 0 && IsPair(layout, i - 1, ':', ':');

			return !isFirstHalf && !isSecondHalf;
		}

		bool HasTokenOfType(const LayoutTable& layout, u32 first, u32 last, TokenType type)
		{
			for (u32 i = first; i <= last; ++i)
			{
				if (layout.m_Tokens.m_Types[i] == type)
				{
					return true;
				}
			}

			return false;
		}

		bool HasLineStart(const LayoutTable& layout, u32 first, u32 last)
		{
			for (u32 i = first; i <= last; ++i)
			{
				if (layout.m_StartsLine[i] != 0)
				{
					return true;
				}
			}

			return false;
		}

		// The column of the first token on the line that holds token i.
		u32 LineIndentOf(const LayoutTable& layout, u32 i)
		{
			while (i > 0 && layout.m_StartsLine[i] == 0)
			{
				--i;
			}

			return layout.m_Indents[i];
		}

		void StartLine(LayoutTable& layout, u32 i, u32 indent)
		{
			if (layout.m_StartsLine[i] != 0 && layout.m_Indents[i] == indent)
			{
				return;
			}

			layout.m_StartsLine[i] = 1;
			layout.m_Indents[i] = indent;
			layout.m_IsChanged = true;
		}

		// Joins token i to the line before it. A preprocessor directive keeps its own line.
		void JoinLine(LayoutTable& layout, u32 i)
		{
			if (layout.m_StartsLine[i] == 0 || layout.m_Tokens.m_Types[i] == TokenType::PREPROCESSOR)
			{
				return;
			}

			layout.m_StartsLine[i] = 0;
			layout.m_IsChanged = true;
		}

		// Moves every line that starts inside the group from column `from` to column `to`; the lines keep their shape.
		void MoveLines(LayoutTable& layout, TokenGroup group, u32 from, u32 to)
		{
			if (from == to)
			{
				return;
			}

			for (u32 i = group.m_First; i <= group.m_Last; ++i)
			{
				if (layout.m_StartsLine[i] == 0 || layout.m_Tokens.m_Types[i] == TokenType::PREPROCESSOR)
				{
					continue;
				}

				const u32 moved = layout.m_Indents[i] + to;
				layout.m_Indents[i] = moved > from ? moved - from : 0;
				layout.m_IsChanged = true;
			}
		}

		// The group starts a line at `indent`; its further lines move with it.
		void PlaceGroup(LayoutTable& layout, TokenGroup group, u32 indent)
		{
			const u32 oldIndent = LineIndentOf(layout, group.m_First);

			if (group.m_First < group.m_Last)
			{
				MoveLines(layout, { group.m_First + 1, group.m_Last }, oldIndent, indent);
			}

			StartLine(layout, group.m_First, indent);
		}

		// The token after the bracket pair, template argument list or token at i, for a walk over one bracket level.
		u32 NextOnLevel(const LayoutTable& layout, u32 i, u32 end)
		{
			const char c = PunctuationAt(layout, i);

			if (IsOpenBracket(c))
			{
				const u32 partner = layout.m_Query.FindPartnerBracket(i);

				return partner != INVALID_INDEX && partner < end ? partner + 1 : end;
			}

			if (c != '<' || i == 0 || layout.m_Tokens.m_Types[i - 1] != TokenType::IDENTIFIER)
			{
				return i + 1;
			}

			// `Name<A, B<C>>`: only names, `::`, `,`, `*`, `&` and numbers stand inside; anything else is a comparison.
			u32 depth = 1;

			for (u32 token = i + 1; token < end; ++token)
			{
				const char inner = PunctuationAt(layout, token);
				depth += inner == '<' ? 1u : 0u;
				depth -= inner == '>' ? 1u : 0u;

				if (depth == 0)
				{
					return token + 1;
				}

				const bool isArgumentToken =
					inner == NO_PUNCTUATION || std::string_view(":,*&<>").find(inner) != std::string_view::npos;

				if (!isArgumentToken)
				{
					break;
				}
			}

			return i + 1;
		}

		// The elements between two brackets. An element ends with its comma and a comment on the comma's line.
		void CollectElements(const LayoutTable& layout, u32 open, u32 close, std::vector<TokenGroup>& elements)
		{
			elements.clear();
			u32 first = open + 1;
			u32 i = first;

			while (i < close)
			{
				const char c = PunctuationAt(layout, i);

				if (c != ',')
				{
					i = NextOnLevel(layout, i, close);

					continue;
				}

				while (IsTrailingComment(layout, i + 1))
				{
					++i;
				}

				elements.push_back({ first, i });
				first = i + 1;
				i = first;
			}

			if (first < close)
			{
				elements.push_back({ first, close - 1 });
			}
		}

		// Is this the body of an HLSL function with a semantic (`float4 PSMain() : SV_Target0 {`)?
		// The structure scan takes it for a list. A conditional (`a ? F() : Vec4 { ... }`) has no type name before `F`.
		bool IsSemanticFunctionBody(const LayoutTable& layout, u32 open)
		{
			if (open < 3 || layout.m_Tokens.m_Types[open - 1] != TokenType::IDENTIFIER)
			{
				return false;
			}

			const bool isColon = IsSingleColon(layout, open - 2);
			const char beforeColon = PunctuationAt(layout, open - 3);

			if (!isColon || beforeColon != ')')
			{
				return false;
			}

			const u32 parameters = layout.m_Query.FindPartnerBracket(open - 3);

			if (parameters == INVALID_INDEX || parameters < 2)
			{
				return false;
			}

			const bool hasName = layout.m_Tokens.m_Types[parameters - 1] == TokenType::IDENTIFIER;
			const bool hasType = layout.m_Tokens.m_Types[parameters - 2] == TokenType::IDENTIFIER;

			return hasName && hasType;
		}

		// Do the braces hold statements instead of the elements of a list?
		bool HasStatements(const LayoutTable& layout, u32 open, u32 close)
		{
			static constexpr std::string_view STATEMENT_WORDS[] =
			{
				"if",
				"for",
				"while",
				"do",
				"switch",
				"return",
				"discard",
			};

			u32 i = open + 1;

			while (i < close)
			{
				const char c = PunctuationAt(layout, i);
				const std::string_view word = TextOf(layout, i);
				const bool isStatementWord =
					std::find(std::begin(STATEMENT_WORDS), std::end(STATEMENT_WORDS), word) != std::end(STATEMENT_WORDS);

				if (c == ';' || isStatementWord)
				{
					return true;
				}

				i = NextOnLevel(layout, i, close);
			}

			return false;
		}

		bool IsWrappedList(const LayoutTable& layout, u32 open)
		{
			const char c = PunctuationAt(layout, open);

			if (c != '{')
			{
				return false;
			}

			const u32 close = layout.m_Query.FindPartnerBracket(open);
			const bool isList = layout.m_Query.GetBraceType(open) == StructureTable::BRACE_LIST;

			if (!isList || close == INVALID_INDEX)
			{
				return false;
			}

			const bool isWrapped = HasLineStart(layout, open + 1, close);
			const bool hasStatements = HasStatements(layout, open, close);
			const bool isFunctionBody = IsSemanticFunctionBody(layout, open);

			return isWrapped && !hasStatements && !isFunctionBody;
		}

		void PlaceElements(LayoutTable& layout, const std::vector<TokenGroup>& elements, u32 indent)
		{
			for (const TokenGroup& element : elements)
			{
				PlaceGroup(layout, element, indent);
			}
		}

		// -------------------------------------------------------------------------------------------------------------
		// calls, declarations and definitions
		// -------------------------------------------------------------------------------------------------------------

		bool IsControlWord(std::string_view word)
		{
			static constexpr std::string_view CONTROL_WORDS[] =
			{
				"if",
				"for",
				"while",
				"switch",
				"catch",
				"return",
				"sizeof",
				"alignof",
				"alignas",
				"decltype",
				"typeof",
				"throw",
				"co_return",
				"co_await",
				"co_yield",
				"else",
				"do",
				"case",
				"new",
				"delete",
				"requires",
				"noexcept",
				"defined",
				"constexpr",
				"and",
				"or",
				"not",
			};

			return std::find(std::begin(CONTROL_WORDS), std::end(CONTROL_WORDS), word) != std::end(CONTROL_WORDS);
		}

		// Does the `(` at `open` follow a name, a template argument list or the `[ ]` of a lambda?
		bool IsParameterListStart(const LayoutTable& layout, u32 open)
		{
			if (open == 0)
			{
				return false;
			}

			if (layout.m_Tokens.m_Types[open - 1] == TokenType::IDENTIFIER)
			{
				return !IsControlWord(TextOf(layout, open - 1));
			}

			const char before = PunctuationAt(layout, open - 1);

			if (before != ']')
			{
				return before == '>';
			}

			const u32 introducer = layout.m_Query.FindPartnerBracket(open - 1);

			if (introducer == INVALID_INDEX || introducer == 0)
			{
				return false;
			}

			const char beforeIntroducer = PunctuationAt(layout, introducer - 1);
			const bool isSubscript =
				layout.m_Tokens.m_Types[introducer - 1] == TokenType::IDENTIFIER || IsCloseBracket(beforeIntroducer);

			const std::string_view wordBefore = TextOf(layout, introducer - 1);

			return !isSubscript || wordBefore == "return";
		}

		// Is the list written over several lines: a break after `(` or after a comma, or an element that is a wrapped `{ }` list?
		// A call whose only break is inside a lambda or a nested call (`Run([&]` / `{` ...) is not.
		bool IsWrappedArgumentList(const LayoutTable& layout, const std::vector<TokenGroup>& elements)
		{
			for (const TokenGroup& element : elements)
			{
				const bool hasWrappedList = IsWrappedList(layout, element.m_First);

				if (layout.m_StartsLine[element.m_First] != 0 || hasWrappedList)
				{
					return true;
				}
			}

			return false;
		}

		void LayOutCall(LayoutTable& layout, u32 open, std::vector<TokenGroup>& elements)
		{
			const u32 close = layout.m_Query.FindPartnerBracket(open);

			if (close == INVALID_INDEX || close == open + 1)
			{
				return;
			}

			const bool hasLineStart = HasLineStart(layout, open + 1, close);

			if (!hasLineStart)
			{
				return;
			}

			const bool isParameterList = IsParameterListStart(layout, open);
			const bool hasDirective = HasTokenOfType(layout, open, close, TokenType::PREPROCESSOR);
			const bool isCommentFirst = IsComment(layout, open + 1) && layout.m_StartsLine[open + 1] == 0;

			if (!isParameterList || hasDirective || isCommentFirst)
			{
				return;
			}

			CollectElements(layout, open, close, elements);

			const bool isWrapped = IsWrappedArgumentList(layout, elements);

			if (!isWrapped)
			{
				return;
			}

			const u32 base = LineIndentOf(layout, open - 1);
			PlaceElements(layout, elements, base + layout.m_Options.m_TabWidth);
			StartLine(layout, open, base);
			StartLine(layout, close, base);
		}

		// -------------------------------------------------------------------------------------------------------------
		// braced lists
		// -------------------------------------------------------------------------------------------------------------

		// Designated fields, or one element per line: the list is laid out. Rows of several values keep their rows.
		bool IsOneElementPerLine(const LayoutTable& layout, const std::vector<TokenGroup>& elements)
		{
			const char firstPunctuation = PunctuationAt(layout, elements.front().m_First);

			if (firstPunctuation == '.')
			{
				return true;
			}

			for (std::size_t i = 1; i < elements.size(); ++i)
			{
				if (layout.m_StartsLine[elements[i].m_First] == 0)
				{
					return false;
				}
			}

			return true;
		}

		void AddTrailingComma(LayoutTable& layout, u32 open, u32 close)
		{
			u32 last = close - 1;

			// `open` is a bracket, so the walk ends there at the latest
			while (IsComment(layout, last))
			{
				--last;
			}

			const char lastPunctuation = PunctuationAt(layout, last);

			if (last > open && lastPunctuation != ',' && layout.m_NeedsComma[last] == 0)
			{
				layout.m_NeedsComma[last] = 1;
				layout.m_IsChanged = true;
			}
		}

		void LayOutList(LayoutTable& layout, u32 open, std::vector<TokenGroup>& elements)
		{
			const bool isWrappedList = IsWrappedList(layout, open);

			if (!isWrappedList || open == 0)
			{
				return;
			}

			const u32 close = layout.m_Query.FindPartnerBracket(open);
			const bool hasDirective = HasTokenOfType(layout, open, close, TokenType::PREPROCESSOR);
			const bool isCommentFirst = IsComment(layout, open + 1) && layout.m_StartsLine[open + 1] == 0;

			if (hasDirective || isCommentFirst || close == open + 1)
			{
				return;
			}

			CollectElements(layout, open, close, elements);

			const bool isOnePerLine = IsOneElementPerLine(layout, elements);

			if (!isOnePerLine)
			{
				return;
			}

			// An element of an outer list or call stands where the outer construct put it.
			const char before = PunctuationAt(layout, open - 1);
			const bool isElement = before == ',' || before == '(' || before == '{';

			if (isElement && layout.m_StartsLine[open] == 0)
			{
				return;
			}

			const u32 base = isElement ? layout.m_Indents[open] : LineIndentOf(layout, open - 1);
			PlaceElements(layout, elements, base + layout.m_Options.m_TabWidth);
			StartLine(layout, open, base);
			StartLine(layout, close, base);
			AddTrailingComma(layout, open, close);
		}

		// -------------------------------------------------------------------------------------------------------------
		// continuation lines
		// -------------------------------------------------------------------------------------------------------------

		// The lines a value continues on: a bracket that starts a line stands at `bracketIndent`, any other token at `indent`.
		// A string literal that goes on with another one stands at `stringIndent`.
		void PlaceContinuationLines(LayoutTable& layout, u32 first, u32 end, u32 indent, u32 bracketIndent, u32 stringIndent)
		{
			u32 i = first;

			while (i < end)
			{
				const u32 next = NextOnLevel(layout, i, end);

				if (layout.m_StartsLine[i] == 0)
				{
					i = next;

					continue;
				}

				const char punctuation = PunctuationAt(layout, i);
				const bool isBracket = IsOpenBracket(punctuation);
				u32 groupEnd = next;

				while (groupEnd < end && layout.m_StartsLine[groupEnd] == 0)
				{
					groupEnd = NextOnLevel(layout, groupEnd, end);
				}

				const bool isString = layout.m_Tokens.m_Types[i] == TokenType::STRING;
				const u32 plainIndent = isString ? stringIndent : indent;

				PlaceGroup(layout, { i, groupEnd - 1 }, isBracket ? bracketIndent : plainIndent);
				i = groupEnd;
			}
		}

		// The first token at or after `first` on this bracket level that ends an expression: `,`, `;`, a closing bracket or a
		// directive; `end` when none does.
		u32 FindExpressionEnd(const LayoutTable& layout, u32 first, u32 end)
		{
			u32 i = first;

			while (i < end)
			{
				const char c = PunctuationAt(layout, i);
				const bool isDirective = layout.m_Tokens.m_Types[i] == TokenType::PREPROCESSOR;
				const bool isClose = IsCloseBracket(c);

				if (c == ',' || c == ';' || isClose || isDirective)
				{
					return i;
				}

				i = NextOnLevel(layout, i, end);
			}

			return end;
		}

		// The column of token `joined` when it stands one space behind the token before it, on the line that starts at `lineStart`.
		u32 JoinedColumn(const LayoutTable& layout, u32 lineStart, u32 joined)
		{
			const TokenTable& tokens = layout.m_Tokens;
			const u32 headBegin = tokens.m_Offsets[lineStart];
			const std::string_view head = layout.m_Source.m_Text.substr(headBegin, EndOf(tokens, joined - 1) - headBegin);

			return AdvanceColumns(layout.m_Indents[lineStart], head, layout.m_Options.m_TabWidth) + 1;
		}

		// The width of the line that starts at `lineStart` when token `joined` and the rest of its line stand on it.
		u32 JoinedWidth(const LayoutTable& layout, u32 lineStart, u32 joined)
		{
			const TokenTable& tokens = layout.m_Tokens;
			const u32 tabWidth = layout.m_Options.m_TabWidth;
			const u32 count = tokens.Count();
			u32 last = joined;

			while (last + 1 < count && layout.m_StartsLine[last + 1] == 0)
			{
				const bool isComment = IsComment(layout, last + 1);

				if (isComment)
				{
					break;
				}

				++last;
			}

			const u32 tailBegin = tokens.m_Offsets[joined];
			const std::string_view tail = layout.m_Source.m_Text.substr(tailBegin, EndOf(tokens, last) - tailBegin);

			return AdvanceColumns(JoinedColumn(layout, lineStart, joined), tail, tabWidth);
		}

		// -------------------------------------------------------------------------------------------------------------
		// designated fields
		// -------------------------------------------------------------------------------------------------------------

		// `.m_Name =` / value on the next line: the value goes behind the `=` when it fits, else one indent in.
		void LayOutField(LayoutTable& layout, u32 equals)
		{
			const bool isAssignment = IsAssignment(layout, equals);
			const u32 count = layout.m_Tokens.Count();

			if (!isAssignment || equals < 2 || equals + 1 >= count || layout.m_StartsLine[equals + 1] == 0)
			{
				return;
			}

			const u32 dot = equals - 2;
			const u32 value = equals + 1;
			const char dotPunctuation = PunctuationAt(layout, dot);
			const char valuePunctuation = PunctuationAt(layout, value);
			const bool isField = dotPunctuation == '.' && layout.m_StartsLine[dot] != 0;
			const bool isCommentFirst = IsComment(layout, value);
			const bool isDirective = layout.m_Tokens.m_Types[value] == TokenType::PREPROCESSOR;

			if (!isField || isCommentFirst || isDirective || valuePunctuation == '{')
			{
				return;
			}

			const u32 end = FindExpressionEnd(layout, value, layout.m_Tokens.Count());
			const u32 base = layout.m_Indents[dot];
			const u32 inner = base + layout.m_Options.m_TabWidth;

			if (JoinedWidth(layout, dot, value) <= layout.m_Options.m_ColumnLimit)
			{
				JoinLine(layout, value);
				PlaceContinuationLines(layout, value + 1, end, inner, base, JoinedColumn(layout, dot, value));
			}
			else
			{
				PlaceContinuationLines(layout, value, end, inner, inner, inner);
			}
		}

		// -------------------------------------------------------------------------------------------------------------
		// conditions
		// -------------------------------------------------------------------------------------------------------------

		// The first token of the expression that holds token i on its bracket level.
		u32 FindExpressionStart(const LayoutTable& layout, u32 i)
		{
			while (i > 0)
			{
				const u32 previous = i - 1;
				const char c = PunctuationAt(layout, previous);

				if (c == ')' || c == ']')
				{
					const u32 open = layout.m_Query.FindPartnerBracket(previous);

					if (open == INVALID_INDEX || open >= previous)
					{
						return i;
					}

					i = open;

					continue;
				}

				const bool isAssignment = IsAssignment(layout, previous);
				const bool isColon = IsSingleColon(layout, previous);
				const bool isSeparator = IsOpenBracket(c) || c == '}' || c == ',' || c == ';' || c == '?';
				const bool isDirective = layout.m_Tokens.m_Types[previous] == TokenType::PREPROCESSOR;
				const bool isReturn = TextOf(layout, previous) == "return";

				if (isAssignment || isColon || isSeparator || isDirective || isReturn)
				{
					return i;
				}

				--i;
			}

			return i;
		}

		// The token that starts the operand after the two-token operator at `op`; a comment behind the operator stays there.
		u32 OperandAfter(const LayoutTable& layout, u32 op)
		{
			u32 operand = op + 2;

			while (IsTrailingComment(layout, operand))
			{
				++operand;
			}

			return operand;
		}

		bool IsBrokenOperator(const LayoutTable& layout, u32 op)
		{
			const bool isLogical = IsLogicalOperator(layout, op);

			if (!isLogical)
			{
				return false;
			}

			const u32 operand = OperandAfter(layout, op);
			const u32 count = layout.m_Tokens.Count();

			return operand < count && layout.m_StartsLine[operand] != 0;
		}

		// The end of the condition that starts at `first`: like FindExpressionEnd, and at a `?` or `:` too.
		u32 FindConditionEnd(const LayoutTable& layout, u32 first, u32 end)
		{
			const u32 expressionEnd = FindExpressionEnd(layout, first, end);
			u32 i = first;

			while (i < expressionEnd)
			{
				const char c = PunctuationAt(layout, i);
				const bool isColon = IsSingleColon(layout, i);
				const bool isBody = c == '{' && layout.m_Query.GetBraceType(i) == StructureTable::BRACE_BLOCK;

				if (c == '?' || isColon || isBody)
				{
					return i;
				}

				i = NextOnLevel(layout, i, expressionEnd);
			}

			return expressionEnd;
		}

		// The next `&&` or `||` on this bracket level; `end` when none comes.
		u32 FindLogicalOperator(const LayoutTable& layout, u32 first, u32 end)
		{
			u32 i = first;

			while (i < end)
			{
				const bool isLogical = IsLogicalOperator(layout, i);

				if (isLogical)
				{
					return i;
				}

				i = NextOnLevel(layout, i, end);
			}

			return i;
		}

		// One `&&` or `||` of the condition ends its line: then every one does. The operands stand level with the first one when it
		// starts a line, else one indent in from the line that holds it.
		void LayOutCondition(LayoutTable& layout, u32 op)
		{
			const bool isBroken = IsBrokenOperator(layout, op);

			if (!isBroken)
			{
				return;
			}

			const u32 first = FindExpressionStart(layout, op);
			const u32 lineIndent = LineIndentOf(layout, first);
			const u32 indent = layout.m_StartsLine[first] != 0 ? lineIndent : lineIndent + layout.m_Options.m_TabWidth;
			const u32 end = FindConditionEnd(layout, first, layout.m_Tokens.Count());
			u32 i = first;

			while (i < end)
			{
				const bool isLogical = IsLogicalOperator(layout, i);

				if (!isLogical)
				{
					i = NextOnLevel(layout, i, end);

					continue;
				}

				const u32 operand = OperandAfter(layout, i);
				const u32 operandEnd = FindLogicalOperator(layout, operand, end);

				if (operand < operandEnd)
				{
					PlaceGroup(layout, { operand, operandEnd - 1 }, indent);
				}

				i = std::max(operandEnd, i + 2);
			}
		}

		// -------------------------------------------------------------------------------------------------------------
		// ternaries
		// -------------------------------------------------------------------------------------------------------------

		// The `?` and `:` tokens of `a ? b : c` or of a chain `a ? b : c ? d : e`, in order, and the token behind the last arm.
		struct Ternary
		{
			std::vector<u32> m_Questions;
			std::vector<u32> m_Colons;
			u32 m_End = 0;
		};

		// False for a ternary inside the middle arm (`a ? b ? c : d : e`), which keeps its layout.
		bool ParseTernary(const LayoutTable& layout, u32 question, Ternary& ternary)
		{
			ternary.m_Questions.clear();
			ternary.m_Colons.clear();
			ternary.m_End = FindExpressionEnd(layout, question, layout.m_Tokens.Count());
			u32 i = question;

			while (i < ternary.m_End)
			{
				const char c = PunctuationAt(layout, i);
				const bool isColon = IsSingleColon(layout, i);
				const bool isArmOpen = ternary.m_Questions.size() > ternary.m_Colons.size();

				if (c == '?' && isArmOpen)
				{
					return false;
				}

				if (c == '?')
				{
					ternary.m_Questions.push_back(i);
				}
				else if (isColon && isArmOpen)
				{
					ternary.m_Colons.push_back(i);
				}
				else if (isColon)
				{
					ternary.m_End = i; // the `:` of an outer construct
				}

				i = NextOnLevel(layout, i, ternary.m_End);
			}

			return ternary.m_Questions.size() == ternary.m_Colons.size();
		}

		// Does a line start on the ternary's own bracket level in its condition, or anywhere behind the `?`?
		bool IsWrappedTernary(const LayoutTable& layout, u32 conditionFirst, u32 question, u32 end)
		{
			u32 i = conditionFirst + 1;

			while (i < question)
			{
				const char c = PunctuationAt(layout, i);

				const bool isOpen = IsOpenBracket(c);

				if (layout.m_StartsLine[i] != 0 && !isOpen)
				{
					return true;
				}

				i = NextOnLevel(layout, i, question);
			}

			return HasLineStart(layout, question, end - 1);
		}

		// `sign` (a `?` or `:`) leads its line at `indent`, its operand stands behind it, up to `end`.
		void PlaceArm(LayoutTable& layout, u32 sign, u32 end, u32 indent)
		{
			PlaceGroup(layout, { sign, end - 1 }, indent);
			JoinLine(layout, sign + 1);

			const u32 inner = indent + layout.m_Options.m_TabWidth;
			PlaceContinuationLines(layout, sign + 2, end, inner, indent, inner);
		}

		void LayOutTernary(LayoutTable& layout, u32 question, Ternary& ternary)
		{
			const char punctuation = PunctuationAt(layout, question);

			if (punctuation != '?')
			{
				return;
			}

			const u32 first = FindExpressionStart(layout, question);
			const bool isInsideTernary =
				first > 0 && (PunctuationAt(layout, first - 1) == '?' || IsSingleColon(layout, first - 1));

			const bool isParsed = ParseTernary(layout, question, ternary);

			if (isInsideTernary || !isParsed || first == question)
			{
				return;
			}

			const bool hasLineComment = HasTokenOfType(layout, first, ternary.m_End - 1, TokenType::LINE_COMMENT);
			// a directive ends the expression, so it can be the token at m_End
			const u32 last = std::min(ternary.m_End, layout.m_Tokens.Count() - 1);
			const bool hasDirective = HasTokenOfType(layout, first, last, TokenType::PREPROCESSOR);
			const bool isWrapped = IsWrappedTernary(layout, first, question, ternary.m_End);

			if (hasLineComment || hasDirective || !isWrapped)
			{
				return;
			}

			const u32 indent = LineIndentOf(layout, first) + layout.m_Options.m_TabWidth;
			const std::size_t count = ternary.m_Questions.size();

			for (std::size_t k = 0; k < count; ++k)
			{
				const u32 colon = ternary.m_Colons[k];
				const u32 armEnd = k + 1 < count ? ternary.m_Questions[k + 1] : ternary.m_End;

				if (count == 1)
				{
					PlaceArm(layout, ternary.m_Questions[k], colon, indent);
				}
				else
				{
					JoinLine(layout, ternary.m_Questions[k]);
					JoinLine(layout, ternary.m_Questions[k] + 1);
				}

				PlaceArm(layout, colon, armEnd, indent);
			}
		}

		// -------------------------------------------------------------------------------------------------------------
		// comments
		// -------------------------------------------------------------------------------------------------------------

		// A `//` comment that opens a block stands level with the code below it.
		// clang-format leaves it in its old column when the block is a lambda in a field value.
		void LayOutLeadingComment(LayoutTable& layout, u32 i)
		{
			const TokenTable& tokens = layout.m_Tokens;

			if (i == 0 || tokens.m_Types[i] != TokenType::LINE_COMMENT || layout.m_StartsLine[i] == 0)
			{
				return;
			}

			const char before = PunctuationAt(layout, i - 1);

			if (before != '{')
			{
				return;
			}

			const u32 count = tokens.Count();
			u32 code = i;

			while (code < count && tokens.m_Types[code] == TokenType::LINE_COMMENT)
			{
				++code;
			}

			const char codePunctuation = PunctuationAt(layout, code);
			const bool isCode = code < count && tokens.m_Types[code] != TokenType::PREPROCESSOR;
			const bool isClose = IsCloseBracket(codePunctuation);

			if (!isCode || isClose || layout.m_StartsLine[code] == 0)
			{
				return;
			}

			for (u32 comment = i; comment < code; ++comment)
			{
				StartLine(layout, comment, layout.m_Indents[code]);
			}
		}

		// -------------------------------------------------------------------------------------------------------------
		// reading and writing the text
		// -------------------------------------------------------------------------------------------------------------

		void ReadLayout(LayoutTable& layout)
		{
			const TokenTable& tokens = layout.m_Tokens;
			const std::string_view text = layout.m_Source.m_Text;
			const u32 count = tokens.Count();
			layout.m_StartsLine.assign(count, 0);
			layout.m_Indents.assign(count, 0);
			layout.m_NeedsComma.assign(count, 0);

			for (u32 i = 0; i < count; ++i)
			{
				if (i > 0 && tokens.m_Lines[i] == tokens.m_EndLines[i - 1])
				{
					continue;
				}

				const u32 at = tokens.m_Offsets[i];
				const std::size_t lineBreak = at > 0 ? text.rfind('\n', at - 1) : std::string_view::npos;
				const std::size_t lineBegin = lineBreak == std::string_view::npos ? 0 : lineBreak + 1;
				layout.m_StartsLine[i] = 1;
				layout.m_Indents[i] = IndentColumns(text.substr(lineBegin, at - lineBegin), layout.m_Options.m_TabWidth);
			}
		}

		void AppendIndent(std::string& out, u32 columns, bool usesTabs, u32 tabWidth)
		{
			if (usesTabs)
			{
				out.append(columns / tabWidth, '\t');
				columns %= tabWidth;
			}

			out.append(columns, ' ');
		}

		// The text with the gaps of `before` that differ in `after` written anew; every other byte is copied.
		void WriteLayout(const LayoutTable& before, const LayoutTable& after, std::string& out)
		{
			const TokenTable& tokens = after.m_Tokens;
			const std::string_view text = after.m_Source.m_Text;
			const bool usesTabs = DetectIndentUnit(after.m_Source) == "\t";
			std::size_t cursor = 0;
			out.clear();
			out.reserve(text.size() + text.size() / 16);

			for (u32 i = 0; i < tokens.Count(); ++i)
			{
				const std::size_t gapBegin = i > 0 ? EndOf(tokens, i - 1) : 0;
				const bool isCommaAdded = i > 0 && after.m_NeedsComma[i - 1] != 0;
				const bool isSameStart = before.m_StartsLine[i] == after.m_StartsLine[i];
				const bool isSameIndent = after.m_StartsLine[i] == 0 || before.m_Indents[i] == after.m_Indents[i];

				if (isCommaAdded)
				{
					out.append(text.substr(cursor, gapBegin - cursor));
					out += ',';
					cursor = gapBegin;
				}

				if (isSameStart && isSameIndent)
				{
					continue;
				}

				const u32 at = tokens.m_Offsets[i];
				out.append(text.substr(cursor, gapBegin - cursor));
				cursor = at;

				if (after.m_StartsLine[i] == 0)
				{
					out.append(JoinedGap(PunctuationAt(after, i - 1), PunctuationAt(after, i)));

					continue;
				}

				const std::string_view gap = text.substr(gapBegin, at - gapBegin);
				const std::size_t lastBreak = gap.rfind('\n');

				// the blank lines above the token stay
				out.append(lastBreak == std::string_view::npos ? after.m_Source.m_LineEnding : gap.substr(0, lastBreak + 1));
				AppendIndent(out, after.m_Indents[i], usesTabs, after.m_Options.m_TabWidth);
			}

			out.append(text.substr(cursor));
		}

		void ApplyLayoutRules(LayoutTable& layout)
		{
			std::vector<TokenGroup> elements;
			Ternary ternary;
			const u32 count = layout.m_Tokens.Count();

			for (u32 i = 0; i < count; ++i)
			{
				LayOutField(layout, i);
				LayOutList(layout, i, elements);
				LayOutCondition(layout, i);
				LayOutTernary(layout, i, ternary);
				LayOutLeadingComment(layout, i);

				const char punctuation = PunctuationAt(layout, i);

				if (punctuation == '(')
				{
					LayOutCall(layout, i, elements);
				}
			}
		}
	} // namespace

	bool ApplyFinalLayout(std::string_view formatted, const FormatOptions& options, std::string& out)
	{
		SourceText source{ formatted, "\n" };
		const std::size_t firstBreak = formatted.find('\n');

		if (firstBreak != std::string_view::npos && firstBreak > 0 && formatted[firstBreak - 1] == '\r')
		{
			source.m_LineEnding = "\r\n";
		}

		Workspace work;
		Tokenize(formatted, work.tokens);
		AnalyzeStructure(source, work.tokens, work.m_Structure, work);
		const StructureQuery query = MakeFullQuery(source, work.tokens, work.m_Structure);
		LayoutTable layout
		{
			source,
			work.tokens,
			query,
			options,
			{},
			{},
			{},
		};

		ReadLayout(layout);
		const LayoutTable original = layout;

		for (u32 round = 0; round < MAX_LAYOUT_ROUNDS; ++round)
		{
			layout.m_IsChanged = false;
			ApplyLayoutRules(layout);

			if (!layout.m_IsChanged)
			{
				break;
			}
		}

		WriteLayout(original, layout, out);

		return out != formatted;
	}
} // namespace codeformat
