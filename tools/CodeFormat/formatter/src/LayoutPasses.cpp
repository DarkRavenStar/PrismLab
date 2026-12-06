// LayoutPasses.cpp - the passes behind the PrismLab coding standard (docs/style/CodingStandard.h/.cpp) that
// clang-format cannot express: brace-own-line, expand-initializer (with matrix rows), blank-between-blocks and move-anonymous-namespace.
// All three are off unless a .codeformat file or --passes enables them (they change many lines).
// Like every pass they read tokens and append edits; they never touch the text.
#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "CodeFormat.h"
#include "CppScan.h"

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
constexpr char NO_PUNCTUATION = '\0';  // PunctuationAt() for a token that is not punctuation
// Punctuation that can stand right before a requires-expression (`= requires`, `(requires`, `&& requires`, ...).
constexpr std::string_view REQUIRES_EXPRESSION_PREFIXES = "=(,&|!?:";

// `requires(T t) { a; b; }` on one line: `{` goes on its own line at the indentation of the line that holds `requires`,
// each statement on its own line one indent in, `}` on its own line (a `;` after it stays). A body with a comment, a
// directive or a last token other than `;` is left alone, so nothing is moved that this pass cannot lay out safely.
void ExpandOneLineRequiresBody
(
    const SourceText& source,
    const TokenTable& tokens,
    u32 keyword,
    u32 open,
    u32 bodyClose,
    const std::string& unit,
    EditTable& edits
)
{
    if (bodyClose == open + 1 || PunctuationAt(source, tokens, bodyClose - 1) != ';')
    {
        return;  // empty body, or a body whose last statement has no `;`
    }
    for (u32 i = open + 1; i < bodyClose; ++i)
    {
        if (IsCommentType(tokens.m_Types[i]) || tokens.m_Types[i] == TokenType::PREPROCESSOR)
        {
            return;
        }
    }
    const std::string indent(LineIndent(source, tokens.m_Offsets[keyword]));
    const std::string inner = std::string(source.m_LineEnding) + indent + unit;
    const std::string outer = std::string(source.m_LineEnding) + indent;
    const u32 line = tokens.m_Lines[open];
    // The gap before `{`, then the gap after `{` and after each statement-ending `;` of the body's top level.
    edits.Add(EndOf(tokens, open - 1), tokens.m_Offsets[open] - EndOf(tokens, open - 1), line, outer);
    edits.Add(EndOf(tokens, open), tokens.m_Offsets[open + 1] - EndOf(tokens, open), line, inner);
    u32 depth = 0;
    for (u32 i = open + 1; i < bodyClose; ++i)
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
        else if (c == ';' && depth == 0)
        {
            edits.Add(EndOf(tokens, i), tokens.m_Offsets[i + 1] - EndOf(tokens, i), line, i + 1 == bodyClose ? outer : inner);
        }
    }
}
}  // namespace

// A requires-expression body follows the standard's Allman rule. clang-format has no option for this particular
// brace, so only the exact multi-line `requires(...) {` form is changed; macros, strings and ordinary requires clauses are tokens
// of different shapes and are left alone.
void RequiresBraceOwnLinePass(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery& query,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions&)
{
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    const std::string unit = DetectIndentUnit(source);
    std::string text;
    for (u32 keyword = scope.first; keyword + 2 < count && keyword + 2 < tokens.Count(); ++keyword)
    {
        if (WordAt(source, tokens, keyword) != "requires" || PunctuationAt(source, tokens, keyword + 1) != '(')
        {
            continue;
        }
        // A requires-expression stands where a value stands. After `)` or `>` it is a requires-clause and the `{`
        // is the function body, which clang-format already puts on its own line.
        // An ad-hoc constraint `requires requires(T t) {` is a requires-expression after the clause keyword.
        const char beforeKeyword = keyword > 0 ? PunctuationAt(source, tokens, keyword - 1) : NO_PUNCTUATION;
        const bool isExpression = (beforeKeyword != NO_PUNCTUATION && REQUIRES_EXPRESSION_PREFIXES.find(beforeKeyword) != std::string_view::npos) ||
                                  (keyword > 0 && (WordAt(source, tokens, keyword - 1) == "return" ||
                                                   WordAt(source, tokens, keyword - 1) == "requires"));  // `requires requires(...) {`
        if (!isExpression)
        {
            continue;
        }
        const u32 close = query.FindPartnerBracket(keyword + 1);
        if (close == INVALID_INDEX || close + 1 >= tokens.Count() || PunctuationAt(source, tokens, close + 1) != '{' ||
            tokens.m_EndLines[close] != tokens.m_Lines[close + 1])
        {
            continue;
        }
        // A body written on one line (`requires(T t) { t.f(); }`) is expanded too: one statement per line.
        const u32 bodyClose = query.FindPartnerBracket(close + 1);
        if (bodyClose == INVALID_INDEX)
        {
            continue;
        }
        if (tokens.m_Lines[bodyClose] == tokens.m_Lines[close + 1])
        {
            ExpandOneLineRequiresBody(source, tokens, keyword, close + 1, bodyClose, unit, edits);
            continue;
        }
        text.assign(source.m_LineEnding);
        text.append(LineIndent(source, tokens.m_Offsets[keyword]));
        edits.Add(EndOf(tokens, close), tokens.m_Offsets[close + 1] - EndOf(tokens, close), tokens.m_Lines[close + 1], text);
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
        const bool isExpandedByShape = (designated && (list.m_Elements.size() >= m_Options.m_ExpandMinFieldCount || hasChild)) ||
                                       (m_Options.m_ExpandNestedLists && hasChild);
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
// (with NestedLists, any list that has a braced list as an element does too)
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
// constructor-empty-body (R2)
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
// A control keyword before `(` is never the name of a member initializer.
bool IsControlWord(std::string_view word)
{
    return word == "if" || word == "for" || word == "while" || word == "switch" || word == "catch" || word == "return";
}

// How many member or base initializers end right before the `{` at `open` (`: a(1), b(2) {`)? 0 when the tokens in front
// of the brace are not a constructor initializer list. Each initializer is `Name(...)` or `Name{...}`, possibly
// qualified or with template arguments, and the list starts with a single `:` after the `)` of the parameter list.
// `colon` receives the token index of that `:`.
u32 CountInitializers(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, u32 open, u32& colon)
{
    u32 count = 0;
    u32 end = open - 1;
    for (;;)
    {
        const char closeChar = PunctuationAt(source, tokens, end);
        if (closeChar != ')' && closeChar != '}')
        {
            return 0;
        }
        const u32 partner = query.FindPartnerBracket(end);
        if (partner == INVALID_INDEX || partner < 2)
        {
            return 0;
        }
        u32 name = partner - 1;
        if (PunctuationAt(source, tokens, name) == '>')
        {
            // `Base<int>(x)`: walk back to the matching `<`; anything that is not part of an argument list ends the walk.
            u32 depth = 0;
            u32 walk = name;
            for (;;)
            {
                const char c = PunctuationAt(source, tokens, walk);
                depth += c == '>' ? 1 : 0;
                depth -= c == '<' ? 1 : 0;
                if (depth == 0)
                {
                    break;
                }
                if (walk == 0 || c == ';' || c == '{' || c == '}' || c == '(' || c == ')')
                {
                    return 0;
                }
                --walk;
            }
            if (walk == 0)
            {
                return 0;
            }
            name = walk - 1;
        }
        if (tokens.m_Types[name] != TokenType::IDENTIFIER || IsControlWord(WordAt(source, tokens, name)))
        {
            return 0;
        }
        while (name >= 2 && PunctuationAt(source, tokens, name - 1) == ':' && PunctuationAt(source, tokens, name - 2) == ':')
        {
            name -= 2;  // `ns::Name`
            if (name > 0 && tokens.m_Types[name - 1] == TokenType::IDENTIFIER)
            {
                --name;
            }
        }
        if (name < 2)
        {
            return 0;
        }
        ++count;
        const u32 separator = name - 1;
        const char c = PunctuationAt(source, tokens, separator);
        if (c == ',')
        {
            end = separator - 1;
            continue;
        }
        if (c != ':' || PunctuationAt(source, tokens, separator - 1) == ':')
        {
            return 0;
        }
        // The `)` of the parameter list (or `noexcept`) stands before the colon; `public:`, `case 1:` and `?:` do not qualify.
        const u32 beforeColon = separator - 1;
        if (PunctuationAt(source, tokens, beforeColon) != ')' && WordAt(source, tokens, beforeColon) != "noexcept")
        {
            return 0;
        }
        colon = separator;
        return count;
    }
}

// Rewrites the text between two tokens when it is not `wanted` already.
void SetGap(const SourceText& source, const TokenTable& tokens, u32 left, u32 right, std::string_view wanted, EditTable& edits)
{
    const u32 begin = EndOf(tokens, left);
    if (source.m_Text.substr(begin, tokens.m_Offsets[right] - begin) != wanted)
    {
        edits.Add(begin, tokens.m_Offsets[right] - begin, tokens.m_Lines[right], wanted);
    }
}
}  // namespace

// A constructor with an initializer list and an empty body: two or more initializers put `{` and `}` on lines of their
// own at the constructor's indentation, exactly one initializer puts ` {}` on the initializer's line.
// A body with anything inside, a comment included, is left alone, and so is an `{}` that does not follow an initializer list.
void ConstructorEmptyBodyPass(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, TokenRange scope, EditTable& edits, const FormatOptions&)
{
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    std::string lineStart;
    for (u32 open = std::max(3u, scope.first); open + 1 < count && open + 1 < tokens.Count(); ++open)
    {
        if (PunctuationAt(source, tokens, open) != '{' || PunctuationAt(source, tokens, open + 1) != '}')
        {
            continue;
        }
        u32 colon = INVALID_INDEX;
        const u32 initializers = CountInitializers(source, tokens, query, open, colon);
        if (initializers == 0)
        {
            continue;
        }
        if (initializers == 1)
        {
            SetGap(source, tokens, open - 1, open, " ", edits);
            SetGap(source, tokens, open, open + 1, "", edits);
            continue;
        }
        lineStart.assign(source.m_LineEnding);
        lineStart.append(LineIndent(source, tokens.m_Offsets[colon - 1]));
        SetGap(source, tokens, open - 1, open, lineStart, edits);
        SetGap(source, tokens, open, open + 1, lineStart, edits);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// token-paste-spaces (R9)
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
bool IsBlank(char c)
{
    return c == ' ' || c == '\t';
}

// Index just past the quoted literal that starts at `at` (a `"` or `'`); the end of the text when it is not closed.
std::size_t SkipQuotedLiteral(std::string_view text, std::size_t at)
{
    const char quote = text[at];
    for (std::size_t i = at + 1; i < text.size(); ++i)
    {
        if (text[i] == '\\')
        {
            ++i;  // an escaped character, including a quote
        }
        else if (text[i] == quote)
        {
            return i + 1;
        }
        else if (text[i] == '\n')
        {
            return i;  // an unclosed literal ends at the line
        }
    }
    return text.size();
}

// Index just past the `//` comment that starts at `at`; a backslash before the line break continues it.
std::size_t SkipLineComment(std::string_view text, std::size_t at)
{
    for (std::size_t i = at; i < text.size(); ++i)
    {
        if (text[i] == '\n')
        {
            std::size_t before = i;
            if (before > at && text[before - 1] == '\r')
            {
                --before;
            }
            if (before == at || text[before - 1] != '\\')
            {
                return i;
            }
        }
    }
    return text.size();
}

// A directive that names a file, not a macro: a `##` in its text is part of a path.
bool IsIncludeDirective(std::string_view directive)
{
    std::size_t at = 1;  // after the `#`
    while (at < directive.size() && IsBlank(directive[at]))
    {
        ++at;
    }
    return directive.compare(at, 7, "include") == 0 || directive.compare(at, 6, "import") == 0;
}
}  // namespace

// `left##right` and `left ##  right` in a preprocessor line become `left ## right`: clang-format writes
// the operator without spaces. Strings, character literals and comments are skipped; `#` (stringify) is not touched; a
// `##` that starts or ends a continuation line keeps the line break and only the other side gets its space.
void TokenPasteSpacesPass(const SourceText& source, const TokenTable& tokens, const StructureQuery&, TokenRange scope, EditTable& edits, const FormatOptions&)
{
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    for (u32 i = scope.first; i < count && i < tokens.Count(); ++i)
    {
        if (tokens.m_Types[i] != TokenType::PREPROCESSOR)
        {
            continue;
        }
        const std::string_view directive = source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]);
        if (IsIncludeDirective(directive))
        {
            continue;
        }
        for (std::size_t at = 1; at < directive.size(); ++at)
        {
            const char c = directive[at];
            if (c == '"' || c == '\'')
            {
                at = SkipQuotedLiteral(directive, at) - 1;
            }
            else if (c == '/' && at + 1 < directive.size() && directive[at + 1] == '/')
            {
                at = SkipLineComment(directive, at) - 1;
            }
            else if (c == '/' && at + 1 < directive.size() && directive[at + 1] == '*')
            {
                const std::size_t end = directive.find("*/", at + 2);
                at = end == std::string_view::npos ? directive.size() : end + 1;
            }
            else if (c == '#' && at + 1 < directive.size() && directive[at + 1] == '#')
            {
                std::size_t left = at;
                while (left > 0 && IsBlank(directive[left - 1]))
                {
                    --left;
                }
                std::size_t right = at + 2;
                while (right < directive.size() && IsBlank(directive[right]))
                {
                    ++right;
                }
                const bool startsLine = left == 0 || directive[left - 1] == '\n';
                const bool endsLine = right >= directive.size() || directive[right] == '\n' || directive[right] == '\r' || directive[right] == '\\';
                if (!startsLine && directive.substr(left, at - left) != " ")
                {
                    edits.Add(tokens.m_Offsets[i] + static_cast<u32>(left), static_cast<u32>(at - left), tokens.m_Lines[i], " ");
                }
                if (!endsLine && directive.substr(at + 2, right - at - 2) != " ")
                {
                    edits.Add(tokens.m_Offsets[i] + static_cast<u32>(at + 2), static_cast<u32>(right - at - 2), tokens.m_Lines[i], " ");
                }
                at = right - 1;
            }
        }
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

// Where the code of the line holding `at` may begin: on the first line, after a byte order mark.
std::size_t LineStart(const SourceText& source, std::size_t at)
{
    while (at > 0 && source.m_Text[at - 1] != '\n')
    {
        --at;
    }
    return std::max(at, toolscommon::ByteOrderMarkLength(source.m_Text));
}

// Start of the line holding `at`, moved up over the `//` comment lines directly above it (a comment that describes the block).
std::size_t StartWithLeadingComments(const SourceText& source, std::size_t at)
{
    std::size_t start = LineStart(source, at);
    while (start > toolscommon::ByteOrderMarkLength(source.m_Text))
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

// Whether the line that starts at `lineStart` begins inside a token (a raw string, a block comment, a directive) or
// continues the line before it: its leading blanks then belong to the text and stay.
bool KeepsLeadingBlanks(const SourceText& source, const TokenTable& tokens, std::size_t lineStart)
{
    const u32* offsets = tokens.m_Offsets.begin();
    const std::size_t after = static_cast<std::size_t>(std::lower_bound(offsets, offsets + tokens.Count(), lineStart) - offsets);
    if (after > 0 && EndOf(tokens, static_cast<u32>(after - 1)) > lineStart)
    {
        return true;
    }
    std::size_t previousEnd = lineStart > 0 ? lineStart - 1 : 0;  // the line break before this line
    if (previousEnd > 0 && source.m_Text[previousEnd - 1] == '\r')
    {
        --previousEnd;
    }
    return previousEnd > 0 && source.m_Text[previousEnd - 1] == '\\';
}

// The source from `begin` to `end` with up to `width` leading blanks taken off every line whose blanks are only layout.
std::string Dedent(const SourceText& source, const TokenTable& tokens, std::size_t begin, std::size_t end, std::size_t width)
{
    const std::string_view text = source.m_Text;
    std::string out;
    out.reserve(end - begin);
    std::size_t i = begin;
    while (i < end)
    {
        const std::size_t toSkip = KeepsLeadingBlanks(source, tokens, i) ? 0 : width;
        std::size_t skipped = 0;
        while (skipped < toSkip && i < end && (text[i] == ' ' || text[i] == '\t'))
        {
            ++i;
            ++skipped;
        }
        while (i < end && text[i] != '\n')
        {
            out += text[i++];
        }
        if (i < end)
        {
            out += text[i++];
        }
    }
    return out;
}

// The nearest token before `i` that is not a comment, or INVALID_INDEX.
u32 PreviousCodeToken(const TokenTable& tokens, u32 i)
{
    while (i != INVALID_INDEX && i > 0)
    {
        --i;
        if (!IsCommentType(tokens.m_Types[i]))
        {
            return i;
        }
    }
    return INVALID_INDEX;
}

// The nearest token after `i` that is not a comment, or INVALID_INDEX.
u32 NextCodeToken(const TokenTable& tokens, u32 i)
{
    for (++i; i < tokens.Count(); ++i)
    {
        if (!IsCommentType(tokens.m_Types[i]))
        {
            return i;
        }
    }
    return INVALID_INDEX;
}

char PunctuationOrNone(const SourceText& source, const TokenTable& tokens, u32 i)
{
    return i == INVALID_INDEX ? '\0' : PunctuationAt(source, tokens, i);
}

std::string_view WordOrNone(const SourceText& source, const TokenTable& tokens, u32 i)
{
    return i == INVALID_INDEX ? std::string_view() : WordAt(source, tokens, i);
}

// Whether the name at `i` is looked up where it is written: not a member (`.x`, `->x`) and not qualified (`a::x`).
bool IsUnqualifiedName(const SourceText& source, const TokenTable& tokens, u32 i)
{
    const u32 previous = PreviousCodeToken(tokens, i);
    const char before = PunctuationOrNone(source, tokens, previous);
    if (before == '.')
    {
        return false;
    }
    if (before != ':' && before != '>')
    {
        return true;
    }
    const char first = PunctuationOrNone(source, tokens, PreviousCodeToken(tokens, previous));
    return !(before == ':' && first == ':') && !(before == '>' && first == '-');
}

// Words that stand where a declared name could, without naming anything a namespace declares.
constexpr std::string_view NEVER_DECLARED_NAMES[] = {
    "__attribute__", "__declspec", "alignas",  "alignof",  "auto",     "bool",     "char",          "class",
    "concept",       "const",      "constexpr", "decltype", "double",   "enum",     "explicit",      "extern",
    "final",         "float",      "friend",    "inline",   "int",      "long",     "namespace",     "noexcept",
    "operator",      "requires",   "short",     "signed",   "sizeof",   "static",   "static_assert", "struct",
    "template",      "typedef",    "typename",  "union",    "unsigned", "using",    "virtual",       "void",
};

// What the walk knows about the statement it is in, written directly in a namespace body.
struct NamespaceStatement
{
    u32 m_ParenDepth = 0;
    bool m_IsUsing = false;  // `using ...;`
};

// Whether the identifier at `i`, written directly in a namespace body, looks like a name that body declares. There is no
// parser here, so a doubtful case counts as declared: the cost is a block that stays where it is.
bool LooksLikeDeclaredName(const SourceText& source, const TokenTable& tokens, u32 i, const NamespaceStatement& statement)
{
    const std::string_view word = WordAt(source, tokens, i);
    if (std::find(std::begin(NEVER_DECLARED_NAMES), std::end(NEVER_DECLARED_NAMES), word) != std::end(NEVER_DECLARED_NAMES))
    {
        return false;
    }
    const u32 previous = PreviousCodeToken(tokens, i);
    const u32 next = NextCodeToken(tokens, i);
    const char before = PunctuationOrNone(source, tokens, previous);
    const char after = PunctuationOrNone(source, tokens, next);
    const bool isQualifier = after == ':' && PunctuationOrNone(source, tokens, NextCodeToken(tokens, next)) == ':';
    if (before == '*' && after == ')')
    {
        return true;  // `typedef void (*Callback)(int);`
    }
    if (statement.m_ParenDepth > 0 || isQualifier)
    {
        return false;
    }
    if (statement.m_IsUsing && after == ';')
    {
        return true;  // `using other::Name;`
    }
    const std::string_view previousWord = WordOrNone(source, tokens, previous);
    if (previousWord == "struct" || previousWord == "class" || previousWord == "union" || previousWord == "enum" ||
        previousWord == "concept" || previousWord == "namespace")
    {
        return true;
    }
    if (before == '=' || !IsUnqualifiedName(source, tokens, i))
    {
        return false;
    }
    return after == '(' || after == ';' || after == '=' || after == '{' || after == '[' || after == ':';
}

// Whether the '{' at `open` is the body of an unscoped enum, whose enumerators belong to the namespace around it.
bool OpensUnscopedEnum(const SourceText& source, const TokenTable& tokens, u32 open)
{
    for (u32 i = PreviousCodeToken(tokens, open); i != INVALID_INDEX; i = PreviousCodeToken(tokens, i))
    {
        const char c = PunctuationAt(source, tokens, i);
        if (c == ';' || c == '{' || c == '}' || c == ')')
        {
            break;
        }
        if (WordAt(source, tokens, i) == "enum")
        {
            const std::string_view next = WordOrNone(source, tokens, NextCodeToken(tokens, i));
            return next != "class" && next != "struct";
        }
    }
    return false;
}

// The word of a preprocessor line: "if", "ifdef", "endif", "include", ...
std::string_view DirectiveName(const SourceText& source, const TokenTable& tokens, u32 i)
{
    const std::string_view line = source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]);
    const std::size_t begin = line.find_first_not_of(" \t", 1);
    if (begin == std::string_view::npos)
    {
        return {};
    }
    std::size_t end = begin;
    while (end < line.size() && line[end] >= 'a' && line[end] <= 'z')
    {
        ++end;
    }
    return line.substr(begin, end - begin);
}

// Whether the block can leave its place without leaving an `#if` branch: no directive between the outer namespace and
// the block (it could be a guard, or a macro the block needs), and every conditional inside the block closes inside it.
bool IsFreeOfOutsideDirectives(const SourceText& source, const TokenTable& tokens, u32 outerKeyword, u32 blockKeyword, u32 close)
{
    for (u32 i = outerKeyword; i < blockKeyword; ++i)
    {
        if (tokens.m_Types[i] == TokenType::PREPROCESSOR)
        {
            return false;
        }
    }
    u32 depth = 0;
    for (u32 i = blockKeyword; i < close; ++i)
    {
        if (tokens.m_Types[i] != TokenType::PREPROCESSOR)
        {
            continue;
        }
        const std::string_view name = DirectiveName(source, tokens, i);
        if (name.starts_with("if"))
        {
            ++depth;
        }
        else if (name == "endif" || name.starts_with("el"))
        {
            if (depth == 0)
            {
                return false;
            }
            depth -= name == "endif" ? 1 : 0;
        }
    }
    return depth == 0;
}

// Whether the block between the tokens `blockKeyword` and `close` looks up one of `names` where it is written.
bool UsesAnyName(const SourceText& source, const TokenTable& tokens, u32 blockKeyword, u32 close, const std::set<std::string_view>& names)
{
    for (u32 i = blockKeyword + 1; i < close; ++i)
    {
        if (tokens.m_Types[i] == TokenType::IDENTIFIER && names.contains(WordAt(source, tokens, i)) &&
            IsUnqualifiedName(source, tokens, i))
        {
            return true;
        }
    }
    return false;
}

struct NamespaceFrame
{
    BraceScope m_Scope = BraceScope::OTHER;
    u32 m_Keyword = INVALID_INDEX;  // the `namespace` token
    bool m_IsUnscopedEnum = false;
    std::vector<std::string_view> m_HeldNames;  // anonymous namespace: what it declares, visible only there if it stays
};
}  // namespace

// A `namespace { ... }` inside a named namespace moves in front of the outermost named namespace (the standard keeps the
// anonymous namespace at the top of a .cpp, outside the named one; codingstandard [namespace.anonymous]). Nothing moves
// when the file has no named namespace around the block. After the move the block is at file scope, so a second run finds nothing.
// A block stays when moving it could change the program: a preprocessor line lies between it and the outer namespace (or a
// conditional crosses its braces), or it looks up a name that this file declares in a named namespace before it. Names a
// header declares in that namespace cannot be seen here: the compiler reports those.
void MoveAnonymousNamespacePass(const SourceText& source, const TokenTable& tokens, const StructureQuery&, TokenRange scope, EditTable& edits, const FormatOptions&)
{
    std::vector<NamespaceFrame> stack;
    const u32 count = std::min(scope.last == INVALID_INDEX ? tokens.Count() : scope.last, tokens.Count());
    std::set<std::string_view> namespaceNames;  // declared in a named namespace so far, and staying there
    bool hasUsingDirective = false;  // `using namespace` in a named namespace: any name could come from it
    NamespaceStatement statement;

    // Where a name declared at the current position goes: the nearest anonymous namespace holds it, else a named one
    // keeps it; at file scope it stays visible wherever a block moves.
    auto declare = [&](std::string_view name)
    {
        for (std::size_t k = stack.size(); k-- > 0;)
        {
            if (stack[k].m_Scope == BraceScope::ANONYMOUS_NAMESPACE)
            {
                stack[k].m_HeldNames.push_back(name);
                return;
            }
            if (stack[k].m_Scope == BraceScope::NAMED_NAMESPACE)
            {
                namespaceNames.insert(name);
                return;
            }
        }
    };
    auto isNamespaceBody = [](const NamespaceFrame& frame) { return frame.m_Scope != BraceScope::OTHER; };

    for (u32 i = 0; i < tokens.Count(); ++i)
    {
        const char c = PunctuationAt(source, tokens, i);
        const bool isInNamespaceBody = !stack.empty() && std::all_of(stack.begin(), stack.end(), isNamespaceBody);
        if (c == '{')
        {
            NamespaceFrame frame;
            frame.m_Scope = ClassifyBrace(source, tokens, i, frame.m_Keyword);
            frame.m_IsUnscopedEnum = frame.m_Scope == BraceScope::OTHER && OpensUnscopedEnum(source, tokens, i);
            stack.push_back(std::move(frame));
            statement = {};
        }
        else if (c == '}' && !stack.empty())
        {
            const NamespaceFrame frame = std::move(stack.back());
            stack.pop_back();
            statement = {};
            if (frame.m_Scope != BraceScope::ANONYMOUS_NAMESPACE)
            {
                continue;
            }
            // The outermost anonymous block that sits inside a named namespace and in namespaces only (a nested one moves with it).
            const auto outer = std::find_if(stack.begin(), stack.end(), [](const NamespaceFrame& f) { return f.m_Scope == BraceScope::NAMED_NAMESPACE; });
            const bool isNested = std::any_of(stack.begin(), stack.end(), [](const NamespaceFrame& f) { return f.m_Scope == BraceScope::ANONYMOUS_NAMESPACE; });
            const bool canMove =
                outer != stack.end() && !isNested && std::all_of(stack.begin(), stack.end(), isNamespaceBody) &&
                frame.m_Keyword >= scope.first && frame.m_Keyword < count &&
                OnlyIndentBefore(source, tokens.m_Offsets[frame.m_Keyword]) &&
                IsFreeOfOutsideDirectives(source, tokens, outer->m_Keyword, frame.m_Keyword, i) && !hasUsingDirective &&
                !UsesAnyName(source, tokens, frame.m_Keyword, i, namespaceNames);
            if (!canMove)
            {
                for (const std::string_view name : frame.m_HeldNames)
                {
                    declare(name);
                }
                continue;
            }
            const std::size_t keywordOffset = tokens.m_Offsets[frame.m_Keyword];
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
            std::string moved = Dedent(source, tokens, blockStart, blockEnd, indent);
            moved += source.m_LineEnding;  // a blank line between the moved block and what follows
            const u32 line = tokens.m_Lines[frame.m_Keyword];
            edits.Add(static_cast<u32>(blockStart), static_cast<u32>(removeEnd - blockStart), line, "");
            edits.Add(static_cast<u32>(StartWithLeadingComments(source, tokens.m_Offsets[outer->m_Keyword])), 0, line, moved);
        }
        else if (isInNamespaceBody)
        {
            if (c == '(')
            {
                ++statement.m_ParenDepth;
            }
            else if (c == ')' && statement.m_ParenDepth > 0)
            {
                --statement.m_ParenDepth;
            }
            else if (c == ';' && statement.m_ParenDepth == 0)
            {
                statement = {};
            }
            else if (WordAt(source, tokens, i) == "using")
            {
                statement.m_IsUsing = true;
                const bool isInNamed = std::any_of(stack.begin(), stack.end(), [](const NamespaceFrame& f) { return f.m_Scope == BraceScope::NAMED_NAMESPACE; });
                hasUsingDirective = hasUsingDirective || (isInNamed && WordOrNone(source, tokens, NextCodeToken(tokens, i)) == "namespace");
            }
            else if (tokens.m_Types[i] == TokenType::IDENTIFIER && LooksLikeDeclaredName(source, tokens, i, statement))
            {
                declare(WordAt(source, tokens, i));
            }
        }
        else if (!stack.empty() && stack.back().m_IsUnscopedEnum && tokens.m_Types[i] == TokenType::IDENTIFIER &&
                 std::all_of(stack.begin(), stack.end() - 1, isNamespaceBody))
        {
            const char before = PunctuationOrNone(source, tokens, PreviousCodeToken(tokens, i));
            if (before == '{' || before == ',')
            {
                declare(WordAt(source, tokens, i));
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// template-args-own-line
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
// The `>` that closes the template argument list opened by the `<` at `open`, or INVALID_INDEX when the tokens do not
// look like one (a statement end, a closing bracket or a preprocessor line comes first).
u32 FindTemplateClose(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, u32 open)
{
    u32 depth = 1;
    for (u32 i = open + 1; i < tokens.Count(); ++i)
    {
        if (IsCommentType(tokens.m_Types[i]))
        {
            continue;
        }
        if (tokens.m_Types[i] == TokenType::PREPROCESSOR)
        {
            return INVALID_INDEX;
        }
        const char c = PunctuationAt(source, tokens, i);
        if (c == '(' || c == '[' || c == '{')
        {
            const u32 match = query.FindPartnerBracket(i);
            if (match == INVALID_INDEX)
            {
                return INVALID_INDEX;
            }
            i = match;
        }
        else if (c == '<')
        {
            ++depth;
        }
        else if (c == '>' && PunctuationAt(source, tokens, i - 1) != '-')
        {
            if (--depth == 0)
            {
                return i;
            }
        }
        else if (c == ';' || c == ')' || c == ']' || c == '}')
        {
            return INVALID_INDEX;
        }
    }
    return INVALID_INDEX;
}
}  // namespace

namespace
{
// How far a template argument list is indented from its statement: `<` and `>` two indents in, the
// arguments three. The names say which is which so the numbers are not repeated.
constexpr u32 TEMPLATE_BRACKET_INDENTS = 2;
constexpr u32 TEMPLATE_ARGUMENT_INDENTS = 3;

std::string Repeat(const std::string& unit, u32 times)
{
    std::string out;
    for (u32 i = 0; i < times; ++i)
    {
        out += unit;
    }
    return out;
}

// Does the range [first, last] hold a comment or a directive? Such an argument list is left alone.
bool HasCommentOrDirective(const TokenTable& tokens, u32 first, u32 last)
{
    for (u32 i = first; i <= last; ++i)
    {
        if (IsCommentType(tokens.m_Types[i]) || tokens.m_Types[i] == TokenType::PREPROCESSOR)
        {
            return true;
        }
    }
    return false;
}

// The first token of the qualified name that ends at `name` (`std::tuple` -> `std`).
u32 QualifiedNameStart(const SourceText& source, const TokenTable& tokens, u32 name)
{
    u32 first = name;
    while (first >= 3 && PunctuationAt(source, tokens, first - 1) == ':' && PunctuationAt(source, tokens, first - 2) == ':' &&
           tokens.m_Types[first - 3] == TokenType::IDENTIFIER)
    {
        first -= 3;
    }
    return first;
}

// Is the token a plain `=` (not `==`, `<=`, `+=` ...)?
bool IsPlainAssign(const SourceText& source, const TokenTable& tokens, u32 i)
{
    if (PunctuationAt(source, tokens, i) != '=' || i == 0)
    {
        return false;
    }
    const char before = PunctuationAt(source, tokens, i - 1);
    const bool isCompound = before != '\0' && std::string_view("=!<>+-*/%&|^").find(before) != std::string_view::npos;
    return !isCompound && !(i + 1 < tokens.Count() && PunctuationAt(source, tokens, i + 1) == '=');
}

// The top-level commas between `open` (`<`) and `close` (`>`): not inside brackets and not inside a nested argument list.
std::vector<u32> TopLevelCommas(const SourceText& source, const TokenTable& tokens, const StructureQuery& query, u32 open, u32 close)
{
    std::vector<u32> commas;
    u32 angleDepth = 0;
    for (u32 i = open + 1; i < close; ++i)
    {
        const char c = PunctuationAt(source, tokens, i);
        if (c == '(' || c == '[' || c == '{')
        {
            const u32 match = query.FindPartnerBracket(i);
            i = match == INVALID_INDEX ? close : match;
        }
        else if (c == '<' && tokens.m_Types[i - 1] == TokenType::IDENTIFIER)
        {
            ++angleDepth;
        }
        else if (c == '>' && angleDepth > 0 && PunctuationAt(source, tokens, i - 1) != '-')
        {
            --angleDepth;
        }
        else if (c == ',' && angleDepth == 0)
        {
            commas.push_back(i);
        }
    }
    return commas;
}
}  // namespace

// Two shapes, both ending as `Name` / `<` / one argument per line / `>`:
//   A: `Name<` + arguments on the following lines + `>` first on its line (a wrapped list): `<` moves to its own line. A `<` that is a
//      comparison (its `>` is not first on a line at the indentation of the line that holds the `<`) stays as it is.
//   B: `= Name<...>;` where clang-format broke the line after `=` (`using Alias =` / `Name<...>;`): the name joins the `=` line and
//      the arguments are laid out one per line.
// In both, `<` and `>` stand TEMPLATE_BRACKET_INDENTS indents in from the statement and the arguments TEMPLATE_ARGUMENT_INDENTS.
// A list that fits on one line elsewhere, and any list with a comment inside, stay as they are.
void TemplateArgsOwnLinePass(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery& query,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions&)
{
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    const std::string unit = DetectIndentUnit(source);
    std::string text;
    for (u32 open = std::max(1u, scope.first); open + 1 < count && open + 1 < tokens.Count(); ++open)
    {
        if (PunctuationAt(source, tokens, open) != '<')
        {
            continue;
        }
        const u32 name = open - 1;
        const std::string_view word = WordAt(source, tokens, name);
        if (word.empty() || word == "template" || word == "operator" || word == "return" || word == "case" ||
            tokens.m_EndLines[name] != tokens.m_Lines[open])
        {
            continue;  // not directly after a name on its line (also true once the pass has run: idempotent)
        }
        const u32 first = QualifiedNameStart(source, tokens, name);
        const bool isAfterAssign = first > 0 && IsPlainAssign(source, tokens, first - 1) && tokens.m_EndLines[first - 1] < tokens.m_Lines[first];
        const bool isLastOnLine = tokens.m_Lines[open + 1] > tokens.m_EndLines[open];
        const u32 close = FindTemplateClose(source, tokens, query, open);
        if (close == INVALID_INDEX || close == open + 1 || HasCommentOrDirective(tokens, open, close))
        {
            continue;
        }
        if (isLastOnLine)
        {
            // Shape A.
            if (tokens.m_EndLines[close - 1] >= tokens.m_Lines[close] ||
                LineIndent(source, tokens.m_Offsets[open]) != LineIndent(source, tokens.m_Offsets[close]))
            {
                continue;
            }
            const std::string closeIndent(LineIndent(source, tokens.m_Offsets[close]));
            const std::string base(isAfterAssign ? LineIndent(source, tokens.m_Offsets[first - 1]) : LineIndent(source, tokens.m_Offsets[open]));
            const std::string bracketIndent = base + Repeat(unit, TEMPLATE_BRACKET_INDENTS);
            // Every line from the first argument to the `>`: the part past the `>` line's indent stays, the base moves.
            std::vector<std::pair<u32, std::string>> lineEdits;
            bool isShiftable = true;
            for (u32 i = open + 1; i <= close && isShiftable; ++i)
            {
                if (tokens.m_Lines[i] <= tokens.m_EndLines[i - 1])
                {
                    continue;  // not first on its line
                }
                const std::string_view indent = LineIndent(source, tokens.m_Offsets[i]);
                if (indent.compare(0, closeIndent.size(), closeIndent) != 0)
                {
                    isShiftable = false;
                    break;
                }
                const std::string relative(indent.substr(closeIndent.size()));
                lineEdits.push_back({ i, (i == close ? bracketIndent : bracketIndent + relative) });
            }
            if (!isShiftable)
            {
                continue;
            }
            if (isAfterAssign)
            {
                edits.Add(EndOf(tokens, first - 1), tokens.m_Offsets[first] - EndOf(tokens, first - 1), tokens.m_Lines[first], " ");
            }
            text.assign(source.m_LineEnding);
            text.append(bracketIndent);
            edits.Add(EndOf(tokens, name), tokens.m_Offsets[open] - EndOf(tokens, name), tokens.m_Lines[open], text);
            for (const auto& lineEdit : lineEdits)
            {
                const u32 token = lineEdit.first;
                const u32 lineBegin = tokens.m_Offsets[token] - static_cast<u32>(LineIndent(source, tokens.m_Offsets[token]).size());
                edits.Add(lineBegin, tokens.m_Offsets[token] - lineBegin, tokens.m_Lines[token], lineEdit.second);
            }
            continue;
        }
        // Shape B: `=` ends its line, then `Name<args>;`.
        // Shape C: clang-format split a qualified name at `::` (`std::` / `tuple<...>`) in a declaration or after `=`.
        bool isSplitQualifier = false;
        for (u32 i = first; i < name; ++i)
        {
            isSplitQualifier = isSplitQualifier || tokens.m_Lines[i + 1] > tokens.m_EndLines[i];
        }
        const char beforeFirst = first > 0 ? PunctuationAt(source, tokens, first - 1) : ';';
        const bool isDeclarationStart = first == 0 || beforeFirst == ';' || beforeFirst == '{' || beforeFirst == '}' ||
                                        (tokens.m_Types[first - 1] == TokenType::IDENTIFIER && WordAt(source, tokens, first - 1) != "return") ||
                                        IsPlainAssign(source, tokens, first - 1);
        const bool isShapeB = isAfterAssign && close + 1 < tokens.Count() && PunctuationAt(source, tokens, close + 1) == ';';
        const bool isShapeC = isSplitQualifier && isDeclarationStart;
        if ((!isShapeB && !isShapeC) || tokens.m_Lines[open] != tokens.m_EndLines[close])
        {
            continue;
        }
        const bool isAssigned = first > 0 && IsPlainAssign(source, tokens, first - 1);
        const std::string base(LineIndent(source, tokens.m_Offsets[isAssigned ? first - 1 : first]));
        const std::string bracketIndent = base + Repeat(unit, TEMPLATE_BRACKET_INDENTS);
        const std::string argumentIndent = base + Repeat(unit, TEMPLATE_ARGUMENT_INDENTS);
        const std::string lineBreak(source.m_LineEnding);
        if (isAssigned && tokens.m_Lines[first] > tokens.m_EndLines[first - 1])
        {
            edits.Add(EndOf(tokens, first - 1), tokens.m_Offsets[first] - EndOf(tokens, first - 1), tokens.m_Lines[first], " ");
        }
        for (u32 i = first; i < name; ++i)
        {
            if (tokens.m_Lines[i + 1] > tokens.m_EndLines[i])
            {
                edits.Add(EndOf(tokens, i), tokens.m_Offsets[i + 1] - EndOf(tokens, i), tokens.m_Lines[i], "");  // `std::` + break + `tuple`
            }
        }
        edits.Add(EndOf(tokens, name), tokens.m_Offsets[open] - EndOf(tokens, name), tokens.m_Lines[open], lineBreak + bracketIndent);
        edits.Add(EndOf(tokens, open), tokens.m_Offsets[open + 1] - EndOf(tokens, open), tokens.m_Lines[open], lineBreak + argumentIndent);
        for (const u32 comma : TopLevelCommas(source, tokens, query, open, close))
        {
            edits.Add(EndOf(tokens, comma), tokens.m_Offsets[comma + 1] - EndOf(tokens, comma), tokens.m_Lines[comma], lineBreak + argumentIndent);
        }
        edits.Add(EndOf(tokens, close - 1), tokens.m_Offsets[close] - EndOf(tokens, close - 1), tokens.m_Lines[close], lineBreak + bracketIndent);
    }
}


// ---------------------------------------------------------------------------------------------------------------------
// statement scanner (shared by blank-line-groups and assignment-rhs-own-line)
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
// One statement that ends in `;` at its own bracket level. Tokens first..semicolon are contiguous in the token table.
struct StatementSpan
{
    u32 m_First = INVALID_INDEX;
    u32 m_Semicolon = INVALID_INDEX;
    u32 m_Open = INVALID_INDEX;  // `{` of the block the statement stands in; INVALID_INDEX at file scope
};

// `}` that is followed by one of these continues the statement around it: `};`, `})`, `},`, `}.Call()`, `}()`.
bool ContinuesStatementAfterBrace(char next)
{
    return next == ';' || next == ')' || next == ',' || next == '.' || next == '(' || next == ']';
}

bool IsLabelStart(const SourceText& source, const TokenTable& tokens, u32 start, u32 colon)
{
    const std::string_view word = WordAt(source, tokens, start);
    return word == "case" || word == "default" || word == "public" || word == "private" || word == "protected" ||
           (colon == start + 1 && tokens.m_Types[start] == TokenType::IDENTIFIER);
}

// Walks the whole file once and lists every statement. A `{` saves the statement it interrupts, so a lambda body or a
// braced list inside a call does not end the call's statement, and statements inside the body are listed on their own.
std::vector<StatementSpan> CollectStatements(const SourceText& source, const TokenTable& tokens)
{
    struct Frame
    {
        u32 m_Start;
        u32 m_ParenDepth;
        u32 m_Open;
    };
    std::vector<StatementSpan> spans;
    std::vector<Frame> frames;
    u32 start = INVALID_INDEX;
    u32 parenDepth = 0;
    for (u32 i = 0; i < tokens.Count(); ++i)
    {
        const TokenType kind = tokens.m_Types[i];
        if (IsCommentType(kind))
        {
            continue;
        }
        if (kind == TokenType::PREPROCESSOR)
        {
            start = INVALID_INDEX;
            continue;
        }
        if (start == INVALID_INDEX)
        {
            start = i;
        }
        const char c = PunctuationAt(source, tokens, i);
        if (c == '(' || c == '[')
        {
            ++parenDepth;
        }
        else if ((c == ')' || c == ']') && parenDepth > 0)
        {
            --parenDepth;
        }
        else if (c == '{')
        {
            frames.push_back({ start, parenDepth, i });
            start = INVALID_INDEX;
            parenDepth = 0;
        }
        else if (c == '}' && !frames.empty())
        {
            const Frame frame = frames.back();
            frames.pop_back();
            parenDepth = frame.m_ParenDepth;
            u32 next = i + 1;
            while (next < tokens.Count() && IsCommentType(tokens.m_Types[next]))
            {
                ++next;
            }
            const bool continues = next < tokens.Count() && ContinuesStatementAfterBrace(PunctuationAt(source, tokens, next));
            start = continues ? frame.m_Start : INVALID_INDEX;
        }
        else if (c == ';' && parenDepth == 0)
        {
            spans.push_back({ start, i, frames.empty() ? INVALID_INDEX : frames.back().m_Open });
            start = INVALID_INDEX;
        }
        else if (c == ':' && parenDepth == 0 && i > 0 && PunctuationAt(source, tokens, i - 1) != ':' &&
                 (i + 1 >= tokens.Count() || PunctuationAt(source, tokens, i + 1) != ':') &&
                 IsLabelStart(source, tokens, start, i))
        {
            start = INVALID_INDEX;  // `case 1:`, `default:`, `public:`, `label:` end before the next statement
        }
    }
    return spans;
}
}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// blank-line-groups
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
bool IsTypeDefinitionWord(std::string_view word)
{
    return word == "struct" || word == "class" || word == "union" || word == "enum" || word == "typedef" ||
           word == "template" || word == "namespace" || word == "using" || word == "extern" || word == "static_assert";
}

// Is the `{` at `open` the body of a class, struct, union, enum or namespace (so its statements are declarations)?
// Walks back to the start of the head; a `)` first means a function or control body.
bool IsRecordOrNamespaceBody(const SourceText& source, const TokenTable& tokens, u32 open)
{
    for (u32 i = open; i-- > 0;)
    {
        const char c = PunctuationAt(source, tokens, i);
        if (c == ')' || c == ';' || c == '{' || c == '}' || tokens.m_Types[i] == TokenType::PREPROCESSOR)
        {
            return false;
        }
        const std::string_view word = WordAt(source, tokens, i);
        if (word == "class" || word == "struct" || word == "union" || word == "namespace" || word == "enum")
        {
            return true;
        }
    }
    return false;
}
}  // namespace

// A statement that spans lines and ends in `);`, `};` or `}();` (a wrapped call, a lambda definition, a multi-line
// initializer) gets a blank line after it when another statement follows in the same block. A blank line that is
// already there stays, none is ever removed, none is added before `}`. Declarations in a class or
// namespace, and type definitions, are not statements in this sense.
void BlankLineGroupsPass(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery&,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions&)
{
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    for (const StatementSpan& span : CollectStatements(source, tokens))
    {
        if (span.m_Semicolon < scope.first || span.m_Semicolon >= count || span.m_Open == INVALID_INDEX ||
            IsRecordOrNamespaceBody(source, tokens, span.m_Open) || span.m_Semicolon == span.m_First)
        {
            continue;
        }
        const char lastBeforeSemicolon = PunctuationAt(source, tokens, span.m_Semicolon - 1);
        if ((lastBeforeSemicolon != ')' && lastBeforeSemicolon != '}') ||
            IsTypeDefinitionWord(WordAt(source, tokens, span.m_First)) ||
            tokens.m_Lines[span.m_First] == tokens.m_EndLines[span.m_Semicolon])
        {
            continue;
        }
        // Trailing comments on the line of the `;` belong to the statement.
        u32 lastOnLine = span.m_Semicolon;
        u32 next = lastOnLine + 1;
        while (next < tokens.Count() && IsCommentType(tokens.m_Types[next]) &&
               tokens.m_Lines[next] == tokens.m_EndLines[lastOnLine])
        {
            lastOnLine = next;
            ++next;
        }
        if (next >= tokens.Count() || tokens.m_Lines[next] <= tokens.m_EndLines[lastOnLine] ||
            tokens.m_Lines[next] - tokens.m_EndLines[lastOnLine] >= 2)
        {
            continue;  // end of file, another statement on the same line, or a blank line is already there
        }
        // Comment lines glued to the next statement stay with it; the blank line goes above them.
        u32 following = next;
        while (following + 1 < tokens.Count() && IsCommentType(tokens.m_Types[following]))
        {
            if (tokens.m_Lines[following + 1] - tokens.m_EndLines[following] >= 2)
            {
                break;  // a blank line after the comment: the comment is not attached to what follows
            }
            ++following;
        }
        if (IsCommentType(tokens.m_Types[following]) || tokens.m_Types[following] == TokenType::PREPROCESSOR)
        {
            continue;
        }
        const char c = PunctuationAt(source, tokens, following);
        const std::string_view word = WordAt(source, tokens, following);
        const bool isLabel = word == "case" || word == "default" || word == "public" || word == "private" ||
                             word == "protected";
        // `else` and `catch` belong to the statement above them; a blank line would cut a braceless `if` from its `else`.
        const bool isContinuation = word == "else" || word == "catch";
        if (c == '}' || c == ')' || c == ']' || c == ',' || c == ';' || isLabel || isContinuation)
        {
            continue;  // end of the block, or not a statement
        }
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


// True when the `'` at `at` is a digit separator (`1'000`, `0xFF'FF`): the word in front of it (letters, digits, `_`, `.`
// and earlier separators) starts with a digit, after any leading `.` (`.5'0`, V3). A prefixed character literal (`u8'x'`,
// `L'x'`) starts with a letter.
static bool IsDigitSeparator(std::string_view line, std::size_t at)
{
    std::size_t start = at;
    while (start > 0)
    {
        const unsigned char before = static_cast<unsigned char>(line[start - 1]);
        if (!std::isalnum(before) && before != '_' && before != '.' && before != '\'')
        {
            break;
        }
        --start;
    }
    while (start < at && line[start] == '.')
    {
        ++start;
    }
    return start < at && std::isdigit(static_cast<unsigned char>(line[start])) != 0;
}

// The closing `quote` of a literal on `line`, searched from `from`; npos when the line ends first. The `\` at `lastText` of
// a line that ends in a backslash is the line splice, not an escape; when the backslash before it is left unpaired
// (`"abc\\` + newline), it escapes the next line's first character after splicing, which `escapeFirst` reports (N2 of the
// tooling review of 921b8b4).
static std::size_t FindClosingQuote(std::string_view line, std::size_t from, char quote, std::size_t lastText, bool endsInBackslash,
                                    bool& escapeFirst)
{
    escapeFirst = false;
    for (std::size_t k = from; k < line.size(); ++k)
    {
        if (line[k] == quote)
        {
            return k;
        }
        if (line[k] != '\\')
        {
            continue;
        }
        if (endsInBackslash && k == lastText)
        {
            return std::string_view::npos;  // the line splice
        }
        if (endsInBackslash && k + 1 == lastText)
        {
            escapeFirst = true;  // this backslash escapes what follows the splice
            return std::string_view::npos;
        }
        ++k;  // an escaped character
    }
    return std::string_view::npos;
}

// What the file indents with: a tab when the first indented code line starts with one, else INDENT_WIDTH spaces.
// Lines that are not code never decide: the lines of a block comment (` * text`, ` */` start with a space even in a tab file,
// for alignment), `//` comments, preprocessor lines and their `\` continuation lines (check, R3) and the lines inside a raw
// string literal. String and character literals are skipped while looking for `/*`, so `"/*"` does not open a comment;
// a digit separator (`1'000`) is not a character literal.
std::string DetectIndentUnit(const SourceText& source)
{
    const std::string_view text = source.m_Text;
    bool inBlockComment = false;
    bool inDirective = false;  // the previous line was a preprocessor line ending in `\`
    bool inLineComment = false;  // the previous line was a `//` comment ending in `\` (V2 of the 1edb473 review)
    std::string rawEnd;  // `)delim"` while inside a raw string literal, else empty
    char openQuote = '\0';  // the quote of a string or character literal continued with `\` onto the next line (N2)
    bool escapeFirst = false;  // `"abc\\` + splice: the backslash left after splicing escapes the next line's first character
    for (std::size_t at = 0; at < text.size();)
    {
        std::size_t lineEnd = text.find('\n', at);
        if (lineEnd == std::string_view::npos)
        {
            lineEnd = text.size();
        }
        const std::string_view line = text.substr(at, lineEnd - at);
        const std::size_t firstText = line.find_first_not_of(" \t\r");
        const bool startsInComment = inBlockComment || !rawEnd.empty() || inLineComment || openQuote != '\0';
        const bool startsInside = startsInComment || inDirective;
        // A `#` inside a comment or a literal is not a directive (side note of the tooling review of 78a340d).
        const bool isDirective = inDirective || (!startsInComment && firstText != std::string_view::npos && line[firstText] == '#');
        const std::size_t lastText = line.find_last_not_of(" \t\r");
        const bool endsInBackslash = lastText != std::string_view::npos && line[lastText] == '\\';
        inDirective = isDirective && endsInBackslash;
        bool hasLineComment = inLineComment;  // a continued `//` comment line is all comment: not scanned
        for (std::size_t k = 0; k < line.size() && !inLineComment; ++k)
        {
            const char c = line[k];
            const char next = k + 1 < line.size() ? line[k + 1] : '\0';
            if (openQuote != '\0')
            {
                if (escapeFirst && endsInBackslash && k == lastText)
                {
                    break;  // a line that is only a splice: the pending escape waits for the next line (N2 rest, review of 86ef1f4)
                }
                const std::size_t from = escapeFirst ? k + 1 : k;
                const std::size_t close = FindClosingQuote(line, from, openQuote, lastText, endsInBackslash, escapeFirst);
                if (close == std::string_view::npos)
                {
                    break;
                }
                k = close;
                openQuote = '\0';
            }
            else if (!rawEnd.empty())
            {
                const std::size_t found = line.find(rawEnd, k);
                if (found == std::string_view::npos)
                {
                    break;
                }
                k = found + rawEnd.size() - 1;
                rawEnd.clear();
            }
            else if (inBlockComment)
            {
                if (c == '*' && next == '/')
                {
                    inBlockComment = false;
                    ++k;
                }
            }
            else if (c == '/' && next == '/')
            {
                hasLineComment = true;
                break;
            }
            else if (c == '/' && next == '*')
            {
                inBlockComment = true;
                ++k;
            }
            else if (c == '"' && k > 0 && line[k - 1] == 'R')
            {
                const std::size_t open = line.find('(', k);
                if (open == std::string_view::npos)
                {
                    break;
                }
                rawEnd = ")" + std::string(line.substr(k + 1, open - k - 1)) + "\"";
                k = open;
            }
            else if (c == '\'' && IsDigitSeparator(line, k))
            {
                // `1'000`: part of a number, not a character literal
            }
            else if (c == '"' || c == '\'')
            {
                const std::size_t close = FindClosingQuote(line, k + 1, c, lastText, endsInBackslash, escapeFirst);
                if (close == std::string_view::npos)
                {
                    openQuote = endsInBackslash ? c : '\0';  // `"text \` goes on to the next line (N2)
                    break;
                }
                k = close;
            }
        }
        openQuote = endsInBackslash ? openQuote : '\0';  // an unclosed literal ends with its line
        escapeFirst = escapeFirst && openQuote != '\0';
        inLineComment = hasLineComment && endsInBackslash;  // `// text \` continues the comment on the next line (V2)
        // A line starting with `*` counts: inside a block comment `startsInside` already excludes it, outside it is a dereference.
        const bool isNotCode = startsInside || (firstText != std::string_view::npos &&
                                                (line[firstText] == '#' || line.substr(firstText, 2) == "//" ||
                                                 line.substr(firstText, 2) == "/*"));
        if (firstText != std::string_view::npos && firstText > 0 && !isNotCode)
        {
            return line[0] == '\t' ? "\t" : std::string(INDENT_WIDTH, ' ');
        }
        at = lineEnd + 1;
    }
    return std::string(INDENT_WIDTH, ' ');
}

// ---------------------------------------------------------------------------------------------------------------------
// assignment-rhs-own-line
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
// A line that ends in one of these continues the expression on the next line (an operator at the end of the line).
bool IsContinuationOperator(char c)
{
    return c != '\0' && std::string_view("+-*/%&|^?:").find(c) != std::string_view::npos;
}

// The first plain `=` of the statement at bracket depth 0 (not `==`, `<=`, `+=`, `operator=`), or INVALID_INDEX.
u32 FindAssignment(const SourceText& source, const TokenTable& tokens, const StatementSpan& span)
{
    u32 depth = 0;
    for (u32 i = span.m_First; i < span.m_Semicolon; ++i)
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
        else if (c == '=' && depth == 0 && i > span.m_First && i + 1 < span.m_Semicolon)
        {
            const char before = PunctuationAt(source, tokens, i - 1);
            const char after = PunctuationAt(source, tokens, i + 1);
            const bool isOperatorName = WordAt(source, tokens, i - 1) == "operator";
            const bool isCompound = before != '\0' && std::string_view("=!<>+-*/%&|^").find(before) != std::string_view::npos;
            if (!isOperatorName && !isCompound && after != '=')
            {
                return i;
            }
        }
    }
    return INVALID_INDEX;
}

// Does the right-hand side (tokens `first`..`last`) break after an operator at bracket depth 0? A break inside
// brackets (a wrapped call, a braced list) or before a `{` (Allman lambda) is not a wrapped right-hand side.
bool IsWrappedRightHandSide(const SourceText& source, const TokenTable& tokens, u32 first, u32 last)
{
    u32 depth = 0;
    for (u32 i = first; i < last; ++i)
    {
        if (IsCommentType(tokens.m_Types[i]))
        {
            return false;  // comments inside the expression: leave it alone
        }
        const char c = PunctuationAt(source, tokens, i);
        if (c == '(' || c == '[' || c == '{')
        {
            ++depth;
        }
        else if (c == ')' || c == ']' || c == '}')
        {
            depth = depth > 0 ? depth - 1 : 0;
        }
        else if (depth == 0 && IsContinuationOperator(c) && tokens.m_Lines[i + 1] > tokens.m_EndLines[i] &&
                 PunctuationAt(source, tokens, i + 1) != '{')
        {
            return true;
        }
    }
    return false;
}
}  // namespace

// `name = a +` / `b +` / `c;`  ->  `name =` / `a +` / `b +` / `c;` with the operands one indent in. Only a right
// hand side that wraps at an operator moves; a call, list or lambda that opens on the `=` line keeps its place.
void AssignmentRhsOwnLinePass(
    const SourceText& source,
    const TokenTable& tokens,
    const StructureQuery&,
    TokenRange scope,
    EditTable& edits,
    const FormatOptions&)
{
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    const std::string unit = DetectIndentUnit(source);
    std::string text;
    for (const StatementSpan& span : CollectStatements(source, tokens))
    {
        if (span.m_Semicolon < scope.first || span.m_Semicolon >= count ||
            WordAt(source, tokens, span.m_First) == "template")
        {
            continue;
        }
        const u32 assign = FindAssignment(source, tokens, span);
        if (assign == INVALID_INDEX)
        {
            continue;
        }
        const u32 rhs = assign + 1;
        if (IsCommentType(tokens.m_Types[rhs]) || tokens.m_Lines[rhs] > tokens.m_EndLines[assign] ||
            !IsWrappedRightHandSide(source, tokens, rhs, span.m_Semicolon))
        {
            continue;  // already on the next line (idempotent), or the right-hand side does not wrap
        }
        text.assign(source.m_LineEnding);
        text.append(LineIndent(source, tokens.m_Offsets[assign]));
        text.append(unit);
        edits.Add(EndOf(tokens, assign), tokens.m_Offsets[rhs] - EndOf(tokens, assign), tokens.m_Lines[assign], text);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// trailing-comment-above (R10)
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
constexpr unsigned UTF8_CONTINUATION_MASK = 0xC0;  // a UTF-8 continuation byte is 10xxxxxx
constexpr unsigned UTF8_CONTINUATION_BITS = 0x80;
}  // namespace

// The column after `text` written from `column` on: a tab (also one inside a string literal or comment) advances to the
// next multiple of `tabWidth`, a UTF-8 continuation byte adds nothing, so every other code point counts once. A wide
// East Asian character also counts as one column (a simplification: no width table).
u32 AdvanceColumns(u32 column, std::string_view text, u32 tabWidth)
{
    for (const char c : text)
    {
        if (c == '\t')
        {
            column += tabWidth - column % tabWidth;
        }
        else if ((static_cast<unsigned char>(c) & UTF8_CONTINUATION_MASK) != UTF8_CONTINUATION_BITS)
        {
            ++column;
        }
    }
    return column;
}

// Columns a line indent takes.
u32 IndentColumns(std::string_view indent, u32 tabWidth)
{
    return AdvanceColumns(0, indent, tabWidth);
}

// The text that replaces a line break between two tokens when a statement is joined onto one line: nothing after an
// opening bracket and before a closing bracket, comma or member access, else one space.
std::string_view JoinedGap(char before, char after)
{
    const bool isTight = before == '(' || before == '[' || before == '.' || after == ')' || after == ']' || after == ',' ||
                         after == ';' || after == '.';
    return isTight ? std::string_view() : std::string_view(" ");
}

// A statement whose trailing `//` comment makes it longer than the column limit: the comment moves to its own line above the
// statement, at the statement's indentation, and a statement clang-format wrapped joins back onto one line when it fits (R10,
// 2026-11-26). Not touched: a comment alone on its line, `/* */` comments, comments inside the statement, statements with
// braces (lambdas, lists), a braceless `if` / `else` / `for` / `while` with its body on the next line (K4), a statement that
// does not fit one line even without the comment, and anything inside a macro.
void TrailingCommentAbovePass(const SourceText& source, const TokenTable& tokens, const StructureQuery&, TokenRange scope, EditTable& edits, const FormatOptions& options)
{
    const u32 count = scope.last == INVALID_INDEX ? tokens.Count() : scope.last;
    for (const StatementSpan& span : CollectStatements(source, tokens))
    {
        const u32 comment = span.m_Semicolon + 1;
        if (span.m_Semicolon < scope.first || span.m_Semicolon >= count || comment >= tokens.Count() ||
            tokens.m_Types[comment] != TokenType::LINE_COMMENT || tokens.m_Lines[comment] != tokens.m_EndLines[span.m_Semicolon])
        {
            continue;
        }
        const u32 first = span.m_First;
        if (first > 0 && tokens.m_EndLines[first - 1] >= tokens.m_Lines[first])
        {
            continue;  // the statement does not start its line (`else Call();`, a label)
        }
        if (tokens.m_Types[first] == TokenType::IDENTIFIER)
        {
            // A braceless `if (x)` / `else` / `while (x)` with its body: the body is the statement, but the comment could not go
            // above it without cutting the head from its body, and above the head it would join them. Skipped.
            const std::string_view head = WordAt(source, tokens, first);
            if (head == "if" || head == "else" || head == "for" || head == "while" || head == "do" || head == "switch")
            {
                continue;
            }
        }
        // The joined statement measured from its indent: tokens and their gaps, a line break counting as the joined gap.
        const std::string_view indent = LineIndent(source, tokens.m_Offsets[first]);
        u32 statementColumns = IndentColumns(indent, options.m_TabWidth);
        bool isSimple = true;
        for (u32 i = first; i <= span.m_Semicolon && isSimple; ++i)
        {
            const char c = PunctuationAt(source, tokens, i);
            isSimple = !IsCommentType(tokens.m_Types[i]) && tokens.m_Types[i] != TokenType::PREPROCESSOR && c != '{' && c != '}' &&
                       tokens.m_Lines[i] == tokens.m_EndLines[i];
            statementColumns = AdvanceColumns(statementColumns, source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]), options.m_TabWidth);
            if (i < span.m_Semicolon)
            {
                const u32 gapBegin = EndOf(tokens, i);
                if (tokens.m_Lines[i + 1] > tokens.m_EndLines[i])
                {
                    const char next = PunctuationAt(source, tokens, i + 1);
                    isSimple = isSimple && c != '<' && c != '>' && next != '<' && next != '>';  // a template list or a comparison
                    statementColumns += static_cast<u32>(JoinedGap(c, next).size());
                }
                else
                {
                    statementColumns = AdvanceColumns(statementColumns, source.m_Text.substr(gapBegin, tokens.m_Offsets[i + 1] - gapBegin), options.m_TabWidth);
                }
            }
        }
        if (!isSimple)
        {
            continue;
        }
        std::string_view commentText = source.m_Text.substr(tokens.m_Offsets[comment], tokens.m_Lengths[comment]);
        while (!commentText.empty() && (commentText.back() == ' ' || commentText.back() == '\t' || commentText.back() == '\r'))
        {
            commentText.remove_suffix(1);
        }
        if (commentText.ends_with('\\'))
        {
            continue;  // above the statement, the `\` at its end would splice the statement into the comment
        }
        // The gap before the comment as written (clang-format's SpacesBeforeTrailingComments: 1 in PrismLab, 2 in the shared
        // style), then the comment, both from where the joined statement ends.
        const u32 gapBegin = EndOf(tokens, span.m_Semicolon);
        u32 withCommentColumns = AdvanceColumns(statementColumns, source.m_Text.substr(gapBegin, tokens.m_Offsets[comment] - gapBegin), options.m_TabWidth);
        withCommentColumns = AdvanceColumns(withCommentColumns, commentText, options.m_TabWidth);
        if (statementColumns > options.m_ColumnLimit || withCommentColumns <= options.m_ColumnLimit)
        {
            continue;  // the statement alone is too long to join, or the comment does not make it too long
        }
        const u32 line = tokens.m_Lines[first];
        const u32 lineBegin = tokens.m_Offsets[first] - static_cast<u32>(indent.size());
        std::string above(indent);
        above.append(commentText);
        above.append(source.m_LineEnding);
        edits.Add(lineBegin, 0, line, above);
        for (u32 i = first; i < span.m_Semicolon; ++i)
        {
            if (tokens.m_Lines[i + 1] > tokens.m_EndLines[i])
            {
                edits.Add(EndOf(tokens, i), tokens.m_Offsets[i + 1] - EndOf(tokens, i), line,
                          JoinedGap(PunctuationAt(source, tokens, i), PunctuationAt(source, tokens, i + 1)));
            }
        }
        const u32 commentEnd = tokens.m_Offsets[comment] + static_cast<u32>(commentText.size());
        edits.Add(EndOf(tokens, span.m_Semicolon), commentEnd - EndOf(tokens, span.m_Semicolon), line, "");
    }
}

}  // namespace codeformat
