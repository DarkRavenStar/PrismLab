// Tools/Lint/Src/CppHeads.cpp
// Head classification (see CppHeads.h). Each matcher names the Tools/lint.py pattern it replaces; where the pattern could
// backtrack, the comment says why the greedy reading is the only one that can succeed.

#include "CppHeads.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "CppText.h"
#include "TextMatch.h"

namespace prismlint
{
	namespace
	{
		using namespace textmatch;
		using Group = std::pair<std::size_t, std::size_t>; // offsets of a '(' and its ')'

		constexpr std::string_view ACCESS_WORDS[] = { "public", "private", "protected" };
		constexpr std::string_view RECORD_WORDS[] = { "struct", "class", "union" };
		constexpr std::string_view SCOPE_WORDS[] =
		{ "namespace",
													 "struct",
													 "class",
													 "union",
													 "enum" };
		constexpr std::string_view LOOP_WORDS[] = { "for", "while", "switch" };
		constexpr std::string_view TRAILER_WORDS[] =
		{ "const",    "volatile", "noexcept",
													   "override", "final",
			"mutable" };
		constexpr std::string_view PURE_TAILS[] = { "0", "default", "delete" };
		constexpr std::string_view CONTROL_WORDS[] =
		{
			"if",       "for",      "while",      "switch",        "catch",         "return",
			"sizeof",   "decltype", "alignof",    "alignas",       "static_assert", "noexcept",
			"requires", "throw",    "__declspec", "__attribute__",
		};
		constexpr std::string_view OPERATOR_WORD = "operator";

		std::string_view LeftStrip(std::string_view text)
		{
			return text.substr(std::min(SkipSpaces(text, 0), text.size()));
		}

		std::string_view RightStrip(std::string_view text)
		{
			while (!text.empty() && IsSpace(static_cast<unsigned char>(text.back())))
			{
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
			const std::size_t at = SkipSpaces(head, 0);

			for (std::string_view word : ACCESS_WORDS)
			{
				const std::size_t colon = SkipSpaces(head, at + word.size());
				const bool isAccess = StartsAt(head, at, word) && StartsAt(head, colon, ":") &&
					!StartsAt(head, colon, "::");

				if (isAccess)
				{
					return SkipSpaces(head, colon + 1);
				}
			}

			const std::size_t attribute = AttributeEnd(head, at);

			return attribute == NPOS ? NPOS : SkipSpaces(head, attribute);
		}

		// strip_template_heads: drops leading `template <...>` clauses (every < and > counts, as in the Python).
		std::string_view StripTemplateHeads(std::string_view head)
		{
			while (true)
			{
				const std::size_t word = SkipSpaces(head, 0);
				const std::size_t angle = SkipSpaces(head, word + 8);

				if (!StartsAt(head, word, "template") || !StartsAt(head, angle, "<"))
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
			const bool isWord = BoundaryBefore(head, at) &&
				(StartsAt(head, at, "alignas") || StartsAt(head, at, "__declspec"));

			if (!isWord)
			{
				return NPOS;
			}

			const std::size_t open = SkipSpaces(head, at + (head[at] == 'a' ? 7 : 10));

			if (!StartsAt(head, open, "("))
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

			if (StartsAt(plain, 0, "typedef") && IsSpaceAt(plain, 7))
			{
				at = SkipSpaces(plain, 7);
			}

			name.clear();

			if (WordAt(plain, at, "enum"))
			{
				return true;
			}

			for (std::string_view word : RECORD_WORDS)
			{
				if (!WordAt(plain, at, word))
				{
					continue;
				}

				std::size_t nameStart = SkipSpaces(plain, at + word.size());
				const std::size_t attribute = AttributeEnd(plain, nameStart);
				nameStart = attribute == NPOS ? nameStart : SkipSpaces(plain, attribute);
				name = std::string(plain.substr(nameStart, WordEnd(plain, nameStart) - nameStart));

				return true;
			}

			return false;
		}

		// ^(?:inline\s+)?namespace\b|^extern\b
		bool StartsNamespaceOrExtern(std::string_view head)
		{
			const std::size_t afterInline = IsSpaceAt(head, 6) ? SkipSpaces(head, 6) : NPOS;

			if (StartsAt(head, 0, "inline") && afterInline != NPOS &&
				WordAt(head, afterInline, "namespace"))
			{
				return true;
			}

			return WordAt(head, 0, "namespace") || WordAt(head, 0, "extern");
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
					if (BoundaryBefore(text, at) && BoundaryAfter(text, at + word.size()))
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
				const bool isArrow = StartsAt(head, i, "->");

				if ((isColon || isArrow) && !IsInsideGroup(groups, i))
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
				at = isDestructor ? SkipSpaces(text, at + 1) : at;

				if (at >= text.size() || !IsIdentifierStart(static_cast<unsigned char>(text[at])))
				{
					return NPOS;
				}

				const std::size_t end = WordEnd(text, at);
				const std::size_t next = SkipSpaces(text, end);

				if (next == text.size())
				{
					return end;
				}

				if (isDestructor || !StartsAt(text, next, "::"))
				{
					return NPOS;
				}

				at = SkipSpaces(text, next + 2);
			}

			return NPOS;
		}

		// HEAD_NAME alternative 2 at `at`: operator\s*(?:\(\s*\)|[^\s(]+)\s*$. The end of the name, or NPOS.
		std::size_t OperatorNameEnd(std::string_view text, std::size_t at)
		{
			if (!StartsAt(text, at, OPERATOR_WORD))
			{
				return NPOS;
			}

			const std::size_t symbol = SkipSpaces(text, at + OPERATOR_WORD.size());
			const std::size_t callClose =
				StartsAt(text, symbol, "(") ? SkipSpaces(text, symbol + 1) : NPOS;

			if (callClose != NPOS && StartsAt(text, callClose, ")") &&
				SkipSpaces(text, callClose + 1) == text.size())
			{
				return callClose + 1;
			}

			std::size_t end = symbol;

			while (end < text.size() && text[end] != '(' &&
				   !IsSpace(static_cast<unsigned char>(text[end])))
			{
				++end;
			}

			return end > symbol && SkipSpaces(text, end) == text.size() ? end : NPOS;
		}

		// HEAD_NAME.search: the leftmost start from which a (qualified) name or an operator name runs to the end of `prefix`.
		bool SearchHeadName(std::string_view prefix, std::string& name)
		{
			for (std::size_t at = 0; at < prefix.size(); ++at)
			{
				const unsigned char c = static_cast<unsigned char>(prefix[at]);

				if (!IsIdentifierStart(c) && c != '~')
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
				const bool isWord = BoundaryBefore(trailer, at) &&
					(StartsAt(trailer, at, "noexcept") || StartsAt(trailer, at, "requires"));

				if (isWord && StartsAt(trailer, SkipSpaces(trailer, at + 8), "("))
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
				if (IsSpace(static_cast<unsigned char>(trailer[at])) || trailer[at] == '&')
				{
					++at;
					continue;
				}

				const auto word = std::find_if
				(
					std::begin(TRAILER_WORDS),
					std::end(TRAILER_WORDS),
					[&](std::string_view candidate) { return WordAt(trailer, at, candidate); }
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
				if (!IsSpace(static_cast<unsigned char>(c)))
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
				std::find(std::begin(CONTROL_WORDS), std::end(CONTROL_WORDS), last) !=
				std::end(CONTROL_WORDS);

			return isControl || (last.size() > 1 && IsUpperName(last));
		}

		// The function a declarator names: the last parameter list whose prefix ends in a name and whose trailer holds only
		// qualifiers. A control word or an ALL_CAPS macro name makes it no function.
		HeadClass NameDeclarator(std::string_view declarator)
		{
			const std::vector<Group> groups = TopLevelGroups(declarator);

			for (auto group = groups.rbegin(); group != groups.rend(); ++group)
			{
				const std::string_view prefix = RightStrip(declarator.substr(0, group->first));
				const std::string_view trailer =
					CutSpecificationClause(declarator.substr(group->second + 1));

				std::string name;

				if (!SearchHeadName(prefix, name) || !IsHeadTrailer(trailer))
				{
					continue;
				}

				std::string qualified = name.starts_with(OPERATOR_WORD) ? name : RemoveSpaces(name);

				if (IsStatementName(LastNamePart(qualified)))
				{
					return {};
				}

				return { HeadKind::Function, std::move(qualified) };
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
				at = SkipSpaces(head, at);

				if (at == head.size())
				{
					return count > 0;
				}

				at = AttributeEnd(head, at);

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
				if ((head[at] == ' ' || head[at] == '[') && IsAttributeChainToEnd(head, at))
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
				}
				else if (StartsAt(head, i, "::"))
				{
					++i;
				}
				else if (head[i] == ':' && depth == 0)
				{
					return i + 1;
				}
				else if (head[i] == ':')
				{
					--depth;
				}
			}

			return NPOS;
		}

		// strip_leading_label: the head without one leading `case <expr>:`, `default:` or `label:`; false when there is none.
		bool StripLeadingLabel(std::string_view head, std::string_view& rest)
		{
			if (head.starts_with("else") || head.starts_with("do"))
			{
				return false;
			}

			if (WordAt(head, 0, "case"))
			{
				const std::size_t end = CaseLabelEnd(head);
				rest = end == NPOS ? rest : LeftStrip(head.substr(end));

				return end != NPOS;
			}

			if (head.empty() || !IsIdentifierStart(static_cast<unsigned char>(head[0])))
			{
				return false;
			}

			const std::size_t colon = SkipSpaces(head, WordEnd(head, 0));

			if (!StartsAt(head, colon, ":") || StartsAt(head, colon, "::"))
			{
				return false;
			}

			rest = head.substr(SkipSpaces(head, colon + 1));

			return true;
		}

		// CONTROL_HEAD.match: (?:else\s+)?(?:if(?:\s+constexpr)?|for|while|switch)\s*\( at the start; the offset after the
		// '(' or NPOS.
		std::size_t ControlKeywordEnd(std::string_view head)
		{
			const std::size_t at =
				StartsAt(head, 0, "else") && IsSpaceAt(head, 4) ? SkipSpaces(head, 4) : 0;

			if (StartsAt(head, at, "if"))
			{
				const std::size_t constexprAt = SkipSpaces(head, at + 2);
				const std::size_t afterConstexpr = SkipSpaces(head, constexprAt + 9);

				if (constexprAt > at + 2 && StartsAt(head, constexprAt, "constexpr") &&
					StartsAt(head, afterConstexpr, "("))
				{
					return afterConstexpr + 1;
				}

				return StartsAt(head, constexprAt, "(") ? constexprAt + 1 : NPOS;
			}

			for (std::string_view word : LOOP_WORDS)
			{
				const std::size_t open = SkipSpaces(head, at + word.size());

				if (StartsAt(head, at, word))
				{
					return StartsAt(head, open, "(") ? open + 1 : NPOS;
				}
			}

			return NPOS;
		}
	} // namespace

	std::string CollapseSpaces(std::string_view text)
	{
		std::string out;
		out.reserve(text.size());

		for (std::size_t at = SkipSpaces(text, 0); at < text.size();)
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
						[](char c) { return IsSpace(static_cast<unsigned char>(c)); }
					) -
					text.begin()
				)
			);

			out += out.empty() ? "" : " ";
			out.append(text.substr(at, end - at));
			at = SkipSpaces(text, end);
		}

		return out;
	}

	std::size_t MatchingClose(
		std::string_view text,
		std::size_t start,
		std::size_t stop,
		char open,
		char close
	)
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

		if (MatchTypeHead(plain, result.m_Name) && plain.find('(') == NPOS)
		{
			result.m_Kind = HeadKind::Scope;

			return result;
		}

		if (StartsNamespaceOrExtern(head))
		{
			return
			{
				HeadKind::Scope,
				{},
			};
		}

		const std::vector<Group> groups = TopLevelGroups(head);

		if (groups.empty())
		{
			return {};
		}

		const bool hasTrailingReturn = head.find("->", groups.front().second + 1) != NPOS;

		if (HasScopeKeyword(head.substr(groups.back().second + 1)) && !hasTrailingReturn)
		{
			return
			{
				HeadKind::Scope,
				{},
			}; // a macro call before a namespace or type: VK_DEFINE_HANDLE(X) namespace render {
		}

		const std::string_view beforeParameters = head.substr(0, groups.front().first);

		if (beforeParameters.find('=') != NPOS && beforeParameters.find(OPERATOR_WORD) == NPOS)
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
			const std::size_t value = SkipSpaces(head, at + 1);
			const bool isPureTail = std::any_of
			(
				std::begin(PURE_TAILS),
				std::end(PURE_TAILS),
				[&](std::string_view tail)
				{
					return StartsAt(head, value, tail) &&
						SkipSpaces(head, value + tail.size()) == head.size();
				}
			);

			if (isPureTail)
			{
				head = head.substr(0, at);
				break;
			}
		}

		const std::size_t externAt = SkipSpaces(head, 0);

		if (WordAt(head, externAt, "extern"))
		{
			head = head.substr(externAt + 6);
		}

		HeadClass headClass = ClassifyHead(head);

		return headClass.m_Kind == HeadKind::Function ? headClass.m_Name : std::string();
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
