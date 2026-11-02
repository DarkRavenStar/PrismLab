// codeformat.cpp - lexer, annotate pass, emit pass and the pass table. The passes themselves are in passes.cpp.
#include "codeformat.hpp"

#include <algorithm>
#include <cstring>

namespace codeformat
{
void Annotation::Clear()
{
    match.clear();
    braceKind.clear();
}

void EditArray::Add(u32 at, u32 removeBytes, u32 atLine, std::string_view text)
{
    offset.push_back(at);
    remove.push_back(removeBytes);
    line.push_back(atLine);
    textBegin.push_back(static_cast<u32>(textPool.size()));
    textLength.push_back(static_cast<u32>(text.size()));
    textPool.append(text);
}

void EditArray::Clear()
{
    offset.clear();
    remove.clear();
    line.clear();
    textBegin.clear();
    textLength.clear();
    textPool.clear();
}

// ---------------------------------------------------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
constexpr u32 AVERAGE_BYTES_PER_TOKEN = 3;
constexpr std::ptrdiff_t RAW_DELIMITER_MAX = 16;

constexpr u8 CLASS_IDENT_START = 1;
constexpr u8 CLASS_DIGIT = 2;

struct CharClassTable
{
    u8 value[256] = {};
    constexpr CharClassTable()
    {
        for (int c = 0; c < 256; ++c)
        {
            const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
            value[c] = letter ? CLASS_IDENT_START : ((c >= '0' && c <= '9') ? CLASS_DIGIT : 0);
        }
    }
};
constexpr CharClassTable CHAR_CLASS;

bool IsIdentStart(unsigned char c)
{
    return (CHAR_CLASS.value[c] & CLASS_IDENT_START) != 0;
}

bool IsDigit(unsigned char c)
{
    return (CHAR_CLASS.value[c] & CLASS_DIGIT) != 0;
}

bool IsIdentChar(unsigned char c)
{
    return CHAR_CLASS.value[c] != 0;
}

// Encoding prefixes that may precede a string or char literal; a trailing R makes it a raw string.
bool IsStringPrefix(const char* s, std::size_t n, bool& raw)
{
    raw = n > 0 && s[n - 1] == 'R';
    const std::size_t m = raw ? n - 1 : n;
    if (m == 0)
    {
        return raw;
    }
    if (m == 1)
    {
        return s[0] == 'u' || s[0] == 'U' || s[0] == 'L';
    }
    return m == 2 && s[0] == 'u' && s[1] == '8';
}

struct Lexer
{
    const char* begin;
    const char* end;
    const char* p;
    u32 line;
    TokenArray& out;
    bool atLineStart = true;

    void Push(Kind kind, const char* start, u32 startLine)
    {
        if (out.count == out.kind.capacity)
        {
            out.Reserve(out.kind.capacity * 2);
        }
        const u32 i = out.count++;
        out.kind[i] = kind;
        out.offset[i] = static_cast<u32>(start - begin);
        out.length[i] = static_cast<u32>(p - start);
        out.line[i] = startLine;
        out.endLine[i] = line;
    }

    // Skips a quoted literal starting at the opening quote; stops after the closing quote or before a newline.
    void SkipQuoted(char quote)
    {
        ++p;
        while (p < end && *p != quote && *p != '\n')
        {
            if (*p == '\\' && p + 1 < end && p[1] != '\n' && p[1] != '\r')
            {
                ++p;
            }
            ++p;
        }
        if (p < end && *p == quote)
        {
            ++p;
        }
    }

    // p is at the opening quote of R"delim( ... )delim".
    void SkipRawString()
    {
        const char* open = ++p;
        while (p < end && *p != '(' && *p != '\n' && p - open <= RAW_DELIMITER_MAX)
        {
            ++p;
        }
        if (p >= end || *p != '(')
        {
            return;  // malformed: the token ends here
        }
        const std::size_t delimLength = static_cast<std::size_t>(p - open);
        ++p;
        while (p < end)
        {
            if (*p == ')' && static_cast<std::size_t>(end - p) > delimLength + 1 &&
                std::memcmp(p + 1, open, delimLength) == 0 && p[1 + delimLength] == '"')
            {
                p += delimLength + 2;
                return;
            }
            if (*p == '\n')
            {
                ++line;
            }
            ++p;
        }
    }

    void SkipBlockComment()
    {
        p += 2;
        while (p < end && !(*p == '*' && p + 1 < end && p[1] == '/'))
        {
            if (*p == '\n')
            {
                ++line;
            }
            ++p;
        }
        p = (end - p >= 2) ? p + 2 : end;
    }

    void SkipDirective()
    {
        while (p < end && *p != '\n')
        {
            if (*p == '\\' && p + 1 < end && (p[1] == '\n' || (p[1] == '\r' && p + 2 < end && p[2] == '\n')))
            {
                p += p[1] == '\n' ? 2 : 3;
                ++line;
            }
            else if (*p == '/' && p + 1 < end && p[1] == '/')
            {
                while (p < end && *p != '\n')
                {
                    ++p;
                }
            }
            else if (*p == '/' && p + 1 < end && p[1] == '*')
            {
                SkipBlockComment();
            }
            else if (*p == '"')
            {
                SkipQuoted('"');
            }
            else
            {
                ++p;
            }
        }
    }

    void SkipNumber()
    {
        while (p < end)
        {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (IsIdentChar(c) || c == '.')
            {
                // exponent signs: 1e+3, 0x1p-2
                if ((c == 'e' || c == 'E' || c == 'p' || c == 'P') && p + 1 < end && (p[1] == '+' || p[1] == '-'))
                {
                    ++p;
                }
                ++p;
            }
            else if (c == '\'' && p + 1 < end && IsIdentChar(static_cast<unsigned char>(p[1])))
            {
                p += 2;
            }
            else
            {
                break;
            }
        }
    }

    Kind LexWord(const char* start)
    {
        while (p < end && IsIdentChar(static_cast<unsigned char>(*p)))
        {
            ++p;
        }
        bool raw = false;
        const std::size_t n = static_cast<std::size_t>(p - start);
        if (p < end && *p == '"' && IsStringPrefix(start, n, raw))
        {
            if (raw)
            {
                SkipRawString();
            }
            else
            {
                SkipQuoted('"');
            }
            return Kind::String;
        }
        if (p < end && *p == '\'' && IsStringPrefix(start, n, raw) && !raw)
        {
            SkipQuoted('\'');
            return Kind::Char;
        }
        return Kind::Identifier;
    }

    // Lexes the next token and returns true, or returns false at the end of the text.
    bool Next()
    {
        while (p < end)
        {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (c == '\n')
            {
                ++line;
                ++p;
                atLineStart = true;
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v')
            {
                ++p;
                continue;
            }
            const char* start = p;
            const u32 startLine = line;
            Kind kind = Kind::Punct;
            if (c == '#' && atLineStart)
            {
                SkipDirective();
                kind = Kind::Preproc;
            }
            else if (c == '/' && p + 1 < end && p[1] == '/')
            {
                while (p < end && *p != '\n')
                {
                    ++p;
                }
                kind = Kind::LineComment;
            }
            else if (c == '/' && p + 1 < end && p[1] == '*')
            {
                SkipBlockComment();
                kind = Kind::BlockComment;
            }
            else if (IsIdentStart(c))
            {
                kind = LexWord(start);
            }
            else if (c == '"')
            {
                SkipQuoted('"');
                kind = Kind::String;
            }
            else if (c == '\'')
            {
                SkipQuoted('\'');
                kind = Kind::Char;
            }
            else if (IsDigit(c) || (c == '.' && p + 1 < end && IsDigit(static_cast<unsigned char>(p[1]))))
            {
                SkipNumber();
                kind = Kind::Number;
            }
            else
            {
                ++p;
            }
            Push(kind, start, startLine);
            atLineStart = false;
            return true;
        }
        return false;
    }

    void Run()
    {
        while (Next())
        {
        }
    }
};
}  // namespace

bool LexFrom(
    std::string_view text,
    u32 startOffset,
    u32 startLine,
    bool atLineStart,
    TokenArray& out,
    bool (*stop)(void* context, const TokenArray& tokens, u32 index),
    void* context
)
{
    const char* begin = text.data();
    Lexer lexer{ begin, begin + text.size(), begin + startOffset, startLine, out, atLineStart };
    while (lexer.Next())
    {
        if (stop != nullptr && stop(context, out, out.count - 1))
        {
            return true;
        }
    }
    return false;
}

void Lex(std::string_view text, TokenArray& out)
{
    out.Clear();
    out.Reserve(text.size() / AVERAGE_BYTES_PER_TOKEN + 16);
    Lexer lexer{ text.data(), text.data() + text.size(), text.data(), 1, out };
    lexer.Run();
}

// ---------------------------------------------------------------------------------------------------------------------
// Annotate: bracket matching and brace classification in one forward walk.
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
// Statement state packed into a frame word: kind(8) | flags(8) | parenDepth(16).
constexpr u32 KIND_MASK = 0xFF;
constexpr u32 FLAG_TYPE_KEYWORD = 1u << 8;  // struct/class/union/enum/namespace/extern seen in this statement
constexpr u32 FLAG_ENUM_KEYWORD = 1u << 9;
constexpr u32 FLAG_PAREN_CLOSED = 1u << 10;  // a ( ... ) at depth 0 closed in this statement (function-like)
constexpr u32 DEPTH_SHIFT = 16;
constexpr u32 DEPTH_ONE = 1u << DEPTH_SHIFT;
constexpr u32 DEPTH_MAX = 0xFFFF;

bool IsBlockLeadKeyword(std::string_view s)
{
    return s == "else" || s == "do" || s == "try" || s == "const" || s == "override" || s == "final" ||
           s == "noexcept" || s == "mutable" || s == "volatile";
}

// Called for every identifier, so it dispatches on the length before comparing.
bool IsTypeKeyword(std::string_view s)
{
    switch (s.size())
    {
        case 5:
            return s == "class" || s == "union";
        case 6:
            return s == "struct" || s == "extern";
        case 9:
            return s == "namespace";
        default:
            return false;
    }
}

char PunctAt(const Source& source, const TokenArray& tokens, u32 i)
{
    return tokens.kind[i] == Kind::Punct ? source.text[tokens.offset[i]] : '\0';
}

bool IsComment(Kind kind)
{
    return kind == Kind::LineComment || kind == Kind::BlockComment;
}

u8 ClassifyBrace(const Source& source, const TokenArray& tokens, u32 prev, u32 beforePrev, u32 state, u32 parent)
{
    char prevPunct = '\0';
    bool identLike = false;
    std::string_view prevWord;
    if (prev != NONE)
    {
        prevPunct = PunctAt(source, tokens, prev);
        if (tokens.kind[prev] == Kind::Identifier)
        {
            identLike = true;
            prevWord = source.text.substr(tokens.offset[prev], tokens.length[prev]);
        }
        else if (prevPunct == '>')
        {
            identLike = true;
        }
    }
    if (prevPunct == '=' || prevPunct == '(' || prevPunct == ',')
    {
        return Annotation::BRACE_LIST;
    }
    if (prevPunct == '{')
    {
        return parent == Annotation::BRACE_LIST ? Annotation::BRACE_LIST : Annotation::BRACE_BLOCK;
    }
    if (!identLike)
    {
        return Annotation::BRACE_BLOCK;
    }
    if (prevWord == "return")
    {
        return Annotation::BRACE_LIST;
    }
    if (IsBlockLeadKeyword(prevWord))
    {
        return Annotation::BRACE_BLOCK;
    }
    if (state & FLAG_ENUM_KEYWORD)
    {
        return Annotation::BRACE_ENUM;
    }
    if (!(state & FLAG_TYPE_KEYWORD) && (state & FLAG_PAREN_CLOSED) && prevWord.size() > 0 && beforePrev != NONE)
    {
        // `Foo() : m_A{ ... }, m_B{ ... }`: a member initializer, not the function body.
        const char before = PunctAt(source, tokens, beforePrev);
        if (before == ':' || before == ',')
        {
            return Annotation::BRACE_LIST;
        }
    }
    if (state & (FLAG_TYPE_KEYWORD | FLAG_PAREN_CLOSED))
    {
        return Annotation::BRACE_BLOCK;
    }
    return Annotation::BRACE_LIST;
}
}  // namespace

void Annotate(const Source& source, const TokenArray& tokens, Annotation& out, Workspace& work)
{
    const u32 count = tokens.Count();
    out.match.assign(count, NONE);
    out.braceKind.assign(count, Annotation::BRACE_NONE);
    work.stack.clear();
    work.frames.clear();

    u32 state = 0;  // flags | depth << DEPTH_SHIFT
    u32 prev = NONE;  // previous token that is neither comment nor directive
    u32 beforePrev = NONE;
    for (u32 i = 0; i < count; ++i)
    {
        const Kind kind = tokens.kind[i];
        if (IsComment(kind) || kind == Kind::Preproc)
        {
            continue;
        }
        if (kind == Kind::Identifier)
        {
            const std::string_view word = source.text.substr(tokens.offset[i], tokens.length[i]);
            if (IsTypeKeyword(word))
            {
                state |= FLAG_TYPE_KEYWORD;
            }
            else if (word.size() == 4 && word == "enum")
            {
                state |= FLAG_TYPE_KEYWORD | FLAG_ENUM_KEYWORD;
            }
        }
        else if (kind == Kind::Punct)
        {
            const char c = source.text[tokens.offset[i]];
            const u32 depth = state >> DEPTH_SHIFT;
            switch (c)
            {
                case '(':
                case '[':
                    work.stack.push_back(i);
                    if (c == '(' && depth < DEPTH_MAX)
                    {
                        state += DEPTH_ONE;
                    }
                    break;
                case ')':
                case ']':
                {
                    const char opener = c == ')' ? '(' : '[';
                    if (!work.stack.empty() && PunctAt(source, tokens, work.stack.back()) == opener)
                    {
                        out.match[i] = work.stack.back();
                        out.match[work.stack.back()] = i;
                        work.stack.pop_back();
                    }
                    if (c == ')' && depth > 0)
                    {
                        state -= DEPTH_ONE;
                        if (depth == 1)
                        {
                            state |= FLAG_PAREN_CLOSED;
                        }
                    }
                    break;
                }
                case ';':
                    if (depth == 0)
                    {
                        state = 0;
                    }
                    break;
                case '{':
                {
                    const u32 parent =
                        work.frames.empty() ? u32(Annotation::BRACE_BLOCK) : (work.frames.back() & KIND_MASK);
                    const u8 brace = ClassifyBrace(source, tokens, prev, beforePrev, state, parent);
                    out.braceKind[i] = brace;
                    work.stack.push_back(i);
                    work.frames.push_back((state & ~KIND_MASK) | brace);
                    state = 0;
                    break;
                }
                case '}':
                {
                    if (!work.stack.empty() && PunctAt(source, tokens, work.stack.back()) == '{')
                    {
                        const u32 open = work.stack.back();
                        out.match[i] = open;
                        out.match[open] = i;
                        work.stack.pop_back();
                        const u32 frame = work.frames.back();
                        work.frames.pop_back();
                        // A list is part of the statement around it; blocks and enum bodies end the statement.
                        state = (out.braceKind[open] == Annotation::BRACE_LIST) ? (frame & ~KIND_MASK) : 0;
                    }
                    break;
                }
                default:
                    break;
            }
        }
        beforePrev = prev;
        prev = i;
    }
}

#include "local.inl"

// ---------------------------------------------------------------------------------------------------------------------
// Pass table
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
const PassInfo PASSES[] = {
    { "paren-own-line",
      "long call layout: move '(' of a BlockIndent call onto its own line",
      &Options::parenOwnLine,
      &PassParenOwnLine },
    { "trailing-comma",
      "add a trailing comma to multi-line braced lists and enums",
      &Options::trailingComma,
      &PassTrailingComma },
    { "brace-own-line",
      "standard: '{' of a multi-line initializer after '=' or 'return' goes on its own line",
      &Options::braceOwnLine,
      &PassBraceOwnLine },
    { "expand-initializer",
      "standard: designated initializers with many fields or nested lists, and NxN matrices, one element per line",
      &Options::expandInitializer,
      &PassExpandInitializer },
    { "blank-between-blocks",
      "standard: a blank line after an if/for/while/switch block when another statement follows",
      &Options::blankBetweenBlocks,
      &PassBlankBetweenBlocks },
};
}  // namespace

std::size_t PassCount()
{
    return sizeof(PASSES) / sizeof(PASSES[0]);
}

const PassInfo& PassAt(std::size_t index)
{
    return PASSES[index];
}

// ---------------------------------------------------------------------------------------------------------------------
// Emit
// ---------------------------------------------------------------------------------------------------------------------
void Emit(const Source& source, const EditArray& edits, const Options& options, Workspace& work, std::string& out)
{
    auto& order = work.order;
    order.clear();
    for (u32 e = 0; e < edits.Count(); ++e)
    {
        bool inRange = options.ranges.empty();
        for (const LineRange& range : options.ranges)
        {
            inRange = inRange || (edits.line[e] >= range.first && edits.line[e] <= range.last);
        }
        if (inRange)
        {
            order.push_back(e);
        }
    }
    std::stable_sort
    (
        order.begin(),
        order.end(),
        [&](u32 a, u32 b)
        {
            return edits.offset[a] < edits.offset[b];
        }
    );

    out.clear();
    out.reserve(source.text.size() + order.size() * 16);
    u32 cursor = 0;
    for (const u32 e : order)
    {
        if (edits.offset[e] < cursor)
        {
            continue;  // overlaps an earlier edit: skip, the next run picks it up
        }
        out.append(source.text.data() + cursor, edits.offset[e] - cursor);
        out.append(edits.textPool, edits.textBegin[e], edits.textLength[e]);
        cursor = edits.offset[e] + edits.remove[e];
    }
    out.append(source.text.data() + cursor, source.text.size() - cursor);
}

// Lines past the end of a range that a pass may still need to see (a comment between the last element and '}').
namespace
{
constexpr u32 RANGE_SLACK_LINES = 16;
}  // namespace

// Narrows the passes to the tokens on the requested lines; the token arrays are sorted by line, so two binary searches.
TokenScope ScopeForRanges(const TokenArray& tokens, const Options& options)
{
    TokenScope scope;
    if (options.ranges.empty())
    {
        return scope;
    }
    u32 firstLine = NONE;
    u32 lastLine = 0;
    for (const LineRange& range : options.ranges)
    {
        firstLine = std::min(firstLine, range.first);
        lastLine = std::max(lastLine, range.last == NONE ? NONE : range.last + RANGE_SLACK_LINES);
    }
    const u32* lines = tokens.line.begin();
    scope.first = static_cast<u32>(std::lower_bound(lines, lines + tokens.Count(), firstLine) - lines);
    scope.last = static_cast<u32>(std::upper_bound(lines, lines + tokens.Count(), lastLine) - lines);
    return scope;
}

bool Format(std::string_view text, const Options& options, Workspace& work, std::string& out)
{
    Source source{ text, "\n" };
    const std::size_t firstBreak = text.find('\n');
    if (firstBreak != std::string_view::npos && firstBreak > 0 && text[firstBreak - 1] == '\r')
    {
        source.eol = "\r\n";
    }
    Lex(text, work.tokens);
    work.edits.Clear();
    const TokenScope scope = ScopeForRanges(work.tokens, options);
    // A range run asks the local query; only whole-file runs need the annotation arrays.
    const bool local = !options.ranges.empty() && !options.forceFullAnnotate;
    if (!local)
    {
        Annotate(source, work.tokens, work.annotation, work);
    }
    const Query query =
        local ? MakeLocalQuery(source, work.tokens, work.local) : MakeFullQuery(source, work.tokens, work.annotation);
    for (std::size_t i = 0; i < PassCount(); ++i)
    {
        const PassInfo& pass = PassAt(i);
        if (options.*(pass.enabled))
        {
            pass.run(source, work.tokens, query, scope, work.edits, options);
        }
    }
    if (work.edits.Count() == 0)
    {
        return false;
    }
    Emit(source, work.edits, options, work, out);
    return out != text;
}
}  // namespace codeformat
