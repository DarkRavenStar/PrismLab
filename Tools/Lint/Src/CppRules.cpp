// Tools/Lint/Src/CppRules.cpp
// Per-file rule findings (see CppRules.h). Brace walks run over the SIMD-gathered offsets of { } ( ) ; instead of every
// byte; pattern searches jump between the bytes a pattern can start with.

#include "CppRules.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "CppHeads.h"
#include "TextMatch.h"
#include "ToolTypes.h"

namespace prismlint
{
	namespace
	{
		constexpr std::size_t NPOS = textmatch::NPOS; // the "not found" position, as in TextMatch.h
		constexpr std::string_view RECORD_WORDS[] = { "struct", "class", "union" };
		constexpr std::string_view STRUCTURE_SPECIALS = ";{}()"; // bytes a base clause stops at
		// bytes before a type keyword searched for `friend`
		constexpr std::size_t FRIEND_LOOKBACK = 64;
		constexpr std::string_view UNNAMED_TYPE = "(unnamed)";
		// the words the matches of each pattern start with
		constexpr std::string_view TYPE_WORDS[] = { "enum", "struct", "class", "union" };
		constexpr std::string_view ALIAS_WORDS[] = { "using", "concept" };
		constexpr std::string_view NAMESPACE_WORDS[] = { "namespace" };
		constexpr std::string_view STD_WORDS[] = { "std" };

		constexpr std::string_view NON_CALL_WORDS[] =
		{
			"if",
			"while",
			"for",
			"switch",
			"catch",
			"return",
			"constexpr",
			"sizeof",
			"alignof",
			"decltype",
			"defined",
			"static_cast",
			"reinterpret_cast",
			"const_cast",
			"dynamic_cast",
			"noexcept",
			"requires",
			"typeid",
			"bool",
			"char",
			"char8_t",
			"char16_t",
			"char32_t",
			"wchar_t",
			"short",
			"int",
			"long",
			"float",
			"double",
			"signed",
			"unsigned",
			"void",
		};

		bool IsConditionCallName(std::string_view word)
		{
			const bool isMacro = word.starts_with("CORE_") || word.starts_with("MARK_");
			const bool isExcluded =
				std::find(std::begin(NON_CALL_WORDS), std::end(NON_CALL_WORDS), word) != std::end(NON_CALL_WORDS);

			const bool isIdentifier = !word.empty() ? IsIdentifierStart(static_cast<u8>(word.front())) : false;

			return isIdentifier && !isMacro && !isExcluded;
		}

		struct ConditionToken
		{
			std::string_view m_Text;
			std::size_t m_Offset = 0;
			std::size_t m_Mate = NPOS;
			std::size_t m_Separator = NPOS; // last top-level semicolon of an opening delimiter
			std::string_view m_TemplateName{}; // base name of a balanced <...> ending here
			std::size_t m_Calls = 0; // inclusive prefix counts
			std::size_t m_Joins = 0;
			bool m_IsLambdaBody = false; // an opening brace whose calls and joins belong to the lambda's own statements
		};

		struct TemplateOpen
		{
			std::size_t m_Token;
			std::size_t m_Depth;
		};

		bool IsExpressionCall(const std::vector<ConditionToken>& tokens, std::size_t at)
		{
			if (at == 0)
			{
				return false;
			}

			const ConditionToken& previous = tokens[at - 1];
			const std::string_view text = previous.m_Text;

			if (text == ">")
			{
				return IsConditionCallName(previous.m_TemplateName);
			}

			if (text == ")")
			{
				// A builtin C-style cast is not a parenthesized callable.
				const std::size_t open = previous.m_Mate;
				const bool hasPrefix = open != NPOS && open > 0;
				const bool isDecltype = hasPrefix ? tokens[open - 1].m_Text == "decltype" : false;
				const bool isSingleWord = open != NPOS ? open + 2 == at - 1 : false;
				const bool isTypeWord = isSingleWord ? !IsConditionCallName(tokens[open + 1].m_Text) : false;

				return !isDecltype && !isTypeWord;
			}

			if (text == "]")
			{
				// [](...) declares lambda parameters; array[index](...) invokes a callable element.
				const std::size_t open = previous.m_Mate;
				const bool hasBase = open != NPOS && open > 0;
				const std::string_view base = hasBase ? tokens[open - 1].m_Text : std::string_view{};
				const bool isName = IsConditionCallName(base);

				return isName || base == ")" || base == "]" || base == ">";
			}

			const bool isName = IsConditionCallName(text);

			return text == "}" || isName;
		}

		// A `[` that does not follow something that can be subscripted starts a lambda.
		bool IsLambdaIntroducer(const std::vector<ConditionToken>& tokens, std::size_t open)
		{
			if (open == 0)
			{
				return true;
			}

			const std::string_view before = tokens[open - 1].m_Text;
			const bool isName = IsConditionCallName(before);

			return !isName && before != ")" && before != "]" && before != ">";
		}

		// One forward token pass. Delimiter stacks and prefix counts make all later range queries constant time.
		std::vector<ConditionToken> ConditionTokens(std::string_view code)
		{
			std::vector<ConditionToken> tokens;
			std::vector<std::size_t> delimiters;
			std::vector<TemplateOpen> angles;
			std::size_t calls = 0;
			std::size_t joins = 0;
			std::size_t lambdaDepth = NPOS; // delimiter depth of a lambda introducer whose body has not opened yet

			for (std::size_t at = 0; at < code.size();)
			{
				if (IsSpace(static_cast<u8>(code[at])))
				{
					++at;
					continue;
				}

				const std::size_t start = at++;
				const bool isWord = IsWord(static_cast<u8>(code[start]));

				if (isWord)
				{
					at = textmatch::WordEnd(code, start);
				}
				else
				{
					const bool hasNext = at < code.size();
					const bool isJoin = hasNext ? (code[start] == '&' || code[start] == '|') && code[at] == code[start] : false;
					at += isJoin ? 1 : 0;
				}

				const std::size_t index = tokens.size();
				tokens.push_back({ code.substr(start, at - start), start });
				ConditionToken& token = tokens.back();
				const std::string_view text = token.m_Text;
				const bool isOpen = text == "(" || text == "[" || text == "{";
				const bool isClose = text == ")" || text == "]" || text == "}";
				const bool isCall = text == "(" ? IsExpressionCall(tokens, index) : false;
				const std::size_t next = textmatch::SkipSpaces(code, at);
				const char after = next < code.size() ? code[next] : '\0';
				const bool isTypeEnd = after == '>' || after == ',' || after == ')' || after == '.';
				const bool hasAngles = !angles.empty();
				// A trailing T&& in template type arguments is a reference, not a logical join.
				const bool isReference = text == "&&" && hasAngles && isTypeEnd;
				const bool isJoin = text == "&&" || text == "||";
				calls += isCall ? 1 : 0;
				joins += isJoin && !isReference ? 1 : 0;
				token.m_Calls = calls;
				token.m_Joins = joins;
				const bool hasDelimiters = !delimiters.empty();

				if (isOpen)
				{
					const bool isLambdaBody = text == "{" && lambdaDepth == delimiters.size();

					if (isLambdaBody)
					{
						token.m_IsLambdaBody = true;
						lambdaDepth = NPOS;
					}

					delimiters.push_back(index);
				}
				else if (isClose && hasDelimiters)
				{
					const std::size_t open = delimiters.back();
					const std::string_view opening = tokens[open].m_Text;
					const bool isPair =
						(opening == "(" && text == ")") || (opening == "[" && text == "]") || (opening == "{" && text == "}");

					if (isPair)
					{
						token.m_Mate = open;
						tokens[open].m_Mate = index;
					}

					delimiters.pop_back();

					if (isPair && tokens[open].m_IsLambdaBody)
					{
						// The body is left out of every range around the lambda: its own if and return are checked there.
						calls = tokens[open].m_Calls;
						joins = tokens[open].m_Joins;
						token.m_Calls = calls;
						token.m_Joins = joins;
					}

					const bool isLambdaStart = isPair && text == "]" && IsLambdaIntroducer(tokens, open);

					if (isLambdaStart)
					{
						lambdaDepth = delimiters.size();
					}
				}
				else if (text == ";" && hasDelimiters)
				{
					tokens[delimiters.back()].m_Separator = index;
				}

				if (text == "<" && index > 0)
				{
					const std::string_view before = tokens[index - 1].m_Text;
					const bool isName = IsIdentifierStart(static_cast<u8>(before.front()));

					if (isName || before == ">")
					{
						angles.push_back({ index, delimiters.size() });
					}
				}
				else if (text == ">" && hasAngles)
				{
					const TemplateOpen open = angles.back();

					if (open.m_Depth == delimiters.size())
					{
						token.m_TemplateName = tokens[open.m_Token - 1].m_Text;
						angles.pop_back();
					}
				}

				while (!angles.empty())
				{
					const bool isOutside = angles.back().m_Depth > delimiters.size();
					const bool isBoundary = text == ";" && angles.back().m_Depth == delimiters.size();

					if (!isOutside && !isBoundary)
					{
						break;
					}

					angles.pop_back();
				}
			}

			return tokens;
		}

		// Walks the braces of a namespace / type / extern block: functions are recorded, scopes walked into (scan of scan_cpp).
		class FunctionScanner
		{
		public:
			FunctionScanner(
				const SourceFile& file,
				std::vector<FunctionDefinition>& definitions,
				std::vector<FunctionDeclaration>& declarations
			)
				: m_File(file)
				, m_Code(file.m_Stripped)
				, m_Definitions(definitions)
				, m_Declarations(declarations)
			{
			}

			void Scan(std::size_t start, std::size_t stop);

		private:
			const SourceFile& m_File;
			std::string_view m_Code;
			std::vector<FunctionDefinition>& m_Definitions;
			std::vector<FunctionDeclaration>& m_Declarations;
			std::vector<std::string> m_Scope;

			std::string Qualify(const std::string& name) const;
			void OnSemicolon(std::size_t headStart, std::size_t at);
			std::size_t OnOpenBrace(std::size_t headStart, std::size_t at, std::size_t stop);
		};

		std::string FunctionScanner::Qualify(const std::string& name) const
		{
			const bool isQualified = name.find("::") != std::string::npos;
			const bool isScopeEmpty = m_Scope.empty();

			if (isQualified || isScopeEmpty)
			{
				return name;
			}

			std::string qualified;

			for (const std::string& part : m_Scope)
			{
				qualified += part + "::";
			}

			return qualified + name;
		}

		void FunctionScanner::OnSemicolon(std::size_t headStart, std::size_t at)
		{
			const std::string_view head = m_Code.substr(headStart, at - headStart);
			const std::string name = DeclaredFunction(head);

			if (!name.empty())
			{
				const std::size_t first = headStart + std::min(textmatch::SkipSpaces(head, 0), head.size());
				m_Declarations.push_back({ Qualify(name), m_File.LineOf(first) });
			}
		}

		std::size_t FunctionScanner::OnOpenBrace(std::size_t headStart, std::size_t at, std::size_t stop)
		{
			const std::size_t end = MatchingBrace(m_File, at, stop);
			HeadClass head = ClassifyHead(m_Code.substr(headStart, at - headStart));

			if (head.m_Type == HeadType::Function)
			{
				m_Definitions.push_back({ Qualify(head.m_Name),
					static_cast<u32>(at),
					static_cast<u32>(end) });
			}
			else if (head.m_Type == HeadType::Scope)
			{
				const bool isNamed = !head.m_Name.empty();

				if (isNamed)
				{
					m_Scope.push_back(std::move(head.m_Name));
				}

				Scan(at + 1, end);

				if (isNamed)
				{
					m_Scope.pop_back();
				}
			}

			return end;
		}

		void FunctionScanner::Scan(std::size_t start, std::size_t stop)
		{
			const std::vector<u32>& structure = m_File.m_Structure;
			std::size_t headStart = start;
			std::size_t k = FirstAtOrAfter(structure, start);
			const std::size_t structureSize = structure.size();

			while (k < structureSize && structure[k] < stop)
			{
				const std::size_t at = structure[k];
				const char c = m_Code[at];

				if (c == ';')
				{
					OnSemicolon(headStart, at);
				}

				if (c == ';' || c == '}')
				{
					headStart = at + 1;
				}

				if (c == '{')
				{
					const std::size_t end = OnOpenBrace(headStart, at, stop);
					headStart = end + 1;
					k = FirstAtOrAfter(structure, end + 1);
					continue;
				}

				++k;
			}
		}

		// The walk of control_nesting: braces inside an open parenthesis never end the head of the statement around them.
		class NestingWalker
		{
		public:
			NestingWalker(const SourceFile& file, std::size_t open)
				: m_File(file)
				, m_Code(file.m_Stripped)
				, m_Open(open)
			{
			}

			void Walk(std::size_t start, std::size_t stop, u32 depth);

			Nesting m_Deepest;

		private:
			const SourceFile& m_File;
			std::string_view m_Code;
			std::size_t m_Open;

			u32 BlockDepth(std::size_t headStart, std::size_t at, u32 depth);
		};

		// The depth inside the block opened at `at`: one more when its head is control flow.
		u32 NestingWalker::BlockDepth(std::size_t headStart, std::size_t at, u32 depth)
		{
			if (!IsControlHead(m_Code.substr(headStart, at - headStart)))
			{
				return depth;
			}

			if (depth + 1 > m_Deepest.m_Depth)
			{
				m_Deepest = { depth + 1, m_File.LineOf(at) - m_File.LineOf(m_Open) };
			}

			return depth + 1;
		}

		void NestingWalker::Walk(std::size_t start, std::size_t stop, u32 depth)
		{
			const std::vector<u32>& structure = m_File.m_Structure;
			std::size_t headStart = start;
			int parens = 0;
			std::size_t k = FirstAtOrAfter(structure, start);
			const std::size_t structureSize = structure.size();

			while (k < structureSize && structure[k] < stop)
			{
				const std::size_t at = structure[k];
				const char c = m_Code[at];
				parens += c == '(' ? 1 : 0;
				parens = c == ')' ? std::max(parens - 1, 0) : parens;
				headStart = (c == ';' || c == '}') && parens == 0 ? at + 1 : headStart;

				if (c != '{')
				{
					++k;
					continue;
				}

				const std::size_t end = MatchingBrace(m_File, at, stop);
				Walk(at + 1, end, parens == 0 ? BlockDepth(headStart, at, depth) : depth);
				headStart = parens == 0 ? end + 1 : headStart;
				k = FirstAtOrAfter(structure, end + 1);
			}
		}

		bool IsStructureSpecial(char c)
		{
			return STRUCTURE_SPECIALS.find(c) != std::string_view::npos;
		}

		// \((?:[^;{}()]|\([^;{}()]*\))*\) at `at`: the offset after it, or NPOS.
		std::size_t ParenGroupEnd(std::string_view text, std::size_t at)
		{
			for (std::size_t i = at + 1; i < text.size();)
			{
				if (!IsStructureSpecial(text[i]))
				{
					++i;
					continue;
				}

				if (text[i] == ')')
				{
					return i + 1;
				}

				const std::size_t inner = text[i] == '(' ? text.find_first_of(STRUCTURE_SPECIALS, i + 1) : NPOS;

				if (inner == NPOS || text[inner] != ')')
				{
					return NPOS;
				}

				i = inner + 1;
			}

			return NPOS;
		}

		// BASE_CLAUSE at `at`: bytes other than ; { } ( ) and parenthesised groups nested two deep; the offset after it.
		std::size_t BaseClauseEnd(std::string_view text, std::size_t at)
		{
			while (at < text.size())
			{
				const std::size_t group = text[at] == '(' ? ParenGroupEnd(text, at) : NPOS;

				if (group != NPOS)
				{
					at = group;
				}
				else if (!IsStructureSpecial(text[at]))
				{
					++at;
				}
				else
				{
					break;
				}
			}

			return at;
		}

		std::size_t RecordWordLength(std::string_view text, std::size_t at)
		{
			for (std::string_view word : RECORD_WORDS)
			{
				if (textmatch::StartsAt(text, at, word))
				{
					return word.size();
				}
			}

			return 0;
		}

		struct LocalTypeMatch
		{
			std::size_t m_End = NPOS;
			std::string_view m_Name;
			bool m_IsEnum = false;
		};

		// LOCAL_TYPE at `at` of `text` (a body without its `{`): (enum )?struct|class|union [attributes] Name [final]
		// [: bases] {. Lookbehind: the byte before is no word character and no ':'.
		LocalTypeMatch MatchLocalType(std::string_view text, std::size_t at)
		{
			LocalTypeMatch match;

			if (at > 0)
			{
				const bool isWordBefore = IsWord(static_cast<u8>(text[at - 1]));

				if (isWordBefore || text[at - 1] == ':')
				{
					return match;
				}
			}

			std::size_t q = at;

			const bool isEnumWord = textmatch::StartsAt(text, q, "enum");
			const bool isSpaceAfterEnum = textmatch::IsSpaceAt(text, q + 4);

			if (isEnumWord && isSpaceAfterEnum)
			{
				match.m_IsEnum = true;
				q = textmatch::SkipSpaces(text, q + 4);
			}

			const std::size_t keyword = RecordWordLength(text, q);

			const bool isSpaceAfterKeyword = textmatch::IsSpaceAt(text, q + keyword);

			if (keyword == 0 || !isSpaceAfterKeyword)
			{
				return match;
			}

			const std::size_t nameStart = textmatch::SkipTypeAttributes(text, textmatch::SkipSpaces(text, q + keyword));
			const std::size_t nameEnd = textmatch::WordEnd(text, nameStart);
			q = textmatch::SkipSpaces(text, nameEnd);
			q = textmatch::StartsAt(text, q, "final") ? textmatch::SkipSpaces(text, q + 5) : q;
			q = textmatch::CharAt(text, q, ':') && !textmatch::StartsAt(text, q, "::") ? BaseClauseEnd(text, q + 1) : q;

			if (textmatch::CharAt(text, q, '{'))
			{
				match.m_End = q + 1;
				match.m_Name = text.substr(nameStart, nameEnd - nameStart);
			}

			return match;
		}

		// The lookahead of TYPE_DECLARATION after a name: { ; a ':' that is not '::', or `final`.
		bool IsDeclarationEnd(std::string_view code, std::size_t at)
		{
			const bool isBrace = textmatch::CharAt(code, at, '{');
			const bool isSemicolon = textmatch::CharAt(code, at, ';');
			const bool isColon = textmatch::CharAt(code, at, ':');
			const bool isScope = textmatch::StartsAt(code, at, "::");
			const bool isFinalWord = textmatch::WordAt(code, at, "final");

			return isBrace || isSemicolon || (isColon && !isScope) || isFinalWord;
		}

		struct DeclarationMatch
		{
			std::size_t m_End = NPOS;
			std::string_view m_Name;
		};

		// ([A-Za-z_]\w*)\s*(?=\{|;|:(?!:)|final\b) at `at`. When the whole word fails, a name ending in "final" can still match
		// as the shorter name followed by the `final` lookahead (the only shorter reading the pattern can take).
		DeclarationMatch MatchDeclaredName(std::string_view code, std::size_t at)
		{
			if (!textmatch::IsIdentifierStartAt(code, at))
			{
				return {};
			}

			const std::size_t end = textmatch::WordEnd(code, at);
			const std::size_t after = textmatch::SkipSpaces(code, end);

			if (IsDeclarationEnd(code, after))
			{
				return { after, code.substr(at, end - at) };
			}

			const bool hasFinalRoom = end - at > 5;
			const bool isFinalSuffix = hasFinalRoom ? code.substr(end - 5, 5) == "final" : false;

			return isFinalSuffix ? DeclarationMatch{ end - 5, code.substr(at, end - 5 - at) } : DeclarationMatch{};
		}

		// The part of TYPE_DECLARATION after the keyword: \s+ [attributes] [EXPORT_MACRO\s+] Name.
		DeclarationMatch MatchTypeTail(std::string_view code, std::size_t at)
		{
			if (!textmatch::IsSpaceAt(code, at))
			{
				return {};
			}

			const std::size_t nameStart = textmatch::SkipTypeAttributes(code, textmatch::SkipSpaces(code, at));
			std::size_t macroEnd = nameStart;

			const std::size_t codeSize = code.size();

			while (macroEnd < codeSize &&
				   ((code[macroEnd] >= 'A' && code[macroEnd] <= 'Z') ||
					(code[macroEnd] >= '0' && code[macroEnd] <= '9' && macroEnd > nameStart) ||
					(code[macroEnd] == '_' && macroEnd > nameStart)))
			{
				++macroEnd;
			}

			const bool isSpaceAfterMacro = textmatch::IsSpaceAt(code, macroEnd);

			if (macroEnd > nameStart && isSpaceAfterMacro)
			{
				const DeclarationMatch afterMacro = MatchDeclaredName(code, textmatch::SkipSpaces(code, macroEnd));

				if (afterMacro.m_End != NPOS)
				{
					return afterMacro;
				}
			}

			return MatchDeclaredName(code, nameStart);
		}

		// TYPE_DECLARATION at `at`: the alternatives `enum class|struct`, class, struct, union, enum in the pattern's order.
		DeclarationMatch MatchTypeDeclaration(std::string_view code, std::size_t at)
		{
			if (!textmatch::BoundaryBefore(code, at))
			{
				return {};
			}

			const bool isEnumWord = textmatch::StartsAt(code, at, "enum");
			const bool isSpaceAfterEnum = textmatch::IsSpaceAt(code, at + 4);

			if (isEnumWord && isSpaceAfterEnum)
			{
				const std::size_t inner = textmatch::SkipSpaces(code, at + 4);
				const std::size_t length =
					textmatch::StartsAt(code, inner, "class") ? 5 : (textmatch::StartsAt(code, inner, "struct") ? 6 : 0);

				const DeclarationMatch scoped = length > 0 ? MatchTypeTail(code, inner + length) : DeclarationMatch{};

				if (scoped.m_End != NPOS)
				{
					return scoped;
				}
			}

			for (std::string_view word :
				 { std::string_view("class"), std::string_view("struct"), std::string_view("union"), std::string_view("enum") })
			{
				if (textmatch::StartsAt(code, at, word))
				{
					return MatchTypeTail(code, at + word.size());
				}
			}

			return {};
		}

		// FRIEND_BEFORE: `friend` (a whole word on its left) then only whitespace up to `at`, within FRIEND_LOOKBACK bytes.
		bool IsAfterFriend(std::string_view code, std::size_t at)
		{
			const std::size_t window = at > FRIEND_LOOKBACK ? at - FRIEND_LOOKBACK : 0;
			std::size_t end = at;

			while (end > window)
			{
				const bool isSpaceByte = IsSpace(static_cast<u8>(code[end - 1]));

				if (!isSpaceByte)
				{
					break;
				}

				--end;
			}

			const bool hasFriendRoom = end >= window + 6;

			if (!hasFriendRoom)
			{
				return false;
			}

			const bool isFriendWord = code.substr(end - 6, 6) == "friend";
			const bool isBoundaryBefore = textmatch::BoundaryBefore(code, end - 6);

			return isFriendWord && isBoundaryBefore;
		}

		// ALIAS_DECLARATION at `at`: \b(?:using|concept)\s+(Name)\s*=
		DeclarationMatch MatchAlias(std::string_view code, std::size_t at)
		{
			const std::size_t length =
				textmatch::StartsAt(code, at, "using") ? 5 : (textmatch::StartsAt(code, at, "concept") ? 7 : 0);

			const bool isBoundaryBefore = textmatch::BoundaryBefore(code, at);
			const bool isSpaceAfterWord = textmatch::IsSpaceAt(code, at + length);

			if (length == 0 || !isBoundaryBefore || !isSpaceAfterWord)
			{
				return {};
			}

			const std::size_t nameStart = textmatch::SkipSpaces(code, at + length);
			const std::size_t nameEnd = textmatch::WordEnd(code, nameStart);
			const std::size_t equals = textmatch::SkipSpaces(code, nameEnd);

			const bool isNameStart = textmatch::IsIdentifierStartAt(code, nameStart);
			const bool isEquals = textmatch::CharAt(code, equals, '=');

			if (!isNameStart || !isEquals)
			{
				return {};
			}

			return { equals + 1, code.substr(nameStart, nameEnd - nameStart) };
		}

		// One `::` step of a namespace name: \s*::\s*(?:inline\s+)?Name; the offset after the name, or NPOS.
		std::size_t NamespacePartEnd(std::string_view code, std::size_t at)
		{
			const std::size_t colons = textmatch::SkipSpaces(code, at);

			if (!textmatch::StartsAt(code, colons, "::"))
			{
				return NPOS;
			}

			const std::size_t part = textmatch::SkipSpaces(code, colons + 2);
			const std::size_t afterInline = textmatch::SkipSpaces(code, part + 6);

			const bool isInlineWord = textmatch::StartsAt(code, part, "inline");
			const bool isSpaceAfterInline = textmatch::IsSpaceAt(code, part + 6);
			const bool isNameAfterInline = textmatch::IsIdentifierStartAt(code, afterInline);

			if (isInlineWord && isSpaceAfterInline && isNameAfterInline)
			{
				return textmatch::WordEnd(code, afterInline);
			}

			return textmatch::IsIdentifierStartAt(code, part) ? textmatch::WordEnd(code, part) : NPOS;
		}

		// NAMESPACE_DECLARATION at `at`: \bnamespace\s+ [[attributes]] A::inline B::C, then { or = (the name is the whole chain).
		DeclarationMatch MatchNamespace(std::string_view code, std::size_t at)
		{
			const bool isBoundaryBefore = textmatch::BoundaryBefore(code, at);
			const bool isNamespaceWord = textmatch::StartsAt(code, at, "namespace");
			const bool isSpaceAfterWord = textmatch::IsSpaceAt(code, at + 9);

			if (!isBoundaryBefore || !isNamespaceWord || !isSpaceAfterWord)
			{
				return {};
			}

			std::size_t nameStart = textmatch::SkipSpaces(code, at + 9);

			for (std::size_t end = textmatch::AttributeEnd(code, nameStart); end != NPOS;
				 end = textmatch::AttributeEnd(code, nameStart))
			{
				nameStart = textmatch::SkipSpaces(code, end);
			}

			if (!textmatch::IsIdentifierStartAt(code, nameStart))
			{
				return {};
			}

			std::size_t nameEnd = textmatch::WordEnd(code, nameStart);

			for (std::size_t next = NamespacePartEnd(code, nameEnd); next != NPOS; next = NamespacePartEnd(code, nameEnd))
			{
				nameEnd = next;
			}

			const std::size_t after = textmatch::SkipSpaces(code, nameEnd);

			const bool isBrace = textmatch::CharAt(code, after, '{');
			const bool isEquals = textmatch::CharAt(code, after, '=');

			if (!isBrace && !isEquals)
			{
				return {};
			}

			return { after, code.substr(nameStart, nameEnd - nameStart) };
		}

		std::string_view StripSpaces(std::string_view text)
		{
			const std::size_t first = textmatch::SkipSpaces(text, 0);
			std::size_t last = text.size();

			while (last > first)
			{
				const bool isSpaceByte = IsSpace(static_cast<u8>(text[last - 1]));

				if (!isSpaceByte)
				{
					break;
				}

				--last;
			}

			return text.substr(first, last - first);
		}

		// Every part of a namespace chain, each stripped and without a leading `inline `.
		void AddNamespaceParts(std::size_t offset, std::string_view chain, std::vector<NamedDeclaration>& named)
		{
			for (std::size_t start = 0; start <= chain.size();)
			{
				const std::size_t separator = std::min(chain.find("::", start), chain.size());
				std::string_view part = StripSpaces(chain.substr(start, separator - start));

				const bool isInlineWord = part.starts_with("inline");
				const bool isSpaceAfterInline = textmatch::IsSpaceAt(part, 6);

				if (isInlineWord && isSpaceAfterInline)
				{
					part = part.substr(textmatch::SkipSpaces(part, 6));
				}

				named.push_back({ offset, std::string(part) });
				start = separator + 2;
			}
		}

		bool IsUpper(char c)
		{
			return c >= 'A' && c <= 'Z';
		}

		bool IsLower(char c)
		{
			return c >= 'a' && c <= 'z';
		}

		bool IsAsciiDigit(char c)
		{
			return c >= '0' && c <= '9';
		}

		// PASCAL_NAME.fullmatch: [A-Z][A-Za-z0-9]*[a-z][A-Za-z0-9]*
		bool IsPascalName(std::string_view name)
		{
			const bool isAlphanumeric = std::all_of
			(
				name.begin(),
				name.end(),
				[](char c)
				{
					const bool isUpper = IsUpper(c);
					const bool isLower = IsLower(c);
					const bool isDigit = IsAsciiDigit(c);

					return isUpper || isLower || isDigit;
				}
			);

			if (name.empty())
			{
				return false;
			}

			const bool isUpperFirst = IsUpper(name[0]);

			if (!isUpperFirst || !isAlphanumeric)
			{
				return false;
			}

			return std::any_of(name.begin() + 1, name.end(), IsLower);
		}

		std::size_t RunEnd(std::string_view name, std::size_t at, bool (*isClass)(char))
		{
			while (at < name.size())
			{
				const bool isInClass = isClass(name[at]);

				if (!isInClass)
				{
					break;
				}

				++at;
			}

			return at;
		}

		// The end of the ACRONYM_WORD token at `at`: [A-Z]+(?=[A-Z][a-z]) | [A-Z]?[a-z]+ | [A-Z]+ | \d+ (UIScale -> UI Scale).
		std::size_t AcronymWordEnd(std::string_view name, std::size_t at)
		{
			if (IsAsciiDigit(name[at]))
			{
				return RunEnd(name, at, IsAsciiDigit);
			}

			if (IsLower(name[at]))
			{
				return RunEnd(name, at, IsLower);
			}

			const std::size_t upperEnd = RunEnd(name, at, IsUpper);
			const bool hasNextLetter = upperEnd < name.size();
			const bool isLowerNext = hasNextLetter ? IsLower(name[upperEnd]) : false;

			if (upperEnd - at >= 2 && isLowerNext)
			{
				return upperEnd - 1;
			}

			if (upperEnd - at == 1 && isLowerNext)
			{
				return RunEnd(name, upperEnd, IsLower);
			}

			return upperEnd;
		}

		// str.capitalize: "UI" -> "Ui".
		std::string Capitalize(std::string_view word)
		{
			std::string out(word);

			for (std::size_t i = 0; i < out.size(); ++i)
			{
				const bool isUpperWanted = i == 0;
				const char c = out[i];
				out[i] = isUpperWanted && IsLower(c)
					? static_cast<char>(c - 'a' + 'A')
													 : (!isUpperWanted && IsUpper(c) ? static_cast<char>(c - 'A' + 'a') : c);
			}

			return out;
		}

		// The acronym a title-case word stands for (the last preferred one whose capitalized form it is), or "".
		std::string_view PreferredSpelling(std::string_view word, const std::vector<std::string>& preferred)
		{
			std::string_view found;

			for (const std::string& acronym : preferred)
			{
				found = Capitalize(acronym) == word ? std::string_view(acronym) : found;
			}

			return found;
		}
	} // namespace

	CompoundExpressions FindCompoundExpressions(const SourceFile& file)
	{
		const std::vector<ConditionToken> tokens = ConditionTokens(file.m_Stripped);
		const std::size_t count = tokens.size();
		std::vector<std::size_t> statementEnds(count + 1, count);

		// The next semicolon at this delimiter level. Nested lambdas and braced initializers are skipped as units.
		for (std::size_t i = count; i > 0;)
		{
			--i;
			const ConditionToken& token = tokens[i];
			const bool isEnd = token.m_Text == ";" || token.m_Text == "}";
			const bool isOpening = token.m_Mate != NPOS && token.m_Mate > i;
			statementEnds[i] = isEnd ? i : statementEnds[isOpening ? token.m_Mate + 1 : i + 1];
		}

		CompoundExpressions found;

		for (std::size_t i = 0; i < count; ++i)
		{
			const std::string_view word = tokens[i].m_Text;
			const bool isCondition = word == "if" || word == "while";
			const bool isReturn = word == "return";

			if (!isCondition && !isReturn)
			{
				continue;
			}

			std::size_t start = i;
			std::size_t end = statementEnds[i + 1];

			if (isCondition)
			{
				std::size_t open = i + 1;

				if (open < count && tokens[open].m_Text == "constexpr")
				{
					++open;
				}

				const bool hasOpen = open < count ? tokens[open].m_Text == "(" : false;
				const bool hasClose = hasOpen ? tokens[open].m_Mate != NPOS : false;

				if (!hasClose)
				{
					continue;
				}

				start = tokens[open].m_Separator == NPOS ? open : tokens[open].m_Separator;
				end = tokens[open].m_Mate;
			}

			const bool hasEnd = end < count;
			const bool hasCalls = hasEnd ? tokens[end].m_Calls > tokens[start].m_Calls : false;
			const bool hasJoins = hasEnd ? tokens[end].m_Joins > tokens[start].m_Joins : false;

			if (hasCalls && hasJoins)
			{
				std::vector<u32>& lines = isReturn ? found.m_Returns : found.m_Conditions;
				lines.push_back(file.LineOf(tokens[i].m_Offset));
			}
		}

		return found;
	}

	void ScanFunctions(
		const SourceFile& file,
		std::vector<FunctionDefinition>& definitions,
		std::vector<FunctionDeclaration>& declarations
	)
	{
		FunctionScanner scanner(file, definitions, declarations);
		scanner.Scan(0, file.m_Stripped.size());
	}

	Nesting ControlNesting(const SourceFile& file, const FunctionDefinition& function)
	{
		// The two branches of an #if ... #else are alternatives, not one sequence: walk the first branch only.
		SourceFile firstBranches;
		firstBranches.m_Stripped = KeepFirstConditionalBranches(file, function.m_Open, function.m_Close);

		if (firstBranches.m_Stripped.empty())
		{
			NestingWalker walker(file, function.m_Open);
			walker.Walk(function.m_Open + 1, function.m_Close, 0);

			return walker.m_Deepest;
		}

		firstBranches.m_Newlines = file.m_Newlines;
		CollectStructure(firstBranches);
		// With one branch per conditional the braces may pair up differently than in the scan of all branches.
		const std::size_t close = MatchingBrace(firstBranches, function.m_Open, firstBranches.m_Stripped.size());
		NestingWalker walker(firstBranches, function.m_Open);
		walker.Walk(function.m_Open + 1, close, 0);

		return walker.m_Deepest;
	}

	std::vector<std::string> LocalTypeNames(const SourceFile& file, const FunctionDefinition& function)
	{
		// The body without its `{`, up to and with its `}`: the text the Python pattern searches.
		const std::string_view text =
			std::string_view(file.m_Stripped).substr(function.m_Open + 1, function.m_Close - function.m_Open);

		std::vector<std::string> names;

		textmatch::FindAllWords
		(
			text,
			TYPE_WORDS,
			[&](std::size_t at)
			{
				const LocalTypeMatch match = MatchLocalType(text, at);

				if (match.m_End != NPOS && !match.m_IsEnum)
				{
					names.emplace_back(match.m_Name.empty() ? UNNAMED_TYPE : match.m_Name);
				}

				return match.m_End;
			}
		);

		return names;
	}

	std::vector<ContainerUse> FindContainerUses(const SourceFile& file, const std::vector<std::string>& banned)
	{
		const std::string_view code = file.m_Code;
		std::vector<ContainerUse> uses;

		textmatch::FindAllWords
		(
			code,
			STD_WORDS,
			[&](std::size_t at)
			{
				const std::size_t colons = textmatch::SkipSpaces(code, at + 3);
				const std::size_t nameStart = textmatch::SkipSpaces(code, colons + 2);
				const std::size_t nameEnd = textmatch::WordEnd(code, nameStart);
				const std::string_view name =
					code.substr(std::min(nameStart, code.size()), nameEnd - std::min(nameStart, nameEnd));

				const bool isStdWord = textmatch::StartsAt(code, at, "std");
				const bool isBoundaryBefore = textmatch::BoundaryBefore(code, at);
				const bool isScopeAfter = textmatch::StartsAt(code, colons, "::");
				const bool isBanned = std::find(banned.begin(), banned.end(), name) != banned.end();
				const bool isUse = isStdWord && isBoundaryBefore && isScopeAfter && isBanned;

				if (!isUse)
				{
					return NPOS;
				}

				uses.push_back({ std::string(name), file.LineOf(at) });

				return nameEnd;
			}
		);

		return uses;
	}

	std::string AcronymProblem(std::string_view name, const std::vector<std::string>& preferred)
	{
		if (!IsPascalName(name))
		{
			return {};
		}

		std::vector<std::string_view> seen;
		std::string problem;

		for (std::size_t at = 0; at < name.size();)
		{
			const std::size_t end = AcronymWordEnd(name, at);
			const std::string_view word = name.substr(at, end - at);
			const std::string_view acronym = PreferredSpelling(word, preferred);
			at = end;

			const bool isSeen = std::find(seen.begin(), seen.end(), word) != seen.end();

			const bool isAcronymEmpty = acronym.empty();

			if (isAcronymEmpty || isSeen)
			{
				continue;
			}

			seen.push_back(word);
			problem +=
				(problem.empty() ? "" : ", ") + std::string("write ") + std::string(acronym) + ", not " + std::string(word);
		}

		return problem;
	}

	std::string FileStem(std::string_view relative)
	{
		const std::size_t slash = relative.rfind('/');
		const std::string_view name = slash == std::string_view::npos ? relative : relative.substr(slash + 1);

		return std::string(name.substr(0, name.find('.')));
	}

	std::string_view FileSuffix(std::string_view relative)
	{
		const std::size_t slash = relative.rfind('/');
		const std::string_view name = slash == std::string_view::npos ? relative : relative.substr(slash + 1);

		const std::size_t dot = name.rfind('.');

		const std::size_t nameLength = name.size();
		const bool hasSuffix = dot != std::string_view::npos && dot > 0 && dot + 1 < nameLength;

		return hasSuffix ? name.substr(dot) : std::string_view();
	}

	std::vector<NamedDeclaration> FindTypeDeclarations(const SourceFile& file)
	{
		const std::string_view code = file.m_Stripped;
		std::vector<NamedDeclaration> named;

		textmatch::FindAllWords
		(
			code,
			TYPE_WORDS,
			[&](std::size_t at)
			{
				const DeclarationMatch match = MatchTypeDeclaration(code, at);

				const bool isAfterFriend = match.m_End != NPOS ? IsAfterFriend(code, at) : false;

				if (match.m_End != NPOS && !isAfterFriend)
				{
					named.push_back({ at, std::string(match.m_Name) });
				}

				return match.m_End;
			}
		);

		textmatch::FindAllWords
		(
			code,
			ALIAS_WORDS,
			[&](std::size_t at)
			{
				const DeclarationMatch match = MatchAlias(code, at);

				if (match.m_End != NPOS)
				{
					named.push_back({ at, std::string(match.m_Name) });
				}

				return match.m_End;
			}
		);

		textmatch::FindAllWords
		(
			code,
			NAMESPACE_WORDS,
			[&](std::size_t at)
			{
				const DeclarationMatch match = MatchNamespace(code, at);

				if (match.m_End != NPOS)
				{
					AddNamespaceParts(at, match.m_Name, named);
				}

				return match.m_End;
			}
		);

		std::sort
		(
			named.begin(),
			named.end(),
			[](const NamedDeclaration& a, const NamedDeclaration& b)
			{
				return a.m_Offset != b.m_Offset ? a.m_Offset < b.m_Offset : a.m_Name < b.m_Name;
			}
		);

		return named;
	}
} // namespace prismlint
