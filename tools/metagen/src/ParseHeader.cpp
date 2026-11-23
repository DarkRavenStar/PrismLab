// tools/metagen/src/ParseHeader.cpp
// Parses META_STRUCT / META_ENUM / META_PROPERTY macro tags and //[[meta::struct|enum|property[.Name = value]]] comment
// tags in C++ headers (reference engine style: the tag stands on its own line ABOVE the declaration). Only the tagged declarations are understood; everything else is walked over with brace
// tracking so namespaces are known. Anything the parser cannot represent exactly is an error with a line number,
// never a silent guess.
#include <cstring>
#include <string>
#include <vector>

#include "Lexer.h"
#include "Metagen.h"
#include "ProfileZone.h"

namespace metagen
{
namespace
{
constexpr std::string_view TAG_STRUCT = "META_STRUCT";
constexpr std::string_view TAG_ENUM = "META_ENUM";
constexpr std::string_view TAG_PROPERTY = "META_PROPERTY";
constexpr std::string_view TAG_PREFIX = "META_";

// The entity store markers (engine/entities/ComponentCategory.h) and the entities::ComponentCategory value each one stands for.
struct EntityMarker
{
    std::string_view m_Name;
    std::string_view m_Category;
};

constexpr EntityMarker ENTITIES_MARKERS[] = {
    { "ENTITIES_COMPONENT", "DATA" },
    { "ENTITIES_TAG", "TAG" },
    { "ENTITIES_SINGLETON", "SINGLETON" },
};

const EntityMarker* FindEntityMarker(std::string_view word)
{
    for (const EntityMarker& marker : ENTITIES_MARKERS)
    {
        if (marker.m_Name == word)
        {
            return &marker;
        }
    }
    return nullptr;
}

// True when the text holds a marker name (ENTITIES_TAG): the quick test before tokenizing a file without META_ tags. The bare
// name, not the call, so a marker written without its parentheses is parsed and reported.
bool HasEntityMarkers(std::string_view text)
{
    for (const EntityMarker& marker : ENTITIES_MARKERS)
    {
        if (text.find(marker.m_Name) != std::string_view::npos)
        {
            return true;
        }
    }
    return false;
}

bool IsWordToken(const Token& token)
{
    return token.m_Type == TokenType::IDENTIFIER || token.m_Type == TokenType::NUMBER;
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

// One parsed `//[[meta::property[.Serialize = true, .DebugName = "x"]]]` comment tag.
struct CommentTag
{
    std::string m_Name;  // "struct", "enum" or "property"
    std::string m_Type;  // the struct in namespace meta that type-checks the designators: "Struct", "Enum", "Property"
    std::vector<Attribute> m_Designators;  // key without the dot, value as written
};

std::string_view TrimSpaces(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
    {
        text.remove_suffix(1);
    }
    return text;
}

bool IsWordCharacter(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

// Splits `a = 1, b = "x,y", c = f(1, 2)` at the commas outside strings and brackets.
std::vector<std::string_view> SplitTopLevelCommas(std::string_view body)
{
    std::vector<std::string_view> items;
    size_t itemBegin = 0;
    int depth = 0;
    char quote = 0;
    for (size_t i = 0; i < body.size(); ++i)
    {
        const char c = body[i];
        if (quote)
        {
            if (c == '\\')
            {
                ++i;
            }
            else if (c == quote)
            {
                quote = 0;
            }
        }
        else if (c == '"' || c == '\'')
        {
            quote = c;
        }
        else if (c == '(' || c == '[' || c == '{')
        {
            ++depth;
        }
        else if (c == ')' || c == ']' || c == '}')
        {
            --depth;
        }
        else if (c == ',' && depth == 0)
        {
            items.push_back(body.substr(itemBegin, i - itemBegin));
            itemBegin = i + 1;
        }
    }
    items.push_back(body.substr(itemBegin));
    return items;
}

// Returns an empty string on success, else the error text. `text` is what stands between `//[[` and `]]`.
// Not ours (does not start with `meta::`): isOurs = false, no error: other tools may use //[[...]] comments.
std::string ParseCommentTag(std::string_view text, bool& isOurs, CommentTag& out)
{
    constexpr std::string_view NAMESPACE_PREFIX = "meta::";
    text = TrimSpaces(text);
    isOurs = text.substr(0, NAMESPACE_PREFIX.size()) == NAMESPACE_PREFIX;
    if (!isOurs)
    {
        return {};
    }
    text.remove_prefix(NAMESPACE_PREFIX.size());
    size_t nameEnd = 0;
    while (nameEnd < text.size() && IsWordCharacter(text[nameEnd]))
    {
        ++nameEnd;
    }
    out.m_Name = std::string(text.substr(0, nameEnd));
    if (out.m_Name == "struct")
    {
        out.m_Type = "Struct";
    }
    else if (out.m_Name == "enum")
    {
        out.m_Type = "Enum";
    }
    else if (out.m_Name == "property")
    {
        out.m_Type = "Property";
    }
    else if (out.m_Name == "system")
    {
        out.m_Type = "System";
    }
    else
    {
        return "unknown tag meta::" + out.m_Name + " (known: meta::struct, meta::enum, meta::property, meta::system)";
    }
    text = TrimSpaces(text.substr(nameEnd));
    if (text.empty())
    {
        return {};
    }
    if (text.front() != '[' || text.back() != ']')
    {
        return "expected meta::" + out.m_Name + "[.Designator = value, ...] or just meta::" + out.m_Name;
    }
    const std::string_view body = TrimSpaces(text.substr(1, text.size() - 2));
    if (body.empty())
    {
        return {};
    }
    for (std::string_view item : SplitTopLevelCommas(body))
    {
        item = TrimSpaces(item);
        if (item.empty() || item.front() != '.')
        {
            return "meta::" + out.m_Name + " items are designators like .Name = value, found '" + std::string(item) + "'";
        }
        size_t keyEnd = 1;
        while (keyEnd < item.size() && IsWordCharacter(item[keyEnd]))
        {
            ++keyEnd;
        }
        const std::string_view rest = TrimSpaces(item.substr(keyEnd));
        if (keyEnd == 1 || rest.empty() || rest.front() != '=' || TrimSpaces(rest.substr(1)).empty())
        {
            return "designator '" + std::string(item) + "' needs a name and a value: .Name = value";
        }
        Attribute designator;
        designator.m_Key = std::string(item.substr(1, keyEnd - 1));
        designator.m_Value = std::string(TrimSpaces(rest.substr(1)));
        out.m_Designators.push_back(std::move(designator));
    }
    return {};
}

// A comment tag's designators as the attributes the rest of metagen understands. `Skip` / `Transient` are the flags
// `skip` / `transient` (only when true); `Type = "Vec4"` is `type = Vec4`; every other designator keeps its name.
std::vector<Attribute> DesignatorsToAttributes(const std::vector<Attribute>& designators)
{
    std::vector<Attribute> attributes;
    for (const Attribute& designator : designators)
    {
        if (designator.m_Key == "Skip" || designator.m_Key == "Transient")
        {
            if (designator.m_Value == "true")
            {
                Attribute flag;
                flag.m_Key = designator.m_Key == "Skip" ? "skip" : "transient";
                attributes.push_back(std::move(flag));
            }
            continue;
        }
        Attribute attribute = designator;
        const std::string& value = designator.m_Value;
        if (designator.m_Key == "Type" && value.size() >= 2 && value.front() == '"' && value.back() == '"')
        {
            attribute.m_Key = "type";
            attribute.m_Value = value.substr(1, value.size() - 2);
        }
        attributes.push_back(std::move(attribute));
    }
    return attributes;
}

// HLSL scalar and vector types of a constant buffer and the C++ spellings that mean them (last name component only).
struct HlslType
{
    const char* m_CppName;
    const char* m_HlslName;
    uint32_t m_Size;
};

constexpr HlslType HLSL_TYPES[] = {
    { "f32", "float", 4 },    { "float", "float", 4 },       { "i32", "int", 4 },       { "int", "int", 4 },
    { "u32", "uint", 4 },     { "unsigned", "uint", 4 },     { "Vec2", "float2", 8 },   { "float2", "float2", 8 },
    { "Vec3", "float3", 12 }, { "float3", "float3", 12 },    { "Vec4", "float4", 16 },  { "float4", "float4", 16 },
    { "Mat4", "float4x4", 64 }, { "float4x4", "float4x4", 64 },
};
constexpr uint32_t HLSL_ROW_SIZE = 16;  // constant buffer rows: a member never straddles one

std::string Unquote(const std::string& text)
{
    if (text.size() >= 2 && text.front() == '"' && text.back() == '"')
    {
        return text.substr(1, text.size() - 2);
    }
    return text;
}

struct Scope
{
    bool m_IsNamespace = false;
    bool m_IsAnonymous = false;
    std::string m_Name;
};

struct HeaderParser
{
    const std::vector<Token>& m_Tokens;
    FileModel& m_Model;
    size_t m_Position = 0;
    std::vector<Scope> m_Scopes{};
    std::string m_TagName{};  // tag of the declaration being parsed, for messages: META_STRUCT or meta::struct

    const Token& Peek(size_t ahead = 0) const
    {
        const size_t at = m_Position + ahead;
        return at < m_Tokens.size() ? m_Tokens[at] : m_Tokens.back();
    }

    void ReportError(const Token& at, std::string message)
    {
        Diagnostic diagnostic;
        diagnostic.m_Line = at.m_Line;
        diagnostic.m_Column = at.m_Column;
        diagnostic.m_Message = std::move(message);
        m_Model.m_Diagnostics.push_back(std::move(diagnostic));
    }

    std::string CurrentNamespace() const
    {
        std::string namespaceName;
        for (const Scope& scope : m_Scopes)
        {
            if (!scope.m_Name.empty())
            {
                if (!namespaceName.empty())
                {
                    namespaceName += "::";
                }
                namespaceName += scope.m_Name;
            }
        }
        return namespaceName;
    }

    bool IsAtNamespaceScope() const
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

    bool IsInAnonymousNamespace() const
    {
        for (const Scope& s : m_Scopes)
        {
            if (s.m_IsAnonymous)
            {
                return true;
            }
        }
        return false;
    }

    // Index of the token matching the opener at `open` ('(' '[' '{'), or END's index when unbalanced.
    size_t FindClosingBracket(size_t open) const
    {
        const char opener = m_Tokens[open].m_Text[0];
        const char closer = opener == '(' ? ')' : opener == '[' ? ']' : '}';
        int depth = 0;
        for (size_t i = open; i < m_Tokens.size(); ++i)
        {
            const Token& token = m_Tokens[i];
            if (token.m_Type == TokenType::END_OF_TEXT)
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
            ReportError
            (
                tag,
                std::string(tag.m_Text) + " needs an argument list, e.g. " + std::string(tag.m_Text) + "()"
            );
            return false;
        }
        const size_t open = m_Position;
        const size_t close = FindClosingBracket(open);
        if (m_Tokens[close].m_Type == TokenType::END_OF_TEXT)
        {
            ReportError(tag, "unbalanced parentheses in " + std::string(tag.m_Text) + "(...)");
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
                const Token* firstToken = &m_Tokens[itemBegin];
                const Token* e = &m_Tokens[i];
                const Token* equalsToken = nullptr;
                for (const Token* p = firstToken; p != e; ++p)
                {
                    if (p->Is('='))
                    {
                        equalsToken = p;
                        break;
                    }
                }
                Attribute attribute;
                if (equalsToken)
                {
                    attribute.m_Key = JoinTokens(firstToken, equalsToken);
                    attribute.m_Value = JoinTokens(equalsToken + 1, e);
                }
                else
                {
                    attribute.m_Key = JoinTokens(firstToken, e);
                }
                if (attribute.m_Key.empty())
                {
                    ReportError(*firstToken, "empty attribute name in " + std::string(tag.m_Text) + "(...)");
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
                m_Position = FindClosingBracket(m_Position) + 1;
            }
            else if (Peek().Is("alignas") && Peek(1).Is('('))
            {
                m_Position = FindClosingBracket(m_Position + 1) + 1;
            }
            else
            {
                return;
            }
        }
    }

    void BuildHlsl(const Token& tag, TypeDeclaration& declaration);
    void FinishTaggedDeclaration(const Token& tag, const std::string& tagName, TypeDeclaration& declaration);
    void ParseEntityMarker(const Token& tag, const EntityMarker& marker);
    void ParseTaggedStruct(const Token& tag, TypeDeclaration& declaration);
    void ParseTaggedEnum(const Token& tag, TypeDeclaration& declaration);
    void ParseTaggedSystem(const Token& tag, const std::vector<Attribute>& designators);
    bool ParseSystemParam(const Token& tag, size_t begin, size_t end, SystemDeclaration& system);
    bool ParseAccessLists(const Token& tag, SystemDeclaration& system);
    bool ParseMember(size_t begin, size_t end, std::vector<Attribute>& pendingAttributes, TypeDeclaration& declaration);
    void Run();
};

void HeaderParser::Run()
{
    while (Peek().m_Type != TokenType::END_OF_TEXT)
    {
        const Token& token = Peek();
        if (token.m_Type == TokenType::PREPROCESSOR)
        {
            ++m_Position;
            continue;
        }
        if (token.Is("namespace"))
        {
            // namespace a::b {   |   namespace {   |   namespace x = y;
            size_t i = m_Position + 1;
            std::string name;
            while (m_Tokens[i].m_Type == TokenType::IDENTIFIER || m_Tokens[i].Is("::"))
            {
                name.append(m_Tokens[i].m_Text);
                ++i;
            }
            if (m_Tokens[i].Is('{'))
            {
                Scope s;
                s.m_IsNamespace = true;
                s.m_IsAnonymous = name.empty();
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
        if (token.m_Type == TokenType::COMMENT_TAG)
        {
            const Token& tag = token;
            ++m_Position;
            CommentTag parsed;
            bool isOurs = false;
            const std::string error = ParseCommentTag(tag.m_Text, isOurs, parsed);
            if (!isOurs)
            {
                continue;
            }
            if (!error.empty())
            {
                ReportError(tag, error);
                continue;
            }
            if (parsed.m_Name == "property")
            {
                ReportError(tag, "meta::property outside a meta::struct body");
                continue;
            }
            if (parsed.m_Name == "system")
            {
                ParseTaggedSystem(tag, parsed.m_Designators);
                continue;
            }
            TypeDeclaration declaration;
            declaration.m_RecordType = parsed.m_Name == "struct" ? DeclarationType::STRUCT : DeclarationType::ENUM;
            declaration.m_Line = tag.m_Line;
            declaration.m_Attributes = DesignatorsToAttributes(parsed.m_Designators);
            declaration.m_TagChecks.push_back(TagCheck{ parsed.m_Type, parsed.m_Designators, tag.m_Line });
            FinishTaggedDeclaration(tag, "meta::" + parsed.m_Name, declaration);
            continue;
        }
        if (token.m_Type == TokenType::IDENTIFIER && FindEntityMarker(token.m_Text) != nullptr)
        {
            const Token& tag = token;
            ++m_Position;
            ParseEntityMarker(tag, *FindEntityMarker(tag.m_Text));
            continue;
        }
        if (token.m_Type == TokenType::IDENTIFIER && token.m_Text.substr(0, TAG_PREFIX.size()) == TAG_PREFIX)
        {
            const Token& tag = token;
            ++m_Position;
            if (tag.m_Text == TAG_PROPERTY)
            {
                ReportError(tag, "META_PROPERTY outside a META_STRUCT body");
                std::vector<Attribute> ignored;
                ParseTagArguments(tag, ignored);
                continue;
            }
            if (tag.m_Text != TAG_STRUCT && tag.m_Text != TAG_ENUM)
            {
                // Our tag namespace: a typo like META_STRCT must not pass silently.
                ReportError
                (
                    tag,
                    "unknown tag " + std::string(tag.m_Text) + " (known: META_STRUCT, META_ENUM, META_PROPERTY)"
                );
                continue;
            }
            TypeDeclaration declaration;
            declaration.m_RecordType = tag.m_Text == TAG_STRUCT ? DeclarationType::STRUCT : DeclarationType::ENUM;
            declaration.m_Line = tag.m_Line;
            if (!ParseTagArguments(tag, declaration.m_Attributes))
            {
                continue;
            }
            FinishTaggedDeclaration(tag, std::string(tag.m_Text), declaration);
            continue;
        }
        ++m_Position;
    }
}

// For a struct tagged .Hlsl = true: maps each member to its HLSL type, lays them out with constant buffer packing (4-byte
// scalars, vectors stay inside one 16-byte row, matrices start a row), stores the offsets and size for the generated
// static_asserts and the HLSL text as the type attribute HlslSource.
void HeaderParser::BuildHlsl(const Token& tag, TypeDeclaration& declaration)
{
    std::string hlslName = declaration.m_Name;
    bool isStructured = false;
    for (const Attribute& attribute : declaration.m_Attributes)
    {
        if (attribute.m_Key == "HlslName" && !Unquote(attribute.m_Value).empty())
        {
            hlslName = Unquote(attribute.m_Value);
        }
        if (attribute.m_Key == "HlslStructured" && attribute.m_Value == "true")
        {
            isStructured = true;
        }
    }
    std::string source = "struct " + hlslName + "\n{\n";
    uint32_t offset = 0;
    for (FieldDeclaration& field : declaration.m_Fields)
    {
        // A C array of 2 to 4 scalars (`f32 m_Row0[4]`) is the HLSL vector of that width: the bytes are the same.
        uint32_t vectorWidth = 0;
        if (field.m_ContainerType == ContainerType::ARRAY && field.m_CountExpression.size() == 1 && field.m_CountExpression[0] >= '2' &&
            field.m_CountExpression[0] <= '4')
        {
            vectorWidth = static_cast<uint32_t>(field.m_CountExpression[0] - '0');
        }
        if (field.m_ContainerType != ContainerType::NONE && vectorWidth == 0)
        {
            ReportError(tag, "Hlsl struct " + declaration.m_Name + ": member " + field.m_Name + " is a vector or an array that is not 2 to 4 scalars long, not supported yet");
            return;
        }
        std::string last = field.m_Type;
        const size_t separator = last.rfind("::");
        if (separator != std::string::npos)
        {
            last = last.substr(separator + 2);
        }
        const HlslType* found = nullptr;
        for (const HlslType& candidate : HLSL_TYPES)
        {
            if (last == candidate.m_CppName)
            {
                found = &candidate;
            }
        }
        if (!found)
        {
            ReportError(tag, "Hlsl struct " + declaration.m_Name + ": member " + field.m_Name + " has type " + field.m_Type + ", which has no HLSL mapping");
            return;
        }
        std::string hlslTypeName = found->m_HlslName;
        uint32_t memberSize = found->m_Size;
        if (vectorWidth != 0)
        {
            if (found->m_Size != 4)
            {
                ReportError(tag, "Hlsl struct " + declaration.m_Name + ": member " + field.m_Name + " is an array of " + field.m_Type + ", only f32, i32 and u32 arrays map to vectors");
                return;
            }
            hlslTypeName += std::to_string(vectorWidth);
            memberSize = 4 * vectorWidth;
        }
        const uint32_t rowOffset = offset % HLSL_ROW_SIZE;
        if (!isStructured && (memberSize >= HLSL_ROW_SIZE || (rowOffset != 0 && rowOffset + memberSize > HLSL_ROW_SIZE)))
        {
            offset = (offset + HLSL_ROW_SIZE - 1) / HLSL_ROW_SIZE * HLSL_ROW_SIZE;
        }
        field.m_HlslOffset = offset;
        offset += memberSize;
        source += "    " + hlslTypeName + " " + field.m_Name + ";\n";
    }
    source += "};\n";
    declaration.m_HlslSize = isStructured ? offset : (offset + HLSL_ROW_SIZE - 1) / HLSL_ROW_SIZE * HLSL_ROW_SIZE;
    if (declaration.m_HlslSize == 0)
    {
        ReportError(tag, "Hlsl struct " + declaration.m_Name + " has no members");
        return;
    }
    Attribute generated;
    generated.m_Key = "HlslSource";
    generated.m_Value = source;
    declaration.m_Attributes.push_back(std::move(generated));
}

void HeaderParser::FinishTaggedDeclaration(const Token& tag, const std::string& tagName, TypeDeclaration& declaration)
{
    if (!IsAtNamespaceScope())
    {
        ReportError
        (
            tag,
            tagName + " inside a type or function body: tagged types must be declared at namespace scope"
        );
        return;
    }
    if (IsInAnonymousNamespace())
    {
        ReportError
        (
            tag,
            "tagged types cannot live in an anonymous namespace (the generated .meta.cpp cannot name them)"
        );
        return;
    }
    m_TagName = tagName;
    declaration.m_Namespace = CurrentNamespace();
    const size_t errorsBefore = m_Model.m_Diagnostics.size();
    if (declaration.m_RecordType == DeclarationType::STRUCT)
    {
        ParseTaggedStruct(tag, declaration);
    }
    else
    {
        ParseTaggedEnum(tag, declaration);
    }
    if (m_Model.m_Diagnostics.size() == errorsBefore && declaration.m_RecordType == DeclarationType::STRUCT)
    {
        for (const Attribute& attribute : declaration.m_Attributes)
        {
            if (attribute.m_Key == "Hlsl" && attribute.m_Value == "true")
            {
                BuildHlsl(tag, declaration);
                break;
            }
        }
    }
    if (m_Model.m_Diagnostics.size() == errorsBefore)
    {
        m_Model.m_Types.push_back(std::move(declaration));
    }
}

// `ENTITIES_COMPONENT(.Inspect = true)` above a struct (engine/entities/ComponentCategory.h). The arguments are the designators of a
// //[[meta::struct[...]]] tag and are checked the same way (fields of meta::Struct); the marker sets m_EntityCategory.
// The marker must agree with the members metagen sees: ENTITIES_TAG() on an empty struct, ENTITIES_COMPONENT() on one with data.
void HeaderParser::ParseEntityMarker(const Token& tag, const EntityMarker& marker)
{
    const std::string tagName = std::string(marker.m_Name) + "()";
    if (!Peek().Is('('))
    {
        ReportError(tag, std::string(marker.m_Name) + " needs an argument list: " + tagName + " above the struct");
        return;
    }
    const size_t open = m_Position;
    const size_t close = FindClosingBracket(open);
    if (m_Tokens[close].m_Type == TokenType::END_OF_TEXT)
    {
        ReportError(tag, "unbalanced parentheses in " + std::string(marker.m_Name) + "(...)");
        m_Position = close;
        return;
    }
    // The arguments as a comment tag's text, so the designator rules and messages are those of meta::struct.
    const std::string asTag = "meta::struct[" + JoinTokens(&m_Tokens[open + 1], &m_Tokens[close]) + "]";
    m_Position = close + 1;
    CommentTag parsed;
    bool isOurs = false;
    const std::string error = ParseCommentTag(asTag, isOurs, parsed);
    if (!error.empty())
    {
        ReportError(tag, std::string(marker.m_Name) + ": " + error);
        return;
    }
    TypeDeclaration declaration;
    declaration.m_RecordType = DeclarationType::STRUCT;
    declaration.m_Line = tag.m_Line;
    declaration.m_EntityCategory = std::string(marker.m_Category);
    declaration.m_Attributes = DesignatorsToAttributes(parsed.m_Designators);
    if (!parsed.m_Designators.empty())
    {
        declaration.m_TagChecks.push_back(TagCheck{ "Struct", parsed.m_Designators, tag.m_Line });
    }
    const size_t typesBefore = m_Model.m_Types.size();
    FinishTaggedDeclaration(tag, tagName, declaration);
    if (m_Model.m_Types.size() == typesBefore)
    {
        return;
    }
    const TypeDeclaration& parsedType = m_Model.m_Types.back();
    if (marker.m_Category == "TAG" && !parsedType.m_Fields.empty())
    {
        ReportError(tag, "ENTITIES_TAG() " + parsedType.m_Name + " has data members: a tag is an empty struct; mark it ENTITIES_COMPONENT()");
    }
    else if (marker.m_Category == "DATA" && parsedType.m_Fields.empty())
    {
        ReportError(tag, "ENTITIES_COMPONENT() " + parsedType.m_Name + " has no data members: mark it ENTITIES_TAG()");
    }
}

// The designators of //[[meta::system[...]]]. Values are pasted into the generated SystemDesc as written, inside the
// system's namespace, so `.Stage = STAGE_UPDATE` (a constant) works like `.Stage = "Update"`, and a wrong value type is a
// compile error on the generated line.
constexpr std::string_view SYSTEM_DESIGNATORS[] = {
    "Name", "Stage", "After", "Before", "ChunkRows", "Parallel", "ForceSerial", "Exclusive", "Unused",
    "AccessStruct", "Read", "Write", "Has", "Without", "ReadSingleton", "WriteSingleton",
    "OptRead", "OptWrite", "OptHas", "Add", "Remove", "Destroy",
};

// The access lists of an access-struct system. Write, Read, Has, Without and the Opt lists say what the query matches
// and touches; Add and Remove are staged structural changes (command buffer) and do not change the query; the singleton
// lists name the world singletons; Destroy is a flag (`.Destroy = true`), not a list of types.
constexpr std::string_view ACCESS_LISTS[] = {
    "Write", "Read", "Has", "Without", "OptRead", "OptWrite", "OptHas", "Add", "Remove", "WriteSingleton", "ReadSingleton",
};

// Which lists exclude each other's types: a type may be in one query list (Write ... OptHas) or one singleton list, and in
// one structural list (Add, Remove); it may be in a query list and a structural list (read a component, then remove it).
enum class AccessListGroup : uint8_t
{
    QUERY,
    STRUCTURAL,
    SINGLETON,
};

AccessListGroup GroupOfAccessList(std::string_view list)
{
    if (list == "Add" || list == "Remove")
    {
        return AccessListGroup::STRUCTURAL;
    }
    if (list == "ReadSingleton" || list == "WriteSingleton")
    {
        return AccessListGroup::SINGLETON;
    }
    return AccessListGroup::QUERY;
}

// The member of <System>Row's group for one listed type: its last name without the suffix (scene::LocalTransformComponent
// gives LocalTransform, FixedTimeSingleton gives FixedTime), so `row.Read.LocalTransform` and `row.Add.LocalTransform()`.
std::string AccessMemberName(std::string_view type)
{
    const size_t colon = type.rfind("::");
    std::string_view name = colon == std::string_view::npos ? type : type.substr(colon + 2);
    for (std::string_view suffix : { std::string_view("Component"), std::string_view("Singleton"), std::string_view("Tag") })
    {
        if (name.size() > suffix.size() && name.substr(name.size() - suffix.size()) == suffix)
        {
            name.remove_suffix(suffix.size());
            break;
        }
    }
    return std::string(name);
}

// //[[meta::system[...]]] above `[static|inline] void Name(params) [noexcept] { ... }` or `...;` at namespace scope.
// The function may live in an anonymous namespace: the generated .systems.inl is included into the same file.
void HeaderParser::ParseTaggedSystem(const Token& tag, const std::vector<Attribute>& designators)
{
    m_TagName = "meta::system";
    for (const Attribute& designator : designators)
    {
        bool isKnown = false;
        for (std::string_view known : SYSTEM_DESIGNATORS)
        {
            isKnown |= designator.m_Key == known;
        }
        if (!isKnown)
        {
            ReportError(
                tag,
                "meta::system: unknown designator ." + designator.m_Key +
                    " (known: .Name, .Stage, .After, .Before, .ChunkRows, .Parallel, .ForceSerial, .Exclusive, .Unused, "
                    ".AccessStruct, .Read, .Write, .Has, .Without, .OptRead, .OptWrite, .OptHas, .Add, .Remove, .Destroy, "
                    ".ReadSingleton, .WriteSingleton)"
            );
            return;
        }
    }
    if (!IsAtNamespaceScope())
    {
        ReportError(tag, "meta::system inside a type or function body: systems are free functions at namespace scope");
        return;
    }
    SkipDeclarationAttributes();
    if (Peek().Is("template"))
    {
        ReportError(tag, "meta::system on a function template: not generated; register each instance with entities::AddSystem<&fn>");
        return;
    }
    while (Peek().Is("static") || Peek().Is("inline"))
    {
        ++m_Position;
    }
    if (!Peek().Is("void"))
    {
        ReportError(tag, "meta::system must be followed by a function returning void, found '" + std::string(Peek().m_Text) + "'");
        return;
    }
    ++m_Position;
    const Token& name = Peek();
    if (name.m_Type != TokenType::IDENTIFIER || !Peek(1).Is('('))
    {
        ReportError(tag, "meta::system: expected `void Name(parameters)`; qualified names and operators are not supported");
        return;
    }
    SystemDeclaration system;
    system.m_Name = std::string(name.m_Text);
    system.m_Namespace = CurrentNamespace();
    system.m_Designators = designators;
    system.m_Line = tag.m_Line;
    const size_t open = m_Position + 1;
    const size_t close = FindClosingBracket(open);
    if (m_Tokens[close].m_Type == TokenType::END_OF_TEXT)
    {
        ReportError(tag, "meta::system " + system.m_Name + ": unbalanced parentheses");
        m_Position = close;
        return;
    }
    // Split the parameter list at top-level commas. Angle brackets count as brackets here: inside a parameter list they
    // only open template arguments (Access<Read<A>, Write<B>>), never a comparison.
    bool isOk = true;
    int iterated = 0;
    size_t itemBegin = open + 1;
    int depth = 0;
    for (size_t i = open + 1; i <= close && isOk; ++i)
    {
        const Token& token = m_Tokens[i];
        if (i != close && (token.Is('(') || token.Is('[') || token.Is('{') || token.Is('<')))
        {
            ++depth;
        }
        else if (i != close && (token.Is(')') || token.Is(']') || token.Is('}') || token.Is('>')))
        {
            --depth;
        }
        else if (i == close || (depth == 0 && token.Is(',')))
        {
            if (i > itemBegin)
            {
                isOk = ParseSystemParam(tag, itemBegin, i, system);
                const SystemParamType type = isOk ? system.m_Params.back().m_Type : SystemParamType::SINGLETON;
                const bool isIterated = type == SystemParamType::ENTITY || type == SystemParamType::ARCHETYPE_VIEW ||
                                        type == SystemParamType::CHUNK_COLUMNS;
                iterated += isIterated ? 1 : 0;
            }
            itemBegin = i + 1;
        }
    }
    m_Position = close + 1;
    if (Peek().Is("noexcept"))
    {
        ++m_Position;
    }
    if (Peek().Is('{'))
    {
        m_Position = FindClosingBracket(m_Position) + 1;  // the body is not ours to read
    }
    else if (Peek().Is(';'))
    {
        ++m_Position;
    }
    else
    {
        ReportError(tag, "meta::system " + system.m_Name + ": expected a body `{` or `;` after the parameter list");
        return;
    }
    if (!isOk)
    {
        return;
    }
    if (iterated > 1)
    {
        ReportError(
            tag,
            "meta::system " + system.m_Name + ": a system iterates at most one Entity<>, ArchetypeView<> or ChunkColumns<> parameter"
        );
        return;
    }
    if (!ParseAccessLists(tag, system))
    {
        return;
    }
    m_Model.m_Systems.push_back(std::move(system));
}

// .AccessStruct = true (engine/entities/README.md "Row systems"): the system takes `const <Name>Row& row`, and the lists
// .Write / .Read / .Has / .Without / .OptRead / .OptWrite / .OptHas / .Add / .Remove / .ReadSingleton / .WriteSingleton =
// { Type, ... } and the flag .Destroy = true say what the generated row holds. Without the switch the lists are an error, so
// an access is never declared twice.
bool HeaderParser::ParseAccessLists(const Token& tag, SystemDeclaration& system)
{
    const std::string where = "meta::system " + system.m_Name;
    bool isAccessStruct = false;
    bool hasList = false;
    for (const Attribute& designator : system.m_Designators)
    {
        isAccessStruct |= designator.m_Key == "AccessStruct" && designator.m_Value == "true";
        hasList |= designator.m_Key == "Destroy";
        for (std::string_view list : ACCESS_LISTS)
        {
            hasList |= designator.m_Key == list;
        }
    }
    if (!isAccessStruct)
    {
        if (hasList)
        {
            ReportError(
                tag,
                where + ": .Read / .Write / .Has / .Without / .OptRead / .OptWrite / .OptHas / .Add / .Remove / .Destroy / "
                        ".ReadSingleton / .WriteSingleton need .AccessStruct = true"
            );
            return false;
        }
        return true;
    }
    const std::string structName = system.m_Name + "Row";
    if (system.m_Params.size() != 1 || system.m_Params[0].m_Type != SystemParamType::SINGLETON || system.m_Params[0].m_IsWrite ||
        system.m_Params[0].m_TypeText != structName)
    {
        ReportError(tag, where + ": with .AccessStruct = true the system takes one parameter, `const " + structName + "& row`");
        return false;
    }
    system.m_Params[0].m_Type = SystemParamType::ACCESS_STRUCT;
    bool hasComponent = false;
    for (const Attribute& designator : system.m_Designators)
    {
        if (designator.m_Key != "Destroy")
        {
            continue;
        }
        if (TrimSpaces(designator.m_Value) != "true")
        {
            ReportError(tag, where + ": .Destroy is a flag, write .Destroy = true");
            return false;
        }
        system.m_AccessEntries.push_back({ .m_List = "Destroy", .m_Type = {}, .m_Member = {} });
    }
    for (std::string_view list : ACCESS_LISTS)
    {
        for (const Attribute& designator : system.m_Designators)
        {
            if (designator.m_Key != list)
            {
                continue;
            }
            const std::string_view value = TrimSpaces(designator.m_Value);
            if (value.size() < 2 || value.front() != '{' || value.back() != '}')
            {
                ReportError(tag, where + ": ." + designator.m_Key + " is a list of types, { A, B }");
                return false;
            }
            for (std::string_view item : SplitTopLevelCommas(value.substr(1, value.size() - 2)))
            {
                item = TrimSpaces(item);
                if (item.empty())
                {
                    continue;
                }
                SystemAccessEntry entry;
                entry.m_List = std::string(list);
                entry.m_Type = std::string(item);
                const bool hasMember = list != "Has" && list != "Without";
                entry.m_Member = hasMember ? AccessMemberName(item) : std::string();
                for (const SystemAccessEntry& other : system.m_AccessEntries)
                {
                    if (other.m_List == "Destroy" || GroupOfAccessList(other.m_List) != GroupOfAccessList(list))
                    {
                        continue;  // a type may appear once per group: a query list and Add / Remove do not clash
                    }
                    if (other.m_Type == entry.m_Type)
                    {
                        ReportError(tag, where + ": " + entry.m_Type + " is listed twice");
                        return false;
                    }
                    if (!entry.m_Member.empty() && other.m_Member == entry.m_Member)
                    {
                        ReportError(tag, where + ": " + entry.m_Type + " and " + other.m_Type + " both give the member " + entry.m_Member);
                        return false;
                    }
                }
                hasComponent |= list == "Write" || list == "Read" || list == "Has";
                system.m_AccessEntries.push_back(std::move(entry));
            }
        }
    }
    if (!hasComponent)
    {
        ReportError(tag, where + ": a row system iterates chunks, so it needs a component in .Write, .Read or .Has");
        return false;
    }
    return true;
}

// One parameter, tokens [begin, end): `[const] entities::Entity<...> [&] [name]`, `entities::Commands [name]`, `[const] R& [name]`.
bool HeaderParser::ParseSystemParam(const Token& tag, size_t begin, size_t end, SystemDeclaration& system)
{
    const std::string where = "meta::system " + system.m_Name + ", parameter " + std::to_string(system.m_Params.size() + 1);
    // A trailing parameter name: an identifier after a type token.
    const bool hasName = end - begin >= 2 && m_Tokens[end - 1].m_Type == TokenType::IDENTIFIER &&
                         !m_Tokens[end - 2].Is("::") && !m_Tokens[end - 2].Is("const") &&
                         (m_Tokens[end - 2].Is('>') || m_Tokens[end - 2].Is('&') || m_Tokens[end - 2].Is('*') ||
                          m_Tokens[end - 2].m_Type == TokenType::IDENTIFIER);
    if (hasName)
    {
        --end;
    }
    bool isConst = false;
    if (m_Tokens[begin].Is("const"))
    {
        isConst = true;
        ++begin;
    }
    bool isReference = false;
    if (end > begin && m_Tokens[end - 1].Is('&'))
    {
        isReference = true;
        --end;
    }
    if (end > begin && m_Tokens[end - 1].Is("const"))  // `R const&`
    {
        isConst = true;
        --end;
    }
    if (end <= begin)
    {
        ReportError(tag, where + ": no type");
        return false;
    }
    if (m_Tokens[end - 1].Is('*') || m_Tokens[end - 1].Is('&'))
    {
        ReportError(tag, where + ": pointers and && are not system parameters (views by value, singletons as R& or const R&)");
        return false;
    }
    SystemParam param;
    param.m_TypeText = JoinTokens(&m_Tokens[begin], &m_Tokens[end]);
    // The kind from the spelling: [entities::]Entity<...>, Query<...>, ArchetypeView<...>, ChunkColumns<...>, WorldView<...>,
    // Commands. An alias (using MyQuery = entities::Query<...>) is not followed: the parser cannot see through it.
    size_t head = begin;
    if (m_Tokens[head].Is("entities") && head + 2 < end && m_Tokens[head + 1].Is("::"))
    {
        head += 2;
    }
    const std::string_view word = m_Tokens[head].m_Text;
    const bool isTemplate = head + 1 < end && m_Tokens[head + 1].Is('<');
    struct ViewWord
    {
        std::string_view m_Word;
        SystemParamType m_Type;
    };
    constexpr ViewWord VIEWS[] = {
        { "Entity", SystemParamType::ENTITY },
        { "Query", SystemParamType::QUERY },
        { "ArchetypeView", SystemParamType::ARCHETYPE_VIEW },
        { "ChunkColumns", SystemParamType::CHUNK_COLUMNS },
        { "WorldView", SystemParamType::WORLD_VIEW },
    };
    for (const ViewWord& view : VIEWS)
    {
        if (word == view.m_Word && isTemplate)
        {
            param.m_Type = view.m_Type;
            system.m_Params.push_back(std::move(param));
            return true;
        }
    }
    if (word == "Commands" && head + 1 == end)
    {
        param.m_Type = SystemParamType::COMMANDS;
        system.m_Params.push_back(std::move(param));
        return true;
    }
    if (!isReference)
    {
        ReportError(
            tag,
            where + ": '" + param.m_TypeText +
                "' is neither a view spelled out (entities::Entity<entities::Access<...>>, Query, ArchetypeView, ChunkColumns, "
                "WorldView, Commands; aliases are not followed) nor a singleton reference (R& or const R&)"
        );
        return false;
    }
    param.m_Type = SystemParamType::SINGLETON;
    param.m_IsWrite = !isConst;
    system.m_Params.push_back(std::move(param));
    return true;
}


void HeaderParser::ParseTaggedStruct(const Token& tag, TypeDeclaration& declaration)
{
    const Token& next = Peek();
    if (next.m_Type == TokenType::END_OF_TEXT)
    {
        ReportError(tag, m_TagName + " at the end of the file: no declaration follows");
        return;
    }
    if (next.m_Type == TokenType::PREPROCESSOR)
    {
        ReportError(next, m_TagName + " must be followed by a struct or class definition, found a preprocessor line");
        return;
    }
    if (next.Is("template"))
    {
        ReportError
        (
            next,
            "templates cannot be reflected: tag a concrete struct (e.g. a `using` of the instantiation is not "
            "supported either)"
        );
        return;
    }
    if (!next.Is("struct") && !next.Is("class"))
    {
        ReportError
        (
            next,
            m_TagName + " must be followed by a struct or class definition, found '" + std::string(next.m_Text) +
                "' (a macro that expands to a type cannot be reflected)"
        );
        return;
    }
    ++m_Position;
    SkipDeclarationAttributes();
    if (Peek().m_Type != TokenType::IDENTIFIER)
    {
        ReportError(Peek(), "expected the struct name after '" + std::string(next.m_Text) + "'");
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
        ReportError
        (
            Peek(),
            "base classes are not supported by metagen v1: '" + declaration.m_Name +
                "' (reflect the base as a member instead)"
        );
        return;
    }
    if (Peek().Is(';'))
    {
        ReportError(Peek(), m_TagName + " on a forward declaration of '" + declaration.m_Name + "': tag the definition");
        return;
    }
    if (!Peek().Is('{'))
    {
        ReportError(Peek(), "expected '{' after struct " + declaration.m_Name);
        return;
    }
    const size_t open = m_Position;
    const size_t close = FindClosingBracket(open);
    if (m_Tokens[close].m_Type == TokenType::END_OF_TEXT)
    {
        ReportError(Peek(), "unterminated body of struct " + declaration.m_Name);
        m_Position = close;
        return;
    }

    // Members: split the body into declarations at top-level ';' (function bodies and nested braces skipped).
    std::vector<Attribute> pending;
    std::vector<TagCheck> pendingChecks;  // from a comment tag
    bool hasPendingTag = false;
    const Token* pendingTag = nullptr;
    std::string pendingTagName = std::string(TAG_PROPERTY);
    // A singleton marked without designators (ENTITIES_SINGLETON()) is only categorised: it is one runtime object per world that
    // systems name by type, never shown in the inspector or saved, and nothing is generated for its members (the emitter writes
    // only the category constant). Its members are left unread, so it may hold pointers, std::vector and const members, which
    // reflection cannot express. Give it designators (ENTITIES_SINGLETON(.Inspect = true)) to reflect it like any other struct.
    const bool isCategoryOnlySingleton = declaration.m_EntityCategory == "SINGLETON" && declaration.m_Attributes.empty();
    size_t i = isCategoryOnlySingleton ? close : open + 1;
    while (i < close)
    {
        const Token& token = m_Tokens[i];
        if (token.m_Type == TokenType::PREPROCESSOR)
        {
            ReportError
            (
                token,
                "preprocessor directive inside " + m_TagName + " " + declaration.m_Name +
                    ": conditional members cannot be reflected"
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
        if (token.m_Type == TokenType::COMMENT_TAG)
        {
            CommentTag parsed;
            bool isOurs = false;
            const std::string error = ParseCommentTag(token.m_Text, isOurs, parsed);
            ++i;
            if (!isOurs)
            {
                continue;
            }
            if (!error.empty())
            {
                ReportError(token, error);
                continue;
            }
            if (parsed.m_Name != "property")
            {
                ReportError
                (
                    token,
                    "meta::" + parsed.m_Name + " inside struct " + declaration.m_Name +
                        ": tagged types must be declared at namespace scope"
                );
                continue;
            }
            // One property per line is the style: consecutive tags above one member add up.
            if (!hasPendingTag)
            {
                pending.clear();
                pendingChecks.clear();
            }
            for (Attribute& attribute : DesignatorsToAttributes(parsed.m_Designators))
            {
                pending.push_back(std::move(attribute));
            }
            pendingChecks.push_back(TagCheck{ parsed.m_Type, parsed.m_Designators, token.m_Line });
            hasPendingTag = true;
            pendingTag = &token;
            pendingTagName = "meta::property";
            continue;
        }
        if (token.Is(TAG_PROPERTY))
        {
            if (hasPendingTag)
            {
                ReportError(token, "two META_PROPERTY tags in a row: merge them into one");
            }
            m_Position = i + 1;
            pending.clear();
            pendingChecks.clear();
            ParseTagArguments(token, pending);
            hasPendingTag = true;
            pendingTag = &token;
            pendingTagName = std::string(TAG_PROPERTY);
            i = m_Position;
            continue;
        }
        if (token.Is(TAG_STRUCT) || token.Is(TAG_ENUM))
        {
            ReportError
            (
                token,
                std::string(token.m_Text) + " inside struct " + declaration.m_Name +
                    ": tagged types must be declared at namespace scope"
            );
            i = (m_Tokens[i + 1].Is('(') ? FindClosingBracket(i + 1) : i) + 1;
            continue;
        }
        // Find the end of this member declaration.
        size_t scanIndex = i;
        int angleDepth = 0;
        bool hasAssignment = false;
        bool hasParenthesis = false; // '(' at the top level before any '=': a function, constructor or operator
        bool isInMemberInitializers = false; // constructor `: m_A(1), m_B{ 2 }` before the body
        bool isFunction = false;
        size_t end = close;
        while (scanIndex < close)
        {
            const Token& scanToken = m_Tokens[scanIndex];
            if (scanToken.m_Type == TokenType::PREPROCESSOR || scanToken.m_Type == TokenType::COMMENT_TAG)
            {
                end = scanIndex;
                break;
            }
            if (scanToken.Is(';'))
            {
                end = scanIndex;
                break;
            }
            if (scanToken.Is("operator"))
            {
                // Operator names (`==`, `()`, `<`) must not count as initializers or template brackets.
                ++scanIndex;
                if (m_Tokens[scanIndex].Is('(') && m_Tokens[scanIndex + 1].Is(')'))
                {
                    scanIndex += 2;
                }
                while (scanIndex < close && !m_Tokens[scanIndex].Is('('))
                {
                    ++scanIndex;
                }
                continue;
            }
            if (!hasAssignment && scanToken.Is('<'))
            {
                ++angleDepth;
            }
            else if (!hasAssignment && scanToken.Is('>') && angleDepth > 0)
            {
                --angleDepth;
            }
            else if (scanToken.Is('='))
            {
                hasAssignment = true;
            }
            else if (scanToken.Is(':') && hasParenthesis)
            {
                isInMemberInitializers = true;
            }
            if (scanToken.Is('('))
            {
                // `alignas(16)` and `decltype(expr)` are part of a member's declaration, not a function's parameter list:
                // counting them made every alignas member (the usual spelling on SIMD and GPU structs) look like a function.
                const bool isDeclarationSpecifier =
                    scanIndex > i && (m_Tokens[scanIndex - 1].Is("alignas") || m_Tokens[scanIndex - 1].Is("decltype"));
                if (!hasAssignment && angleDepth == 0 && !hasParenthesis && !isDeclarationSpecifier)
                {
                    hasParenthesis = true;
                }
                scanIndex = FindClosingBracket(scanIndex) + 1;
                continue;
            }
            if (scanToken.Is('['))
            {
                scanIndex = FindClosingBracket(scanIndex) + 1;
                continue;
            }
            if (scanToken.Is('{'))
            {
                const Token& prev = m_Tokens[scanIndex - 1];
                const bool isBody =
                    hasParenthesis && !hasAssignment && (!isInMemberInitializers || prev.Is(')') || prev.Is('}'));
                if (isBody)
                {
                    isFunction = true;
                    scanIndex = FindClosingBracket(scanIndex) + 1;
                    end = scanIndex;  // functions with a body end at their '}'
                    break;
                }
                scanIndex = FindClosingBracket(scanIndex) + 1;
                continue;
            }
            ++scanIndex;
        }
        if (scanIndex >= close && end == close)
        {
            end = close;
        }
        if (hasParenthesis)
        {
            isFunction = true;
        }
        if (isFunction)
        {
            if (hasPendingTag)
            {
                ReportError(*pendingTag, pendingTagName + " must be followed by a data member, found a function");
                hasPendingTag = false;
            }
        }
        else if (end > i)
        {
            const size_t fieldsBefore = declaration.m_Fields.size();
            if (!ParseMember(i, end, pending, declaration) && hasPendingTag)
            {
                ReportError(*pendingTag, pendingTagName + " must be followed by a data member");
            }
            if (declaration.m_Fields.size() > fieldsBefore)
            {
                declaration.m_Fields.back().m_TagChecks = std::move(pendingChecks);
            }
            hasPendingTag = false;
            pending.clear();
            pendingChecks.clear();
        }
        i = end < close && m_Tokens[end].Is(';') ? end + 1 : (end > i ? end : i + 1);
    }
    if (hasPendingTag)
    {
        ReportError(*pendingTag, pendingTagName + " at the end of struct " + declaration.m_Name + ": no member follows");
    }
    m_Position = close + 1;
    if (!Peek().Is(';'))
    {
        ReportError
        (
            Peek(),
            "expected ';' after the definition of struct " + declaration.m_Name +
                " (declarators after the closing brace are not supported)"
        );
    }
}

// Returns false when the declaration is not a data member (static, using, nested type, ...).
bool HeaderParser::ParseMember(size_t begin, size_t end, std::vector<Attribute>& pending, TypeDeclaration& declaration)
{
    size_t b = begin;
    // Leading [[...]] / alignas(...)
    while (b < end && ((m_Tokens[b].Is('[') && m_Tokens[b + 1].Is('[')) || m_Tokens[b].Is("alignas")))
    {
        b = (m_Tokens[b].Is("alignas") ? FindClosingBracket(b + 1) : FindClosingBracket(b)) + 1;
    }
    if (b >= end)
    {
        return false;
    }
    const Token& first = m_Tokens[b];
    static const char* const NON_DATA_MEMBER_KEYWORDS[] = { "static",        "using",    "typedef",   "friend",
                                                            "static_assert", "template", "constexpr", "inline",
                                                            "consteval",     "virtual",  "explicit",  "operator" };
    for (const char* word : NON_DATA_MEMBER_KEYWORDS)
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
                const size_t closeIndex = FindClosingBracket(k);
                if (closeIndex + 1 < end)
                {
                    ReportError
                    (
                        m_Tokens[closeIndex + 1],
                        "member declared with an inline type definition in " + declaration.m_Name +
                            ": declare the type first, then the member"
                    );
                }
                return false;
            }
        }
        // `struct Foo x;` elaborated type specifier: drop the keyword.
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
        ReportError
        (
            first,
            "'" + std::string(first.m_Text) + "' members cannot be reflected (" + declaration.m_Name + ")"
        );
        return true;
    }

    for (size_t k = b; k < end; ++k)
    {
        if (m_Tokens[k].Is("decltype"))
        {
            ReportError(
                m_Tokens[k],
                "decltype members cannot be reflected (" + declaration.m_Name + "): spell the type, or tag the member skip"
            );
            return true;
        }
        if (m_Tokens[k].Is('=') || m_Tokens[k].Is('{'))
        {
            break;  // the type is over; a decltype in the initializer is fine
        }
    }

    // Initializer start: first top-level '=' or '{' (outside template angle brackets).
    size_t declaratorEnd = end;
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
            declaratorEnd = k;
            break;
        }
        else if (token.Is('(') || token.Is('['))
        {
            k = FindClosingBracket(k);
        }
        else if (angle == 0 && token.Is(','))
        {
            ReportError
            (
                token,
                "several members in one declaration in " + declaration.m_Name + ": declare one member per line"
            );
            return true;
        }
        else if (angle == 0 && token.Is(':'))
        {
            ReportError(token, "bit-field members cannot be reflected (" + declaration.m_Name + ")");
            return true;
        }
    }

    // `float m_A = 0.0f, m_B = 0.0f;` : the first scan stops at the first '=' or '{', so the second declarator would be dropped
    // silently. Look for a ',' at the top level of the initializer (brackets and template angles are skipped).
    {
        int initializerAngle = 0;
        for (size_t k = declaratorEnd; k < end; ++k)
        {
            const Token& token = m_Tokens[k];
            if (token.Is('(') || token.Is('[') || token.Is('{'))
            {
                k = FindClosingBracket(k);
            }
            else if (token.Is('<') && k > declaratorEnd && m_Tokens[k - 1].m_Type == TokenType::IDENTIFIER)
            {
                ++initializerAngle;  // `Foo<1, 2>::value`: the comma belongs to the template arguments
            }
            else if (token.Is('>') && initializerAngle > 0)
            {
                --initializerAngle;
            }
            else if (token.Is(',') && initializerAngle == 0)
            {
                ReportError(
                    token,
                    "several members in one declaration in " + declaration.m_Name + ": declare one member per line"
                );
                return true;
            }
        }
    }

    FieldDeclaration field;
    field.m_Attributes = pending;
    size_t nameIndex = declaratorEnd - 1;
    if (m_Tokens[nameIndex].Is(']'))
    {
        // C array: name[N]
        size_t open = nameIndex;
        while (open > b && !m_Tokens[open].Is('['))
        {
            --open;
        }
        if (!m_Tokens[open].Is('['))
        {
            // A `]` with no `[` in this member: without this check the count below would be read backwards.
            ReportError(m_Tokens[nameIndex], "unbalanced ']' in a member of " + declaration.m_Name);
            return true;
        }
        if (open > b && m_Tokens[open - 1].Is(']'))
        {
            ReportError(m_Tokens[open], "multi-dimensional arrays cannot be reflected (" + declaration.m_Name + ")");
            return true;
        }
        field.m_ContainerType = ContainerType::ARRAY;
        field.m_CountExpression = JoinTokens(&m_Tokens[open + 1], &m_Tokens[nameIndex]);
        if (field.m_CountExpression.empty())
        {
            ReportError(m_Tokens[open], "array member without a size in " + declaration.m_Name);
            return true;
        }
        nameIndex = open - 1;
    }
    if (nameIndex < b || nameIndex >= end || m_Tokens[nameIndex].m_Type != TokenType::IDENTIFIER || nameIndex == b)
    {
        ReportError
        (
            m_Tokens[b],
            "cannot read this member declaration in " + declaration.m_Name + " (expected `Type m_Name;`)"
        );
        return true;
    }
    field.m_Name = std::string(m_Tokens[nameIndex].m_Text);
    field.m_Line = m_Tokens[nameIndex].m_Line;
    for (size_t k = b; k < nameIndex; ++k)
    {
        if (m_Tokens[k].Is('*') || m_Tokens[k].Is('&'))
        {
            ReportError
            (
                m_Tokens[k],
                "pointer and reference members cannot be reflected: " + declaration.m_Name + "::" + field.m_Name +
                    " (tag it META_PROPERTY(skip))"
            );
            return true;
        }
        if (m_Tokens[k].Is("const") || m_Tokens[k].Is("volatile"))
        {
            ReportError(m_Tokens[k], "const members cannot be reflected: " + declaration.m_Name + "::" + field.m_Name);
            return true;
        }
    }
    // Containers: std::vector<T>, std::array<T, N>.
    const Token* typeBegin = &m_Tokens[b];
    const Token* typeEnd = &m_Tokens[nameIndex];
    const size_t typeLength = static_cast<size_t>(typeEnd - typeBegin);
    auto isStdContainer = [&](const char* name)
    {
        return typeLength >= 5 && typeBegin[0].Is("std") && typeBegin[1].Is("::") && typeBegin[2].Is(name) &&
               typeBegin[3].Is('<') && typeEnd[-1].Is('>');
    };
    if (field.m_ContainerType == ContainerType::NONE && isStdContainer("vector"))
    {
        field.m_ContainerType = ContainerType::VECTOR;
        field.m_Type = JoinTokens(typeBegin + 4, typeEnd - 1);
    }
    else if (field.m_ContainerType == ContainerType::NONE && isStdContainer("array"))
    {
        // Last top-level comma separates the element type and the count.
        const Token* comma = nullptr;
        int depth = 0;
        for (const Token* p = typeBegin + 4; p != typeEnd - 1; ++p)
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
            ReportError(*typeBegin, "cannot read std::array arguments of " + declaration.m_Name + "::" + field.m_Name);
            return true;
        }
        field.m_ContainerType = ContainerType::ARRAY;
        field.m_Type = JoinTokens(typeBegin + 4, comma);
        field.m_CountExpression = JoinTokens(comma + 1, typeEnd - 1);
    }
    else if (field.m_ContainerType == ContainerType::ARRAY && isStdContainer("vector"))
    {
        ReportError
        (
            *typeBegin,
            "arrays of std::vector cannot be reflected (" + declaration.m_Name + "::" + field.m_Name + ")"
        );
        return true;
    }
    else
    {
        field.m_Type = JoinTokens(typeBegin, typeEnd);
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
        ReportError
        (
            *typeBegin,
            "template type '" + field.m_Type + "' in " + declaration.m_Name + "::" + field.m_Name +
                " cannot be reflected (supported containers: std::vector, std::array; tag it META_PROPERTY(skip))"
        );
        return true;
    }
    declaration.m_Fields.push_back(std::move(field));
    return true;
}

void HeaderParser::ParseTaggedEnum(const Token& tag, TypeDeclaration& declaration)
{
    const Token& next = Peek();
    if (next.m_Type == TokenType::END_OF_TEXT)
    {
        ReportError(tag, m_TagName + " at the end of the file: no declaration follows");
        return;
    }
    if (!next.Is("enum"))
    {
        ReportError(next, m_TagName + " must be followed by an enum definition, found '" + std::string(next.m_Text) + "'");
        return;
    }
    ++m_Position;
    if (Peek().Is("class") || Peek().Is("struct"))
    {
        ++m_Position;
    }
    SkipDeclarationAttributes();
    if (Peek().m_Type != TokenType::IDENTIFIER)
    {
        ReportError(Peek(), "expected the enum name (anonymous enums cannot be reflected)");
        return;
    }
    declaration.m_Name = std::string(Peek().m_Text);
    ++m_Position;
    if (Peek().Is(':'))
    {
        ++m_Position;
        const size_t typeBegin = m_Position;
        while (Peek().m_Type == TokenType::IDENTIFIER || Peek().Is("::"))
        {
            ++m_Position;
        }
        declaration.m_UnderlyingType = JoinTokens(&m_Tokens[typeBegin], &m_Tokens[m_Position]);
    }
    if (Peek().Is(';'))
    {
        ReportError(Peek(), m_TagName + " on an opaque declaration of '" + declaration.m_Name + "': tag the definition");
        return;
    }
    if (!Peek().Is('{'))
    {
        ReportError(Peek(), "expected '{' after enum " + declaration.m_Name);
        return;
    }
    const size_t close = FindClosingBracket(m_Position);
    if (m_Tokens[close].m_Type == TokenType::END_OF_TEXT)
    {
        ReportError(Peek(), "unterminated body of enum " + declaration.m_Name);
        m_Position = close;
        return;
    }
    size_t i = m_Position + 1;
    while (i < close)
    {
        const Token& token = m_Tokens[i];
        if (token.m_Type == TokenType::PREPROCESSOR)
        {
            ReportError(token, "preprocessor directive inside " + m_TagName + " " + declaration.m_Name);
            ++i;
            continue;
        }
        if (token.m_Type != TokenType::IDENTIFIER)
        {
            ReportError
            (
                token,
                "expected an enumerator name in " + declaration.m_Name + ", found '" + std::string(token.m_Text) + "'"
            );
            break;
        }
        EnumeratorDeclaration value;
        value.m_Name = std::string(token.m_Text);
        value.m_Line = token.m_Line;
        declaration.m_Enumerators.push_back(value);
        ++i;
        // Skip `= expr` up to the next top-level ','.
        while (i < close && !m_Tokens[i].Is(','))
        {
            if (m_Tokens[i].Is('(') || m_Tokens[i].Is('[') || m_Tokens[i].Is('{'))
            {
                i = FindClosingBracket(i);
            }
            ++i;
        }
        ++i;
    }
    m_Position = close + 1;
    if (!Peek().Is(';'))
    {
        ReportError(Peek(), "expected ';' after the definition of enum " + declaration.m_Name);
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
    const bool hasCommentTags = HasCommentTags(text);
    if (!hasCommentTags && !HasHeaderTags(text) && !HasEntityMarkers(text))
    {
        return model;
    }
    METAGEN_ZONE("parse");
    LexResult lex;
    {
        METAGEN_ZONE("lex");
        lex = Tokenize(text, false, hasCommentTags);
    }
    if (lex.m_ErrorMessage)
    {
        Diagnostic d;
        d.m_Line = lex.m_ErrorLine;
        d.m_Message = lex.m_ErrorMessage;
        model.m_Diagnostics.push_back(d);
        return model;
    }
    HeaderParser parser{ lex.m_Tokens, model };
    parser.Run();
    return model;
}
}  // namespace metagen
