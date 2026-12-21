// Tools/Lint/Src/CppHeads.cpp
// Head classification (see CppHeads.h). Each matcher is a hand-written equivalent of a regular expression of Tools/Lint.py;
// where the pattern could
// backtrack, the comment says why the greedy reading is the only one that can succeed.

#include "CppHeads.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "CppText.h"
#include "TextMatch.h"
#include "ToolTypes.h"

namespace prismlint
{
	namespace
	{
		constexpr std::size_t NPOS = textmatch::NPOS; // the "not found" position, as in TextMatch.h
		using Group = std::pair<std::size_t, std::size_t>; // offsets of a '(' and its ')'

		constexpr std::string_view ACCESS_WORDS[] = { "public", "private", "protected" };
		constexpr std::string_view RECORD_WORDS[] = { "struct", "class", "union" };
		constexpr std::string_view SCOPE_WORDS[] = { "namespace",
			"struct",
			"class",
			"union",
			"enum" };
		constexpr std::string_view LOOP_WORDS[] = { "for", "while", "switch" };
		constexpr std::string_view TRAILER_WORDS[] = { "const", "volatile", "noexcept",
			"override", "final",
			"mutable" };
		constexpr std::string_view PURE_TAILS[] = { "0", "default", "delete" };
		constexpr std::string_view CONTROL_WORDS[] =
		{
			"if",
			"for",
			"while",
			"switch",
			"catch",
			"return",
			"sizeof",
			"decltype",
			"alignof",
			"alignas",
			"static_assert",
			"noexcept",
			"requires",
			"throw",
			"__declspec",
			"__attribute__",
		};
		constexpr std::string_view OPERATOR_WORD = "operator";

		std::string_view LeftStrip(std::string_view text)
		{
			return text.substr(std::min(textmatch::SkipSpaces(text, 0), text.size()));
		}

		std::string_view RightStrip(std::string_view text)
		{
			while (!text.empty())
			{
				const bool isSpaceByte = IsSpace(static_cast<u8>(text.back()));

				if (!isSpaceByte)
				{
					break;
				}

				text.remove_suffix(1);
			}

			return text;
		}

		std::string_view Strip(std::string_view text)
		{
			return RightStrip(LeftStrip(text));
		}

		// HEAD_PREFIX: one leading access specifier (public:) or [[attribute]]; the offset after it, or NPOS.
		std::size_t HeadPrefixEnd(std::string_view head)
		{
			const std::size_t at = textmatch::SkipSpaces(head, 0);

			for (std::string_view word : ACCESS_WORDS)
			{
				const std::size_t colon = textmatch::SkipSpaces(head, at + word.size());
				const bool isWordAtStart = textmatch::StartsAt(head, at, word);
				const bool isColonAfter = textmatch::StartsAt(head, colon, ":");
				const bool isScopeAfter = textmatch::StartsAt(head, colon, "::");
				const bool isAccess = isWordAtStart && isColonAfter && !isScopeAfter;

				if (isAccess)
				{
					return textmatch::SkipSpaces(head, colon + 1);
				}
			}

			const std::size_t attribute = textmatch::AttributeEnd(head, at);

			return attribute == NPOS ? NPOS : textmatch::SkipSpaces(head, attribute);
		}

		// strip_template_heads: drops leading `template <...>` clauses (every < and > counts, as in the Python).
		std::string_view StripTemplateHeads(std::string_view head)
		{
			while (true)
			{
				const std::size_t word = textmatch::SkipSpaces(head, 0);
				const std::size_t angle = textmatch::SkipSpaces(head, word + 8);

				const bool isTemplateWord = textmatch::StartsAt(head, word, "template");
				const bool isAngleOpen = textmatch::StartsAt(head, angle, "<");

				if (!isTemplateWord || !isAngleOpen)
				{
					return head;
				}

				int depth = 0;
				std::size_t index = angle;

				for (; index < head.size(); ++index)
				{
					depth += head[index] == '<' ? 1 : (head[index] == '>' ? -1 : 0);

					if (depth == 0)
					{
						break;
					}
				}

				head = head.substr(std::min(index + 1, head.size()));
			}
		}

		// \b(?:alignas|__declspec)\s*\([^()]*\) at `at`: the offset after it, or NPOS.
		std::size_t SpecifierCallEnd(std::string_view head, std::size_t at)
		{
			const bool isBoundaryBefore = textmatch::BoundaryBefore(head, at);

			if (!isBoundaryBefore)
			{
				return NPOS;
			}

			const bool isAlignas = textmatch::StartsAt(head, at, "alignas");
			const bool isDeclspec = textmatch::StartsAt(head, at, "__declspec");

			if (!isAlignas && !isDeclspec)
			{
				return NPOS;
			}

			const std::size_t open = textmatch::SkipSpaces(head, at + (head[at] == 'a' ? 7 : 10));

			if (!textmatch::StartsAt(head, open, "("))
			{
				return NPOS;
			}

			const std::size_t close = head.find_first_of("()", open + 1);

			return close != NPOS && head[close] == ')' ? close + 1 : NPOS;
		}

		std::string RemoveSpecifierCalls(std::string_view head)
		{
			std::string out;
			std::size_t copied = 0;

			for (std::size_t at = 0; at < head.size();)
			{
				const std::size_t end = SpecifierCallEnd(head, at);

				if (end == NPOS)
				{
					++at;
					continue;
				}

				out.append(head.substr(copied, at - copied));
				copied = end;
				at = end;
			}

			out.append(head.substr(copied));

			return out;
		}

		// TYPE_HEAD: `[typedef] struct|class|union [[attr]] Name` or `enum ...` at the start; sets the type name ("" for an enum).
		bool MatchTypeHead(std::string_view plain, std::string& name)
		{
			std::size_t at = 0;

			const bool isTypedef = textmatch::StartsAt(plain, 0, "typedef");
			const bool isSpaceAfterTypedef = textmatch::IsSpaceAt(plain, 7);

			if (isTypedef && isSpaceAfterTypedef)
			{
				at = textmatch::SkipSpaces(plain, 7);
			}

			name.clear();

			if (textmatch::WordAt(plain, at, "enum"))
			{
				return true;
			}

			for (std::string_view word : RECORD_WORDS)
			{
				if (!textmatch::WordAt(plain, at, word))
				{
					continue;
				}

				std::size_t nameStart = textmatch::SkipSpaces(plain, at + word.size());
				const std::size_t attribute = textmatch::AttributeEnd(plain, nameStart);
				nameStart = attribute == NPOS ? nameStart : textmatch::SkipSpaces(plain, attribute);
				name = std::string(plain.substr(nameStart, textmatch::WordEnd(plain, nameStart) - nameStart));

				return true;
			}

			return false;
		}

		// ^(?:inline\s+)?namespace\b|^extern\b
		bool StartsNamespaceOrExtern(std::string_view head)
		{
			const std::size_t afterInline = textmatch::IsSpaceAt(head, 6) ? textmatch::SkipSpaces(head, 6) : NPOS;

			const bool isInline = textmatch::StartsAt(head, 0, "inline");
			const bool isNamespaceAfterInline = textmatch::WordAt(head, afterInline, "namespace");

			if (isInline && afterInline != NPOS && isNamespaceAfterInline)
			{
				return true;
			}

			const bool isNamespace = textmatch::WordAt(head, 0, "namespace");
			const bool isExtern = textmatch::WordAt(head, 0, "extern");

			return isNamespace || isExtern;
		}

		// top_level_groups: the parenthesised groups that are not inside another one.
		std::vector<Group> TopLevelGroups(std::string_view head)
		{
			std::vector<Group> groups;
			int depth = 0;
			std::size_t start = 0;

			for (std::size_t i = 0; i < head.size(); ++i)
			{
				if (head[i] == '(')
				{
					start = depth == 0 ? i : start;
					++depth;
				}
				else if (head[i] == ')' && depth > 0 && --depth == 0)
				{
					groups.emplace_back(start, i);
				}
			}

			return groups;
		}

		bool IsInsideGroup(const std::vector<Group>& groups, std::size_t at)
		{
			return std::any_of
			(
				groups.begin(),
				groups.end(),
				[at](const Group& group) { return group.first < at && at < group.second; }
			);
		}

		// SCOPE_KEYWORD.search: \b(namespace|struct|class|union|enum)\b anywhere in text.
		bool HasScopeKeyword(std::string_view text)
		{
			for (std::string_view word : SCOPE_WORDS)
			{
				for (std::size_t at = text.find(word); at != NPOS; at = text.find(word, at + 1))
				{
					const bool isBoundaryBefore = textmatch::BoundaryBefore(text, at);
					const bool isBoundaryAfter = textmatch::BoundaryAfter(text, at + word.size());

					if (isBoundaryBefore && isBoundaryAfter)
					{
						return true;
					}
				}
			}

			return false;
		}

		// Where the declarator ends: at the ':' of a constructor initializer list or the '->' of a trailing return type that
		// follows the first group and is outside every group.
		std::size_t DeclaratorEnd(std::string_view head, const std::vector<Group>& groups)
		{
			for (std::size_t i = groups.front().second + 1; i + 1 < head.size(); ++i)
			{
				const bool isColon = head[i] == ':' && head[i + 1] != ':' && head[i - 1] != ':';
				const bool isArrow = textmatch::StartsAt(head, i, "->");

				const bool isDeclaratorMark = isColon || isArrow;

				if (!isDeclaratorMark)
				{
					continue;
				}

				const bool isInsideGroup = IsInsideGroup(groups, i);

				if (!isInsideGroup)
				{
					return i;
				}
			}

			return head.size();
		}

		// HEAD_NAME alternative 1 at `at`: (?:Name\s*::\s*)*(?:~\s*)?Name\s*$. The end of the name, or NPOS. A name always runs
		// to the end of its word: what follows must be whitespace, `::` or the end, so the greedy reading is the only one.
		std::size_t QualifiedNameEnd(std::string_view text, std::size_t at)
		{
			while (at < text.size())
			{
				const bool isDestructor = text[at] == '~';
				at = isDestructor ? textmatch::SkipSpaces(text, at + 1) : at;

				const bool isNameStart = textmatch::IsIdentifierStartAt(text, at);

				if (!isNameStart)
				{
					return NPOS;
				}

				const std::size_t end = textmatch::WordEnd(text, at);
				const std::size_t next = textmatch::SkipSpaces(text, end);

				if (next == text.size())
				{
					return end;
				}

				const bool isScopeNext = textmatch::StartsAt(text, next, "::");

				if (isDestructor || !isScopeNext)
				{
					return NPOS;
				}

				at = textmatch::SkipSpaces(text, next + 2);
			}

			return NPOS;
		}

		// HEAD_NAME alternative 2 at `at`: operator\s*(?:\(\s*\)|[^\s(]+)\s*$. The end of the name, or NPOS.
		std::size_t OperatorNameEnd(std::string_view text, std::size_t at)
		{
			if (!textmatch::StartsAt(text, at, OPERATOR_WORD))
			{
				return NPOS;
			}

			const std::size_t symbol = textmatch::SkipSpaces(text, at + OPERATOR_WORD.size());
			const std::size_t callClose =
				textmatch::StartsAt(text, symbol, "(") ? textmatch::SkipSpaces(text, symbol + 1) : NPOS;

			const bool isCallClose = textmatch::StartsAt(text, callClose, ")");

			if (callClose != NPOS && isCallClose)
			{
				const bool isCallLast = textmatch::SkipSpaces(text, callClose + 1) == text.size();

				if (isCallLast)
				{
					return callClose + 1;
				}
			}

			std::size_t end = symbol;

			while (end < text.size())
			{
				const bool isSpaceByte = IsSpace(static_cast<u8>(text[end]));

				if (text[end] == '(' || isSpaceByte)
				{
					break;
				}

				++end;
			}

			const bool isNameLast = textmatch::SkipSpaces(text, end) == text.size();

			return end > symbol && isNameLast ? end : NPOS;
		}

		// HEAD_NAME.search: the leftmost start from which a (qualified) name or an operator name runs to the end of `prefix`.
		bool SearchHeadName(std::string_view prefix, std::string& name)
		{
			for (std::size_t at = 0; at < prefix.size(); ++at)
			{
				const u8 c = static_cast<u8>(prefix[at]);

				const bool isNameStart = IsIdentifierStart(c);

				if (!isNameStart && c != '~')
				{
					continue;
				}

				std::size_t end = QualifiedNameEnd(prefix, at);
				end = end != NPOS ? end : OperatorNameEnd(prefix, at);

				if (end != NPOS)
				{
					name = std::string(prefix.substr(at, end - at));

					return true;
				}
			}

			return false;
		}

		// The trailer after a parameter list without a `noexcept(...)` / `requires(...)` clause and all that follows it.
		std::string_view CutSpecificationClause(std::string_view trailer)
		{
			for (std::size_t at = 0; at < trailer.size(); ++at)
			{
				const bool isBoundaryBefore = textmatch::BoundaryBefore(trailer, at);

				if (!isBoundaryBefore)
				{
					continue;
				}

				const bool isNoexcept = textmatch::StartsAt(trailer, at, "noexcept");
				const bool isRequires = textmatch::StartsAt(trailer, at, "requires");

				if (!isNoexcept && !isRequires)
				{
					continue;
				}

				const bool isClauseOpen = textmatch::StartsAt(trailer, textmatch::SkipSpaces(trailer, at + 8), "(");

				if (isClauseOpen)
				{
					return trailer.substr(0, at);
				}
			}

			return trailer;
		}

		// HEAD_TRAILER: only whitespace, const, volatile, noexcept, override, final, mutable, & and && after the parameters.
		bool IsHeadTrailer(std::string_view trailer)
		{
			std::size_t at = 0;

			while (at < trailer.size())
			{
				const bool isSpaceByte = IsSpace(static_cast<u8>(trailer[at]));

				if (isSpaceByte || trailer[at] == '&')
				{
					++at;
					continue;
				}

				const auto word = std::find_if
				(
					std::begin(TRAILER_WORDS),
					std::end(TRAILER_WORDS),
					[&](std::string_view candidate) { return textmatch::WordAt(trailer, at, candidate); }
				);

				if (word == std::end(TRAILER_WORDS))
				{
					return false;
				}

				at += word->size();
			}

			return true;
		}

		// Python str.isupper: at least one cased letter and no lowercase one.
		bool IsUpperName(std::string_view name)
		{
			const bool hasUpper = std::any_of
			(
				name.begin(),
				name.end(),
				[](char c) { return c >= 'A' && c <= 'Z'; }
			);

			const bool hasLower = std::any_of
			(
				name.begin(),
				name.end(),
				[](char c) { return c >= 'a' && c <= 'z'; }
			);

			return hasUpper && !hasLower;
		}

		std::string RemoveSpaces(std::string_view text)
		{
			std::string out;

			for (const char c : text)
			{
				if (!IsSpace(static_cast<u8>(c)))
				{
					out += c;
				}
			}

			return out;
		}

		std::string_view LastNamePart(std::string_view qualified)
		{
			const std::size_t separator = qualified.rfind("::");

			return separator == NPOS ? qualified : qualified.substr(separator + 2);
		}

		bool IsStatementName(std::string_view last)
		{
			const bool isControl =
				std::find(std::begin(CONTROL_WORDS), std::end(CONTROL_WORDS), last) != std::end(CONTROL_WORDS);

			const bool isUpperName = IsUpperName(last);

			const bool isLongName = last.size() > 1;

			return isControl || (isLongName && isUpperName);
		}

		// The function a declarator names: the last parameter list whose prefix ends in a name and whose trailer holds only
		// qualifiers. A control word or an ALL_CAPS macro name makes it no function.
		HeadClass NameDeclarator(std::string_view declarator)
		{
			const std::vector<Group> groups = TopLevelGroups(declarator);

			for (auto group = groups.rbegin(); group != groups.rend(); ++group)
			{
				const std::string_view prefix = RightStrip(declarator.substr(0, group->first));
				const std::string_view trailer = CutSpecificationClause(declarator.substr(group->second + 1));

				std::string name;

				const bool isNameFound = SearchHeadName(prefix, name);

				if (!isNameFound)
				{
					continue;
				}

				const bool isTrailer = IsHeadTrailer(trailer);

				if (!isTrailer)
				{
					continue;
				}

				std::string qualified = name.starts_with(OPERATOR_WORD) ? name : RemoveSpaces(name);

				if (IsStatementName(LastNamePart(qualified)))
				{
					return {};
				}

				return { HeadType::Function, std::move(qualified) };
			}

			return {};
		}

		// CONTROL_ATTRIBUTES.sub: drops the trailing [[likely]] groups. The leftmost start from which a chain of attributes
		// (each after optional whitespace) runs to the end.
		bool IsAttributeChainToEnd(std::string_view head, std::size_t at)
		{
			int count = 0;

			while (true)
			{
				at = textmatch::SkipSpaces(head, at);

				if (at == head.size())
				{
					return count > 0;
				}

				at = textmatch::AttributeEnd(head, at);

				if (at == NPOS)
				{
					return false;
				}

				++count;
			}
		}

		std::string_view StripTrailingAttributes(std::string_view head)
		{
			if (!head.ends_with("]]"))
			{
				return head;
			}

			for (std::size_t at = 0; at < head.size(); ++at)
			{
				const bool isChainStart = head[at] == ' ' || head[at] == '[';
				const bool isChain = isChainStart ? IsAttributeChainToEnd(head, at) : false;

				if (isChain)
				{
					return head.substr(0, at);
				}
			}

			return head;
		}

		// The rest of `case <expr>:` (a ':' at ternary depth 0 that is not part of '::'), or NPOS.
		std::size_t CaseLabelEnd(std::string_view head)
		{
			int depth = 0;

			for (std::size_t i = 4; i < head.size(); ++i)
			{
				if (head[i] == '?')
				{
					++depth;

					continue;
				}

				if (textmatch::StartsAt(head, i, "::"))
				{
					++i;

					continue;
				}

				if (head[i] != ':')
				{
					continue;
				}

				if (depth == 0)
				{
					return i + 1;
				}

				--depth;
			}

			return NPOS;
		}

		// strip_leading_label: the head without one leading `case <expr>:`, `default:` or `label:`; false when there is none.
		bool StripLeadingLabel(std::string_view head, std::string_view& rest)
		{
			const bool isElse = head.starts_with("else");
			const bool isDo = head.starts_with("do");

			if (isElse || isDo)
			{
				return false;
			}

			if (textmatch::WordAt(head, 0, "case"))
			{
				const std::size_t end = CaseLabelEnd(head);
				rest = end == NPOS ? rest : LeftStrip(head.substr(end));

				return end != NPOS;
			}

			const bool isLabelStart = textmatch::IsIdentifierStartAt(head, 0);

			if (!isLabelStart)
			{
				return false;
			}

			const std::size_t colon = textmatch::SkipSpaces(head, textmatch::WordEnd(head, 0));

			const bool isColonAfter = textmatch::StartsAt(head, colon, ":");
			const bool isScopeAfter = textmatch::StartsAt(head, colon, "::");

			if (!isColonAfter || isScopeAfter)
			{
				return false;
			}

			rest = head.substr(textmatch::SkipSpaces(head, colon + 1));

			return true;
		}

		// CONTROL_HEAD.match: (?:else\s+)?(?:if(?:\s+constexpr)?|for|while|switch)\s*\( at the start; the offset after the
		// '(' or NPOS.
		std::size_t ControlKeywordEnd(std::string_view head)
		{
			const std::size_t at =
				textmatch::StartsAt(head, 0, "else") && textmatch::IsSpaceAt(head, 4) ? textmatch::SkipSpaces(head, 4) : 0;

			if (textmatch::StartsAt(head, at, "if"))
			{
				const std::size_t constexprAt = textmatch::SkipSpaces(head, at + 2);
				const std::size_t afterConstexpr = textmatch::SkipSpaces(head, constexprAt + 9);

				const bool isConstexpr = textmatch::StartsAt(head, constexprAt, "constexpr");
				const bool isOpenAfterConstexpr = textmatch::StartsAt(head, afterConstexpr, "(");

				if (constexprAt > at + 2 && isConstexpr && isOpenAfterConstexpr)
				{
					return afterConstexpr + 1;
				}

				return textmatch::StartsAt(head, constexprAt, "(") ? constexprAt + 1 : NPOS;
			}

			for (std::string_view word : LOOP_WORDS)
			{
				const std::size_t open = textmatch::SkipSpaces(head, at + word.size());

				if (textmatch::StartsAt(head, at, word))
				{
					return textmatch::StartsAt(head, open, "(") ? open + 1 : NPOS;
				}
			}

			return NPOS;
		}
	} // namespace

	std::string CollapseSpaces(std::string_view text)
	{
		std::string out;
		out.reserve(text.size());

		for (std::size_t at = textmatch::SkipSpaces(text, 0); at < text.size();)
		{
			const std::size_t end = std::min
			(
				text.size(),
				static_cast<std::size_t>
				(
					std::find_if
					(
						text.begin() + static_cast<std::ptrdiff_t>(at),
						text.end(),
						[](char c) { return IsSpace(static_cast<u8>(c)); }
					) -
					text.begin()
				)
			);

			out += out.empty() ? "" : " ";
			out.append(text.substr(at, end - at));
			at = textmatch::SkipSpaces(text, end);
		}

		return out;
	}

	std::size_t MatchingClose(std::string_view text, std::size_t start, std::size_t stop, char open, char close)
	{
		int depth = 0;

		for (std::size_t i = start; i < stop; ++i)
		{
			depth += text[i] == open ? 1 : (text[i] == close ? -1 : 0);

			if (text[i] == close && depth == 0)
			{
				return i;
			}
		}

		return stop - 1;
	}

	HeadClass ClassifyHead(std::string_view raw)
	{
		const std::string collapsed = CollapseSpaces(raw);
		std::string_view head = collapsed;

		for (std::size_t end = HeadPrefixEnd(head); end != NPOS; end = HeadPrefixEnd(head))
		{
			head = head.substr(end);
		}

		head = Strip(StripTemplateHeads(head));
		const std::string plain = RemoveSpecifierCalls(head);
		HeadClass result;

		const bool isTypeHead = MatchTypeHead(plain, result.m_Name);
		const bool hasParenthesis = plain.find('(') != NPOS;

		if (isTypeHead && !hasParenthesis)
		{
			result.m_Type = HeadType::Scope;

			return result;
		}

		if (StartsNamespaceOrExtern(head))
		{
			return
			{
				HeadType::Scope,
				{},
			};
		}

		const std::vector<Group> groups = TopLevelGroups(head);

		if (groups.empty())
		{
			return {};
		}

		const bool hasTrailingReturn = head.find("->", groups.front().second + 1) != NPOS;

		const bool hasScopeKeyword = HasScopeKeyword(head.substr(groups.back().second + 1));

		if (hasScopeKeyword && !hasTrailingReturn)
		{
			return
			{
				HeadType::Scope,
				{},
			}; // a macro call before a namespace or type: VK_DEFINE_HANDLE(X) namespace render {
		}

		const std::string_view beforeParameters = head.substr(0, groups.front().first);

		const bool hasAssignment = beforeParameters.find('=') != NPOS;
		const bool hasOperatorWord = beforeParameters.find(OPERATOR_WORD) != NPOS;

		if (hasAssignment && !hasOperatorWord)
		{
			return {}; // an initializer: auto x = F(...) { ... }
		}

		return NameDeclarator(head.substr(0, DeclaratorEnd(head, groups)));
	}

	std::string DeclaredFunction(std::string_view head)
	{
		head = RightStrip(head);

		for (std::size_t at = head.find('='); at != NPOS; at = head.find('=', at + 1))
		{
			const std::size_t value = textmatch::SkipSpaces(head, at + 1);
			const bool isPureTail = std::any_of
			(
				std::begin(PURE_TAILS),
				std::end(PURE_TAILS),
				[&](std::string_view tail)
				{
					const bool isTailAt = textmatch::StartsAt(head, value, tail);

					if (!isTailAt)
					{
						return false;
					}

					return textmatch::SkipSpaces(head, value + tail.size()) == head.size();
				}
			);

			if (isPureTail)
			{
				head = head.substr(0, at);
				break;
			}
		}

		const std::size_t externAt = textmatch::SkipSpaces(head, 0);

		if (textmatch::WordAt(head, externAt, "extern"))
		{
			head = head.substr(externAt + 6);
		}

		HeadClass headClass = ClassifyHead(head);

		return headClass.m_Type == HeadType::Function ? headClass.m_Name : std::string();
	}

	bool IsControlHead(std::string_view raw)
	{
		const std::string collapsed = CollapseSpaces(raw);
		std::string_view head = StripTrailingAttributes(collapsed);

		for (std::string_view rest; StripLeadingLabel(head, rest);)
		{
			head = rest;
		}

		if (head == "else" || head == "do")
		{
			return true;
		}

		if (head.empty())
		{
			return false;
		}

		while (!head.empty())
		{
			const std::size_t open = ControlKeywordEnd(head);

			if (open == NPOS)
			{
				return false;
			}

			const std::size_t close = MatchingClose(head, open - 1, head.size(), '(', ')');

			if (head[close] != ')')
			{
				return false;
			}

			head = Strip(head.substr(close + 1));
		}

		return true;
	}
} // namespace prismlint
