// Passes.cpp - the formatting passes. A pass reads tokens + annotation and appends edits; it never touches the text.
// To add a pass: write PassX here, declare it in CodeFormat.h, add a bool to FormatOptions and a row to RADIX_PASS_COUNT in CodeFormat.cpp,
// add golden files tests/golden/<name>.in.cpp / .out.cpp and a switch name in Main.cpp (--passes=...).
#include <algorithm>
#include <string>

#include "CodeFormat.h"

namespace codeformat
{
namespace
{
bool IsCommentKind(TokenKind kind)
{
    return kind == TokenKind::LINE_COMMENT || kind == TokenKind::BLOCK_COMMENT;
}

char PunctuationAt(const SourceText& source, const TokenTable& tokens, u32 i)
{
    return tokens.m_Kinds[i] == TokenKind::PUNCTUATION ? source.m_Text[tokens.m_Offsets[i]] : '\0';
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

// After the closing ')' of a definition or declaration with a body or qualifiers, does not apply.
bool IsDefinitionTail(const SourceText& source, const TokenTable& tokens, u32 close)
{
    u32 next = close + 1;
    while (next < tokens.Count() && IsCommentKind(tokens.m_Kinds[next]))
    {
        ++next;
    }
    if (next >= tokens.Count())
    {
        return false;
    }
    if (tokens.m_Kinds[next] == TokenKind::IDENTIFIER)
    {
        const std::string_view w = WordAt(source, tokens, next);
        return w == "const" || w == "noexcept" || w == "override" || w == "final" || w == "volatile" || w == "requires";
    }
    const char c = PunctuationAt(source, tokens, next);
    if (c == '{' || c == ':')
    {
        return true;
    }
    if (c == '-' && next + 1 < tokens.Count() && PunctuationAt(source, tokens, next + 1) == '>')
    {
        return true;
    }
    return c == '=' && !(next + 1 < tokens.Count() && PunctuationAt(source, tokens, next + 1) == '=');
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
void ParenOwnLinePass(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery& query,
    TokenRange tokenRange,
    EditTable& edits,
    const FormatOptions&
)
{
    const u32 count = tokenRange.last == INVALID_INDEX ? tokens.Count() : tokenRange.last;
    std::string text;
    for (u32 i = std::max(1u, tokenRange.first); i + 1 < count && i + 1 < tokens.Count(); ++i)
    {
        if (tokens.m_Kinds[i] != TokenKind::PUNCTUATION || source.m_Text[tokens.m_Offsets[i]] != '(')
        {
            continue;
        }
        const u32 close = query.FindPartnerBracket(i);
        if (close == INVALID_INDEX || close == i + 1)
        {
            continue;
        }
        const bool isAfterName =
            (tokens.m_Kinds[i - 1] == TokenKind::IDENTIFIER && !IsNonCallKeyword(WordAt(source, tokens, i - 1))) ||
            PunctuationAt(source, tokens, i - 1) == '>';
        if (!isAfterName || tokens.m_EndLines[i - 1] != tokens.m_Lines[i])
        {
            continue;  // not directly after a name on its line (also true once the pass has run: idempotent)
        }
        if (tokens.m_Lines[i + 1] <= tokens.m_Lines[i] || tokens.m_EndLines[close - 1] >= tokens.m_Lines[close])
        {
            continue;  // '(' not last on its line, or ')' not first on its line
        }
        if (IsDefinitionTail(source, tokens, close))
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
void TrailingCommaPass(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery& query,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions&
)
{
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    // Visits the closing braces in scope, so a narrow scope never needs the (possibly far earlier) opening brace.
    for (u32 close = std::max(1u, scope.first); close < count && close < tokens.Count(); ++close)
    {
        if (tokens.m_Kinds[close] != TokenKind::PUNCTUATION || source.m_Text[tokens.m_Offsets[close]] != '}')
        {
            continue;
        }
        const u32 open = query.FindPartnerBracket(close);
        if (open == INVALID_INDEX)
        {
            continue;
        }
        const u8 brace = query.GetBraceKind(open);
        if ((brace != StructureTable::BRACE_LIST && brace != StructureTable::BRACE_ENUM) ||
            tokens.m_EndLines[close - 1] >= tokens.m_Lines[close])
        {
            continue;  // not a list, or '}' not first on its line
        }
        u32 last = close - 1;
        while (last > open && IsCommentKind(tokens.m_Kinds[last]))
        {
            --last;
        }
        if (last <= open)
        {
            continue;  // empty (only comments inside)
        }
        const char c = PunctuationAt(source, tokens, last);
        if (c == ',' || c == ';' || tokens.m_Kinds[last] == TokenKind::PREPROCESSOR)
        {
            continue;
        }
        edits.Add(tokens.m_Offsets[last] + tokens.m_Lengths[last], 0, tokens.m_EndLines[last], ",");
    }
}
}  // namespace codeformat
