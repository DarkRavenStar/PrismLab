// tools/metagen/src/Lexer.cpp
// Tokenizer for headers and .meta tables. Skips comments with memchr / memmem-style searches so long comment blocks
// cost little; everything else is a byte loop (headers are small: a 20 KB header tokenizes in tens of microseconds).
#include "Lexer.h"

#include <cstring>

#include "CppScan.h"

namespace metagen
{
namespace
{
using toolscommon::IsDigit;
using toolscommon::IsIdentifierCharacter;
using toolscommon::IsIdentifierStart;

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
            const toolscommon::ScanResult comment = toolscommon::ScanBlockComment(cursor.m_Position + 2, cursor.m_End);
            if (!comment.m_IsTerminated)
            {
                fail("unterminated /* comment");
                break;
            }
            cursor.SkipTo(comment.m_End);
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
                // Only the five raw-string prefixes of C++ open a raw string; any other identifier that ends in R
                // (BAR"x") is an identifier followed by an ordinary string.
                bool isRawPrefix = false;
                const bool isPrefix = toolscommon::IsStringPrefix(begin, static_cast<size_t>(p - begin), isRawPrefix);
                if (isPrefix && isRawPrefix && *p == '"')
                {
                    const toolscommon::ScanResult rawString = toolscommon::ScanRawString(p, cursor.m_End);
                    if (!rawString.m_IsTerminated)
                    {
                        fail(rawString.m_IsMalformed ? "malformed raw string literal" : "unterminated raw string literal");
                        break;
                    }
                    pushToken(TokenType::STRING, begin, rawString.m_End);
                    cursor.SkipTo(rawString.m_End);
                    continue;
                }
                if (isPrefix && !isRawPrefix)
                {
                    const toolscommon::ScanResult literal = toolscommon::ScanQuoted(p, cursor.m_End);
                    if (!literal.m_IsTerminated)
                    {
                        fail("unterminated literal");
                        break;
                    }
                    pushToken(TokenType::STRING, begin, literal.m_End);
                    cursor.m_Position = literal.m_End;
                    continue;
                }
            }
            pushToken(TokenType::IDENTIFIER, begin, p);
            cursor.m_Position = p;
            continue;
        }
        if (IsDigit(c) || (c == '.' && cursor.m_Position + 1 < cursor.m_End && IsDigit(cursor.m_Position[1])))
        {
            const char* p = toolscommon::ScanNumber(begin, cursor.m_End);
            pushToken(TokenType::NUMBER, begin, p);
            cursor.m_Position = p;
            continue;
        }
        if (c == '"' || c == '\'')
        {
            const toolscommon::ScanResult literal = toolscommon::ScanQuoted(begin, cursor.m_End);
            if (!literal.m_IsTerminated)
            {
                fail("unterminated literal");
                break;
            }
            pushToken(TokenType::STRING, begin, literal.m_End);
            cursor.m_Position = literal.m_End;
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
