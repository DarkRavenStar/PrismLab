// Passes.cpp - the formatting passes. A pass reads tokens + annotation and appends edits; it never touches the text.
// To add a pass: write PassX here, declare it in CodeFormat.h, add a bool to FormatOptions and a row to PASS_TABLE in
// CodeFormat.cpp (its name there is the --passes switch), and add golden files Tests/Golden/<name>.in.cpp / .out.cpp.
#include <algorithm>
#include <string>
#include <vector>

#include "CodeFormat.h"

namespace codeformat
{
	namespace
	{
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
			return source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]);
		}

		// Keywords that take a parenthesised expression; their '(' is never a call.
		bool IsNonCallKeyword(std::string_view w)
		{
			static constexpr std::string_view NON_CALL_KEYWORDS[] =
			{
				"if",
				"for",
				"while",
				"switch",
				"catch",
				"return",
				"sizeof",
				"alignof",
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
				"and",
				"or",
				"not",
				"static_assert",
			};

			for (const std::string_view word : NON_CALL_KEYWORDS)
			{
				if (w == word)
				{
					return true;
				}
			}

			return false;
		}

		// Keywords that start a statement which ends without a `;` of its own (`if (x) {}`) or that only appear as statements: a brace
		// block starting with one is a function body, never a braced temporary.
		bool IsStatementKeyword(std::string_view w)
		{
			static constexpr std::string_view STATEMENT_KEYWORDS[] =
			{
				"if",    "for",      "while", "switch",  "try",   "do",       "return",    "co_return", "goto",
				"break", "continue", "case",  "default", "__try", "__except", "__finally", "__leave", // MSVC structured exception handling
			};

			return std::find(std::begin(STATEMENT_KEYWORDS), std::end(STATEMENT_KEYWORDS), w) != std::end(STATEMENT_KEYWORDS);
		}

		// Is the token at `at` the single character `c` on its own (not part of `::`, `==`)? Used on tokens that are one character each.
		bool IsLonePunctuation(const SourceText& source, const TokenTable& tokens, u32 at, char c)
		{
			if (PunctuationAt(source, tokens, at) != c)
			{
				return false;
			}

			const u32 offset = tokens.m_Offsets[at];
			const u32 tokenCount = tokens.Count();
			bool joinsBefore = false;
			bool joinsAfter = false;

			if (at > 0)
			{
				const char previousPunctuation = PunctuationAt(source, tokens, at - 1);
				joinsBefore = previousPunctuation == c && tokens.m_Offsets[at - 1] + 1 == offset;
			}

			if (at + 1 < tokenCount)
			{
				const char nextPunctuation = PunctuationAt(source, tokens, at + 1);
				joinsAfter = nextPunctuation == c && tokens.m_Offsets[at + 1] == offset + 1;
			}

			return !joinsBefore && !joinsAfter;
		}

		// After `= `: `0`, `default` or `delete` makes the declaration complete (no body).
		bool IsBodylessInitializer(const SourceText& source, const TokenTable& tokens, u32 at)
		{
			if (at >= tokens.Count())
			{
				return false;
			}

			if (tokens.m_Types[at] == TokenType::IDENTIFIER)
			{
				const std::string_view w = WordAt(source, tokens, at);

				return w == "default" || w == "delete";
			}

			return source.m_Text[tokens.m_Offsets[at]] == '0';
		}

		// The last token before `at` that is not a comment, or `at` itself when there is none.
		u32 PreviousCode(const TokenTable& tokens, u32 at)
		{
			u32 p = at;

			while (p > 0)
			{
				--p;

				if (!IsCommentType(tokens.m_Types[p]))
				{
					return p;
				}
			}

			return at;
		}

		// `last`, moved back past comment tokens, but never before `open`.
		u32 SkipCommentsBackward(const TokenTable& tokens, u32 last, u32 open)
		{
			while (last > open)
			{
				const bool isComment = IsCommentType(tokens.m_Types[last]);

				if (!isComment)
				{
					break;
				}

				--last;
			}

			return last;
		}

		// The first token after `at` that is not a comment, or the token count when there is none.
		u32 NextCode(const TokenTable& tokens, u32 at)
		{
			u32 n = at + 1;
			const u32 tokenCount = tokens.Count();

			while (n < tokenCount)
			{
				const bool isComment = IsCommentType(tokens.m_Types[n]);

				if (!isComment)
				{
					break;
				}

				++n;
			}

			return n;
		}

		// Operator words that may stand before a lambda: `not []{ ... }()`, `throw [x]{ ... }()`. Allowing them does not move a
		// definition: a function body that starts with one is recognised by its `;` (a body without any `;` is misread, a known
		// limit).
		bool IsOperatorWord(std::string_view w)
		{
			return w == "and" ||
				w == "or" ||
				w == "not" ||
				w == "xor" ||
				w == "bitand" ||
				w == "bitor" ||
				w == "compl" ||
				w == "not_eq" ||
				w == "throw" ||
				w == "co_await" ||
				w == "co_yield" ||
				w == "return" ||
				w == "co_return";
		}

		// Words between a lambda's parameter list (or `[...]`) and its body: `[]() mutable constexpr noexcept {`.
		bool IsLambdaSpecifier(std::string_view w)
		{
			return w == "mutable" || w == "constexpr" || w == "consteval" || w == "noexcept";
		}

		// Is the `{` at `brace` written against the word before it (`Type{`, no space)?
		bool IsAdjacentWordBrace(const TokenTable& tokens, u32 brace)
		{
			const u32 word = PreviousCode(tokens, brace);

			return word + 1 == brace &&
				tokens.m_Types[word] == TokenType::IDENTIFIER &&
				tokens.m_Offsets[brace] == tokens.m_Offsets[word] + tokens.m_Lengths[word];
		}

		// The bracket bookkeeping of the IsBracedTemporary scan.
		struct BracedTemporaryScan
		{
			explicit BracedTemporaryScan(u32 tokenCount)
				: m_LambdaCaptureClose(tokenCount)
				, m_LambdaParamsClose(tokenCount)
			{
			}

			// one entry per open `{`; the outer one is the candidate temporary
			std::vector<bool> m_BraceIsLambda
			{
				false,
			};

			std::vector<bool> m_ParenIsLambdaParams; // one entry per open `(`: `[](...)`
			// one entry per open `[`: does it open a lambda's capture list?
			std::vector<bool> m_BracketIsCapture;
			// the `]` that last closed a lambda's capture list
			u32 m_LambdaCaptureClose;
			// the `)` that last closed a lambda's parameter list
			u32 m_LambdaParamsClose;
			u32 m_LambdaDepth = 0; // how many of the open braces are lambda bodies
		};

		// Does the `[` at `bracket` open a lambda's capture list? `prev` is the code token before it and `before` its punctuation.
		// A `[` opens a capture list only after punctuation (`{[]`, `= [&]`, `([x]`): not after a word, a literal, `)` or `]`
		// (a subscript `a[0]`, `operator[]`), and not as either bracket of an attribute `[[x]]`. Otherwise a body after
		// `] noexcept {` would be taken for a lambda.
		bool OpensCaptureList(const SourceText& source, const TokenTable& tokens, u32 bracket, u32 prev, char before)
		{
			const u32 afterBracket = NextCode(tokens, bracket);
			const u32 tokenCount = tokens.Count();
			bool isAttribute = before == '[';
			bool afterOperatorWord = false;

			if (!isAttribute && afterBracket < tokenCount)
			{
				isAttribute = PunctuationAt(source, tokens, afterBracket) == '[';
			}

			if (tokens.m_Types[prev] == TokenType::IDENTIFIER)
			{
				afterOperatorWord = IsOperatorWord(WordAt(source, tokens, prev));
			}

			return ((before != '\0' && before != ')' && before != ']') || afterOperatorWord) &&
				!isAttribute;
		}

		// Does the `{` after the code token `prev` (punctuation `before`) open a lambda body?
		//
		// Brackets:
		//   - `]{` opens a lambda body only when that `]` closes a capture list.
		//   - `]]{` closes an attribute (`[[likely]] {`, also with a comment between the brackets).
		//   - `a[0] {` closes a subscript.
		//   - Attribute and subscript are both statements in a body.
		//
		// Blocks and keywords:
		//   - Any block inside a lambda body is the lambda's own statement (`[&]{ if (x) { return 1; } return 2; }()`).
		//   - `mutable`, `constexpr`, `consteval` and `noexcept` mark a lambda body only right after a lambda's `)` or `]`.
		//   - Example: `[]() mutable noexcept {`.
		//   - `if consteval {` is a statement in a body.
		bool IsLambdaBodyBrace
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 prev,
			char before,
			const BracedTemporaryScan& scan
		)
		{
			u32 specifierStart = prev;

			for (;;)
			{
				if (tokens.m_Types[specifierStart] != TokenType::IDENTIFIER)
				{
					break;
				}

				const bool isSpecifier = IsLambdaSpecifier(WordAt(source, tokens, specifierStart));

				if (!isSpecifier)
				{
					break;
				}

				const u32 previousStart = PreviousCode(tokens, specifierStart);

				if (previousStart == specifierStart)
				{
					break;
				}

				specifierStart = previousStart;
			}

			const bool afterSpecifiers = specifierStart != prev &&
				(specifierStart == scan.m_LambdaParamsClose ||
					specifierStart == scan.m_LambdaCaptureClose);

			return scan.m_LambdaDepth > 0 ||
				prev == scan.m_LambdaCaptureClose ||
				(before == ')' && prev == scan.m_LambdaParamsClose) ||
				afterSpecifiers;
		}

		// The identifier that starts the `scope::` qualifier ending right before `nameStart`, or `nameStart` itself when there is none.
		u32 ScopeBefore(const SourceText& source, const TokenTable& tokens, u32 nameStart)
		{
			const u32 colon = PreviousCode(tokens, nameStart);
			const u32 firstColon = PreviousCode(tokens, colon);
			const u32 scope = PreviousCode(tokens, firstColon);

			const char colonPunctuation = PunctuationAt(source, tokens, colon);
			const char firstColonPunctuation = PunctuationAt(source, tokens, firstColon);

			if (colon == nameStart ||
				firstColon == colon ||
				scope == firstColon ||
				colonPunctuation != ':' ||
				firstColonPunctuation != ':' ||
				tokens.m_Types[scope] != TokenType::IDENTIFIER)
			{
				return nameStart;
			}

			return scope;
		}

		// The first token of the possibly qualified name that ends at `nameEnd` (`a::b::Inner`, with a leading `::` too: `a, ::Inner{}`).
		u32 QualifiedNameStart(const SourceText& source, const TokenTable& tokens, u32 nameEnd)
		{
			u32 nameStart = nameEnd;

			for (u32 scope = ScopeBefore(source, tokens, nameStart); scope != nameStart;
				 scope = ScopeBefore(source, tokens, nameStart))
			{
				nameStart = scope;
			}

			const u32 globalColon = PreviousCode(tokens, nameStart);
			const u32 globalFirst = PreviousCode(tokens, globalColon);

			const char globalColonPunctuation = PunctuationAt(source, tokens, globalColon);
			const char globalFirstPunctuation = PunctuationAt(source, tokens, globalFirst);

			if (globalColon != nameStart &&
				globalFirst != globalColon &&
				globalColonPunctuation == ':' &&
				globalFirstPunctuation == ':')
			{
				nameStart = globalFirst;
			}

			return nameStart;
		}

		// Is the `{` at `brace` a nested list (`Inner{1}`, `= {..}`, `f({1})`) rather than a statement block?
		// A block written against a word is a nested list when something is in it. An empty one may be a macro
		// statement (`SCOPE{}`, `__try{} __finally{}`), so it is a list only where a statement
		// cannot start: after `,`, `=`, `(` or `?`, also past a qualified name (`a, ns::Inner{}`, `.b = Vec{}`).
		// After `{` it may be a body's first statement (`ATTR{ SCOPE{} }`), so `Type{ Inner{} }` stays unmoved.
		bool IsNestedListBrace(const SourceText& source, const TokenTable& tokens, u32 brace, u32 prev, char before)
		{
			if (before == '{' || before == ',' || before == '(' || before == '=')
			{
				return true;
			}

			const std::string_view word =
				tokens.m_Types[prev] == TokenType::IDENTIFIER
					? WordAt(source, tokens, prev)
					: std::string_view{};

			const bool isAdjacentWord = IsAdjacentWordBrace(tokens, brace);

			if (!isAdjacentWord)
			{
				return false;
			}

			const bool isStatementWord = IsStatementKeyword(word);

			if (isStatementWord)
			{
				return false;
			}

			const bool isNonCallWord = IsNonCallKeyword(word);

			if (isNonCallWord)
			{
				return false;
			}

			const u32 afterOpen = NextCode(tokens, brace);
			const u32 tokenCount = tokens.Count();

			if (afterOpen >= tokenCount)
			{
				return true;
			}

			const char afterOpenPunctuation = PunctuationAt(source, tokens, afterOpen);

			if (afterOpenPunctuation != '}')
			{
				return true;
			}

			const u32 nameStart = QualifiedNameStart(source, tokens, prev);
			const u32 beforeNameAt = PreviousCode(tokens, nameStart);
			const char beforeName = beforeNameAt == nameStart
				? '\0'
				: PunctuationAt(source, tokens, beforeNameAt);

			return beforeName == ',' || beforeName == '=' || beforeName == '(' || beforeName == '?';
		}

		// An inner `{` of the scan: records it and answers true when it is a lambda body or a nested list; a label `x: {`, a macro
		// statement `FOREACH(x) {`, `else {`, `[[likely]] {` is a body, so false.
		bool AcceptInnerBrace
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 brace,
			u32 prev,
			char before,
			BracedTemporaryScan& scan
		)
		{
			const bool isLambdaBody = IsLambdaBodyBrace(source, tokens, prev, before, scan);

			if (!isLambdaBody)
			{
				const bool isNestedList = IsNestedListBrace(source, tokens, brace, prev, before);

				if (!isNestedList)
				{
					return false;
				}
			}

			scan.m_BraceIsLambda.push_back(isLambdaBody);
			scan.m_LambdaDepth += isLambdaBody ? 1 : 0;

			return true;
		}

		// Is the `{` at `open`, written against the word before it, a braced temporary (`Type{1}`) rather than a function body
		// behind an attribute macro (`ATTR{ ... }`)? The comment at the call in ClassifyRefQualifiedTail has the rule; any
		// doubt answers false (a body).
		bool IsBracedTemporary(const SourceText& source, const TokenTable& tokens, u32 open)
		{
			if (!IsAdjacentWordBrace(tokens, open))
			{
				return false;
			}

			BracedTemporaryScan scan(tokens.Count());
			bool hasContent = false;

			for (u32 b = open + 1; b < tokens.Count(); ++b)
			{
				const TokenType type = tokens.m_Types[b];

				if (IsCommentType(type))
				{
					continue;
				}

				if (type == TokenType::PREPROCESSOR)
				{
					return false;
				}

				const char p = PunctuationAt(source, tokens, b);

				if (p == '}')
				{
					scan.m_LambdaDepth -= scan.m_BraceIsLambda.back() ? 1 : 0;
					scan.m_BraceIsLambda.pop_back();

					if (scan.m_BraceIsLambda.empty())
					{
						return hasContent;
					}

					continue;
				}

				bool isBlockedStart = !hasContent && p == '{';

				if (!hasContent && !isBlockedStart && type == TokenType::IDENTIFIER)
				{
					isBlockedStart = IsStatementKeyword(WordAt(source, tokens, b));
				}

				if (isBlockedStart)
				{
					return false; // `ATTR{ {} }`, `ATTR{ if (x) {} }`
				}

				hasContent = true;
				const u32 prev = PreviousCode(tokens, b);
				const char before = PunctuationAt(source, tokens, prev);
				const bool hasOpenBracket = !scan.m_BracketIsCapture.empty();
				const bool hasOpenParen = !scan.m_ParenIsLambdaParams.empty();

				if (p == '[')
				{
					scan.m_BracketIsCapture.push_back(OpensCaptureList(source, tokens, b, prev, before));
				}
				else if (p == ']' && hasOpenBracket)
				{
					scan.m_LambdaCaptureClose = scan.m_BracketIsCapture.back() ? b : scan.m_LambdaCaptureClose;
					scan.m_BracketIsCapture.pop_back();
				}
				else if (p == '(')
				{
					scan.m_ParenIsLambdaParams.push_back(prev == scan.m_LambdaCaptureClose);
				}
				else if (p == ')' && hasOpenParen)
				{
					scan.m_LambdaParamsClose = scan.m_ParenIsLambdaParams.back() ? b : scan.m_LambdaParamsClose;
					scan.m_ParenIsLambdaParams.pop_back();
				}
				else if (p == ';' && scan.m_LambdaDepth == 0)
				{
					return false; // a statement outside any lambda: a body
				}

				if (p != '{')
				{
					continue;
				}

				const bool isAccepted = AcceptInnerBrace(source, tokens, b, prev, before, scan);

				if (!isAccepted)
				{
					return false;
				}
			}

			return false; // unclosed: a body (the safe reading)
		}

		enum class TailKind
		{
			BODY, // a body or a constructor initializer list follows: a definition
			BODYLESS, // `;`, `= 0;`, `= default;`, `= delete;` ends it: a declaration
			OTHER, // neither: the `)` sits inside a larger expression or list
		};

		TailKind ClassifyTail(const SourceText& source, const TokenTable& tokens, u32 close);

		// The index just past the bracket group that starts at `start` (`open` = `(` or `[`): its matching close is the last token of
		// the group; an unclosed group runs to the end of the tokens.
		u32 SkipBracketGroup(const SourceText& source, const TokenTable& tokens, u32 start, char open)
		{
			const char closeChar = open == '(' ? ')' : ']';
			u32 depth = 0;
			u32 t = start;

			for (; t < tokens.Count(); ++t)
			{
				const char p = PunctuationAt(source, tokens, t);
				depth += p == open ? 1 : 0;

				if (p == closeChar && --depth == 0)
				{
					break;
				}
			}

			return t + 1;
		}

		// Skips attribute macros (`ATTR`, `ATTR(x)`, `ns::ATTR`, `[[...]]`) from `after`: words, `::`, balanced `(...)` after a word and
		// attribute specifiers `[[...]]`. Returns the first token that is none of them.
		u32 SkipAttributeMacros(const SourceText& source, const TokenTable& tokens, u32 after)
		{
			u32 t = after;

			while (t < tokens.Count())
			{
				const char p0 = PunctuationAt(source, tokens, t);
				// `::`
				bool isScope = false;

				if (p0 == ':')
				{
					isScope = !IsLonePunctuation(source, tokens, t, ':');
				}

				const bool isComment = IsCommentType(tokens.m_Types[t]);

				if (tokens.m_Types[t] == TokenType::IDENTIFIER || isComment || isScope)
				{
					++t;
				}
				else if ((p0 == '(' && t > after) || p0 == '[')
				{
					t = SkipBracketGroup(source, tokens, t, p0);
				}
				else
				{
					break;
				}
			}

			return t;
		}

		// The tail after a ref-qualifier: `next` is the first `&` after the closing ')' (`) & {`, `) && = delete;`). Classifies what
		// follows it. Only when a definition or declaration part follows, so the `&` of an expression such as `F(a) & mask;` stays OTHER.
		TailKind ClassifyRefQualifiedTail(const SourceText& source, const TokenTable& tokens, u32 next)
		{
			u32 last = next;
			const u32 tokenCount = tokens.Count();

			if (last + 1 < tokenCount)
			{
				const char followingPunctuation = PunctuationAt(source, tokens, last + 1);
				const bool isJoined = tokens.m_Offsets[last + 1] == tokens.m_Offsets[last] + 1;

				if (followingPunctuation == '&' && isJoined)
				{
					++last;
				}
			}

			const u32 after = NextCode(tokens, last);

			if (after >= tokenCount)
			{
				return TailKind::OTHER;
			}

			const char a = PunctuationAt(source, tokens, after);
			const std::string_view w =
				tokens.m_Types[after] == TokenType::IDENTIFIER
					? WordAt(source, tokens, after)
					: std::string_view{};

			// `&=` (written together) is the compound assignment `F(a) &= y;`, not `& = delete`.
			const bool isAndAssign = a == '=' && tokens.m_Offsets[after] == tokens.m_Offsets[last] + 1;
			const bool qualifierPart = a == '{' ||
				a == ';' ||
				(a == '=' && !isAndAssign) ||
				a == '-' ||
				w == "noexcept" ||
				w == "override" ||
				w == "final" ||
				w == "requires";

			if (qualifierPart)
			{
				return ClassifyTail(source, tokens, last);
			}

			// Attribute macros (`) & ATTR {`, `) & ATTR(x) {`) count only when `{` comes right
			// after them. Anything else is an expression (`F(a) & mask;`, and the ternary `F(a) & y ? b : c;` whose `:` is not an
			// initializer list) and stays OTHER.
			const u32 t = SkipAttributeMacros(source, tokens, after);

			if (t >= tokenCount)
			{
				return TailKind::OTHER;
			}

			const char bracePunctuation = PunctuationAt(source, tokens, t);

			if (bracePunctuation != '{')
			{
				return TailKind::OTHER;
			}

			// `Type{1}` is a braced temporary in an expression, not a body: `x = F(a) & Type{1};` stays a call.
			// That form has the `{` written against the word and an expression inside.
			// Anything that may be a body counts as a definition, because paren-own-line never moves one.
			//
			// The braces are a temporary only when they hold an expression:
			//   - Closed, and not empty.
			//   - Not starting with a block or a statement keyword.
			//   - No directive.
			//
			// Inside such a temporary:
			//   - Every inner `{` is a nested list (`Type{{1, 2}}`, `Type{ Inner{1} }`, `f({1})`) or a lambda body.
			//   - Lambda bodies look like `[]{` or `[](int a) {`.
			//   - Every `;` is in a lambda body (`Type{[]{ return 1; }()}`).
			//
			// It is a body when it has:
			//   - A label (`x: {`).
			//   - A macro statement (`FOREACH(x) {`).
			//   - A `;` outside a lambda.
			//
			// Known cost: an empty `Type{}` reads as a body, so that call is not moved.
			return IsBracedTemporary(source, tokens, t) ? TailKind::OTHER : TailKind::BODY;
		}

		// The tail when the token after ')' is punctuation (not a word or `->`): `{` or `:` starts a body, `= 0` / `= default` /
		// `= delete` and `;` end a declaration, anything else sits inside a larger expression.
		TailKind ClassifyPunctuationTail(const SourceText& source, const TokenTable& tokens, u32 next)
		{
			const char c = PunctuationAt(source, tokens, next);
			const u32 tokenCount = tokens.Count();

			if (c == '{' || c == ':')
			{
				return TailKind::BODY;
			}

			bool isEqualsPair = false;

			if (c == '=' && next + 1 < tokenCount)
			{
				isEqualsPair = PunctuationAt(source, tokens, next + 1) == '=';
			}

			if (c == '=' && !isEqualsPair)
			{
				return IsBodylessInitializer(source, tokens, next + 1)
					? TailKind::BODYLESS
					: TailKind::BODY;
			}

			return c == ';' ? TailKind::BODYLESS : TailKind::OTHER;
		}

		// The tail made of qualifiers, a requires-clause, a trailing return type or attribute macros: scan from `next` to the first
		// `{` or lone `:` (a body), `;` or `= 0` / `= default` / `= delete` (a declaration). A comma inside `<...>` does not end the scan.
		TailKind ClassifyScannedTail(const SourceText& source, const TokenTable& tokens, u32 next)
		{
			u32 depth = 0;
			u32 angles = 0;
			const u32 tokenCount = tokens.Count();

			for (u32 t = next; t < tokenCount; ++t)
			{
				if (tokens.m_Types[t] != TokenType::PUNCTUATION)
				{
					continue;
				}

				const char c = PunctuationAt(source, tokens, t);

				if (c == '(' || c == '[')
				{
					++depth;
				}
				else if (c == ')' || c == ']')
				{
					if (depth == 0)
					{
						return TailKind::OTHER; // the list this declaration sits in ends first
					}

					--depth;
				}
				else if (depth > 0)
				{
					continue;
				}

				bool isAngleClose = false;

				if (c == '>' && angles > 0)
				{
					isAngleClose = PunctuationAt(source, tokens, t - 1) != '-';
				}

				if (c == '<' && t > 0 && tokens.m_Types[t - 1] == TokenType::IDENTIFIER)
				{
					++angles; // a template argument list: its commas belong to it
				}
				else if (isAngleClose)
				{
					--angles;
				}
				else if (angles > 0)
				{
					continue;
				}

				if (c == '?')
				{
					// a ternary: an expression, its `:` is no initializer list
					return TailKind::OTHER;
				}

				if (c == '{')
				{
					return TailKind::BODY;
				}

				if (c == ';')
				{
					return TailKind::BODYLESS;
				}

				if (c == ',')
				{
					return TailKind::OTHER;
				}

				if (IsLonePunctuation(source, tokens, t, ':'))
				{
					return TailKind::BODY; // constructor initializer list
				}

				const bool isLoneEquals = IsLonePunctuation(source, tokens, t, '=');

				if (!isLoneEquals || t + 1 >= tokenCount)
				{
					continue;
				}

				const char previousPunctuation = PunctuationAt(source, tokens, t - 1);

				if (previousPunctuation == '<' || previousPunctuation == '>' || previousPunctuation == '!')
				{
					continue;
				}

				return IsBodylessInitializer(source, tokens, t + 1) ? TailKind::BODYLESS : TailKind::BODY;
			}

			return TailKind::OTHER;
		}

		// After the closing ')': what follows? Qualifiers (`const`, `noexcept(...)`, `override`, `final`, `volatile`), a requires-clause,
		// a trailing return type and an unknown word (an attribute macro) are skipped to the first `{` or `:` (constructor initializer
		// list), which makes it a definition, or to a `;` or a `= 0` / `= default` / `= delete`, which makes it a declaration.
		// A comma inside `<...>` (a template argument list in the trailing type or the requires-clause) does not end the scan.
		TailKind ClassifyTail(const SourceText& source, const TokenTable& tokens, u32 close)
		{
			const u32 next = NextCode(tokens, close);
			const u32 tokenCount = tokens.Count();

			if (next >= tokenCount)
			{
				return TailKind::OTHER;
			}

			const char nextPunctuation = PunctuationAt(source, tokens, next);

			if (nextPunctuation == '&')
			{
				return ClassifyRefQualifiedTail(source, tokens, next);
			}

			bool isArrow = false;

			if (nextPunctuation == '-' && next + 1 < tokenCount)
			{
				isArrow = PunctuationAt(source, tokens, next + 1) == '>';
			}

			if (tokens.m_Types[next] != TokenType::IDENTIFIER && !isArrow)
			{
				return ClassifyPunctuationTail(source, tokens, next);
			}

			return ClassifyScannedTail(source, tokens, next);
		}

		// Does a body follow the closing ')' (definition)? paren-own-line moves one only in the mode ALL.
		bool IsDefinitionTail(const SourceText& source, const TokenTable& tokens, u32 close)
		{
			return ClassifyTail(source, tokens, close) == TailKind::BODY;
		}

		// Leading whitespace of the line that contains byte `at`.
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
	} // namespace

	// long call layout: `name(` + arguments on the following lines + `)` first on its line  ->  `(` moves to its own line at the
	// indentation of the closing `)`, which in BlockIndent form is the statement's indentation.
	namespace
	{
		// A parameter of a declaration that itself spans lines (a lambda default argument) needs call layout, so
		// the declaration form below only applies when every top-level parameter fits on one line.
		bool HasMultiLineParameter(const SourceText& source, const TokenTable& tokens, u32 open, u32 close)
		{
			u32 depth = 0;
			u32 firstLine = 0;
			u32 lastLine = 0;

			for (u32 token = open + 1; token <= close; ++token)
			{
				const char c = PunctuationAt(source, tokens, token);
				const bool isSeparator = depth == 0 && (token == close || c == ',');

				if (isSeparator)
				{
					if (firstLine != 0 && lastLine > firstLine)
					{
						return true;
					}

					firstLine = 0;
					continue;
				}

				if (IsCommentType(tokens.m_Types[token]))
				{
					continue; // a trailing comment after a comma is not part of the next parameter
				}

				if (c == '(' || c == '[' || c == '{')
				{
					++depth;
				}
				else if (c == ')' || c == ']' || c == '}')
				{
					--depth;
				}

				if (firstLine == 0)
				{
					firstLine = tokens.m_Lines[token];
				}

				lastLine = tokens.m_EndLines[token];
			}

			return false;
		}

		// Is the qualified `A::B::name` a call because nothing stands in front of its qualifier? `name` is the callee; skip the
		// qualifier (`A::B::`) and see whether the statement starts there.
		bool IsQualifiedCallStart(const SourceText& source, const TokenTable& tokens, u32 name)
		{
			u32 qualifierStart = name;

			for (;;)
			{
				if (qualifierStart < 2)
				{
					break;
				}

				const char firstColon = PunctuationAt(source, tokens, qualifierStart - 1);
				const char secondColon = PunctuationAt(source, tokens, qualifierStart - 2);

				if (firstColon != ':' || secondColon != ':')
				{
					break;
				}

				qualifierStart -= 2;

				const bool hasQualifierWord = qualifierStart > 0 && tokens.m_Types[qualifierStart - 1] == TokenType::IDENTIFIER;

				if (!hasQualifierWord)
				{
					continue;
				}

				const bool isNonCallWord = IsNonCallKeyword(WordAt(source, tokens, qualifierStart - 1));

				if (!isNonCallWord)
				{
					--qualifierStart;
				}
			}

			if (qualifierStart == name)
			{
				return false;
			}

			u32 beforeQualifier = qualifierStart;

			while (beforeQualifier > 0)
			{
				const bool isComment = IsCommentType(tokens.m_Types[beforeQualifier - 1]);

				if (!isComment)
				{
					break;
				}

				--beforeQualifier;
			}

			const char c = beforeQualifier > 0 ? PunctuationAt(source, tokens, beforeQualifier - 1) : ';';

			return beforeQualifier == 0 ||
				c == ';' ||
				c == '{' ||
				c == '}' ||
				tokens.m_Types[beforeQualifier - 1] == TokenType::PREPROCESSOR;
		}

		// How many type tokens (names, `::`, `*`, `&`, template arguments) stand between the start of the statement and `name`; 0 when
		// the statement has an expression token in front (`=`, `(`, `.`, `+` or a call keyword), which makes it a call.
		u32 CountTypeTokensBefore(const SourceText& source, const TokenTable& tokens, u32 name)
		{
			u32 typeTokens = 0;

			for (u32 token = name; token-- > 0;)
			{
				const TokenType kind = tokens.m_Types[token];
				const char c = PunctuationAt(source, tokens, token);

				if (kind == TokenType::IDENTIFIER)
				{
					if (IsNonCallKeyword(WordAt(source, tokens, token)))
					{
						return 0;
					}

					++typeTokens;
				}
				else if (kind == TokenType::NUMBER || c == '*' || c == '&' || c == '<' || c == '>' || c == ',')
				{
					++typeTokens;
				}
				else if (c == ':')
				{
					const char previousPunctuation = token > 0 ? PunctuationAt(source, tokens, token - 1) : '\0';

					if (previousPunctuation == ':')
					{
						--token; // `::` is part of a qualified type
						++typeTokens;
						continue;
					}

					break; // `public:` or a label ends the previous statement
				}
				else if (kind == TokenType::PREPROCESSOR ||
					kind == TokenType::LINE_COMMENT ||
					kind == TokenType::BLOCK_COMMENT ||
					c == ';' ||
					c == '{' ||
					c == '}')
				{
					break;
				}
				else
				{
					return 0; // `=`, `(`, `.`, `+` ... : an expression, so a call
				}
			}

			return typeTokens;
		}

		// A `Name(...)` statement is a declaration when only type tokens (names, `::`, `*`, `&`, template arguments) stand
		// between the start of the statement and the name, and at least one type token is there. A `return`, `=` or `(`
		// before the name makes it a call. The scan fails closed: unfamiliar syntax counts as a call, so an unknown
		// statement is never laid out as a declaration.
		bool IsDeclaration(const SourceText& source, const TokenTable& tokens, u32 open, u32 close)
		{
			// only `);` and the bodyless tails (`) const;`, `= 0;`, `-> T;`) end a declaration
			const u32 afterClose = NextCode(tokens, close);
			const u32 tokenCount = tokens.Count();

			if (afterClose >= tokenCount)
			{
				return false;
			}

			const TailKind tail = ClassifyTail(source, tokens, close);

			if (tail != TailKind::BODYLESS)
			{
				return false;
			}

			const u32 name = open - 1;

			if (tokens.m_Types[name] != TokenType::IDENTIFIER)
			{
				return false;
			}

			const bool isQualifiedCall = IsQualifiedCallStart(source, tokens, name);

			if (isQualifiedCall)
			{
				return false;
			}

			const u32 typeTokenCount = CountTypeTokensBefore(source, tokens, name);

			if (typeTokenCount == 0)
			{
				return false;
			}

			const bool hasMultiLineParameter = HasMultiLineParameter(source, tokens, open, close);

			return !hasMultiLineParameter;
		}
	} // namespace

	namespace
	{
		// A `<` at `less` after a name opens an argument list when a `>` closes it before the list ends at `close`. Returns that `>`, or
		// `less` itself when none closes it.
		u32 SkipTemplateArguments(const SourceText& source, const TokenTable& tokens, u32 less, u32 close)
		{
			u32 angle = 1;
			u32 bracket = 0;
			u32 j = less + 1;

			for (; j < close && angle > 0; ++j)
			{
				const char d = PunctuationAt(source, tokens, j);
				const char previousPunctuation = PunctuationAt(source, tokens, j - 1);

				if (d == '(' || d == '[' || d == '{')
				{
					++bracket;
				}
				else if (d == ')' || d == ']' || d == '}')
				{
					bracket = bracket > 0 ? bracket - 1 : 0;
				}
				else if (bracket == 0 && d == '<')
				{
					++angle;
				}
				else if (bracket == 0 && d == '>' && previousPunctuation != '-')
				{
					--angle;
				}
				else if (bracket == 0 && d == ';')
				{
					break;
				}
			}

			return angle == 0 ? j - 1 : less;
		}

		// How many top-level arguments or parameters the list between `open` and `close` holds: the commas outside every
		// bracket and outside a template argument list (`Make<int, int>(x)` is one argument), plus one.
		u32 CountTopLevelItems
		(
			const SourceText& source,
			const TokenTable& tokens,
			u32 open,
			u32 close,
			std::vector<u32>* commas = nullptr
		)
		{
			if (close == open + 1)
			{
				return 0;
			}

			u32 items = 1;
			u32 depth = 0;

			for (u32 i = open + 1; i < close; ++i)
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
				else if (c == '<' && depth == 0 && tokens.m_Types[i - 1] == TokenType::IDENTIFIER)
				{
					i = SkipTemplateArguments(source, tokens, i, close);
				}
				else if (c == ',' && depth == 0)
				{
					++items;

					if (commas != nullptr)
					{
						commas->push_back(i);
					}
				}
			}

			return items;
		}
	} // namespace

	// paren-own-line: true when the line holding `Name(` would fit in ColumnLimit with the list from `open` to `close` joined
	// onto it (and the rest of the `)` line after it, trailing comments left out). Such a list was broken by its author, not by
	// clang-format, and keeps its layout. A comment inside the list or a token that itself spans lines (a raw string) never
	// fits.
	static bool FitsJoined
	(
		const SourceText& source,
		const TokenTable& tokens,
		u32 open,
		u32 close,
		const FormatOptions& options
	)
	{
		u32 first = open;

		// Back to the start of the statement on this line: an earlier statement (`a = 1; Call(`) or a comment before it is not measured.
		while (first > 0 && tokens.m_EndLines[first - 1] == tokens.m_Lines[open])
		{
			const bool isComment = IsCommentType(tokens.m_Types[first - 1]);
			const char previousPunctuation = PunctuationAt(source, tokens, first - 1);

			if (isComment || previousPunctuation == ';' || previousPunctuation == '{' || previousPunctuation == '}')
			{
				break;
			}

			--first;
		}

		u32 last = close;
		const u32 tokenCount = tokens.Count();

		while (last + 1 < tokenCount && tokens.m_Lines[last + 1] == tokens.m_EndLines[close])
		{
			const bool isComment = IsCommentType(tokens.m_Types[last + 1]);

			if (isComment)
			{
				break;
			}

			++last;
		}

		u32 columns = IndentColumns(LineIndent(source, tokens.m_Offsets[first]), options.m_TabWidth);

		for (u32 i = first; i <= last; ++i)
		{
			const bool isComment = IsCommentType(tokens.m_Types[i]);
			const bool isInnerComment = i > open && i < close && isComment;

			if (tokens.m_Lines[i] != tokens.m_EndLines[i] || isInnerComment)
			{
				return false;
			}

			// Token text and same-line gaps as written, by one rule: a tab advances to the next multiple of TabWidth, a code point
			// counts once (AdvanceColumns, shared with trailing-comment-above).
			columns =
				AdvanceColumns(columns, source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]), options.m_TabWidth);

			if (i < last)
			{
				const u32 gapBegin = tokens.m_Offsets[i] + tokens.m_Lengths[i];

				if (tokens.m_Lines[i + 1] > tokens.m_EndLines[i])
				{
					columns += static_cast<u32>
					(
						JoinedGap(PunctuationAt(source, tokens, i), PunctuationAt(source, tokens, i + 1)).size()
					);
				}
				else
				{
					columns = AdvanceColumns
					(
						columns,
						source.m_Text.substr(gapBegin, tokens.m_Offsets[i + 1] - gapBegin),
						options.m_TabWidth
					);
				}
			}
		}

		return columns <= options.m_ColumnLimit;
	}

	// paren-own-line: true when the list from `open` to `close` keeps its layout: it is short (under ParenOwnLineMinArguments
	// items), or the author broke it although it fits the column limit joined. False when the minimum is 0.
	static bool KeepsListLayout
	(
		const SourceText& source,
		const TokenTable& tokens,
		u32 open,
		u32 close,
		const FormatOptions& options
	)
	{
		if (options.m_ParenOwnLineMinArguments == 0)
		{
			return false;
		}

		const u32 itemCount = CountTopLevelItems(source, tokens, open, close);

		if (itemCount < options.m_ParenOwnLineMinArguments)
		{
			return true;
		}

		return FitsJoined(source, tokens, open, close, options);
	}

	// Is the token before the `(` at `open` a name whose list the mode may move, or the `>` of a template argument list?
	// `if`, `while` and the other control keywords never count, nor does the `constexpr` of `if constexpr (`.
	// `static_assert` counts in the mode ALL.
	static bool IsAfterCallName(const SourceText& source, const TokenTable& tokens, u32 open, ParenOwnLineMode mode)
	{
		if (tokens.m_Types[open - 1] == TokenType::IDENTIFIER)
		{
			const std::string_view word = WordAt(source, tokens, open - 1);

			if (word == "static_assert")
			{
				return mode == ParenOwnLineMode::ALL;
			}

			const bool isControlWord = word == "constexpr" || IsNonCallKeyword(word);

			return !isControlWord;
		}

		return PunctuationAt(source, tokens, open - 1) == '>';
	}

	// paren-own-line, aligned layout: `Name(first,` / aligned arguments / `last);` with the first argument on the `(` line.
	// When the list has at least ParenOwnLineMinArguments arguments, each on one line, no comments, and the mode covers it (a
	// definition only in the mode ALL, a declaration not in the mode CALLS), it becomes `Name` / `(` / one argument per line one
	// indent in / `)` followed by what came after the `)`.
	static void AddAlignedCallEdits
	(
		const SourceText& source,
		const TokenTable& tokens,
		u32 open,
		u32 close,
		const FormatOptions& options,
		EditTable& edits
	)
	{
		const bool isDefinition = IsDefinitionTail(source, tokens, close);
		bool isCallDeclaration = false;

		if (!isDefinition && options.m_ParenOwnLineMode == ParenOwnLineMode::CALLS)
		{
			isCallDeclaration = IsDeclaration(source, tokens, open, close);
		}

		const bool isDefinitionKept = isDefinition && options.m_ParenOwnLineMode != ParenOwnLineMode::ALL;

		if (isDefinitionKept || isCallDeclaration)
		{
			return;
		}

		std::vector<u32> commas;
		const u32 itemCount = CountTopLevelItems(source, tokens, open, close, &commas);

		if (itemCount < options.m_ParenOwnLineMinArguments)
		{
			return;
		}

		const bool fitsJoined = FitsJoined(source, tokens, open, close, options);

		if (fitsJoined)
		{
			return;
		}

		// Every argument must sit on one line (a nested wrapped call or lambda keeps its own layout) and no comment may be inside.
		u32 argumentFirst = open + 1;
		commas.push_back(close);

		for (const u32 end : commas)
		{
			for (u32 token = argumentFirst; token < end; ++token)
			{
				const bool isComment = IsCommentType(tokens.m_Types[token]);

				if (isComment || tokens.m_Types[token] == TokenType::PREPROCESSOR)
				{
					return;
				}
			}

			if (end == argumentFirst || tokens.m_Lines[argumentFirst] != tokens.m_EndLines[end - 1])
			{
				return;
			}

			argumentFirst = end + 1;
		}

		const std::string base(LineIndent(source, tokens.m_Offsets[open]));
		const std::string lineBreak(source.m_LineEnding);
		const std::string inner = lineBreak + base + DetectIndentUnit(source);
		const u32 name = open - 1;
		const u32 line = tokens.m_Lines[open];
		edits.Add
		(
			tokens.m_Offsets[name] + tokens.m_Lengths[name],
			tokens.m_Offsets[open] - (tokens.m_Offsets[name] + tokens.m_Lengths[name]),
			line,
			lineBreak + base
		);

		edits.Add(tokens.m_Offsets[open] + 1, tokens.m_Offsets[open + 1] - (tokens.m_Offsets[open] + 1), line, inner);

		for (std::size_t k = 0; k + 1 < commas.size(); ++k)
		{
			const u32 comma = commas[k];
			edits.Add
			(
				tokens.m_Offsets[comma] + 1,
				tokens.m_Offsets[comma + 1] - (tokens.m_Offsets[comma] + 1),
				tokens.m_Lines[comma],
				inner
			);
		}

		edits.Add
		(
			tokens.m_Offsets[close - 1] + tokens.m_Lengths[close - 1],
			tokens.m_Offsets[close] - (tokens.m_Offsets[close - 1] + tokens.m_Lengths[close - 1]),
			tokens.m_Lines[close],
			lineBreak + base
		);
	}

	void ParenOwnLinePass
	(
		const SourceText& source,
		const TokenTable& tokens,
		const StructureQuery& query,
		TokenRange tokenRange,
		EditTable& edits,
		const FormatOptions& options
	)
	{
		const u32 count = tokenRange.last == INVALID_INDEX ? tokens.Count() : tokenRange.last;
		std::string text;

		for (u32 i = std::max(1u, tokenRange.first); i + 1 < count && i + 1 < tokens.Count(); ++i)
		{
			if (tokens.m_Types[i] != TokenType::PUNCTUATION ||
				source.m_Text[tokens.m_Offsets[i]] != '(')
			{
				continue;
			}

			const u32 close = query.FindPartnerBracket(i);

			if (close == INVALID_INDEX || close == i + 1)
			{
				continue;
			}

			const bool isAfterName = IsAfterCallName(source, tokens, i, options.m_ParenOwnLineMode);

			if (!isAfterName || tokens.m_EndLines[i - 1] != tokens.m_Lines[i])
			{
				// not directly after a name on its line (also true once the pass has run: idempotent)
				continue;
			}

			if (options.m_ParenOwnLineMinArguments > 0 &&
				tokens.m_Lines[i + 1] == tokens.m_Lines[i] &&
				tokens.m_Lines[close] > tokens.m_Lines[i] &&
				tokens.m_EndLines[close - 1] >= tokens.m_Lines[close])
			{
				// clang-format's aligned layout
				AddAlignedCallEdits(source, tokens, i, close, options, edits);

				continue;
			}

			if (tokens.m_Lines[i + 1] <= tokens.m_Lines[i] ||
				tokens.m_EndLines[close - 1] >= tokens.m_Lines[close])
			{
				continue; // '(' not last on its line, or ')' not first on its line
			}

			bool isMetaMacro = false;

			if (tokens.m_Types[i - 1] == TokenType::IDENTIFIER)
			{
				isMetaMacro = WordAt(source, tokens, i - 1).starts_with("META_");
			}

			bool isDefinitionKept = false;

			if (!isMetaMacro && options.m_ParenOwnLineMode != ParenOwnLineMode::ALL)
			{
				isDefinitionKept = IsDefinitionTail(source, tokens, close);
			}

			if (isDefinitionKept)
			{
				continue;
			}

			const bool keepsLayout = KeepsListLayout(source, tokens, i, close, options);

			if (keepsLayout)
			{
				// a short list, or one the author broke that fits the column limit, keeps its layout
				continue;
			}

			bool isCallDeclaration = false;

			if (options.m_ParenOwnLineMode == ParenOwnLineMode::CALLS)
			{
				isCallDeclaration = IsDeclaration(source, tokens, i, close);
			}

			if (isCallDeclaration)
			{
				continue;
			}

			const u32 gapBegin = tokens.m_Offsets[i - 1] + tokens.m_Lengths[i - 1];
			text.assign(source.m_LineEnding);
			text.append(LineIndent(source, tokens.m_Offsets[close]));
			edits.Add(gapBegin, tokens.m_Offsets[i] - gapBegin, tokens.m_Lines[i], text);
		}
	}

	// Trailing comma after the last element of a braced list or enum body that is written one element per line.
	void TrailingCommaPass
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

		// Visits the closing braces in scope, so a narrow scope never needs the (possibly far earlier) opening brace.
		for (u32 close = std::max(1u, scope.first); close < count && close < tokens.Count(); ++close)
		{
			if (tokens.m_Types[close] != TokenType::PUNCTUATION ||
				source.m_Text[tokens.m_Offsets[close]] != '}')
			{
				continue;
			}

			const u32 open = query.FindPartnerBracket(close);

			if (open == INVALID_INDEX)
			{
				continue;
			}

			const u8 brace = query.GetBraceType(open);

			if ((brace != StructureTable::BRACE_LIST && brace != StructureTable::BRACE_ENUM) ||
				tokens.m_EndLines[close - 1] >= tokens.m_Lines[close])
			{
				continue; // not a list, or '}' not first on its line
			}

			const u32 last = SkipCommentsBackward(tokens, close - 1, open);

			if (last <= open)
			{
				continue; // empty (only comments inside)
			}

			const char c = PunctuationAt(source, tokens, last);

			if (c == ',' || c == ';' || tokens.m_Types[last] == TokenType::PREPROCESSOR)
			{
				continue;
			}

			edits.Add(tokens.m_Offsets[last] + tokens.m_Lengths[last], 0, tokens.m_EndLines[last], ",");
		}
	}
} // namespace codeformat
