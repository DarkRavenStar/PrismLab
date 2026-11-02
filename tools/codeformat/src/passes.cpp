// passes.cpp - the formatting passes. A pass reads tokens + annotation and appends edits; it never touches the text.
// To add a pass: write PassX here, declare it in codeformat.hpp, add a bool to Options and a row to PASSES in codeformat.cpp,
// add golden files tests/golden/<name>.in.cpp / .out.cpp and a switch name in main.cpp (--passes=...).
#include <algorithm>
#include <string>

#include "codeformat.hpp"

namespace codeformat
{
namespace
{
bool IsComment(Kind kind)
{
    return kind == Kind::LineComment || kind == Kind::BlockComment;
}

char PunctAt(const Source& source, const TokenArray& tokens, u32 i)
{
    return tokens.kind[i] == Kind::Punct ? source.text[tokens.offset[i]] : '\0';
}

std::string_view WordAt(const Source& source, const TokenArray& tokens, u32 i)
{
    return source.text.substr(tokens.offset[i], tokens.length[i]);
}

// Keywords that take a parenthesised expression; their '(' is never a call.
bool IsControlKeyword(std::string_view w)
{
    static constexpr std::string_view WORDS[] = {
        "if",     "for",      "while",     "switch",   "catch",    "return", "sizeof", "alignof",       "decltype",
        "typeof", "throw",    "co_return", "co_await", "co_yield", "else",   "do",     "case",          "new",
        "delete", "requires", "noexcept",  "defined",  "and",      "or",     "not",    "static_assert",
    };
    for (const std::string_view word : WORDS)
    {
        if (w == word)
        {
            return true;
        }
    }
    return false;
}

// After the closing ')' of a definition or declaration with a body or qualifiers, does not apply.
bool FollowsLikeDefinition(const Source& source, const TokenArray& tokens, u32 close)
{
    u32 next = close + 1;
    while (next < tokens.Count() && IsComment(tokens.kind[next]))
    {
        ++next;
    }
    if (next >= tokens.Count())
    {
        return false;
    }
    if (tokens.kind[next] == Kind::Identifier)
    {
        const std::string_view w = WordAt(source, tokens, next);
        return w == "const" || w == "noexcept" || w == "override" || w == "final" || w == "volatile" || w == "requires";
    }
    const char c = PunctAt(source, tokens, next);
    if (c == '{' || c == ':')
    {
        return true;
    }
    if (c == '-' && next + 1 < tokens.Count() && PunctAt(source, tokens, next + 1) == '>')
    {
        return true;
    }
    return c == '=' && !(next + 1 < tokens.Count() && PunctAt(source, tokens, next + 1) == '=');
}

// Leading whitespace of the line that contains byte `at`.
std::string_view LineIndent(const Source& source, u32 at)
{
    std::size_t begin = at;
    while (begin > 0 && source.text[begin - 1] != '\n')
    {
        --begin;
    }
    std::size_t end = begin;
    while (end < source.text.size() && (source.text[end] == ' ' || source.text[end] == '\t'))
    {
        ++end;
    }
    return source.text.substr(begin, end - begin);
}
}  // namespace

// long call layout: `name(` + arguments on the following lines + `)` first on its line  ->  `(` moves to its own line at the
// indentation of the closing `)`, which in BlockIndent form is the statement's indentation.
void PassParenOwnLine(
    const Source& source,
    const TokenArray& tokens,
    const Query& query,
    TokenScope scope,
    EditArray& edits,
    const Options&
)
{
    const u32 count = scope.last == NONE ? tokens.Count() : scope.last;
    std::string text;
    for (u32 i = std::max(1u, scope.first); i + 1 < count && i + 1 < tokens.Count(); ++i)
    {
        if (tokens.kind[i] != Kind::Punct || source.text[tokens.offset[i]] != '(')
        {
            continue;
        }
        const u32 close = query.Match(i);
        if (close == NONE || close == i + 1)
        {
            continue;
        }
        const bool nameBefore =
            (tokens.kind[i - 1] == Kind::Identifier && !IsControlKeyword(WordAt(source, tokens, i - 1))) ||
            PunctAt(source, tokens, i - 1) == '>';
        if (!nameBefore || tokens.endLine[i - 1] != tokens.line[i])
        {
            continue;  // not directly after a name on its line (also true once the pass has run: idempotent)
        }
        if (tokens.line[i + 1] <= tokens.line[i] || tokens.endLine[close - 1] >= tokens.line[close])
        {
            continue;  // '(' not last on its line, or ')' not first on its line
        }
        if (FollowsLikeDefinition(source, tokens, close))
        {
            continue;
        }
        const u32 gapBegin = tokens.offset[i - 1] + tokens.length[i - 1];
        text.assign(source.eol);
        text.append(LineIndent(source, tokens.offset[close]));
        edits.Add(gapBegin, tokens.offset[i] - gapBegin, tokens.line[i], text);
    }
}

// Trailing comma after the last element of a braced list or enum body that is written one element per line.
void PassTrailingComma(
    const Source& source,
    const TokenArray& tokens,
    const Query& query,
    TokenScope scope,
    EditArray& edits,
    const Options&
)
{
    const u32 count = scope.last == NONE ? tokens.Count() : scope.last;
    // Visits the closing braces in scope, so a narrow scope never needs the (possibly far earlier) opening brace.
    for (u32 close = std::max(1u, scope.first); close < count && close < tokens.Count(); ++close)
    {
        if (tokens.kind[close] != Kind::Punct || source.text[tokens.offset[close]] != '}')
        {
            continue;
        }
        const u32 open = query.Match(close);
        if (open == NONE)
        {
            continue;
        }
        const u8 brace = query.BraceKind(open);
        if ((brace != Annotation::BRACE_LIST && brace != Annotation::BRACE_ENUM) ||
            tokens.endLine[close - 1] >= tokens.line[close])
        {
            continue;  // not a list, or '}' not first on its line
        }
        u32 last = close - 1;
        while (last > open && IsComment(tokens.kind[last]))
        {
            --last;
        }
        if (last <= open)
        {
            continue;  // empty (only comments inside)
        }
        const char c = PunctAt(source, tokens, last);
        if (c == ',' || c == ';' || tokens.kind[last] == Kind::Preproc)
        {
            continue;
        }
        edits.Add(tokens.offset[last] + tokens.length[last], 0, tokens.endLine[last], ",");
    }
}
}  // namespace codeformat
