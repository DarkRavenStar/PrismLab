// tools/metagen/src/Lexer.cpp
// Tokenizer for headers and .meta tables. Skips comments with memchr / memmem-style searches so long comment blocks
// cost little; everything else is a byte loop (headers are small: a 20 KB header tokenizes in tens of microseconds).
#include "Lexer.h"

#include <cstring>
#include <string>

namespace metagen
{
namespace
{
bool IsIdentifierStart(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || static_cast<unsigned char>(c) >= 0x80;
}

bool IsIdentifierCharacter(char c)
{
    return IsIdentifierStart(c) || (c >= '0' && c <= '9');
}

bool IsDigit(char c)
{
    return c >= '0' && c <= '9';
}

struct Cursor
{
    const char* m_Begin;
    const char* m_Position;
    const char* m_End;
    const char* m_LineStart;
    uint32_t m_Line = 1;

    // Advances to `to`, counting newlines on the way (memchr per line, not per byte).
    void SkipTo(const char* to)
    {
        while (true)
        {
            const void* newline = std::memchr(m_Position, '\n', static_cast<size_t>(to - m_Position));
            if (!newline)
            {
                break;
            }
            m_Position = static_cast<const char*>(newline) + 1;
            m_LineStart = m_Position;
            ++m_Line;
        }
        m_Position = to;
    }
};

// Finds "*/" from `from`; nullptr when missing.
const char* FindBlockCommentEnd(const char* from, const char* end)
{
    while (from < end)
    {
        const void* star = std::memchr(from, '*', static_cast<size_t>(end - from));
        if (!star)
        {
            return nullptr;
        }
        const char* s = static_cast<const char*>(star);
        if (s + 1 < end && s[1] == '/')
        {
            return s + 2;
        }
        from = s + 1;
    }
    return nullptr;
}

// End of a quoted literal starting at `p` (the quote); nullptr when it runs past the line or the text.
const char* FindQuoteEnd(const char* p, const char* end)
{
    const char quote = *p++;
    while (p < end)
    {
        if (*p == '\\')
        {
            p += 2;
            continue;
        }
        if (*p == quote)
        {
            return p + 1;
        }
        if (*p == '\n')
        {
            return nullptr;
        }
        ++p;
    }
    return nullptr;
}
} // namespace

bool HasCommentTags(std::string_view text)
{
    const char* begin = text.data();
    const char* end = begin + text.size();
    const char* from = begin;
    while (from < end)
    {
        const void* found = std::memchr(from, '[', static_cast<size_t>(end - from));
        if (!found)
        {
            return false;
        }
        const char* bracket = static_cast<const char*>(found);
        if (bracket - begin >= 2 && bracket[-1] == '/' && bracket[-2] == '/' && bracket + 1 < end && bracket[1] == '[')
        {
            return true;
        }
        from = bracket + 1;
    }
    return false;
}

LexResult Tokenize(std::string_view text, bool hashIsPunctuation, bool commentTags)
{
    LexResult result;
    result.m_Tokens.reserve(text.size() / 6 + 8);
    Cursor cursor{ text.data(), text.data(), text.data() + text.size(), text.data() };
    bool hasTokenOnLine = false;

    auto pushToken = [&](TokenType kind, const char* begin, const char* end)
    {
        Token token;
        token.m_Type = kind;
        token.m_Text = std::string_view(begin, static_cast<size_t>(end - begin));
        token.m_Line = cursor.m_Line;
        token.m_Column = static_cast<uint32_t>(begin - cursor.m_LineStart) + 1;
        result.m_Tokens.push_back(token);
        hasTokenOnLine = true;
    };
    auto fail = [&](const char* message)
    {
        result.m_ErrorMessage = message;
        result.m_ErrorLine = cursor.m_Line;
    };

    while (cursor.m_Position < cursor.m_End && !result.m_ErrorMessage)
    {
        const char c = *cursor.m_Position;
        if (c == '\n')
        {
            ++cursor.m_Position;
            cursor.m_LineStart = cursor.m_Position;
            ++cursor.m_Line;
            hasTokenOnLine = false;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v')
        {
            ++cursor.m_Position;
            continue;
        }
        if (c == '/' && cursor.m_Position + 1 < cursor.m_End && cursor.m_Position[1] == '/')
        {
            const void* nl =
                std::memchr(cursor.m_Position, '\n', static_cast<size_t>(cursor.m_End - cursor.m_Position));
            const char* lineEnd = nl ? static_cast<const char*>(nl) : cursor.m_End;
            const bool isCommentTagStart = commentTags && !hasTokenOnLine && lineEnd - cursor.m_Position >= 4 &&
                                           cursor.m_Position[2] == '[' && cursor.m_Position[3] == '[';
            if (isCommentTagStart)
            {
                const char* last = lineEnd;
                while (last > cursor.m_Position && (last[-1] == '\r' || last[-1] == ' ' || last[-1] == '\t'))
                {
                    --last;
                }
                if (last - cursor.m_Position < 6 || last[-1] != ']' || last[-2] != ']')
                {
                    fail("comment tag without a closing ]] on its line");
                    break;
                }
                pushToken(TokenType::COMMENT_TAG, cursor.m_Position + 4, last - 2);
                hasTokenOnLine = false; // the tag is a comment: a declaration may still start this line's successors
            }
            cursor.m_Position = lineEnd;
            continue;
        }
        if (c == '/' && cursor.m_Position + 1 < cursor.m_End && cursor.m_Position[1] == '*')
        {
            const char* close = FindBlockCommentEnd(cursor.m_Position + 2, cursor.m_End);
            if (!close)
            {
                fail("unterminated /* comment");
                break;
            }
            cursor.SkipTo(close);
            continue;
        }
        if (c == '#' && !hashIsPunctuation && !hasTokenOnLine)
        {
            // Preprocessor directive: to the end of the line, following backslash continuations.
            const char* begin = cursor.m_Position;
            const char* p = begin;
            while (true)
            {
                const void* nl = std::memchr(p, '\n', static_cast<size_t>(cursor.m_End - p));
                const char* lineEnd = nl ? static_cast<const char*>(nl) : cursor.m_End;
                const char* last = lineEnd;
                while (last > p && (last[-1] == '\r' || last[-1] == ' ' || last[-1] == '\t'))
                {
                    --last;
                }
                if (nl && last > p && last[-1] == '\\')
                {
                    p = lineEnd + 1;
                    continue;
                }
                pushToken(TokenType::PREPROCESSOR, begin, last);
                cursor.SkipTo(lineEnd);
                break;
            }
            continue;
        }
        const char* begin = cursor.m_Position;
        if (IsIdentifierStart(c))
        {
            const char* p = begin + 1;
            while (p < cursor.m_End && IsIdentifierCharacter(*p))
            {
                ++p;
            }
            // Literal prefixes: R"..." raw strings, u8"..", L'x' and friends.
            if (p < cursor.m_End && (*p == '"' || *p == '\''))
            {
                std::string_view prefix(begin, static_cast<size_t>(p - begin));
                // Only the five raw-string prefixes of C++ open a raw string; any other identifier that ends in R
                // (BAR"x") is an identifier followed by an ordinary string.
                const bool isRawPrefix = prefix == "R" || prefix == "u8R" || prefix == "uR" || prefix == "UR" || prefix == "LR";
                const bool raw = isRawPrefix && *p == '"';
                if (raw)
                {
                    const char* openParen =
                        static_cast<const char*>(std::memchr(p, '(', static_cast<size_t>(cursor.m_End - p)));
                    if (!openParen || openParen - p > 17)
                    {
                        fail("malformed raw string literal");
                        break;
                    }
                    std::string close = ")";
                    close.append(p + 1, openParen);
                    close.push_back('"');
                    std::string_view rest(openParen, static_cast<size_t>(cursor.m_End - openParen));
                    const size_t at = rest.find(close);
                    if (at == std::string_view::npos)
                    {
                        fail("unterminated raw string literal");
                        break;
                    }
                    const char* end = openParen + at + close.size();
                    pushToken(TokenType::STRING, begin, end);
                    cursor.SkipTo(end);
                    continue;
                }
                if (prefix == "u8" || prefix == "u" || prefix == "U" || prefix == "L")
                {
                    const char* end = FindQuoteEnd(p, cursor.m_End);
                    if (!end)
                    {
                        fail("unterminated literal");
                        break;
                    }
                    pushToken(TokenType::STRING, begin, end);
                    cursor.m_Position = end;
                    continue;
                }
            }
            pushToken(TokenType::IDENTIFIER, begin, p);
            cursor.m_Position = p;
            continue;
        }
        if (IsDigit(c) || (c == '.' && cursor.m_Position + 1 < cursor.m_End && IsDigit(cursor.m_Position[1])))
        {
            const char* p = begin + 1;
            while (p < cursor.m_End)
            {
                const char d = *p;
                if (IsIdentifierCharacter(d) || d == '.' || d == '\'')
                {
                    ++p;
                }
                else if ((d == '+' || d == '-') && (p[-1] == 'e' || p[-1] == 'E' || p[-1] == 'p' || p[-1] == 'P'))
                {
                    ++p;
                }
                else
                {
                    break;
                }
            }
            pushToken(TokenType::NUMBER, begin, p);
            cursor.m_Position = p;
            continue;
        }
        if (c == '"' || c == '\'')
        {
            const char* end = FindQuoteEnd(begin, cursor.m_End);
            if (!end)
            {
                fail("unterminated literal");
                break;
            }
            pushToken(TokenType::STRING, begin, end);
            cursor.m_Position = end;
            continue;
        }
        if (c == ':' && cursor.m_Position + 1 < cursor.m_End && cursor.m_Position[1] == ':')
        {
            pushToken(TokenType::PUNCTUATION, begin, begin + 2);
            cursor.m_Position += 2;
            continue;
        }
        pushToken(TokenType::PUNCTUATION, begin, begin + 1);
        ++cursor.m_Position;
    }

    Token end;
    end.m_Type = TokenType::END_OF_TEXT;
    end.m_Line = cursor.m_Line;
    end.m_Text = std::string_view(cursor.m_End, 0);
    result.m_Tokens.push_back(end);
    return result;
}
} // namespace metagen
