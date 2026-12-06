// Passes.cpp - the formatting passes. A pass reads tokens + annotation and appends edits; it never touches the text.
// To add a pass: write PassX here, declare it in CodeFormat.h, add a bool to FormatOptions and a row to RADIX_PASS_COUNT in CodeFormat.cpp,
// add golden files tests/golden/<name>.in.cpp / .out.cpp and a switch name in Main.cpp (--passes=...).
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
    return tokens.m_Types[i] == TokenType::PUNCTUATION ? source.m_Text[tokens.m_Offsets[i]] : '\0';
}

std::string_view WordAt(const SourceText& source, const TokenTable& tokens, u32 i)
{
    return source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]);
}

// Keywords that take a parenthesised expression; their '(' is never a call.
bool IsNonCallKeyword(std::string_view w)
{
    static constexpr std::string_view NON_CALL_KEYWORDS[] = {
        "if",     "for",      "while",     "switch",   "catch",    "return", "sizeof", "alignof",       "decltype",
        "typeof", "throw",    "co_return", "co_await", "co_yield", "else",   "do",     "case",          "new",
        "delete", "requires", "noexcept",  "defined",  "and",      "or",     "not",    "static_assert",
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
    static constexpr std::string_view STATEMENT_KEYWORDS[] = {
        "if", "for", "while", "switch", "try", "do", "return", "co_return", "goto", "break", "continue", "case", "default",
        "__try", "__except", "__finally", "__leave",  // MSVC structured exception handling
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
    const bool joinsBefore = at > 0 && PunctuationAt(source, tokens, at - 1) == c && tokens.m_Offsets[at - 1] + 1 == offset;
    const bool joinsAfter = at + 1 < tokens.Count() && PunctuationAt(source, tokens, at + 1) == c && tokens.m_Offsets[at + 1] == offset + 1;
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

// The first token after `at` that is not a comment, or the token count when there is none.
u32 NextCode(const TokenTable& tokens, u32 at)
{
    u32 n = at + 1;
    while (n < tokens.Count() && IsCommentType(tokens.m_Types[n]))
    {
        ++n;
    }
    return n;
}

// Operator words that may stand before a lambda: `not []{ ... }()`, `throw [x]{ ... }()`.
// A body statement starting with one either has a `;` or is the accepted no-`;` limit, so allowing them cannot move a definition.
bool IsOperatorWord(std::string_view w)
{
    return w == "and" || w == "or" || w == "not" || w == "xor" || w == "bitand" || w == "bitor" || w == "compl" || w == "not_eq" ||
           w == "throw" || w == "co_await" || w == "co_yield" || w == "return" || w == "co_return";
}

// Words between a lambda's parameter list (or `[...]`) and its body: `[]() mutable constexpr noexcept {`.
bool IsLambdaSpecifier(std::string_view w)
{
    return w == "mutable" || w == "constexpr" || w == "consteval" || w == "noexcept";
}

// Is the `{` at `open`, written against the word before it, a braced temporary (`Type{1}`) rather than a function body behind an
// attribute macro (`ATTR{ ... }`)? See the comment at the call in ClassifyTail for the rule; any doubt answers false (a body).
bool IsBracedTemporary(const SourceText& source, const TokenTable& tokens, u32 open)
{
    const auto isAdjacentWord = [&](u32 brace) {
        const u32 w = PreviousCode(tokens, brace);
        return w + 1 == brace && tokens.m_Types[w] == TokenType::IDENTIFIER && tokens.m_Offsets[brace] == tokens.m_Offsets[w] + tokens.m_Lengths[w];
    };
    if (!isAdjacentWord(open))
    {
        return false;
    }
    std::vector<bool> braceIsLambda{ false };  // one entry per open `{`; the outer one is the candidate temporary
    std::vector<bool> parenIsLambdaParams;  // one entry per open `(`: `[](...)`
    std::vector<bool> bracketIsCapture;  // one entry per open `[`: does it open a lambda's capture list?
    u32 lambdaCaptureClose = tokens.Count();  // the `]` that last closed a lambda's capture list
    u32 lambdaDepth = 0;  // how many of the open braces are lambda bodies
    u32 lambdaParamsClose = tokens.Count();  // the `)` that last closed a lambda's parameter list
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
            lambdaDepth -= braceIsLambda.back() ? 1 : 0;
            braceIsLambda.pop_back();
            if (braceIsLambda.empty())
            {
                return hasContent;
            }
            continue;
        }
        if (!hasContent && (p == '{' || (type == TokenType::IDENTIFIER && IsStatementKeyword(WordAt(source, tokens, b)))))
        {
            return false;  // `ATTR{ {} }`, `ATTR{ if (x) {} }`
        }
        hasContent = true;
        const u32 prev = PreviousCode(tokens, b);
        const char before = PunctuationAt(source, tokens, prev);
        if (p == '[')
        {
            // A `[` opens a capture list only after punctuation (`{[]`, `= [&]`, `([x]`): not after a word, a literal, `)` or `]`
            // (a subscript `a[0]`, `operator[]`), and not as either bracket of an attribute `[[x]]` (
            // an attribute or subscript `]` before `noexcept {` made a body read as a lambda).
            const u32 afterBracket = NextCode(tokens, b);
            const bool isAttribute = before == '[' || (afterBracket < tokens.Count() && PunctuationAt(source, tokens, afterBracket) == '[');
            const bool afterOperatorWord = tokens.m_Types[prev] == TokenType::IDENTIFIER && IsOperatorWord(WordAt(source, tokens, prev));
            bracketIsCapture.push_back(((before != '\0' && before != ')' && before != ']') || afterOperatorWord) && !isAttribute);
        }
        else if (p == ']' && !bracketIsCapture.empty())
        {
            lambdaCaptureClose = bracketIsCapture.back() ? b : lambdaCaptureClose;
            bracketIsCapture.pop_back();
        }
        else if (p == '(')
        {
            parenIsLambdaParams.push_back(prev == lambdaCaptureClose);
        }
        else if (p == ')' && !parenIsLambdaParams.empty())
        {
            lambdaParamsClose = parenIsLambdaParams.back() ? b : lambdaParamsClose;
            parenIsLambdaParams.pop_back();
        }
        else if (p == ';' && lambdaDepth == 0)
        {
            return false;  // a statement outside any lambda: a body
        }
        else if (p == '{')
        {
            const std::string_view word = tokens.m_Types[prev] == TokenType::IDENTIFIER ? WordAt(source, tokens, prev) : std::string_view{};
            // `]{` opens a lambda body only when that `]` closes a capture list: `]]{` closes an attribute (`[[likely]] {`, also with
            // a comment between the brackets) and `a[0] {` a subscript; both are statements in a body.
            // Any block inside a lambda body is the lambda's own statement (`[&]{ if (x) { return 1; } return 2; }()`).
            // `mutable`, `constexpr`, `consteval` and `noexcept` mark a lambda body only right after a lambda's `)` or `]`
            // (`[]() mutable noexcept {`); `if consteval {` is a statement in a body.
            u32 specifierStart = prev;
            while (tokens.m_Types[specifierStart] == TokenType::IDENTIFIER && IsLambdaSpecifier(WordAt(source, tokens, specifierStart)) &&
                   PreviousCode(tokens, specifierStart) != specifierStart)
            {
                specifierStart = PreviousCode(tokens, specifierStart);
            }
            const bool afterSpecifiers = specifierStart != prev && (specifierStart == lambdaParamsClose || specifierStart == lambdaCaptureClose);
            const bool isLambdaBody = lambdaDepth > 0 || prev == lambdaCaptureClose || (before == ')' && prev == lambdaParamsClose) || afterSpecifiers;
            // A block written against a word is a nested list (`Inner{1}`) when something is in it. An empty one may be a macro
            // statement (`SCOPE{}`, `__try{} __finally{}`), so it is a list only where a statement
            // cannot start: after `,`, `=`, `(` or `?`, also past a qualified name (`a, ns::Inner{}`, `.b = Vec{}`, I-2 of the
            // review of dd66790). After `{` it may be a body's first statement (`ATTR{ SCOPE{} }`), so `Type{ Inner{} }` stays unmoved.
            const u32 afterOpen = NextCode(tokens, b);
            const bool isEmptyBlock = afterOpen < tokens.Count() && PunctuationAt(source, tokens, afterOpen) == '}';
            u32 nameStart = prev;
            for (;;)
            {
                const u32 colon = PreviousCode(tokens, nameStart);
                const u32 firstColon = PreviousCode(tokens, colon);
                const u32 scope = PreviousCode(tokens, firstColon);
                if (colon == nameStart || firstColon == colon || scope == firstColon || PunctuationAt(source, tokens, colon) != ':' ||
                    PunctuationAt(source, tokens, firstColon) != ':' || tokens.m_Types[scope] != TokenType::IDENTIFIER)
                {
                    break;
                }
                nameStart = scope;
            }
            // A leading `::` (`a, ::Inner{}`) belongs to the name too.
            const u32 globalColon = PreviousCode(tokens, nameStart);
            const u32 globalFirst = PreviousCode(tokens, globalColon);
            if (globalColon != nameStart && globalFirst != globalColon && PunctuationAt(source, tokens, globalColon) == ':' &&
                PunctuationAt(source, tokens, globalFirst) == ':')
            {
                nameStart = globalFirst;
            }
            const u32 beforeNameAt = PreviousCode(tokens, nameStart);
            const char beforeName = beforeNameAt == nameStart ? '\0' : PunctuationAt(source, tokens, beforeNameAt);
            const bool inExpression = beforeName == ',' || beforeName == '=' || beforeName == '(' || beforeName == '?';
            const bool isList = before == '{' || before == ',' || before == '(' || before == '=' ||
                                (isAdjacentWord(b) && (!isEmptyBlock || inExpression) && !IsStatementKeyword(word) && !IsNonCallKeyword(word));
            if (!isLambdaBody && !isList)
            {
                return false;  // a label `x: {`, a macro statement `FOREACH(x) {`, `else {`, `[[likely]] {`: a body
            }
            braceIsLambda.push_back(isLambdaBody);
            lambdaDepth += isLambdaBody ? 1 : 0;
        }
    }
    return false;  // unclosed: a body (the safe reading)
}

enum class TailKind
{
    BODY,  // a body or a constructor initializer list follows: a definition
    BODYLESS,  // `;`, `= 0;`, `= default;`, `= delete;` ends it: a declaration
    OTHER,  // neither: the `)` sits inside a larger expression or list
};

// After the closing ')': what follows? Qualifiers (`const`, `noexcept(...)`, `override`, `final`, `volatile`), a requires-clause,
// a trailing return type and an unknown word (an attribute macro) are skipped to the first `{` or `:` (constructor initializer
// list), which makes it a definition, or to a `;` or a `= 0` / `= default` / `= delete`, which makes it a declaration.
// A comma inside `<...>` (a template argument list in the trailing type or the requires-clause) does not end the scan (F1, check).
TailKind ClassifyTail(const SourceText& source, const TokenTable& tokens, u32 close)
{
    u32 next = close + 1;
    while (next < tokens.Count() && IsCommentType(tokens.m_Types[next]))
    {
        ++next;
    }
    if (next >= tokens.Count())
    {
        return TailKind::OTHER;
    }
    const bool isArrow = PunctuationAt(source, tokens, next) == '-' && next + 1 < tokens.Count() && PunctuationAt(source, tokens, next + 1) == '>';
    if (PunctuationAt(source, tokens, next) == '&')
    {
        // A ref-qualifier (`) & {`, `) && = delete;`): classify what follows it. Only when a
        // definition or declaration part follows, so the `&` of an expression such as `F(a) & mask;` stays OTHER.
        u32 last = next;
        if (last + 1 < tokens.Count() && PunctuationAt(source, tokens, last + 1) == '&' && tokens.m_Offsets[last + 1] == tokens.m_Offsets[last] + 1)
        {
            ++last;
        }
        u32 after = last + 1;
        while (after < tokens.Count() && IsCommentType(tokens.m_Types[after]))
        {
            ++after;
        }
        if (after >= tokens.Count())
        {
            return TailKind::OTHER;
        }
        const char a = PunctuationAt(source, tokens, after);
        const std::string_view w = tokens.m_Types[after] == TokenType::IDENTIFIER ? WordAt(source, tokens, after) : std::string_view{};
        // `&=` (written together) is the compound assignment `F(a) &= y;`, not `& = delete` (V1 of the 1edb473 review).
        const bool isAndAssign = a == '=' && tokens.m_Offsets[after] == tokens.m_Offsets[last] + 1;
        const bool qualifierPart = a == '{' || a == ';' || (a == '=' && !isAndAssign) || a == '-' || w == "noexcept" ||
                                   w == "override" || w == "final" || w == "requires";
        if (qualifierPart)
        {
            return ClassifyTail(source, tokens, last);
        }
        // Attribute macros (`) & ATTR {`, `) & ATTR(x) {`, N1 of the tooling review of 78a340d) count only when `{` comes right
        // after them: words, `::`, balanced `(...)` after a word and attribute specifiers `[[...]]` (N4 of the review of
        // 86ef1f4). Anything else is an expression (`F(a) & mask;`, and the ternary `F(a) & y ? b : c;` whose `:` is not an
        // initializer list) and stays OTHER.
        u32 t = after;
        while (t < tokens.Count())
        {
            const char p0 = PunctuationAt(source, tokens, t);
            const bool isScope = p0 == ':' && !IsLonePunctuation(source, tokens, t, ':');  // `::`
            if (tokens.m_Types[t] == TokenType::IDENTIFIER || IsCommentType(tokens.m_Types[t]) || isScope)
            {
                ++t;
            }
            else if ((p0 == '(' && t > after) || p0 == '[')
            {
                const char open = p0;
                const char close = p0 == '(' ? ')' : ']';
                u32 depth = 0;
                for (; t < tokens.Count(); ++t)
                {
                    const char p = PunctuationAt(source, tokens, t);
                    depth += p == open ? 1 : 0;
                    if (p == close && --depth == 0)
                    {
                        break;
                    }
                }
                ++t;
            }
            else
            {
                break;
            }
        }
        if (t >= tokens.Count() || PunctuationAt(source, tokens, t) != '{')
        {
            return TailKind::OTHER;
        }
        // `Type{1}` (the `{` written against the word, an expression inside) is a braced temporary in an expression, not a body
        // `x = F(a) & Type{1};` stays a call. Anything that may be a body stays a definition
        // when unsure, a
        // definition is the safe reading, because R7 never moves one. So the braces are a temporary only when the shape is an
        // expression all the way down: closed, not empty, not starting with a block or a statement keyword, no directive, every
        // inner `{` a nested list (`Type{{1, 2}}`, `Type{ Inner{1} }`, `f({1})`) or a lambda body (`[]{`, `[](int a) {`), and
        // every `;` inside a lambda body (`Type{[]{ return 1; }()}`). A label (`x: {`), a macro statement (`FOREACH(x) {`) or a
        // `;` outside a lambda makes it a body. Known cost: an empty `Type{}` reads as a body, so that call is not moved.
        return IsBracedTemporary(source, tokens, t) ? TailKind::OTHER : TailKind::BODY;
    }
    if (tokens.m_Types[next] != TokenType::IDENTIFIER && !isArrow)
    {
        const char c = PunctuationAt(source, tokens, next);
        if (c == '{' || c == ':')
        {
            return TailKind::BODY;
        }
        if (c == '=' && !(next + 1 < tokens.Count() && PunctuationAt(source, tokens, next + 1) == '='))
        {
            return IsBodylessInitializer(source, tokens, next + 1) ? TailKind::BODYLESS : TailKind::BODY;
        }
        return c == ';' ? TailKind::BODYLESS : TailKind::OTHER;
    }
    u32 depth = 0;
    u32 angles = 0;
    for (u32 t = next; t < tokens.Count(); ++t)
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
                return TailKind::OTHER;  // the list this declaration sits in ends first
            }
            --depth;
        }
        else if (depth > 0)
        {
            continue;
        }
        else if (c == '<' && t > 0 && tokens.m_Types[t - 1] == TokenType::IDENTIFIER)
        {
            ++angles;  // a template argument list: its commas belong to it
        }
        else if (c == '>' && angles > 0 && PunctuationAt(source, tokens, t - 1) != '-')
        {
            --angles;
        }
        else if (angles > 0)
        {
            continue;
        }
        else if (c == '?')
        {
            return TailKind::OTHER;  // a ternary: an expression, its `:` is no initializer list (N3 rest, review of 86ef1f4)
        }
        else if (c == '{')
        {
            return TailKind::BODY;
        }
        else if (c == ';')
        {
            return TailKind::BODYLESS;
        }
        else if (c == ',')
        {
            return TailKind::OTHER;
        }
        else if (IsLonePunctuation(source, tokens, t, ':'))
        {
            return TailKind::BODY;  // constructor initializer list
        }
        else if (IsLonePunctuation(source, tokens, t, '=') && t + 1 < tokens.Count() && PunctuationAt(source, tokens, t - 1) != '<' &&
                 PunctuationAt(source, tokens, t - 1) != '>' && PunctuationAt(source, tokens, t - 1) != '!')
        {
            return IsBodylessInitializer(source, tokens, t + 1) ? TailKind::BODYLESS : TailKind::BODY;
        }
    }
    return TailKind::OTHER;
}

// Does a body follow the closing ')' (definition)? Never moved by R7.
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
    while (end < source.m_Text.size() && (source.m_Text[end] == ' ' || source.m_Text[end] == '\t'))
    {
        ++end;
    }
    return source.m_Text.substr(begin, end - begin);
}
}  // namespace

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
            continue;  // a trailing comment after a comma is not part of the next parameter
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

// A `Name(...)` statement is a declaration when only type tokens (names, `::`, `*`, `&`, template arguments) stand
// between the start of the statement and the name, and at least one type token is there. A `return`, `=` or `(`
// before the name makes it a call. The scan fails closed: unfamiliar syntax counts as a call, which is what the
// pass did before this mode existed.
bool IsDeclaration(const SourceText& source, const TokenTable& tokens, u32 open, u32 close)
{
    u32 after = close + 1;
    while (after < tokens.Count() && IsCommentType(tokens.m_Types[after]))
    {
        ++after;
    }
    if (after >= tokens.Count() || ClassifyTail(source, tokens, close) != TailKind::BODYLESS)
    {
        return false;  // only `);` and the bodyless tails (`) const;`, `= 0;`, `-> T;`) end a declaration
    }
    const u32 name = open - 1;
    if (tokens.m_Types[name] != TokenType::IDENTIFIER)
    {
        return false;
    }
    // `ns::Name(` with nothing in front of the qualifier is a call, not a declaration: skip the qualifier
    // (`A::B::`) and see whether the statement starts there.
    u32 qualifierStart = name;
    while (qualifierStart >= 2 && PunctuationAt(source, tokens, qualifierStart - 1) == ':' &&
           PunctuationAt(source, tokens, qualifierStart - 2) == ':')
    {
        qualifierStart -= 2;
        if (qualifierStart > 0 && tokens.m_Types[qualifierStart - 1] == TokenType::IDENTIFIER &&
            !IsNonCallKeyword(WordAt(source, tokens, qualifierStart - 1)))
        {
            --qualifierStart;
        }
    }
    if (qualifierStart != name)
    {
        u32 beforeQualifier = qualifierStart;
        while (beforeQualifier > 0 && IsCommentType(tokens.m_Types[beforeQualifier - 1]))
        {
            --beforeQualifier;
        }
        const char c = beforeQualifier > 0 ? PunctuationAt(source, tokens, beforeQualifier - 1) : ';';
        if (beforeQualifier == 0 || c == ';' || c == '{' || c == '}' || tokens.m_Types[beforeQualifier - 1] == TokenType::PREPROCESSOR)
        {
            return false;
        }
    }
    u32 typeTokens = 0;
    for (u32 token = name; token-- > 0;)
    {
        const TokenType kind = tokens.m_Types[token];
        const char c = PunctuationAt(source, tokens, token);
        if (kind == TokenType::IDENTIFIER)
        {
            if (IsNonCallKeyword(WordAt(source, tokens, token)))
            {
                return false;
            }
            ++typeTokens;
        }
        else if (kind == TokenType::NUMBER || c == '*' || c == '&' || c == '<' || c == '>' || c == ',')
        {
            ++typeTokens;
        }
        else if (c == ':')
        {
            if (token > 0 && PunctuationAt(source, tokens, token - 1) == ':')
            {
                --token;  // `::` is part of a qualified type
                ++typeTokens;
                continue;
            }
            break;  // `public:` or a label ends the previous statement
        }
        else if (kind == TokenType::PREPROCESSOR || kind == TokenType::LINE_COMMENT || kind == TokenType::BLOCK_COMMENT ||
                 c == ';' || c == '{' || c == '}')
        {
            break;
        }
        else
        {
            return false;  // `=`, `(`, `.`, `+` ... : an expression, so a call
        }
    }
    return typeTokens > 0 && !HasMultiLineParameter(source, tokens, open, close);
}
}  // namespace

namespace
{
// How many top-level arguments or parameters the list between `open` and `close` holds: the commas outside every
// bracket and outside a template argument list (`Make<int, int>(x)` is one argument), plus one.
u32 CountTopLevelItems(const SourceText& source, const TokenTable& tokens, u32 open, u32 close, std::vector<u32>* commas = nullptr)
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
            // A `<` after a name opens an argument list when a `>` closes it before the list ends; skip to that `>`.
            u32 angle = 1;
            u32 bracket = 0;
            u32 j = i + 1;
            for (; j < close && angle > 0; ++j)
            {
                const char d = PunctuationAt(source, tokens, j);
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
                else if (bracket == 0 && d == '>' && PunctuationAt(source, tokens, j - 1) != '-')
                {
                    --angle;
                }
                else if (bracket == 0 && d == ';')
                {
                    break;
                }
            }
            if (angle == 0)
            {
                i = j - 1;
            }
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
}  // namespace

// R7: true when the line holding `Name(` would fit in ColumnLimit with the list from `open` to `close` joined onto it (and
// the rest of the `)` line after it, trailing comments left out). Such a list was broken by its author, not by clang-format,
// and keeps its layout. A comment inside the list or a token that itself spans lines (a raw string) never fits.
static bool FitsJoined(const SourceText& source, const TokenTable& tokens, u32 open, u32 close, const FormatOptions& options)
{
    u32 first = open;
    // Back to the start of the statement on this line: an earlier statement (`a = 1; Call(`) or a comment before it is not measured.
    while (first > 0 && tokens.m_EndLines[first - 1] == tokens.m_Lines[open] && !IsCommentType(tokens.m_Types[first - 1]) &&
           PunctuationAt(source, tokens, first - 1) != ';' && PunctuationAt(source, tokens, first - 1) != '{' &&
           PunctuationAt(source, tokens, first - 1) != '}')
    {
        --first;
    }
    u32 last = close;
    while (last + 1 < tokens.Count() && tokens.m_Lines[last + 1] == tokens.m_EndLines[close] && !IsCommentType(tokens.m_Types[last + 1]))
    {
        ++last;
    }
    u32 columns = IndentColumns(LineIndent(source, tokens.m_Offsets[first]), options.m_TabWidth);
    for (u32 i = first; i <= last; ++i)
    {
        if (tokens.m_Lines[i] != tokens.m_EndLines[i] || (i > open && i < close && IsCommentType(tokens.m_Types[i])))
        {
            return false;
        }
        // Token text and same-line gaps as written, by one rule: a tab advances to the next multiple of TabWidth, a code point
        // counts once (AdvanceColumns, shared with trailing-comment-above).
        columns = AdvanceColumns(columns, source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]), options.m_TabWidth);
        if (i < last)
        {
            const u32 gapBegin = tokens.m_Offsets[i] + tokens.m_Lengths[i];
            if (tokens.m_Lines[i + 1] > tokens.m_EndLines[i])
            {
                columns += static_cast<u32>(JoinedGap(PunctuationAt(source, tokens, i), PunctuationAt(source, tokens, i + 1)).size());
            }
            else
            {
                columns = AdvanceColumns(columns, source.m_Text.substr(gapBegin, tokens.m_Offsets[i + 1] - gapBegin), options.m_TabWidth);
            }
        }
    }
    return columns <= options.m_ColumnLimit;
}

// R7, aligned layout: `Name(first,` / aligned arguments / `last);` with the first argument on the `(` line. When the list has at
// least ParenOwnLineMinArguments arguments, each on one line, no comments, and the call is not a definition or (in Calls mode) a
// declaration, it becomes `Name` / `(` / one argument per line one indent in / `)` followed by what came after the `)`.
static void AddAlignedCallEdits(const SourceText& source, const TokenTable& tokens, u32 open, u32 close, const FormatOptions& options, EditTable& edits)
{
    if (IsDefinitionTail(source, tokens, close) ||
        (options.m_ParenOwnLineMode == ParenOwnLineMode::CALLS && IsDeclaration(source, tokens, open, close)))
    {
        return;
    }
    std::vector<u32> commas;
    if (CountTopLevelItems(source, tokens, open, close, &commas) < options.m_ParenOwnLineMinArguments ||
        FitsJoined(source, tokens, open, close, options))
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
            if (IsCommentType(tokens.m_Types[token]) || tokens.m_Types[token] == TokenType::PREPROCESSOR)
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
    edits.Add(tokens.m_Offsets[name] + tokens.m_Lengths[name], tokens.m_Offsets[open] - (tokens.m_Offsets[name] + tokens.m_Lengths[name]), line, lineBreak + base);
    edits.Add(tokens.m_Offsets[open] + 1, tokens.m_Offsets[open + 1] - (tokens.m_Offsets[open] + 1), line, inner);
    for (std::size_t k = 0; k + 1 < commas.size(); ++k)
    {
        const u32 comma = commas[k];
        edits.Add(tokens.m_Offsets[comma] + 1, tokens.m_Offsets[comma + 1] - (tokens.m_Offsets[comma] + 1), tokens.m_Lines[comma], inner);
    }
    edits.Add(tokens.m_Offsets[close - 1] + tokens.m_Lengths[close - 1], tokens.m_Offsets[close] - (tokens.m_Offsets[close - 1] + tokens.m_Lengths[close - 1]), tokens.m_Lines[close], lineBreak + base);
}

void ParenOwnLinePass(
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
        if (tokens.m_Types[i] != TokenType::PUNCTUATION || source.m_Text[tokens.m_Offsets[i]] != '(')
        {
            continue;
        }
        const u32 close = query.FindPartnerBracket(i);
        if (close == INVALID_INDEX || close == i + 1)
        {
            continue;
        }
        const bool isAfterName =
            (tokens.m_Types[i - 1] == TokenType::IDENTIFIER && !IsNonCallKeyword(WordAt(source, tokens, i - 1))) ||
            PunctuationAt(source, tokens, i - 1) == '>';
        if (!isAfterName || tokens.m_EndLines[i - 1] != tokens.m_Lines[i])
        {
            continue;  // not directly after a name on its line (also true once the pass has run: idempotent)
        }
        if (options.m_ParenOwnLineMinArguments > 0 && tokens.m_Lines[i + 1] == tokens.m_Lines[i] &&
            tokens.m_Lines[close] > tokens.m_Lines[i] && tokens.m_EndLines[close - 1] >= tokens.m_Lines[close])
        {
            AddAlignedCallEdits(source, tokens, i, close, options, edits);  // clang-format's aligned layout (R7)
            continue;
        }
        if (tokens.m_Lines[i + 1] <= tokens.m_Lines[i] || tokens.m_EndLines[close - 1] >= tokens.m_Lines[close])
        {
            continue;  // '(' not last on its line, or ')' not first on its line
        }
        if (IsDefinitionTail(source, tokens, close))
        {
            continue;
        }
        if (options.m_ParenOwnLineMinArguments > 0 &&
            (CountTopLevelItems(source, tokens, i, close) < options.m_ParenOwnLineMinArguments || FitsJoined(source, tokens, i, close, options)))
        {
            continue;  // a short list, or one the author broke that fits the column limit, keeps its layout (R7)
        }
        if (options.m_ParenOwnLineMode == ParenOwnLineMode::CALLS && IsDeclaration(source, tokens, i, close))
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
void TrailingCommaPass(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, TokenRange scope, EditTable& edits, const FormatOptions&)
{
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    // Visits the closing braces in scope, so a narrow scope never needs the (possibly far earlier) opening brace.
    for (u32 close = std::max(1u, scope.first); close < count && close < tokens.Count(); ++close)
    {
        if (tokens.m_Types[close] != TokenType::PUNCTUATION || source.m_Text[tokens.m_Offsets[close]] != '}')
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
            continue;  // not a list, or '}' not first on its line
        }
        u32 last = close - 1;
        while (last > open && IsCommentType(tokens.m_Types[last]))
        {
            --last;
        }
        if (last <= open)
        {
            continue;  // empty (only comments inside)
        }
        const char c = PunctuationAt(source, tokens, last);
        if (c == ',' || c == ';' || tokens.m_Types[last] == TokenType::PREPROCESSOR)
        {
            continue;
        }
        edits.Add(tokens.m_Offsets[last] + tokens.m_Lengths[last], 0, tokens.m_EndLines[last], ",");
    }
}
}  // namespace codeformat
