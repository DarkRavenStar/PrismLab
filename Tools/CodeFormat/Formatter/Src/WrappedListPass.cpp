// WrappedListPass.cpp - lays out wrapped initializer lists without changing the tokens in their elements.
#include <algorithm>

#include "CodeFormat.h"

namespace codeformat
{
	namespace
	{
		char Punct(const SourceText& source, const TokenTable& tokens, u32 index)
		{
			return tokens.m_Types[index] == TokenType::PUNCTUATION ? source.m_Text[tokens.m_Offsets[index]] : '\0';
		}

		u32 End(const TokenTable& tokens, u32 index)
		{
			return tokens.m_Offsets[index] + tokens.m_Lengths[index];
		}

		std::string_view Indent(const SourceText& source, u32 offset)
		{
			u32 start = offset;

			while (start > 0 && source.m_Text[start - 1] != '\n')
			{
				--start;
			}

			u32 end = start;
			const std::size_t textSize = source.m_Text.size();

			while (end < textSize && (source.m_Text[end] == ' ' || source.m_Text[end] == '\t'))
			{
				++end;
			}

			return source.m_Text.substr(start, end - start);
		}

		struct Element
		{
			u32 first;
			u32 last;
		};

		// Is the list inside the parentheses of a call to a macro-like name (`M(T{1` ... `})`)? A comma added there would
		// change the number of macro arguments, so such lists are left alone.
		bool IsInMacroLikeCall(const SourceText& source, const TokenTable& tokens, u32 open)
		{
			u32 depth = 0;

			for (u32 i = open; i-- > 0;)
			{
				const char c = Punct(source, tokens, i);

				if (c == ')' || c == ']' || c == '}')
				{
					++depth;
				}
				else if (c == '(' || c == '[' || c == '{')
				{
					if (depth > 0)
					{
						--depth;
						continue;
					}

					if (c != '(' || i == 0 || tokens.m_Types[i - 1] != TokenType::IDENTIFIER)
					{
						return false;
					}

					const std::string_view name = source.m_Text.substr(tokens.m_Offsets[i - 1], tokens.m_Lengths[i - 1]);
					const bool hasLetter = std::any_of
					(
						name.begin(),
						name.end(),
						[](char ch) { return ch >= 'A' && ch <= 'Z'; }
					);

					const bool hasLower = std::any_of
					(
						name.begin(),
						name.end(),
						[](char ch) { return ch >= 'a' && ch <= 'z'; }
					);

					const std::size_t nameLength = name.size();

					return nameLength >= 2 && hasLetter && !hasLower;
				}
			}

			return false;
		}

		bool Parse
		(
			const SourceText& source,
			const TokenTable& tokens,
			const StructureQuery& query,
			u32 open,
			u32 close,
			std::vector<Element>& elements
		)
		{
			// Check all tokens, including inside nested groups, before skipping any group.
			for (u32 i = open + 1; i < close; ++i)
			{
				const TokenType type = tokens.m_Types[i];
				const char c = Punct(source, tokens, i);

				if (type == TokenType::LINE_COMMENT ||
					type == TokenType::BLOCK_COMMENT ||
					type == TokenType::PREPROCESSOR ||
					c == '<' ||
					c == ';')
				{
					return false;
				}

				// A string that spans lines (a raw string, a literal with a line splice) must keep its bytes: re-indenting
				// the lines of the element would change the value.
				if (type == TokenType::STRING && tokens.m_Lines[i] != tokens.m_EndLines[i])
				{
					return false;
				}
			}

			u32 first = open + 1;

			for (u32 i = first; i < close; ++i)
			{
				const char c = Punct(source, tokens, i);

				if (c == '(' || c == '[' || c == '{')
				{
					const u32 partner = query.FindPartnerBracket(i);

					if (partner == INVALID_INDEX || partner >= close)
					{
						return false;
					}

					i = partner;
				}
				else if (c == ',')
				{
					if (i == first)
					{
						return false;
					}

					elements.push_back({ first, i - 1 });
					first = i + 1;
				}
			}

			if (first < close)
			{
				elements.push_back({ first, close - 1 });
			}

			return !elements.empty();
		}

		void AppendElement
		(
			std::string& out,
			const SourceText& source,
			const TokenTable& tokens,
			const Element& element,
			std::string_view indent
		)
		{
			const u32 begin = tokens.m_Offsets[element.first];
			const u32 end = End(tokens, element.last);
			const std::string_view oldIndent = Indent(source, begin);

			for (u32 i = begin; i < end; ++i)
			{
				out += source.m_Text[i];

				if (source.m_Text[i] == '\n' && i + 1 < end)
				{
					u32 next = i + 1;

					while (next < end && (source.m_Text[next] == ' ' || source.m_Text[next] == '\t'))
					{
						++next;
					}

					const std::string_view whitespace = source.m_Text.substr(i + 1, next - i - 1);
					out.append(indent);

					if (whitespace.substr(0, oldIndent.size()) == oldIndent)
					{
						out.append(whitespace.substr(oldIndent.size()));
					}

					i = next - 1;
				}
			}
		}

		// Is the token at `at` an `=` written right after one of `=`, `!`, `<`, `>` (`==`, `!=`, `<=`, `>=`)?
		bool IsJoinedEquals(const SourceText& source, const TokenTable& tokens, u32 at)
		{
			const char atPunctuation = Punct(source, tokens, at);

			if (atPunctuation != '=' || at == 0)
			{
				return false;
			}

			const char beforePunctuation = Punct(source, tokens, at - 1);
			const bool isOperatorCharacter = std::string_view("=!<>").find(beforePunctuation) != std::string_view::npos;

			if (!isOperatorCharacter)
			{
				return false;
			}

			return End(tokens, at - 1) == tokens.m_Offsets[at];
		}
	} // namespace

	void WrappedListPass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange scope,
		EditTable& edits,
		[[maybe_unused]] const FormatOptions& options
	)
	{
		const u32 limit = scope.last == INVALID_INDEX ? tokens.Count() : std::min(scope.last, tokens.Count());
		const std::string unit = DetectIndentUnit(source);

		for (u32 open = std::max(1u, scope.first); open < limit; ++open)
		{
			const char openPunctuation = Punct(source, tokens, open);

			if (openPunctuation != '{')
			{
				continue;
			}

			const u8 braceType = query.GetBraceType(open);

			if (braceType != StructureTable::BRACE_LIST)
			{
				continue;
			}

			const u32 close = query.FindPartnerBracket(open);

			if (close == INVALID_INDEX || close >= limit || tokens.m_Lines[open] == tokens.m_Lines[close])
			{
				continue;
			}

			const u32 previous = open - 1;

			const bool isJoinedEquals = IsJoinedEquals(source, tokens, previous);

			if (isJoinedEquals)
			{
				continue;
			}

			std::vector<Element> elements;

			const bool isInMacroLikeCall = IsInMacroLikeCall(source, tokens, open);

			if (isInMacroLikeCall)
			{
				continue;
			}

			const bool isParsed = Parse(source, tokens, query, open, close, elements);

			if (!isParsed)
			{
				continue;
			}

			const std::string base(Indent(source, tokens.m_Offsets[open]));
			const std::string inner = base + unit;
			std::string replacement(source.m_LineEnding);
			replacement += base + "{";

			for (const Element& element : elements)
			{
				replacement.append(source.m_LineEnding);
				replacement += inner;
				AppendElement(replacement, source, tokens, element, inner);
				replacement += ',';
			}

			replacement.append(source.m_LineEnding);
			replacement += base + "}";
			const u32 start = End(tokens, previous);
			const u32 end = End(tokens, close);

			if (source.m_Text.substr(start, end - start) != replacement)
			{
				edits.Add(start, end - start, tokens.m_Lines[open], replacement);
				// Nested wrapped lists produce edits that overlap this one: the driver skips them and runs another round.
			}
		}
	}
} // namespace codeformat
