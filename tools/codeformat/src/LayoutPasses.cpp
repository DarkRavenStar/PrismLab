// LayoutPasses.cpp - the passes behind the PrismLab coding standard (docs/style/CodingStandard.h/.cpp) that
// clang-format cannot express: brace-own-line, expand-initializer (with matrix rows), blank-between-blocks and move-anonymous-namespace.
// All three are off unless a .codeformat file or --passes enables them (they change many lines).
// Like every pass they read tokens and append edits; they never touch the text.
#include <algorithm>
#include <string>
#include <vector>

#include "CodeFormat.h"

namespace codeformat
{
namespace
{
constexpr u32 INDENT_WIDTH = 4;  // the standard's indentation (docs/style/README.md, indentation)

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
    return tokens.m_Types[i] == TokenType::IDENTIFIER ? source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i])
                                                      : std::string_view();
}

u32 EndOf(const TokenTable& tokens, u32 i)
{
    return tokens.m_Offsets[i] + tokens.m_Lengths[i];
}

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

// ---------------------------------------------------------------------------------------------------------------------
// brace-own-line
// ---------------------------------------------------------------------------------------------------------------------
}  // namespace

// `X x = {` / `return {` followed by a multi-line list  ->  the `{` moves to its own line at the statement's indentation
// (Allman for initializers, codingstandard [init.named]). One-line lists stay where they are.
void BraceOwnLinePass(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, TokenRange scope, EditTable& edits, const FormatOptions&)
{
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    std::string text;
    for (u32 m_Open = std::max(1u, scope.first); m_Open < count && m_Open < tokens.Count(); ++m_Open)
    {
        if (PunctuationAt(source, tokens, m_Open) != '{' || query.GetBraceType(m_Open) != StructureTable::BRACE_LIST)
        {
            continue;
        }
        const u32 before = m_Open - 1;
        const bool isAfterEquals =
            PunctuationAt(source, tokens, before) == '=' &&
            !(before > 0 &&
              (PunctuationAt(source, tokens, before - 1) == '=' || PunctuationAt(source, tokens, before - 1) == '!' ||
               PunctuationAt(source, tokens, before - 1) == '<' || PunctuationAt(source, tokens, before - 1) == '>'));
        const bool isAfterReturn = WordAt(source, tokens, before) == "return";
        if (!isAfterEquals && !isAfterReturn)
        {
            continue;
        }
        const u32 m_Close = query.FindPartnerBracket(m_Open);
        if (m_Close == INVALID_INDEX || tokens.m_Lines[m_Close] == tokens.m_Lines[m_Open] ||
            tokens.m_EndLines[before] != tokens.m_Lines[m_Open])
        {
            continue;  // one-line list, or the brace is already on its own line (idempotent)
        }
        const u32 gapBegin = EndOf(tokens, before);
        text.assign(source.m_LineEnding);
        text.append(LineIndent(source, tokens.m_Offsets[m_Open]));
        edits.Add(gapBegin, tokens.m_Offsets[m_Open] - gapBegin, tokens.m_Lines[m_Open], text);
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

struct ParsedList
{
    u32 open = INVALID_INDEX;
    u32 close = INVALID_INDEX;
    std::vector<ContainerTraits> m_Elements;
    bool m_HasTrailingComma = false;
    bool m_IsUnderstood =
        false;  // false: comments inside, template angle brackets, or unbalanced: leave the list alone
};

class InitializerExpander
{
public:
    InitializerExpander(
        const SourceText& source,
        const TokenTable& tokens,
        const StructureQuery& query,
        const FormatOptions& options,
        EditTable& edits
    )
        : m_Source(source)
        , m_Tokens(tokens)
        , m_Query(query)
        , m_Options(options)
        , m_Edits(edits)
    {
    }

    // Looks at a one-line list; edits it (and the lists inside it) when the rules say it must be multi-line.
    void ExpandIfNeeded(u32 open, std::string_view baseIndent)
    {
        std::vector<u32> listsToExpand;
        if (CollectListsToExpand(open, listsToExpand))
        {
            WriteExpandedList(open, std::string(baseIndent), listsToExpand);
        }
    }

private:
    const SourceText& m_Source;
    const TokenTable& m_Tokens;
    const StructureQuery& m_Query;
    const FormatOptions& m_Options;
    EditTable& m_Edits;

    bool IsPunct(u32 i, char c) const
    {
        return PunctuationAt(m_Source, m_Tokens, i) == c;
    }

    ParsedList Parse(u32 open) const
    {
        ParsedList list;
        list.open = open;
        list.close = m_Query.FindPartnerBracket(open);
        if (list.close == INVALID_INDEX || list.close <= open + 1)
        {
            return list;  // unbalanced or empty
        }
        u32 i = open + 1;
        while (i < list.close)
        {
            const u32 first = i;
            while (i < list.close && !IsPunct(i, ','))
            {
                const char c = PunctuationAt(m_Source, m_Tokens, i);
                if (IsCommentType(m_Tokens.m_Types[i]) || m_Tokens.m_Types[i] == TokenType::PREPROCESSOR || c == '<')
                {
                    return list;  // fail closed
                }
                if (c == '(' || c == '[' || c == '{')
                {
                    const u32 match = m_Query.FindPartnerBracket(i);
                    if (match == INVALID_INDEX || match >= list.close)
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
            list.m_Elements.push_back({ first, i - 1 });
            if (i < list.close)
            {
                ++i;  // the comma
                list.m_HasTrailingComma = i == list.close;
            }
        }
        list.m_IsUnderstood = !list.m_Elements.empty();
        return list;
    }

    bool IsDesignated(const ContainerTraits& element) const
    {
        return element.last > element.first && IsPunct(element.first, '.') &&
               m_Tokens.m_Types[element.first + 1] == TokenType::IDENTIFIER;
    }

    // The `{` that starts an element's value: `{ ... }` or `.name = { ... }`; NONE when the value is something else.
    u32 FindChildListOpen(const ContainerTraits& e) const
    {
        u32 at = e.first;
        if (IsDesignated(e))
        {
            at = e.first + 2;
            if (at <= e.last && IsPunct(at, '='))
            {
                ++at;
            }
        }
        return at <= e.last && IsPunct(at, '{') && m_Query.FindPartnerBracket(at) == e.last ? at : INVALID_INDEX;
    }

    // A matrix: matrixSize rows, each a braced list of matrixSize plain values.
    bool IsMatrix(const ParsedList& list) const
    {
        if (m_Options.matrixSize < 2 || list.m_Elements.size() != m_Options.matrixSize)
        {
            return false;
        }
        for (const ContainerTraits& row : list.m_Elements)
        {
            const u32 child = IsDesignated(row) ? INVALID_INDEX : FindChildListOpen(row);
            if (child == INVALID_INDEX)
            {
                return false;
            }
            const ParsedList cells = Parse(child);
            if (!cells.m_IsUnderstood || cells.m_Elements.size() != m_Options.matrixSize)
            {
                return false;
            }
            for (const ContainerTraits& cell : cells.m_Elements)
            {
                for (u32 t = cell.first; t <= cell.last; ++t)
                {
                    if (IsPunct(t, '{') || IsDesignated(cell))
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
    bool CollectListsToExpand(u32 open, std::vector<u32>& expand) const
    {
        const ParsedList list = Parse(open);
        if (!list.m_IsUnderstood || m_Tokens.m_Lines[list.open] != m_Tokens.m_EndLines[list.close])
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
        for (const ContainerTraits& e : list.m_Elements)
        {
            const u32 child = FindChildListOpen(e);
            if (child != INVALID_INDEX)
            {
                hasChild = true;
                childExpands = CollectListsToExpand(child, expand) || childExpands;
            }
        }
        const bool designated = IsDesignated(list.m_Elements.front());
        const bool isExpandedByShape =
            designated && (list.m_Elements.size() >= m_Options.m_ExpandMinFieldCount || hasChild);
        if (isExpandedByShape || childExpands)
        {
            expand.push_back(open);
            return true;
        }
        return false;
    }

    void ReplaceGap(u32 begin, u32 end, u32 line, std::string_view replacement)
    {
        m_Edits.Add(begin, end - begin, line, replacement);
    }

    void WriteExpandedList(u32 open, const std::string& base, const std::vector<u32>& expand)
    {
        const ParsedList list = Parse(open);
        const std::string inner = base + std::string(INDENT_WIDTH, ' ');
        const std::string newlineInner = std::string(m_Source.m_LineEnding) + inner;
        const std::string newlineBase = std::string(m_Source.m_LineEnding) + base;
        const u32 line = m_Tokens.m_Lines[open];
        ReplaceGap(EndOf(m_Tokens, open), m_Tokens.m_Offsets[list.m_Elements.front().first], line, newlineInner);
        for (std::size_t k = 0; k + 1 < list.m_Elements.size(); ++k)
        {
            const u32 comma = list.m_Elements[k].last + 1;
            ReplaceGap(EndOf(m_Tokens, comma), m_Tokens.m_Offsets[list.m_Elements[k + 1].first], line, newlineInner);
        }
        const u32 last = list.m_Elements.back().last;
        const u32 from = list.m_HasTrailingComma ? EndOf(m_Tokens, last + 1) : EndOf(m_Tokens, last);
        ReplaceGap(from, m_Tokens.m_Offsets[list.close], line, (list.m_HasTrailingComma ? "" : ",") + newlineBase);
        for (const ContainerTraits& e : list.m_Elements)
        {
            const u32 child = FindChildListOpen(e);
            if (child != INVALID_INDEX && std::find(expand.begin(), expand.end(), child) != expand.end())
            {
                WriteExpandedList(child, inner, expand);
            }
        }
    }
};
}  // namespace

// A single-line designated initializer with minFields or more fields, or with a nested list, becomes one field per line
// with a trailing comma; a matrixSize x matrixSize matrix becomes one row per line; a list that holds such a list
// expands too. Nested short lists stay on their field's line (codingstandard [call.nested]).
void ExpandInitializerPass(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery& query,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions& options
)
{
    InitializerExpander expander(source, tokens, query, options, edits);
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    u32 skipUntil = 0;
    for (u32 open = std::max(1u, scope.first); open < count && open < tokens.Count(); ++open)
    {
        if (open < skipUntil || PunctuationAt(source, tokens, open) != '{' ||
            query.GetBraceType(open) != StructureTable::BRACE_LIST)
        {
            continue;
        }
        const u32 close = query.FindPartnerBracket(open);
        if (close == INVALID_INDEX)
        {
            continue;
        }
        if (tokens.m_Lines[open] == tokens.m_EndLines[close])
        {
            expander.ExpandIfNeeded(open, LineIndent(source, tokens.m_Offsets[open]));
            skipUntil = close;  // everything inside was decided together with this list
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// blank-between-blocks
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
bool IsBlockControlKeyword(std::string_view word)
{
    return word == "if" || word == "for" || word == "while" || word == "switch" || word == "catch";
}

// Is the '{' at `open` the body of an if/else/for/while/switch/do/try/catch?
bool IsControlBody(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, u32 open)
{
    if (open == 0)
    {
        return false;
    }
    const u32 before = open - 1;
    if (tokens.m_Types[before] == TokenType::IDENTIFIER)
    {
        const std::string_view w = WordAt(source, tokens, before);
        return w == "else" || w == "do" || w == "try";
    }
    if (PunctuationAt(source, tokens, before) != ')')
    {
        return false;
    }
    const u32 paren = query.FindPartnerBracket(before);
    return paren != INVALID_INDEX && paren > 0 && IsBlockControlKeyword(WordAt(source, tokens, paren - 1));
}
}  // namespace

// A blank line after the closing brace of an if/else/for/while/switch/try block when another statement follows in the
// same scope. "Unrelated" cannot be known from tokens, so every control block counts.
void BlankBetweenBlocksPass(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, TokenRange scope, EditTable& edits, const FormatOptions&)
{
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    for (u32 close = std::max(1u, scope.first); close < count && close < tokens.Count(); ++close)
    {
        if (PunctuationAt(source, tokens, close) != '}')
        {
            continue;
        }
        const u32 open = query.FindPartnerBracket(close);
        if (open == INVALID_INDEX || query.GetBraceType(open) != StructureTable::BRACE_BLOCK ||
            !IsControlBody(source, tokens, query, open))
        {
            continue;
        }
        // The next token that is not a comment on the same line as the brace.
        u32 lastOnLine = close;
        u32 next = close + 1;
        while (next < tokens.Count() && IsCommentType(tokens.m_Types[next]) &&
               tokens.m_Lines[next] == tokens.m_EndLines[lastOnLine])
        {
            lastOnLine = next;
            ++next;
        }
        if (next >= tokens.Count())
        {
            continue;
        }
        if (tokens.m_Lines[next] <= tokens.m_EndLines[lastOnLine])
        {
            continue;  // `} else`, `} while`, `});`: same line
        }
        if (tokens.m_Lines[next] - tokens.m_EndLines[lastOnLine] >= 2)
        {
            continue;  // a blank line is already there
        }
        const char c = PunctuationAt(source, tokens, next);
        const std::string_view w = WordAt(source, tokens, next);
        if (c == '}' || c == ')' || c == ']' || c == ',' || c == ';' || w == "else" || w == "catch" || w == "case" ||
            w == "default" || tokens.m_Types[next] == TokenType::PREPROCESSOR)
        {
            continue;  // end of scope, a continuation, or a label
        }
        // Insert after the line break that ends the brace's line.
        std::size_t at = EndOf(tokens, lastOnLine);
        while (at < source.m_Text.size() && source.m_Text[at] != '\n')
        {
            ++at;
        }
        if (at >= source.m_Text.size())
        {
            continue;
        }
        edits.Add(static_cast<u32>(at + 1), 0, tokens.m_EndLines[lastOnLine], source.m_LineEnding);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// move-anonymous-namespace
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
enum class BraceScope : u8
{
    OTHER,  // function, class, initializer, control block ...
    NAMED_NAMESPACE,
    ANONYMOUS_NAMESPACE,
};

// What the '{' at token `open` opens: `namespace {`, `namespace a::b {` or anything else. Returns the index of the
// `namespace` keyword through `keyword` when it is a namespace.
BraceScope ClassifyBrace(const SourceText& source, const TokenTable& tokens, u32 open, u32& keyword)
{
    if (open == 0)
    {
        return BraceScope::OTHER;
    }
    u32 i = open - 1;
    if (WordAt(source, tokens, i) == "namespace")
    {
        keyword = i;
        return BraceScope::ANONYMOUS_NAMESPACE;
    }
    // namespace a::b::c  -> identifiers and ':' back to the keyword.
    while (tokens.m_Types[i] == TokenType::IDENTIFIER || PunctuationAt(source, tokens, i) == ':')
    {
        if (WordAt(source, tokens, i) == "namespace")
        {
            keyword = i;
            return BraceScope::NAMED_NAMESPACE;
        }
        if (i == 0)
        {
            break;
        }
        --i;
    }
    return BraceScope::OTHER;
}

std::size_t LineStart(const SourceText& source, std::size_t at)
{
    while (at > 0 && source.m_Text[at - 1] != '\n')
    {
        --at;
    }
    return at;
}

// Start of the line holding `at`, moved up over the `//` comment lines directly above it (a comment that describes the block).
std::size_t StartWithLeadingComments(const SourceText& source, std::size_t at)
{
    std::size_t start = LineStart(source, at);
    while (start > 0)
    {
        const std::size_t above = LineStart(source, start - 1);
        std::size_t first = above;
        while (first < start && (source.m_Text[first] == ' ' || source.m_Text[first] == '\t'))
        {
            ++first;
        }
        if (source.m_Text.compare(first, 2, "//") != 0)
        {
            break;
        }
        start = above;
    }
    return start;
}

bool OnlyIndentBefore(const SourceText& source, std::size_t at)
{
    for (std::size_t i = LineStart(source, at); i < at; ++i)
    {
        if (source.m_Text[i] != ' ' && source.m_Text[i] != '\t')
        {
            return false;
        }
    }
    return true;
}

// `text` with up to `width` leading blanks taken off every line.
std::string Dedent(std::string_view text, std::size_t width)
{
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size())
    {
        std::size_t skipped = 0;
        while (skipped < width && i < text.size() && (text[i] == ' ' || text[i] == '\t'))
        {
            ++i;
            ++skipped;
        }
        while (i < text.size() && text[i] != '\n')
        {
            out += text[i++];
        }
        if (i < text.size())
        {
            out += text[i++];
        }
    }
    return out;
}

struct NamespaceFrame
{
    BraceScope m_Scope;
    u32 m_Keyword;  // the `namespace` token
};
}  // namespace

// A `namespace { ... }` inside a named namespace moves in front of the outermost named namespace (the standard keeps the
// anonymous namespace at the top of a .cpp, outside the named one; codingstandard [namespace.anonymous]). Nothing moves
// when the file has no named namespace around the block. After the move the block is at file scope, so a second run finds nothing.
void MoveAnonymousNamespacePass(const SourceText& source, const TokenTable& tokens, const StructureQuery&, TokenRange scope, EditTable& edits, const FormatOptions&)
{
    std::vector<NamespaceFrame> stack;
    const u32 count = std::min(scope.last == INVALID_INDEX ? tokens.Count() : scope.last, tokens.Count());
    u32 outerNamespaceKeyword = INVALID_INDEX;  // the outermost named namespace around the current position
    for (u32 i = 0; i < tokens.Count(); ++i)
    {
        const char c = PunctuationAt(source, tokens, i);
        if (c == '{')
        {
            u32 keyword = INVALID_INDEX;
            const BraceScope kind = ClassifyBrace(source, tokens, i, keyword);
            if (kind == BraceScope::NAMED_NAMESPACE && outerNamespaceKeyword == INVALID_INDEX)
            {
                outerNamespaceKeyword = keyword;
            }
            stack.push_back({ kind, keyword });
        }
        else if (c == '}' && !stack.empty())
        {
            const NamespaceFrame frame = stack.back();
            stack.pop_back();
            if (frame.m_Scope == BraceScope::NAMED_NAMESPACE && stack.empty())
            {
                outerNamespaceKeyword = INVALID_INDEX;
            }
            // Only a block that sits inside a named namespace and is itself directly in namespaces only.
            const bool insideNamed = outerNamespaceKeyword != INVALID_INDEX && frame.m_Scope == BraceScope::ANONYMOUS_NAMESPACE;
            const bool inNamespacesOnly = std::all_of(stack.begin(), stack.end(), [](const NamespaceFrame& f) { return f.m_Scope != BraceScope::OTHER; });
            if (!insideNamed || !inNamespacesOnly || frame.m_Keyword < scope.first || frame.m_Keyword >= count)
            {
                continue;
            }
            const std::size_t keywordOffset = tokens.m_Offsets[frame.m_Keyword];
            if (!OnlyIndentBefore(source, keywordOffset))
            {
                continue;
            }
            // The block: leading comment lines, the namespace to its closing brace and a trailing `// namespace` comment, then the line break.
            const std::size_t blockStart = StartWithLeadingComments(source, keywordOffset);
            u32 last = i;
            while (last + 1 < tokens.Count() && tokens.m_Types[last + 1] == TokenType::LINE_COMMENT && tokens.m_Lines[last + 1] == tokens.m_EndLines[i])
            {
                ++last;
            }
            std::size_t blockEnd = EndOf(tokens, last);
            while (blockEnd < source.m_Text.size() && source.m_Text[blockEnd] != '\n')
            {
                ++blockEnd;
            }
            blockEnd = std::min(blockEnd + 1, source.m_Text.size());
            std::size_t removeEnd = blockEnd;
            if (removeEnd < source.m_Text.size() && (source.m_Text[removeEnd] == '\n' || source.m_Text.compare(removeEnd, 2, "\r\n") == 0))
            {
                removeEnd += source.m_Text[removeEnd] == '\r' ? 2 : 1;  // one blank line after the block goes with it
            }
            const std::size_t indent = keywordOffset - LineStart(source, keywordOffset);
            std::string moved = Dedent(source.m_Text.substr(blockStart, blockEnd - blockStart), indent);
            moved += source.m_LineEnding;  // a blank line between the moved block and what follows
            const u32 line = tokens.m_Lines[frame.m_Keyword];
            edits.Add(static_cast<u32>(blockStart), static_cast<u32>(removeEnd - blockStart), line, "");
            edits.Add(static_cast<u32>(StartWithLeadingComments(source, tokens.m_Offsets[outerNamespaceKeyword])), 0, line, moved);
        }
    }
}

}  // namespace codeformat
