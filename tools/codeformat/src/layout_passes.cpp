// layout_passes.cpp - the passes behind the PrismLab coding standard (docs/style/codingstandard.h/.cpp) that
// clang-format cannot express: brace-own-line, expand-initializer (with matrix rows) and blank-between-blocks.
// All three are off unless a .codeformat file or --passes enables them (they change many lines; see tools/style/wave2.py).
// Like every pass they read tokens and append edits; they never touch the text.
#include <algorithm>
#include <string>
#include <vector>

#include "codeformat.hpp"

namespace codeformat
{
namespace
{
constexpr u32 INDENT_WIDTH = 4;  // the standard's indentation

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
    return tokens.kind[i] == Kind::Identifier ? source.text.substr(tokens.offset[i], tokens.length[i])
                                              : std::string_view();
}

u32 EndOf(const TokenArray& tokens, u32 i)
{
    return tokens.offset[i] + tokens.length[i];
}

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

// ---------------------------------------------------------------------------------------------------------------------
// brace-own-line
// ---------------------------------------------------------------------------------------------------------------------
}  // namespace

// `X x = {` / `return {` followed by a multi-line list  ->  the `{` moves to its own line at the statement's indentation
// (Allman for initializers, codingstandard [init.named]). One-line lists stay where they are.
void PassBraceOwnLine(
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
    for (u32 open = std::max(1u, scope.first); open < count && open < tokens.Count(); ++open)
    {
        if (PunctAt(source, tokens, open) != '{' || query.BraceKind(open) != Annotation::BRACE_LIST)
        {
            continue;
        }
        const u32 before = open - 1;
        const bool afterEquals = PunctAt(source, tokens, before) == '=' &&
                                 !(before > 0 && (PunctAt(source, tokens, before - 1) == '=' ||
                                                  PunctAt(source, tokens, before - 1) == '!' ||
                                                  PunctAt(source, tokens, before - 1) == '<' ||
                                                  PunctAt(source, tokens, before - 1) == '>'));
        const bool afterReturn = WordAt(source, tokens, before) == "return";
        if (!afterEquals && !afterReturn)
        {
            continue;
        }
        const u32 close = query.Match(open);
        if (close == NONE || tokens.line[close] == tokens.line[open] || tokens.endLine[before] != tokens.line[open])
        {
            continue;  // one-line list, or the brace is already on its own line (idempotent)
        }
        const u32 gapBegin = EndOf(tokens, before);
        text.assign(source.eol);
        text.append(LineIndent(source, tokens.offset[open]));
        edits.Add(gapBegin, tokens.offset[open] - gapBegin, tokens.line[open], text);
    }
}

namespace
{
// ---------------------------------------------------------------------------------------------------------------------
// expand-initializer
// ---------------------------------------------------------------------------------------------------------------------
struct ContainerTraits
{
    u32 first;  // token indexes, inclusive
    u32 last;
};

struct ListView
{
    u32 open = NONE;
    u32 close = NONE;
    std::vector<ContainerTraits> elements;
    bool trailingComma = false;
    bool ok = false;  // false: comments inside, template angle brackets, or unbalanced: leave the list alone
};

class Expander
{
public:
    Expander(
        const Source& source,
        const TokenArray& tokens,
        const Query& query,
        const Options& options,
        EditArray& edits
    )
        : m_Source(source)
        , m_Tokens(tokens)
        , m_Query(query)
        , m_Options(options)
        , m_Edits(edits)
    {
    }

    // Looks at a one-line list; edits it (and the lists inside it) when the rules say it must be multi-line.
    void Visit(u32 open, std::string_view baseIndent)
    {
        std::vector<u32> expand;
        if (Decide(open, expand))
        {
            Emit(open, std::string(baseIndent), expand);
        }
    }

private:
    const Source& m_Source;
    const TokenArray& m_Tokens;
    const Query& m_Query;
    const Options& m_Options;
    EditArray& m_Edits;

    bool IsPunct(u32 i, char c) const
    {
        return PunctAt(m_Source, m_Tokens, i) == c;
    }

    ListView Parse(u32 open) const
    {
        ListView list;
        list.open = open;
        list.close = m_Query.Match(open);
        if (list.close == NONE || list.close <= open + 1)
        {
            return list;  // unbalanced or empty
        }
        u32 i = open + 1;
        while (i < list.close)
        {
            const u32 first = i;
            while (i < list.close && !IsPunct(i, ','))
            {
                const char c = PunctAt(m_Source, m_Tokens, i);
                if (IsComment(m_Tokens.kind[i]) || m_Tokens.kind[i] == Kind::Preproc || c == '<')
                {
                    return list;  // fail closed
                }
                if (c == '(' || c == '[' || c == '{')
                {
                    const u32 match = m_Query.Match(i);
                    if (match == NONE || match >= list.close)
                    {
                        return list;
                    }
                    i = match;
                }
                ++i;
            }
            if (i == first)
            {
                return list;  // empty element: `{ , }`
            }
            list.elements.push_back({ first, i - 1 });
            if (i < list.close)
            {
                ++i;  // the comma
                list.trailingComma = i == list.close;
            }
        }
        list.ok = !list.elements.empty();
        return list;
    }

    bool Designated(const ContainerTraits& e) const
    {
        return e.last > e.first && IsPunct(e.first, '.') && m_Tokens.kind[e.first + 1] == Kind::Identifier;
    }

    // The `{` that starts an element's value: `{ ... }` or `.name = { ... }`; NONE when the value is something else.
    u32 ChildList(const ContainerTraits& e) const
    {
        u32 at = e.first;
        if (Designated(e))
        {
            at = e.first + 2;
            if (at <= e.last && IsPunct(at, '='))
            {
                ++at;
            }
        }
        return at <= e.last && IsPunct(at, '{') && m_Query.Match(at) == e.last ? at : NONE;
    }

    // A matrix: matrixSize rows, each a braced list of matrixSize plain values.
    bool IsMatrix(const ListView& list) const
    {
        if (m_Options.matrixSize < 2 || list.elements.size() != m_Options.matrixSize)
        {
            return false;
        }
        for (const ContainerTraits& row : list.elements)
        {
            const u32 child = Designated(row) ? NONE : ChildList(row);
            if (child == NONE)
            {
                return false;
            }
            const ListView cells = Parse(child);
            if (!cells.ok || cells.elements.size() != m_Options.matrixSize)
            {
                return false;
            }
            for (const ContainerTraits& cell : cells.elements)
            {
                for (u32 t = cell.first; t <= cell.last; ++t)
                {
                    if (IsPunct(t, '{') || Designated(cell))
                    {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    // Post-order: children first, so a list that holds a list that must expand expands too. Fills `expand` with the
    // '{' of every list that becomes multi-line.
    bool Decide(u32 open, std::vector<u32>& expand) const
    {
        const ListView list = Parse(open);
        if (!list.ok || m_Tokens.line[list.open] != m_Tokens.endLine[list.close])
        {
            return false;  // already multi-line (or not understood)
        }
        if (IsMatrix(list))
        {
            expand.push_back(open);
            return true;
        }
        bool childExpands = false;
        bool hasChild = false;
        for (const ContainerTraits& e : list.elements)
        {
            const u32 child = ChildList(e);
            if (child != NONE)
            {
                hasChild = true;
                childExpands = Decide(child, expand) || childExpands;
            }
        }
        const bool designated = Designated(list.elements.front());
        const bool byShape = designated && (list.elements.size() >= m_Options.expandMinFields || hasChild);
        if (byShape || childExpands)
        {
            expand.push_back(open);
            return true;
        }
        return false;
    }

    void Gap(u32 begin, u32 end, u32 line, std::string_view replacement)
    {
        m_Edits.Add(begin, end - begin, line, replacement);
    }

    void Emit(u32 open, const std::string& base, const std::vector<u32>& expand)
    {
        const ListView list = Parse(open);
        const std::string inner = base + std::string(INDENT_WIDTH, ' ');
        const std::string newlineInner = std::string(m_Source.eol) + inner;
        const std::string newlineBase = std::string(m_Source.eol) + base;
        const u32 line = m_Tokens.line[open];
        Gap(EndOf(m_Tokens, open), m_Tokens.offset[list.elements.front().first], line, newlineInner);
        for (std::size_t k = 0; k + 1 < list.elements.size(); ++k)
        {
            const u32 comma = list.elements[k].last + 1;
            Gap(EndOf(m_Tokens, comma), m_Tokens.offset[list.elements[k + 1].first], line, newlineInner);
        }
        const u32 last = list.elements.back().last;
        const u32 from = list.trailingComma ? EndOf(m_Tokens, last + 1) : EndOf(m_Tokens, last);
        Gap(from, m_Tokens.offset[list.close], line, (list.trailingComma ? "" : ",") + newlineBase);
        for (const ContainerTraits& e : list.elements)
        {
            const u32 child = ChildList(e);
            if (child != NONE && std::find(expand.begin(), expand.end(), child) != expand.end())
            {
                Emit(child, inner, expand);
            }
        }
    }
};
}  // namespace

// A single-line designated initializer with minFields or more fields, or with a nested list, becomes one field per line
// with a trailing comma; a matrixSize x matrixSize matrix becomes one row per line; a list that holds such a list
// expands too. Nested short lists stay on their field's line (codingstandard [call.nested]).
void PassExpandInitializer(
    const Source& source,
    const TokenArray& tokens,
    const Query& query,
    TokenScope scope,
    EditArray& edits,
    const Options& options
)
{
    Expander expander(source, tokens, query, options, edits);
    const u32 count = scope.last == NONE ? tokens.Count() : scope.last;
    u32 skipUntil = 0;
    for (u32 open = std::max(1u, scope.first); open < count && open < tokens.Count(); ++open)
    {
        if (open < skipUntil || PunctAt(source, tokens, open) != '{' ||
            query.BraceKind(open) != Annotation::BRACE_LIST)
        {
            continue;
        }
        const u32 close = query.Match(open);
        if (close == NONE)
        {
            continue;
        }
        if (tokens.line[open] == tokens.endLine[close])
        {
            expander.Visit(open, LineIndent(source, tokens.offset[open]));
            skipUntil = close;  // everything inside was decided together with this list
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// blank-between-blocks
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
bool IsControlKeyword(std::string_view w)
{
    return w == "if" || w == "for" || w == "while" || w == "switch" || w == "catch";
}

// Is the '{' at `open` the body of an if/else/for/while/switch/do/try/catch?
bool IsControlBody(const Source& source, const TokenArray& tokens, const Query& query, u32 open)
{
    if (open == 0)
    {
        return false;
    }
    const u32 before = open - 1;
    if (tokens.kind[before] == Kind::Identifier)
    {
        const std::string_view w = WordAt(source, tokens, before);
        return w == "else" || w == "do" || w == "try";
    }
    if (PunctAt(source, tokens, before) != ')')
    {
        return false;
    }
    const u32 paren = query.Match(before);
    return paren != NONE && paren > 0 && IsControlKeyword(WordAt(source, tokens, paren - 1));
}
}  // namespace

// A blank line after the closing brace of an if/else/for/while/switch/try block when another statement follows in the
// same scope. "Unrelated" cannot be known from tokens, so every control block counts (open question in the standard).
void PassBlankBetweenBlocks(
    const Source& source,
    const TokenArray& tokens,
    const Query& query,
    TokenScope scope,
    EditArray& edits,
    const Options&
)
{
    const u32 count = scope.last == NONE ? tokens.Count() : scope.last;
    for (u32 close = std::max(1u, scope.first); close < count && close < tokens.Count(); ++close)
    {
        if (PunctAt(source, tokens, close) != '}')
        {
            continue;
        }
        const u32 open = query.Match(close);
        if (open == NONE || query.BraceKind(open) != Annotation::BRACE_BLOCK ||
            !IsControlBody(source, tokens, query, open))
        {
            continue;
        }
        // The next token that is not a comment on the same line as the brace.
        u32 lastOnLine = close;
        u32 next = close + 1;
        while (next < tokens.Count() && IsComment(tokens.kind[next]) && tokens.line[next] == tokens.endLine[lastOnLine])
        {
            lastOnLine = next;
            ++next;
        }
        if (next >= tokens.Count())
        {
            continue;
        }
        if (tokens.line[next] <= tokens.endLine[lastOnLine])
        {
            continue;  // `} else`, `} while`, `});`: same line
        }
        if (tokens.line[next] - tokens.endLine[lastOnLine] >= 2)
        {
            continue;  // a blank line is already there
        }
        const char c = PunctAt(source, tokens, next);
        const std::string_view w = WordAt(source, tokens, next);
        if (c == '}' || c == ')' || c == ']' || c == ',' || c == ';' || w == "else" || w == "catch" || w == "case" ||
            w == "default" || tokens.kind[next] == Kind::Preproc)
        {
            continue;  // end of scope, a continuation, or a label
        }
        // Insert after the line break that ends the brace's line.
        std::size_t at = EndOf(tokens, lastOnLine);
        while (at < source.text.size() && source.text[at] != '\n')
        {
            ++at;
        }
        if (at >= source.text.size())
        {
            continue;
        }
        edits.Add(static_cast<u32>(at + 1), 0, tokens.endLine[lastOnLine], source.eol);
    }
}
}  // namespace codeformat
