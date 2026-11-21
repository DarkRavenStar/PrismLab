// tools/metagen/src/ParseTable.cpp
// Parses .meta table files: data that is not a C++ type (node catalogues, enums with metadata, shader snippets).
//
//   @node Mix { category: Color, inputs: [factor: float = 0.5, a: color, b: color], outputs: [result: color],
//               hlsl: "lerp(a, b, factor)", cpu: mix_color }
//
// Grammar: record := '@' kind Name '{' entries '}' ; entries := (key ':' value ','?)* ;
//          value := word | "string" | '[' items ']' | '{' entries '}' ; item := name ':' word ('=' word)? | value.
// A word is any run of identifier, number and . - + tokens ("0.5", "-1", "a.b"). Comments: // and /* */.
#include "Lexer.h"
#include "Metagen.h"
#include "ProfileZone.h"

namespace metagen
{
namespace
{
struct TableParser
{
    const std::vector<Token>& m_Tokens;
    FileModel& m_Model;
    size_t m_Position = 0;
    bool m_Failed = false;

    const Token& Peek(size_t ahead = 0) const
    {
        const size_t at = m_Position + ahead;
        return at < m_Tokens.size() ? m_Tokens[at] : m_Tokens.back();
    }

    void Error(const Token& at, std::string message)
    {
        if (m_Failed)
        {
            return; // one error per record: the rest would be noise
        }
        m_Failed = true;
        Diagnostic d;
        d.m_Line = at.m_Line;
        d.m_Column = at.m_Column;
        d.m_Message = std::move(message);
        m_Model.m_Diagnostics.push_back(std::move(d));
    }

    static bool IsWordPart(const Token& token)
    {
        return token.m_Type == TokenType::IDENTIFIER || token.m_Type == TokenType::NUMBER || token.Is('.') ||
               token.Is('-') || token.Is('+') || token.Is("::");
    }

    bool ParseWord(std::string& out)
    {
        if (!IsWordPart(Peek()))
        {
            Error(Peek(), "expected a value, found '" + std::string(Peek().m_Text) + "'");
            return false;
        }
        while (IsWordPart(Peek()))
        {
            out.append(Peek().m_Text);
            ++m_Position;
        }
        return true;
    }

    bool ParseFloatList(TableValue& value, int depth)
    {
        if (depth > 32)
        {
            Error(Peek(), "values nested deeper than 32 levels");
            return false;
        }
        const Token& token = Peek();
        if (token.m_Type == TokenType::STRING)
        {
            if (token.m_Text.size() < 2 || token.m_Text.front() != '"')
            {
                Error(token, "only plain \"...\" strings are allowed in .meta files");
                return false;
            }
            value.m_Type = MetaValueType::STRING;
            value.m_Text = std::string(token.m_Text.substr(1, token.m_Text.size() - 2));
            ++m_Position;
            return true;
        }
        if (token.Is('['))
        {
            value.m_Type = MetaValueType::LIST;
            ++m_Position;
            return ParseItems(value.m_Items, ']', depth + 1);
        }
        if (token.Is('{'))
        {
            value.m_Type = MetaValueType::OBJECT;
            ++m_Position;
            return ParseEntries(value.m_Items, depth + 1);
        }
        value.m_Type = MetaValueType::WORD;
        return ParseWord(value.m_Text);
    }

    // key: value pairs up to '}'.
    bool ParseEntries(std::vector<TableValue>& out, int depth)
    {
        while (!Peek().Is('}'))
        {
            if (Peek().m_Type == TokenType::END_OF_TEXT)
            {
                Error(Peek(), "missing '}'");
                return false;
            }
            if (Peek().m_Type != TokenType::IDENTIFIER || !Peek(1).Is(':'))
            {
                Error(Peek(), "expected `key: value`, found '" + std::string(Peek().m_Text) + "'");
                return false;
            }
            TableValue value;
            value.m_Key = std::string(Peek().m_Text);
            m_Position += 2;
            if (!ParseFloatList(value, depth))
            {
                return false;
            }
            out.push_back(std::move(value));
            if (Peek().Is(','))
            {
                ++m_Position;
            }
        }
        ++m_Position;
        return true;
    }

    // List items up to `closer`: `name: type = default` or plain values.
    bool ParseItems(std::vector<TableValue>& out, char closer, int depth)
    {
        while (!Peek().Is(closer))
        {
            if (Peek().m_Type == TokenType::END_OF_TEXT)
            {
                Error(Peek(), std::string("missing '") + closer + "'");
                return false;
            }
            TableValue value;
            if (Peek().m_Type == TokenType::IDENTIFIER && Peek(1).Is(':'))
            {
                value.m_Key = std::string(Peek().m_Text);
                m_Position += 2;
                if (!ParseFloatList(value, depth))
                {
                    return false;
                }
                if (Peek().Is('='))
                {
                    ++m_Position;
                    if (Peek().m_Type == TokenType::STRING)
                    {
                        value.m_Default = std::string(Peek().m_Text);
                        ++m_Position;
                    }
                    else if (!ParseWord(value.m_Default))
                    {
                        return false;
                    }
                }
            }
            else if (!ParseFloatList(value, depth))
            {
                return false;
            }
            out.push_back(std::move(value));
            if (Peek().Is(','))
            {
                ++m_Position;
            }
            else if (!Peek().Is(closer))
            {
                Error
                (
                    Peek(),
                    std::string("expected ',' or '") + closer + "', found '" + std::string(Peek().m_Text) + "'"
                );
                return false;
            }
        }
        ++m_Position;
        return true;
    }

    void Run()
    {
        while (Peek().m_Type != TokenType::END_OF_TEXT)
        {
            m_Failed = false;
            const Token& at = Peek();
            if (!at.Is('@'))
            {
                Error(at, "expected '@kind Name { ... }', found '" + std::string(at.m_Text) + "'");
                SkipToNextRecord();
                continue;
            }
            RecordDeclaration record;
            record.m_Line = at.m_Line;
            ++m_Position;
            if (Peek().m_Type != TokenType::IDENTIFIER || Peek(1).m_Type != TokenType::IDENTIFIER || !Peek(2).Is('{'))
            {
                Error(Peek(), "expected '@kind Name {' after '@'");
                SkipToNextRecord();
                continue;
            }
            record.m_Type = std::string(Peek().m_Text);
            record.m_Name = std::string(Peek(1).m_Text);
            m_Position += 3;
            if (ParseEntries(record.m_Entries, 0))
            {
                m_Model.m_Records.push_back(std::move(record));
            }
            else
            {
                SkipToNextRecord();
            }
        }
    }

    void SkipToNextRecord()
    {
        ++m_Position;
        while (Peek().m_Type != TokenType::END_OF_TEXT && !Peek().Is('@'))
        {
            ++m_Position;
        }
    }
};
} // namespace

FileModel ParseTable(std::string_view text)
{
    FileModel model;
    METAGEN_ZONE("parse");
    LexResult lex;
    {
        METAGEN_ZONE("lex");
        lex = Tokenize(text, true);
    }
    if (lex.m_ErrorMessage)
    {
        Diagnostic d;
        d.m_Line = lex.m_ErrorLine;
        d.m_Message = lex.m_ErrorMessage;
        model.m_Diagnostics.push_back(d);
        return model;
    }
    TableParser parser{ lex.m_Tokens, model };
    parser.Run();
    ValidateRecordSchemas(model);
    return model;
}
} // namespace metagen
