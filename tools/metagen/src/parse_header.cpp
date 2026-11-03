// tools/metagen/src/parse_header.cpp
// Parses META_STRUCT / META_ENUM / META_PROPERTY tags in C++ headers (reference engine style: the tag stands on its own line
// ABOVE the declaration). Only the tagged declarations are understood; everything else is walked over with brace
// tracking so namespaces are known. Anything the parser cannot represent exactly is an error with a line number,
// never a silent guess.
#include <cstring>
#include <string>
#include <vector>

#include "lexer.h"
#include "zone.h"
#include "metagen.h"

namespace metagen
{
namespace
{
constexpr std::string_view TAG_STRUCT = "META_STRUCT";
constexpr std::string_view TAG_ENUM = "META_ENUM";
constexpr std::string_view TAG_PROPERTY = "META_PROPERTY";
constexpr std::string_view TAG_PREFIX = "META_";

bool IsWordToken(const Token& token)
{
    return token.m_Kind == TokenKind::IDENTIFIER || token.m_Kind == TokenKind::NUMBER;
}

// Joins tokens into normalised source text: no spaces except between two words and after commas.
std::string JoinTokens(const Token* begin, const Token* end)
{
    std::string out;
    for (const Token* token = begin; token != end; ++token)
    {
        if (token != begin && IsWordToken(*token) && IsWordToken(token[-1]))
        {
            out.push_back(' ');
        }
        out.append(token->m_Text);
        if (token->Is(',') && token + 1 != end)
        {
            out.push_back(' ');
        }
    }
    return out;
}

struct Scope
{
    bool m_IsNamespace = false;
    bool m_Anonymous = false;
    std::string m_Name;
};

struct Parser
{
    const std::vector<Token>& m_Tokens;
    FileModel& m_Model;
    size_t m_Position = 0;
    std::vector<Scope> m_Scopes{};

    const Token& Peek(size_t ahead = 0) const
    {
        const size_t at = m_Position + ahead;
        return at < m_Tokens.size() ? m_Tokens[at] : m_Tokens.back();
    }

    void Error(const Token& at, std::string message)
    {
        Diagnostic d;
        d.m_Line = at.m_Line;
        d.m_Column = at.m_Column;
        d.m_Message = std::move(message);
        m_Model.m_Errors.push_back(std::move(d));
    }

    std::string CurrentNamespace() const
    {
        std::string namespaceName;
        for (const Scope& s : m_Scopes)
        {
            if (!s.m_Name.empty())
            {
                if (!namespaceName.empty())
                {
                    namespaceName += "::";
                }
                namespaceName += s.m_Name;
            }
        }
        return namespaceName;
    }

    bool AtNamespaceScope() const
    {
        for (const Scope& s : m_Scopes)
        {
            if (!s.m_IsNamespace)
            {
                return false;
            }
        }
        return true;
    }

    bool InAnonymousNamespace() const
    {
        for (const Scope& s : m_Scopes)
        {
            if (s.m_Anonymous)
            {
                return true;
            }
        }
        return false;
    }

    // Index of the token matching the opener at `open` ('(' '[' '{'), or END's index when unbalanced.
    size_t MatchClose(size_t open) const
    {
        const char opener = m_Tokens[open].m_Text[0];
        const char closer = opener == '(' ? ')' : opener == '[' ? ']' : '}';
        int depth = 0;
        for (size_t i = open; i < m_Tokens.size(); ++i)
        {
            const Token& token = m_Tokens[i];
            if (token.m_Kind == TokenKind::END)
            {
                return i;
            }
            if (token.Is(opener))
            {
                ++depth;
            }
            else if (token.Is(closer) && --depth == 0)
            {
                return i;
            }
        }
        return m_Tokens.size() - 1;
    }

    // Parses `( a, b.c, key = value )` at m_Position into attributes; m_Position ends after ')'.
    bool ParseTagArguments(const Token& tag, std::vector<Attribute>& out)
    {
        if (!Peek().Is('('))
        {
            Error(tag, std::string(tag.m_Text) + " needs an argument list, e.g. " + std::string(tag.m_Text) + "()");
            return false;
        }
        const size_t open = m_Position;
        const size_t close = MatchClose(open);
        if (m_Tokens[close].m_Kind == TokenKind::END)
        {
            Error(tag, "unbalanced parentheses in " + std::string(tag.m_Text) + "(...)");
            m_Position = close;
            return false;
        }
        size_t itemBegin = open + 1;
        int depth = 0;
        for (size_t i = open + 1; i <= close; ++i)
        {
            const Token& token = m_Tokens[i];
            if (token.Is('(') || token.Is('[') || token.Is('{'))
            {
                ++depth;
            }
            else if ((token.Is(')') || token.Is(']') || token.Is('}')) && i != close)
            {
                --depth;
            }
            if ((i == close || (depth == 0 && token.Is(','))) && i > itemBegin)
            {
                const Token* b = &m_Tokens[itemBegin];
                const Token* e = &m_Tokens[i];
                const Token* eq = nullptr;
                for (const Token* p = b; p != e; ++p)
                {
                    if (p->Is('='))
                    {
                        eq = p;
                        break;
                    }
                }
                Attribute attribute;
                if (eq)
                {
                    attribute.m_Key = JoinTokens(b, eq);
                    attribute.m_Value = JoinTokens(eq + 1, e);
                }
                else
                {
                    attribute.m_Key = JoinTokens(b, e);
                }
                if (attribute.m_Key.empty())
                {
                    Error(*b, "empty attribute name in " + std::string(tag.m_Text) + "(...)");
                }
                else
                {
                    out.push_back(std::move(attribute));
                }
                itemBegin = i + 1;
            }
            else if (i == close || (depth == 0 && token.Is(',')))
            {
                itemBegin = i + 1;
            }
        }
        m_Position = close + 1;
        return true;
    }

    // Skips leading [[...]] and alignas(...) at m_Position.
    void SkipDeclarationAttributes()
    {
        while (true)
        {
            if (Peek().Is('[') && Peek(1).Is('['))
            {
                m_Position = MatchClose(m_Position) + 1;
            }
            else if (Peek().Is("alignas") && Peek(1).Is('('))
            {
                m_Position = MatchClose(m_Position + 1) + 1;
            }
            else
            {
                return;
            }
        }
    }

    void ParseTaggedStruct(const Token& tag, TypeDeclaration& declaration);
    void ParseTaggedEnum(const Token& tag, TypeDeclaration& declaration);
    bool ParseMember(size_t begin, size_t end, std::vector<Attribute>& pending, TypeDeclaration& declaration);
    void Run();
};

void Parser::Run()
{
    while (Peek().m_Kind != TokenKind::END)
    {
        const Token& token = Peek();
        if (token.m_Kind == TokenKind::PREPROCESSOR)
        {
            ++m_Position;
            continue;
        }
        if (token.Is("namespace"))
        {
            // namespace a::b {   |   namespace {   |   namespace x = y;
            size_t i = m_Position + 1;
            std::string name;
            while (m_Tokens[i].m_Kind == TokenKind::IDENTIFIER || m_Tokens[i].Is("::"))
            {
                name.append(m_Tokens[i].m_Text);
                ++i;
            }
            if (m_Tokens[i].Is('{'))
            {
                Scope s;
                s.m_IsNamespace = true;
                s.m_Anonymous = name.empty();
                s.m_Name = name;
                m_Scopes.push_back(s);
                m_Position = i + 1;
                continue;
            }
            m_Position = i;
            continue;
        }
        if (token.Is('{'))
        {
            m_Scopes.push_back(Scope{});
            ++m_Position;
            continue;
        }
        if (token.Is('}'))
        {
            if (!m_Scopes.empty())
            {
                m_Scopes.pop_back();
            }
            ++m_Position;
            continue;
        }
        if (token.m_Kind == TokenKind::IDENTIFIER && token.m_Text.substr(0, TAG_PREFIX.size()) == TAG_PREFIX)
        {
            const Token& tag = token;
            ++m_Position;
            if (tag.m_Text == TAG_PROPERTY)
            {
                Error(tag, "META_PROPERTY outside a META_STRUCT body");
                std::vector<Attribute> ignored;
                ParseTagArguments(tag, ignored);
                continue;
            }
            if (tag.m_Text != TAG_STRUCT && tag.m_Text != TAG_ENUM)
            {
                // Our tag namespace: a typo like META_STRCT must not pass silently.
                Error
                (
                    tag,
                    "unknown tag " + std::string(tag.m_Text) + " (known: META_STRUCT, META_ENUM, META_PROPERTY)"
                );
                continue;
            }
            TypeDeclaration declaration;
            declaration.m_Kind = tag.m_Text == TAG_STRUCT ? DeclarationKind::STRUCT : DeclarationKind::ENUM;
            declaration.m_Line = tag.m_Line;
            if (!ParseTagArguments(tag, declaration.m_Attributes))
            {
                continue;
            }
            if (!AtNamespaceScope())
            {
                Error
                (
                    tag,
                    std::string(tag.m_Text) +
                        " inside a type or function body: tagged types must be declared at namespace scope"
                );
                continue;
            }
            if (InAnonymousNamespace())
            {
                Error
                (
                    tag,
                    "tagged types cannot live in an anonymous namespace (the generated .meta.cpp cannot name them)"
                );
                continue;
            }
            declaration.m_Namespace = CurrentNamespace();
            const size_t errorsBefore = m_Model.m_Errors.size();
            if (declaration.m_Kind == DeclarationKind::STRUCT)
            {
                ParseTaggedStruct(tag, declaration);
            }
            else
            {
                ParseTaggedEnum(tag, declaration);
            }
            if (m_Model.m_Errors.size() == errorsBefore)
            {
                m_Model.m_Types.push_back(std::move(declaration));
            }
            continue;
        }
        ++m_Position;
    }
}

void Parser::ParseTaggedStruct(const Token& tag, TypeDeclaration& declaration)
{
    const Token& next = Peek();
    if (next.m_Kind == TokenKind::END)
    {
        Error(tag, "META_STRUCT at the end of the file: no declaration follows");
        return;
    }
    if (next.m_Kind == TokenKind::PREPROCESSOR)
    {
        Error(next, "META_STRUCT must be followed by a struct or class definition, found a preprocessor line");
        return;
    }
    if (next.Is("template"))
    {
        Error
        (
            next,
            "templates cannot be reflected: tag a concrete struct (e.g. a `using` of the instantiation is not "
            "supported either)"
        );
        return;
    }
    if (!next.Is("struct") && !next.Is("class"))
    {
        Error
        (
            next,
            "META_STRUCT must be followed by a struct or class definition, found '" + std::string(next.m_Text) +
                "' (a macro that expands to a type cannot be reflected)"
        );
        return;
    }
    ++m_Position;
    SkipDeclarationAttributes();
    if (Peek().m_Kind != TokenKind::IDENTIFIER)
    {
        Error(Peek(), "expected the struct name after '" + std::string(next.m_Text) + "'");
        return;
    }
    declaration.m_Name = std::string(Peek().m_Text);
    ++m_Position;
    if (Peek().Is("final"))
    {
        ++m_Position;
    }
    if (Peek().Is(':'))
    {
        Error
        (
            Peek(),
            "base classes are not supported by metagen v1: '" + declaration.m_Name + "' (reflect the base as a member instead)"
        );
        return;
    }
    if (Peek().Is(';'))
    {
        Error(Peek(), "META_STRUCT on a forward declaration of '" + declaration.m_Name + "': tag the definition");
        return;
    }
    if (!Peek().Is('{'))
    {
        Error(Peek(), "expected '{' after struct " + declaration.m_Name);
        return;
    }
    const size_t open = m_Position;
    const size_t close = MatchClose(open);
    if (m_Tokens[close].m_Kind == TokenKind::END)
    {
        Error(Peek(), "unterminated body of struct " + declaration.m_Name);
        m_Position = close;
        return;
    }

    // Members: split the body into declarations at top-level ';' (function bodies and nested braces skipped).
    std::vector<Attribute> pending;
    bool pendingSet = false;
    const Token* pendingTag = nullptr;
    size_t i = open + 1;
    while (i < close)
    {
        const Token& token = m_Tokens[i];
        if (token.m_Kind == TokenKind::PREPROCESSOR)
        {
            Error
            (
                token,
                "preprocessor directive inside META_STRUCT " + declaration.m_Name + ": conditional members cannot be reflected"
            );
            i++;
            continue;
        }
        if ((token.Is("public") || token.Is("private") || token.Is("protected")) && m_Tokens[i + 1].Is(':'))
        {
            i += 2;
            continue;
        }
        if (token.Is(';'))
        {
            ++i;
            continue;
        }
        if (token.Is(TAG_PROPERTY))
        {
            if (pendingSet)
            {
                Error(token, "two META_PROPERTY tags in a row: merge them into one");
            }
            m_Position = i + 1;
            pending.clear();
            ParseTagArguments(token, pending);
            pendingSet = true;
            pendingTag = &token;
            i = m_Position;
            continue;
        }
        if (token.Is(TAG_STRUCT) || token.Is(TAG_ENUM))
        {
            Error
            (
                token,
                std::string(token.m_Text) + " inside struct " + declaration.m_Name +
                    ": tagged types must be declared at namespace scope"
            );
            i = (m_Tokens[i + 1].Is('(') ? MatchClose(i + 1) : i) + 1;
            continue;
        }
        // Find the end of this member declaration.
        size_t j = i;
        int angle = 0;
        bool sawAssign = false;
        bool sawParen = false; // '(' at the top level before any '=': a function, constructor or operator
        bool initList = false; // constructor `: m_A(1), m_B{ 2 }` before the body
        bool isFunction = false;
        size_t end = close;
        while (j < close)
        {
            const Token& u = m_Tokens[j];
            if (u.m_Kind == TokenKind::PREPROCESSOR)
            {
                end = j;
                break;
            }
            if (u.Is(';'))
            {
                end = j;
                break;
            }
            if (u.Is("operator"))
            {
                // Operator names (`==`, `()`, `<`) must not count as initializers or template brackets.
                ++j;
                if (m_Tokens[j].Is('(') && m_Tokens[j + 1].Is(')'))
                {
                    j += 2;
                }
                while (j < close && !m_Tokens[j].Is('('))
                {
                    ++j;
                }
                continue;
            }
            if (!sawAssign && u.Is('<'))
            {
                ++angle;
            }
            else if (!sawAssign && u.Is('>') && angle > 0)
            {
                --angle;
            }
            else if (u.Is('='))
            {
                sawAssign = true;
            }
            else if (u.Is(':') && sawParen)
            {
                initList = true;
            }
            if (u.Is('('))
            {
                if (!sawAssign && angle == 0 && !sawParen)
                {
                    sawParen = true;
                }
                j = MatchClose(j) + 1;
                continue;
            }
            if (u.Is('['))
            {
                j = MatchClose(j) + 1;
                continue;
            }
            if (u.Is('{'))
            {
                const Token& prev = m_Tokens[j - 1];
                const bool isBody = sawParen && !sawAssign && (!initList || prev.Is(')') || prev.Is('}'));
                if (isBody)
                {
                    isFunction = true;
                    j = MatchClose(j) + 1;
                    end = j;  // functions with a body end at their '}'
                    break;
                }
                j = MatchClose(j) + 1;
                continue;
            }
            ++j;
        }
        if (j >= close && end == close)
        {
            end = close;
        }
        if (sawParen)
        {
            isFunction = true;
        }
        if (isFunction)
        {
            if (pendingSet)
            {
                Error(*pendingTag, "META_PROPERTY must be followed by a data member, found a function");
                pendingSet = false;
            }
        }
        else if (end > i)
        {
            if (!ParseMember(i, end, pending, declaration) && pendingSet)
            {
                Error(*pendingTag, "META_PROPERTY must be followed by a data member");
            }
            pendingSet = false;
            pending.clear();
        }
        i = end < close && m_Tokens[end].Is(';') ? end + 1 : (end > i ? end : i + 1);
    }
    if (pendingSet)
    {
        Error(*pendingTag, "META_PROPERTY at the end of struct " + declaration.m_Name + ": no member follows");
    }
    m_Position = close + 1;
    if (!Peek().Is(';'))
    {
        Error
        (
            Peek(),
            "expected ';' after the definition of struct " + declaration.m_Name +
                " (declarators after the closing brace are not supported)"
        );
    }
}

// Returns false when the declaration is not a data member (static, using, nested type, ...).
bool Parser::ParseMember(size_t begin, size_t end, std::vector<Attribute>& pending, TypeDeclaration& declaration)
{
    size_t b = begin;
    // Leading [[...]] / alignas(...)
    while (b < end && ((m_Tokens[b].Is('[') && m_Tokens[b + 1].Is('[')) || m_Tokens[b].Is("alignas")))
    {
        b = (m_Tokens[b].Is("alignas") ? MatchClose(b + 1) : MatchClose(b)) + 1;
    }
    if (b >= end)
    {
        return false;
    }
    const Token& first = m_Tokens[b];
    static const char* const SKIPPED[] = { "static",    "using",  "typedef",   "friend",  "static_assert", "template",
                                           "constexpr", "inline", "consteval", "virtual", "explicit",      "operator" };
    for (const char* word : SKIPPED)
    {
        if (first.Is(word))
        {
            return false;
        }
    }
    if (first.Is("struct") || first.Is("class") || first.Is("union") || first.Is("enum"))
    {
        // Nested type definition: allowed when nothing is declared with it.
        for (size_t k = b; k < end; ++k)
        {
            if (m_Tokens[k].Is('{'))
            {
                const size_t c = MatchClose(k);
                if (c + 1 < end)
                {
                    Error
                    (
                        m_Tokens[c + 1],
                        "member declared with an inline type definition in " + declaration.m_Name +
                            ": declare the type first, then the member"
                    );
                }
                return false;
            }
        }
        // `struct Foo m_X;` elaborated type specifier: drop the keyword.
        ++b;
        if (b >= end)
        {
            return false;
        }
    }
    for (const Attribute& attribute : pending)
    {
        if (attribute.m_Key == "skip")
        {
            return true;  // members are reflected by default; `skip` drops one, whatever its type
        }
    }
    if (first.Is("mutable") || first.Is("const") || first.Is("volatile"))
    {
        Error(first, "'" + std::string(first.m_Text) + "' members cannot be reflected (" + declaration.m_Name + ")");
        return true;
    }

    // Initializer start: first top-level '=' or '{' (outside template angle brackets).
    size_t declEnd = end;
    int angle = 0;
    for (size_t k = b; k < end; ++k)
    {
        const Token& token = m_Tokens[k];
        if (token.Is('<'))
        {
            ++angle;
        }
        else if (token.Is('>') && angle > 0)
        {
            --angle;
        }
        else if (angle == 0 && (token.Is('=') || token.Is('{')))
        {
            declEnd = k;
            break;
        }
        else if (token.Is('(') || token.Is('['))
        {
            k = MatchClose(k);
        }
        else if (angle == 0 && token.Is(','))
        {
            Error(token, "several members in one declaration in " + declaration.m_Name + ": declare one member per line");
            return true;
        }
        else if (angle == 0 && token.Is(':'))
        {
            Error(token, "bit-field members cannot be reflected (" + declaration.m_Name + ")");
            return true;
        }
    }

    FieldDeclaration field;
    field.m_Attributes = pending;
    size_t nameAt = declEnd - 1;
    if (m_Tokens[nameAt].Is(']'))
    {
        // C array: name[N]
        size_t open = nameAt;
        while (open > b && !m_Tokens[open].Is('['))
        {
            --open;
        }
        if (open > b && m_Tokens[open - 1].Is(']'))
        {
            Error(m_Tokens[open], "multi-dimensional arrays cannot be reflected (" + declaration.m_Name + ")");
            return true;
        }
        field.m_Container = ContainerKind::ARRAY;
        field.m_Count = JoinTokens(&m_Tokens[open + 1], &m_Tokens[nameAt]);
        if (field.m_Count.empty())
        {
            Error(m_Tokens[open], "array member without a size in " + declaration.m_Name);
            return true;
        }
        nameAt = open - 1;
    }
    if (nameAt < b || nameAt >= end || m_Tokens[nameAt].m_Kind != TokenKind::IDENTIFIER || nameAt == b)
    {
        Error(m_Tokens[b], "cannot read this member declaration in " + declaration.m_Name + " (expected `Type m_Name;`)");
        return true;
    }
    field.m_Name = std::string(m_Tokens[nameAt].m_Text);
    field.m_Line = m_Tokens[nameAt].m_Line;
    for (size_t k = b; k < nameAt; ++k)
    {
        if (m_Tokens[k].Is('*') || m_Tokens[k].Is('&'))
        {
            Error
            (
                m_Tokens[k],
                "pointer and reference members cannot be reflected: " + declaration.m_Name + "::" + field.m_Name +
                    " (tag it META_PROPERTY(skip))"
            );
            return true;
        }
        if (m_Tokens[k].Is("const") || m_Tokens[k].Is("volatile"))
        {
            Error(m_Tokens[k], "const members cannot be reflected: " + declaration.m_Name + "::" + field.m_Name);
            return true;
        }
    }
    // Containers: std::vector<T>, std::array<T, N>.
    const Token* tb = &m_Tokens[b];
    const Token* te = &m_Tokens[nameAt];
    const size_t typeLength = static_cast<size_t>(te - tb);
    auto isStd = [&](const char* name)
    {
        return typeLength >= 5 && tb[0].Is("std") && tb[1].Is("::") && tb[2].Is(name) && tb[3].Is('<') && te[-1].Is('>');
    };
    if (field.m_Container == ContainerKind::NONE && isStd("vector"))
    {
        field.m_Container = ContainerKind::VECTOR;
        field.m_Type = JoinTokens(tb + 4, te - 1);
    }
    else if (field.m_Container == ContainerKind::NONE && isStd("array"))
    {
        // Last top-level comma separates the element type and the count.
        const Token* comma = nullptr;
        int depth = 0;
        for (const Token* p = tb + 4; p != te - 1; ++p)
        {
            if (p->Is('<') || p->Is('('))
            {
                ++depth;
            }
            else if (p->Is('>') || p->Is(')'))
            {
                --depth;
            }
            else if (depth == 0 && p->Is(','))
            {
                comma = p;
            }
        }
        if (!comma)
        {
            Error(*tb, "cannot read std::array arguments of " + declaration.m_Name + "::" + field.m_Name);
            return true;
        }
        field.m_Container = ContainerKind::ARRAY;
        field.m_Type = JoinTokens(tb + 4, comma);
        field.m_Count = JoinTokens(comma + 1, te - 1);
    }
    else if (field.m_Container == ContainerKind::ARRAY && isStd("vector"))
    {
        Error(*tb, "arrays of std::vector cannot be reflected (" + declaration.m_Name + "::" + field.m_Name + ")");
        return true;
    }
    else
    {
        field.m_Type = JoinTokens(tb, te);
    }
    for (const Attribute& attribute : pending)
    {
        if (attribute.m_Key == "type" && !attribute.m_Value.empty())
        {
            field.m_Type = attribute.m_Value;  // META_PROPERTY(type = Vec4) for aliases the registry cannot see
        }
    }
    if (field.m_Type.find('<') != std::string::npos && field.m_Type.rfind("std::string", 0) != 0)
    {
        Error
        (
            *tb,
            "template type '" + field.m_Type + "' in " + declaration.m_Name + "::" + field.m_Name +
                " cannot be reflected (supported containers: std::vector, std::array; tag it META_PROPERTY(skip))"
        );
        return true;
    }
    declaration.m_Fields.push_back(std::move(field));
    return true;
}

void Parser::ParseTaggedEnum(const Token& tag, TypeDeclaration& declaration)
{
    const Token& next = Peek();
    if (next.m_Kind == TokenKind::END)
    {
        Error(tag, "META_ENUM at the end of the file: no declaration follows");
        return;
    }
    if (!next.Is("enum"))
    {
        Error(next, "META_ENUM must be followed by an enum definition, found '" + std::string(next.m_Text) + "'");
        return;
    }
    ++m_Position;
    if (Peek().Is("class") || Peek().Is("struct"))
    {
        ++m_Position;
    }
    SkipDeclarationAttributes();
    if (Peek().m_Kind != TokenKind::IDENTIFIER)
    {
        Error(Peek(), "expected the enum name (anonymous enums cannot be reflected)");
        return;
    }
    declaration.m_Name = std::string(Peek().m_Text);
    ++m_Position;
    if (Peek().Is(':'))
    {
        ++m_Position;
        const size_t typeBegin = m_Position;
        while (Peek().m_Kind == TokenKind::IDENTIFIER || Peek().Is("::"))
        {
            ++m_Position;
        }
        declaration.m_Underlying = JoinTokens(&m_Tokens[typeBegin], &m_Tokens[m_Position]);
    }
    if (Peek().Is(';'))
    {
        Error(Peek(), "META_ENUM on an opaque declaration of '" + declaration.m_Name + "': tag the definition");
        return;
    }
    if (!Peek().Is('{'))
    {
        Error(Peek(), "expected '{' after enum " + declaration.m_Name);
        return;
    }
    const size_t close = MatchClose(m_Position);
    if (m_Tokens[close].m_Kind == TokenKind::END)
    {
        Error(Peek(), "unterminated body of enum " + declaration.m_Name);
        m_Position = close;
        return;
    }
    size_t i = m_Position + 1;
    while (i < close)
    {
        const Token& token = m_Tokens[i];
        if (token.m_Kind == TokenKind::PREPROCESSOR)
        {
            Error(token, "preprocessor directive inside META_ENUM " + declaration.m_Name);
            ++i;
            continue;
        }
        if (token.m_Kind != TokenKind::IDENTIFIER)
        {
            Error(token, "expected an enumerator name in " + declaration.m_Name + ", found '" + std::string(token.m_Text) + "'");
            break;
        }
        EnumValueDeclaration value;
        value.m_Name = std::string(token.m_Text);
        value.m_Line = token.m_Line;
        declaration.m_Values.push_back(value);
        ++i;
        // Skip `= expr` up to the next top-level ','.
        while (i < close && !m_Tokens[i].Is(','))
        {
            if (m_Tokens[i].Is('(') || m_Tokens[i].Is('[') || m_Tokens[i].Is('{'))
            {
                i = MatchClose(i);
            }
            ++i;
        }
        ++i;
    }
    m_Position = close + 1;
    if (!Peek().Is(';'))
    {
        Error(Peek(), "expected ';' after the definition of enum " + declaration.m_Name);
    }
}
}  // namespace

bool HasHeaderTags(std::string_view text)
{
    // memchr for 'M' then compare: libc memchr is vectorised on every toolchain we build with.
    const char* p = text.data();
    const char* end = p + text.size();
    while (p + TAG_PREFIX.size() <= end)
    {
        const void* hit = std::memchr(p, 'M', static_cast<size_t>(end - p) - (TAG_PREFIX.size() - 1));
        if (!hit)
        {
            return false;
        }
        p = static_cast<const char*>(hit);
        if (std::memcmp(p, TAG_PREFIX.data(), TAG_PREFIX.size()) == 0)
        {
            return true;
        }
        ++p;
    }
    return false;
}

FileModel ParseHeader(std::string_view text)
{
    FileModel model;
    if (!HasHeaderTags(text))
    {
        return model;
    }
    METAGEN_ZONE("parse");
    LexResult lex;
    {
        METAGEN_ZONE("lex");
        lex = Tokenize(text, false);
    }
    if (lex.m_Error)
    {
        Diagnostic d;
        d.m_Line = lex.m_ErrorLine;
        d.m_Message = lex.m_Error;
        model.m_Errors.push_back(d);
        return model;
    }
    Parser parser{ lex.m_Tokens, model };
    parser.Run();
    return model;
}
}  // namespace metagen
