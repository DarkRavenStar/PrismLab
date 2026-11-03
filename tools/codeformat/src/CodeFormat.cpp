// CodeFormat.cpp - lexer, annotate pass, emit pass and the pass table. The passes themselves are in Passes.cpp.
#include "CodeFormat.h"

#include <algorithm>
#include <cstring>

namespace codeformat
{
void StructureTable::Clear()
{
    m_PartnerTokens.clear();
    m_BraceKinds.clear();
}

void EditTable::Add(u32 at, u32 removeBytes, u32 atLine, std::string_view text)
{
    offset.push_back(at);
    m_RemoveLengths.push_back(removeBytes);
    line.push_back(atLine);
    m_TextOffsets.push_back(static_cast<u32>(m_TextPool.size()));
    m_TextLengths.push_back(static_cast<u32>(text.size()));
    m_TextPool.append(text);
}

void EditTable::Clear()
{
    offset.clear();
    m_RemoveLengths.clear();
    line.clear();
    m_TextOffsets.clear();
    m_TextLengths.clear();
    m_TextPool.clear();
}

// ---------------------------------------------------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
constexpr u32 AVERAGE_BYTES_PER_TOKEN = 3;
constexpr std::ptrdiff_t RAW_DELIMITER_MAX = 16;

constexpr u8 CLASS_IDENTIFIER_START = 1;
constexpr u8 CLASS_DIGIT = 2;

struct CharacterClassTable
{
    u8 m_Values[256] = {};
    constexpr CharacterClassTable()
    {
        for (int c = 0; c < 256; ++c)
        {
            const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
            m_Values[c] = letter ? CLASS_IDENTIFIER_START : ((c >= '0' && c <= '9') ? CLASS_DIGIT : 0);
        }
    }
};
constexpr CharacterClassTable CHARACTER_CLASSES;

bool IsIdentifierStart(unsigned char c)
{
    return (CHARACTER_CLASSES.m_Values[c] & CLASS_IDENTIFIER_START) != 0;
}

bool IsDigit(unsigned char c)
{
    return (CHARACTER_CLASSES.m_Values[c] & CLASS_DIGIT) != 0;
}

bool IsIdentifierCharacter(unsigned char c)
{
    return CHARACTER_CLASSES.m_Values[c] != 0;
}

// Encoding prefixes that may precede a string or char literal; a trailing R makes it a raw string.
bool IsStringPrefix(const char* text, std::size_t length, bool& isRaw)
{
    isRaw = length > 0 && text[length - 1] == 'R';
    const std::size_t m = isRaw ? length - 1 : length;
    if (m == 0)
    {
        return isRaw;
    }
    if (m == 1)
    {
        return text[0] == 'u' || text[0] == 'U' || text[0] == 'L';
    }
    return m == 2 && text[0] == 'u' && text[1] == '8';
}

struct Lexer
{
    const char* m_Begin;
    const char* m_End;
    const char* m_Position;
    u32 line;
    TokenTable& m_Tokens;
    bool m_IsAtLineStart = true;

    void PushToken(TokenKind kind, const char* start, u32 startLine)
    {
        if (m_Tokens.m_Count == m_Tokens.m_Kinds.m_Capacity)
        {
            m_Tokens.Reserve(m_Tokens.m_Kinds.m_Capacity * 2);
        }
        const u32 i = m_Tokens.m_Count++;
        m_Tokens.m_Kinds[i] = kind;
        m_Tokens.m_Offsets[i] = static_cast<u32>(start - m_Begin);
        m_Tokens.m_Lengths[i] = static_cast<u32>(m_Position - start);
        m_Tokens.m_Lines[i] = startLine;
        m_Tokens.m_EndLines[i] = line;
    }

    // Skips a quoted literal starting at the opening quote; stops after the closing quote or before a newline.
    void SkipQuoted(char quote)
    {
        ++m_Position;
        while (m_Position < m_End && *m_Position != quote && *m_Position != '\n')
        {
            if (*m_Position == '\\' && m_Position + 1 < m_End && m_Position[1] != '\n' && m_Position[1] != '\r')
            {
                ++m_Position;
            }
            ++m_Position;
        }
        if (m_Position < m_End && *m_Position == quote)
        {
            ++m_Position;
        }
    }

    // p is at the opening quote of R"delim( ... )delim".
    void SkipRawString()
    {
        const char* open = ++m_Position;
        while (m_Position < m_End && *m_Position != '(' && *m_Position != '\n' && m_Position - open <= RAW_DELIMITER_MAX
        )
        {
            ++m_Position;
        }
        if (m_Position >= m_End || *m_Position != '(')
        {
            return;  // malformed: the token ends here
        }
        const std::size_t delimLength = static_cast<std::size_t>(m_Position - open);
        ++m_Position;
        while (m_Position < m_End)
        {
            if (*m_Position == ')' && static_cast<std::size_t>(m_End - m_Position) > delimLength + 1 &&
                std::memcmp(m_Position + 1, open, delimLength) == 0 && m_Position[1 + delimLength] == '"')
            {
                m_Position += delimLength + 2;
                return;
            }
            if (*m_Position == '\n')
            {
                ++line;
            }
            ++m_Position;
        }
    }

    void SkipBlockComment()
    {
        m_Position += 2;
        while (m_Position < m_End && !(*m_Position == '*' && m_Position + 1 < m_End && m_Position[1] == '/'))
        {
            if (*m_Position == '\n')
            {
                ++line;
            }
            ++m_Position;
        }
        m_Position = (m_End - m_Position >= 2) ? m_Position + 2 : m_End;
    }

    void SkipDirective()
    {
        while (m_Position < m_End && *m_Position != '\n')
        {
            if (*m_Position == '\\' && m_Position + 1 < m_End &&
                (m_Position[1] == '\n' || (m_Position[1] == '\r' && m_Position + 2 < m_End && m_Position[2] == '\n')))
            {
                m_Position += m_Position[1] == '\n' ? 2 : 3;
                ++line;
            }
            else if (*m_Position == '/' && m_Position + 1 < m_End && m_Position[1] == '/')
            {
                while (m_Position < m_End && *m_Position != '\n')
                {
                    ++m_Position;
                }
            }
            else if (*m_Position == '/' && m_Position + 1 < m_End && m_Position[1] == '*')
            {
                SkipBlockComment();
            }
            else if (*m_Position == '"')
            {
                SkipQuoted('"');
            }
            else
            {
                ++m_Position;
            }
        }
    }

    void SkipNumber()
    {
        while (m_Position < m_End)
        {
            const unsigned char c = static_cast<unsigned char>(*m_Position);
            if (IsIdentifierCharacter(c) || c == '.')
            {
                // exponent signs: 1e+3, 0x1p-2
                if ((c == 'e' || c == 'E' || c == 'p' || c == 'P') && m_Position + 1 < m_End &&
                    (m_Position[1] == '+' || m_Position[1] == '-'))
                {
                    ++m_Position;
                }
                ++m_Position;
            }
            else if (c == '\'' && m_Position + 1 < m_End &&
                     IsIdentifierCharacter(static_cast<unsigned char>(m_Position[1])))
            {
                m_Position += 2;
            }
            else
            {
                break;
            }
        }
    }

    TokenKind LexWord(const char* start)
    {
        while (m_Position < m_End && IsIdentifierCharacter(static_cast<unsigned char>(*m_Position)))
        {
            ++m_Position;
        }
        bool raw = false;
        const std::size_t n = static_cast<std::size_t>(m_Position - start);
        if (m_Position < m_End && *m_Position == '"' && IsStringPrefix(start, n, raw))
        {
            if (raw)
            {
                SkipRawString();
            }
            else
            {
                SkipQuoted('"');
            }
            return TokenKind::STRING;
        }
        if (m_Position < m_End && *m_Position == '\'' && IsStringPrefix(start, n, raw) && !raw)
        {
            SkipQuoted('\'');
            return TokenKind::CHARACTER;
        }
        return TokenKind::IDENTIFIER;
    }

    // Lexes the next token and returns true, or returns false at the end of the text.
    bool LexNextToken()
    {
        while (m_Position < m_End)
        {
            const unsigned char c = static_cast<unsigned char>(*m_Position);
            if (c == '\n')
            {
                ++line;
                ++m_Position;
                m_IsAtLineStart = true;
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v')
            {
                ++m_Position;
                continue;
            }
            const char* start = m_Position;
            const u32 startLine = line;
            TokenKind kind = TokenKind::PUNCTUATION;
            if (c == '#' && m_IsAtLineStart)
            {
                SkipDirective();
                kind = TokenKind::PREPROCESSOR;
            }
            else if (c == '/' && m_Position + 1 < m_End && m_Position[1] == '/')
            {
                while (m_Position < m_End && *m_Position != '\n')
                {
                    ++m_Position;
                }
                kind = TokenKind::LINE_COMMENT;
            }
            else if (c == '/' && m_Position + 1 < m_End && m_Position[1] == '*')
            {
                SkipBlockComment();
                kind = TokenKind::BLOCK_COMMENT;
            }
            else if (IsIdentifierStart(c))
            {
                kind = LexWord(start);
            }
            else if (c == '"')
            {
                SkipQuoted('"');
                kind = TokenKind::STRING;
            }
            else if (c == '\'')
            {
                SkipQuoted('\'');
                kind = TokenKind::CHARACTER;
            }
            else if (IsDigit(c) ||
                     (c == '.' && m_Position + 1 < m_End && IsDigit(static_cast<unsigned char>(m_Position[1]))))
            {
                SkipNumber();
                kind = TokenKind::NUMBER;
            }
            else
            {
                ++m_Position;
            }
            PushToken(kind, start, startLine);
            m_IsAtLineStart = false;
            return true;
        }
        return false;
    }

    void LexAll()
    {
        while (LexNextToken())
        {
        }
    }
};
}  // namespace

bool TokenizeFrom(
    std::string_view text,
    u32 startOffset,
    u32 startLine,
    bool atLineStart,
    TokenTable& out,
    bool (*stop)(void* context, const TokenTable& tokens, u32 index),
    void* context
)
{
    const char* begin = text.data();
    Lexer lexer{ begin, begin + text.size(), begin + startOffset, startLine, out, atLineStart };
    while (lexer.LexNextToken())
    {
        if (stop != nullptr && stop(context, out, out.m_Count - 1))
        {
            return true;
        }
    }
    return false;
}

void Tokenize(std::string_view text, TokenTable& out)
{
    out.Clear();
    out.Reserve(text.size() / AVERAGE_BYTES_PER_TOKEN + 16);
    Lexer lexer{ text.data(), text.data() + text.size(), text.data(), 1, out };
    lexer.LexAll();
}

// ---------------------------------------------------------------------------------------------------------------------
// Annotate: bracket matching and brace classification in one forward walk.
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
// Statement state packed into a frame word: kind(8) | flags(8) | parenDepth(16).
constexpr u32 BRACE_KIND_MASK = 0xFF;
constexpr u32 FLAG_TYPE_KEYWORD = 1u << 8;  // struct/class/union/enum/namespace/extern seen in this statement
constexpr u32 FLAG_ENUM_KEYWORD = 1u << 9;
constexpr u32 FLAG_PAREN_CLOSED = 1u << 10;  // a ( ... ) at depth 0 closed in this statement (function-like)
constexpr u32 DEPTH_SHIFT = 16;
constexpr u32 PAREN_DEPTH_UNIT = 1u << DEPTH_SHIFT;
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

char PunctuationAt(const SourceText& source, const TokenTable& tokens, u32 i)
{
    return tokens.m_Kinds[i] == TokenKind::PUNCTUATION ? source.m_Text[tokens.m_Offsets[i]] : '\0';
}

bool IsCommentKind(TokenKind kind)
{
    return kind == TokenKind::LINE_COMMENT || kind == TokenKind::BLOCK_COMMENT;
}

u8 ClassifyBrace(
    const SourceText& source,
    const TokenTable& tokens,
    u32 previousToken,
    u32 tokenBeforePrevious,
    u32 statementState,
    u32 parentBraceKind
)
{
    char previousPunctuation = '\0';
    bool isIdentifierLike = false;
    std::string_view previousWord;
    if (previousToken != INVALID_INDEX)
    {
        previousPunctuation = PunctuationAt(source, tokens, previousToken);
        if (tokens.m_Kinds[previousToken] == TokenKind::IDENTIFIER)
        {
            isIdentifierLike = true;
            previousWord = source.m_Text.substr(tokens.m_Offsets[previousToken], tokens.m_Lengths[previousToken]);
        }
        else if (previousPunctuation == '>')
        {
            isIdentifierLike = true;
        }
    }
    if (previousPunctuation == '=' || previousPunctuation == '(' || previousPunctuation == ',')
    {
        return StructureTable::BRACE_LIST;
    }
    if (previousPunctuation == '{')
    {
        return parentBraceKind == StructureTable::BRACE_LIST ? StructureTable::BRACE_LIST : StructureTable::BRACE_BLOCK;
    }
    if (!isIdentifierLike)
    {
        return StructureTable::BRACE_BLOCK;
    }
    if (previousWord == "return")
    {
        return StructureTable::BRACE_LIST;
    }
    if (IsBlockLeadKeyword(previousWord))
    {
        return StructureTable::BRACE_BLOCK;
    }
    if (statementState & FLAG_ENUM_KEYWORD)
    {
        return StructureTable::BRACE_ENUM;
    }
    if (!(statementState & FLAG_TYPE_KEYWORD) && (statementState & FLAG_PAREN_CLOSED) && previousWord.size() > 0 &&
        tokenBeforePrevious != INVALID_INDEX)
    {
        // `Foo() : m_A{ ... }, m_B{ ... }`: a member initializer, not the function body.
        const char before = PunctuationAt(source, tokens, tokenBeforePrevious);
        if (before == ':' || before == ',')
        {
            return StructureTable::BRACE_LIST;
        }
    }
    if (statementState & (FLAG_TYPE_KEYWORD | FLAG_PAREN_CLOSED))
    {
        return StructureTable::BRACE_BLOCK;
    }
    return StructureTable::BRACE_LIST;
}
}  // namespace

void AnalyzeStructure(const SourceText& source, const TokenTable& tokens, StructureTable& out, Workspace& work)
{
    const u32 count = tokens.Count();
    out.m_PartnerTokens.assign(count, INVALID_INDEX);
    out.m_BraceKinds.assign(count, StructureTable::BRACE_NONE);
    work.m_BracketStack.clear();
    work.m_BraceFrames.clear();

    u32 state = 0;  // flags | depth << DEPTH_SHIFT
    u32 prev = INVALID_INDEX;  // previous token that is neither comment nor directive
    u32 beforePrev = INVALID_INDEX;
    for (u32 i = 0; i < count; ++i)
    {
        const TokenKind kind = tokens.m_Kinds[i];
        if (IsCommentKind(kind) || kind == TokenKind::PREPROCESSOR)
        {
            continue;
        }
        if (kind == TokenKind::IDENTIFIER)
        {
            const std::string_view word = source.m_Text.substr(tokens.m_Offsets[i], tokens.m_Lengths[i]);
            if (IsTypeKeyword(word))
            {
                state |= FLAG_TYPE_KEYWORD;
            }
            else if (word.size() == 4 && word == "enum")
            {
                state |= FLAG_TYPE_KEYWORD | FLAG_ENUM_KEYWORD;
            }
        }
        else if (kind == TokenKind::PUNCTUATION)
        {
            const char c = source.m_Text[tokens.m_Offsets[i]];
            const u32 depth = state >> DEPTH_SHIFT;
            switch (c)
            {
                case '(':
                case '[':
                    work.m_BracketStack.push_back(i);
                    if (c == '(' && depth < DEPTH_MAX)
                    {
                        state += PAREN_DEPTH_UNIT;
                    }
                    break;
                case ')':
                case ']':
                {
                    const char opener = c == ')' ? '(' : '[';
                    if (!work.m_BracketStack.empty() &&
                        PunctuationAt(source, tokens, work.m_BracketStack.back()) == opener)
                    {
                        out.m_PartnerTokens[i] = work.m_BracketStack.back();
                        out.m_PartnerTokens[work.m_BracketStack.back()] = i;
                        work.m_BracketStack.pop_back();
                    }
                    if (c == ')' && depth > 0)
                    {
                        state -= PAREN_DEPTH_UNIT;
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
                    const u32 parent = work.m_BraceFrames.empty() ? u32(StructureTable::BRACE_BLOCK)
                                                                  : (work.m_BraceFrames.back() & BRACE_KIND_MASK);
                    const u8 brace = ClassifyBrace(source, tokens, prev, beforePrev, state, parent);
                    out.m_BraceKinds[i] = brace;
                    work.m_BracketStack.push_back(i);
                    work.m_BraceFrames.push_back((state & ~BRACE_KIND_MASK) | brace);
                    state = 0;
                    break;
                }
                case '}':
                {
                    if (!work.m_BracketStack.empty() &&
                        PunctuationAt(source, tokens, work.m_BracketStack.back()) == '{')
                    {
                        const u32 open = work.m_BracketStack.back();
                        out.m_PartnerTokens[i] = open;
                        out.m_PartnerTokens[open] = i;
                        work.m_BracketStack.pop_back();
                        const u32 frame = work.m_BraceFrames.back();
                        work.m_BraceFrames.pop_back();
                        // A list is part of the statement around it; blocks and enum bodies end the statement.
                        state = (out.m_BraceKinds[open] == StructureTable::BRACE_LIST) ? (frame & ~BRACE_KIND_MASK) : 0;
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

#include "LocalStructureQuery.inl"

// ---------------------------------------------------------------------------------------------------------------------
// Pass table
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
const PassInfo RADIX_PASS_COUNT[] = {
    { "paren-own-line",
      "long call layout: move '(' of a BlockIndent call onto its own line",
      &FormatOptions::m_ParenOwnLine,
      &ParenOwnLinePass },
    { "trailing-comma",
      "add a trailing comma to multi-line braced lists and enums",
      &FormatOptions::m_TrailingComma,
      &TrailingCommaPass },
    { "brace-own-line",
      "standard: '{' of a multi-line initializer after '=' or 'return' goes on its own line",
      &FormatOptions::m_BraceOwnLine,
      &BraceOwnLinePass },
    { "expand-initializer",
      "standard: designated initializers with many fields or nested lists, and NxN matrices, one element per line",
      &FormatOptions::m_ExpandInitializer,
      &ExpandInitializerPass },
    { "blank-between-blocks",
      "standard: a blank line after an if/for/while/switch block when another statement follows",
      &FormatOptions::m_BlankBetweenBlocks,
      &BlankBetweenBlocksPass },
};
}  // namespace

std::size_t PassCount()
{
    return sizeof(RADIX_PASS_COUNT) / sizeof(RADIX_PASS_COUNT[0]);
}

const PassInfo& PassAt(std::size_t index)
{
    return RADIX_PASS_COUNT[index];
}

// ---------------------------------------------------------------------------------------------------------------------
// Emit
// ---------------------------------------------------------------------------------------------------------------------
void ApplyEdits(
    const SourceText& source,
    const EditTable& edits,
    const FormatOptions& options,
    Workspace& work,
    std::string& out
)
{
    auto& order = work.m_EditOrder;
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
    out.reserve(source.m_Text.size() + order.size() * 16);
    u32 cursor = 0;
    for (const u32 e : order)
    {
        if (edits.offset[e] < cursor)
        {
            continue;  // overlaps an earlier edit: skip, the next run picks it up
        }
        out.append(source.m_Text.data() + cursor, edits.offset[e] - cursor);
        out.append(edits.m_TextPool, edits.m_TextOffsets[e], edits.m_TextLengths[e]);
        cursor = edits.offset[e] + edits.m_RemoveLengths[e];
    }
    out.append(source.m_Text.data() + cursor, source.m_Text.size() - cursor);
}

// Lines past the end of a range that a pass may still need to see (a comment between the last element and '}').
namespace
{
constexpr u32 RANGE_SLACK_LINES = 16;
}  // namespace

// Narrows the passes to the tokens on the requested lines; the token arrays are sorted by line, so two binary searches.
TokenRange TokenRangeForLines(const TokenTable& tokens, const FormatOptions& options)
{
    TokenRange scope;
    if (options.ranges.empty())
    {
        return scope;
    }
    u32 firstLine = INVALID_INDEX;
    u32 lastLine = 0;
    for (const LineRange& range : options.ranges)
    {
        firstLine = std::min(firstLine, range.first);
        lastLine = std::max(lastLine, range.last == INVALID_INDEX ? INVALID_INDEX : range.last + RANGE_SLACK_LINES);
    }
    const u32* lines = tokens.m_Lines.begin();
    scope.first = static_cast<u32>(std::lower_bound(lines, lines + tokens.Count(), firstLine) - lines);
    scope.last = static_cast<u32>(std::upper_bound(lines, lines + tokens.Count(), lastLine) - lines);
    return scope;
}

bool Format(std::string_view text, const FormatOptions& options, Workspace& work, std::string& out)
{
    SourceText source{ text, "\n" };
    const std::size_t firstBreak = text.find('\n');
    if (firstBreak != std::string_view::npos && firstBreak > 0 && text[firstBreak - 1] == '\r')
    {
        source.m_LineEnding = "\r\n";
    }
    Tokenize(text, work.tokens);
    work.m_Edits.Clear();
    const TokenRange scope = TokenRangeForLines(work.tokens, options);
    // A range run asks the local query; only whole-file runs need the annotation arrays.
    const bool local = !options.ranges.empty() && !options.forceFullAnnotate;
    if (!local)
    {
        AnalyzeStructure(source, work.tokens, work.m_Structure, work);
    }
    const StructureQuery query = local ? MakeLocalQuery(source, work.tokens, work.m_LocalMemo)
                                       : MakeFullQuery(source, work.tokens, work.m_Structure);
    for (std::size_t i = 0; i < PassCount(); ++i)
    {
        const PassInfo& pass = PassAt(i);
        if (options.*(pass.m_EnabledFlag))
        {
            pass.run(source, work.tokens, query, scope, work.m_Edits, options);
        }
    }
    if (work.m_Edits.Count() == 0)
    {
        return false;
    }
    ApplyEdits(source, work.m_Edits, options, work, out);
    return out != text;
}
}  // namespace codeformat
