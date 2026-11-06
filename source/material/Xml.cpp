// source/material/Xml.cpp
// Minimal XML reader (see Xml.h).
#include <material/Xml.h>

namespace material::xml
{
namespace
{
constexpr char APOSTROPHE = '\'';

struct Cursor
{
    std::string_view m_Text;
    size_t m_Position = 0;

    bool AtEnd() const
    {
        return m_Position >= m_Text.size();
    }
    char Peek() const
    {
        return AtEnd() ? '\0' : m_Text[m_Position];
    }
    bool StartsWith(std::string_view prefix) const
    {
        return m_Text.substr(m_Position, prefix.size()) == prefix;
    }
};

u32 LineOf(const Cursor& cursor)
{
    u32 line = 1;
    for (size_t i = 0; i < cursor.m_Position && i < cursor.m_Text.size(); ++i)
    {
        line += cursor.m_Text[i] == '\n' ? 1u : 0u;
    }
    return line;
}

bool Fail(const Cursor& cursor, std::string* error, const char* message)
{
    if (error)
    {
        *error = "line " + std::to_string(LineOf(cursor)) + ": " + message;
    }
    return false;
}

bool IsSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool IsNameCharacter(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
           c == ':' || c == '.';
}

void SkipSpaces(Cursor& cursor)
{
    while (!cursor.AtEnd() && IsSpace(cursor.Peek()))
    {
        ++cursor.m_Position;
    }
}

// Moves past `terminator`; false when it does not occur.
bool SkipPast(Cursor& cursor, std::string_view terminator)
{
    const size_t found = cursor.m_Text.find(terminator, cursor.m_Position);
    if (found == std::string_view::npos)
    {
        return false;
    }
    cursor.m_Position = found + terminator.size();
    return true;
}

void AppendUtf8(std::string& out, u32 codePoint)
{
    if (codePoint < 0x80)
    {
        out += static_cast<char>(codePoint);
    }
    else if (codePoint < 0x800)
    {
        out += static_cast<char>(0xC0 | (codePoint >> 6));
        out += static_cast<char>(0x80 | (codePoint & 0x3F));
    }
    else if (codePoint < 0x10000)
    {
        out += static_cast<char>(0xE0 | (codePoint >> 12));
        out += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (codePoint & 0x3F));
    }
    else
    {
        out += static_cast<char>(0xF0 | (codePoint >> 18));
        out += static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (codePoint & 0x3F));
    }
}

// Value of one digit in the given base, or 0xffffffff.
u32 DigitValue(char c, bool isHex)
{
    if (c >= '0' && c <= '9')
    {
        return static_cast<u32>(c - '0');
    }
    if (isHex && c >= 'a' && c <= 'f')
    {
        return static_cast<u32>(c - 'a' + 10);
    }
    if (isHex && c >= 'A' && c <= 'F')
    {
        return static_cast<u32>(c - 'A' + 10);
    }
    return 0xffffffffu;
}

// Decodes a numeric character reference body ("#65", "#x41"); false when malformed.
bool DecodeNumericReference(std::string_view entity, u32& codePoint)
{
    const bool isHex = entity.size() > 1 && (entity[1] == 'x' || entity[1] == 'X');
    const size_t firstDigit = isHex ? 2 : 1;
    if (entity.size() <= firstDigit)
    {
        return false;
    }
    codePoint = 0;
    for (size_t i = firstDigit; i < entity.size(); ++i)
    {
        const u32 digit = DigitValue(entity[i], isHex);
        if (digit == 0xffffffffu)
        {
            return false;
        }
        codePoint = codePoint * (isHex ? 16u : 10u) + digit;
        if (codePoint > 0x10FFFF)
        {
            return false;
        }
    }
    return true;
}

// Decodes the entities of an attribute value; an unknown entity is kept as written.
std::string DecodeEntities(std::string_view raw)
{
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i)
    {
        const size_t end = raw[i] == '&' ? raw.find(';', i) : std::string_view::npos;
        if (end == std::string_view::npos || end - i > 10)
        {
            out += raw[i];
            continue;
        }
        const std::string_view entity = raw.substr(i + 1, end - i - 1);
        u32 codePoint = 0;
        if (entity == "amp")
        {
            out += '&';
        }
        else if (entity == "lt")
        {
            out += '<';
        }
        else if (entity == "gt")
        {
            out += '>';
        }
        else if (entity == "quot")
        {
            out += '"';
        }
        else if (entity == "apos")
        {
            out += APOSTROPHE;
        }
        else if (!entity.empty() && entity[0] == '#' && DecodeNumericReference(entity, codePoint))
        {
            AppendUtf8(out, codePoint);
        }
        else
        {
            out += raw[i];
            continue;
        }
        i = end;
    }
    return out;
}

bool ReadName(Cursor& cursor, std::string& name)
{
    const size_t start = cursor.m_Position;
    while (!cursor.AtEnd() && IsNameCharacter(cursor.Peek()))
    {
        ++cursor.m_Position;
    }
    name.assign(cursor.m_Text.substr(start, cursor.m_Position - start));
    return !name.empty();
}

// Skips a "<!...>" declaration (DOCTYPE); an internal subset in [] is skipped as a whole.
bool SkipDeclaration(Cursor& cursor)
{
    const size_t bracket = cursor.m_Text.find('[', cursor.m_Position);
    const size_t close = cursor.m_Text.find('>', cursor.m_Position);
    if (close == std::string_view::npos)
    {
        return false;
    }
    if (bracket != std::string_view::npos && bracket < close)
    {
        return SkipPast(cursor, "]>");
    }
    cursor.m_Position = close + 1;
    return true;
}

// Reads attributes up to the end of the start tag. `isSelfClosing` tells "/>"; returns an error message or nullptr.
const char* ReadAttributes(Cursor& cursor, Element& element, bool& isSelfClosing)
{
    isSelfClosing = false;
    while (true)
    {
        SkipSpaces(cursor);
        const char c = cursor.Peek();
        if (c == '>')
        {
            ++cursor.m_Position;
            return nullptr;
        }
        if (c == '/' && cursor.m_Position + 1 < cursor.m_Text.size() && cursor.m_Text[cursor.m_Position + 1] == '>')
        {
            cursor.m_Position += 2;
            isSelfClosing = true;
            return nullptr;
        }
        Attribute attribute;
        if (!ReadName(cursor, attribute.m_Name))
        {
            return "malformed attribute";
        }
        SkipSpaces(cursor);
        if (cursor.Peek() != '=')
        {
            return "attribute without '='";
        }
        ++cursor.m_Position;
        SkipSpaces(cursor);
        const char quote = cursor.Peek();
        if (quote != '"' && quote != APOSTROPHE)
        {
            return "attribute value is not quoted";
        }
        ++cursor.m_Position;
        const size_t end = cursor.m_Text.find(quote, cursor.m_Position);
        if (end == std::string_view::npos)
        {
            return "unterminated attribute value";
        }
        attribute.m_Value = DecodeEntities(cursor.m_Text.substr(cursor.m_Position, end - cursor.m_Position));
        cursor.m_Position = end + 1;
        element.m_Attributes.push_back(std::move(attribute));
    }
}
}  // namespace

bool Parse(std::string_view text, Document& document, std::string* error)
{
    document = Document{};
    Cursor cursor{ text, 0 };
    if (text.size() >= 3 && text.substr(0, 3) == "\xEF\xBB\xBF")
    {
        cursor.m_Position = 3;  // byte order mark
    }
    std::vector<u32> openElements;  // stack of element indices
    while (true)
    {
        // Text content is dropped: skip to the next markup.
        const size_t next = cursor.m_Text.find('<', cursor.m_Position);
        if (next == std::string_view::npos)
        {
            break;
        }
        cursor.m_Position = next;
        if (cursor.StartsWith("<!--"))
        {
            if (!SkipPast(cursor, "-->"))
            {
                return Fail(cursor, error, "unterminated comment");
            }
        }
        else if (cursor.StartsWith("<?"))
        {
            if (!SkipPast(cursor, "?>"))
            {
                return Fail(cursor, error, "unterminated processing instruction");
            }
        }
        else if (cursor.StartsWith("<![CDATA["))
        {
            if (!SkipPast(cursor, "]]>"))
            {
                return Fail(cursor, error, "unterminated CDATA section");
            }
        }
        else if (cursor.StartsWith("<!"))
        {
            if (!SkipDeclaration(cursor))
            {
                return Fail(cursor, error, "unterminated declaration");
            }
        }
        else if (cursor.StartsWith("</"))
        {
            cursor.m_Position += 2;
            std::string name;
            if (!ReadName(cursor, name))
            {
                return Fail(cursor, error, "missing name in closing tag");
            }
            SkipSpaces(cursor);
            if (cursor.Peek() != '>')
            {
                return Fail(cursor, error, "closing tag not terminated");
            }
            ++cursor.m_Position;
            if (openElements.empty() || document.m_Elements[openElements.back()].m_Name != name)
            {
                return Fail(cursor, error, "closing tag does not match the open element");
            }
            openElements.pop_back();
            if (openElements.empty())
            {
                break;  // the root element is complete
            }
        }
        else
        {
            ++cursor.m_Position;
            Element element;
            if (!ReadName(cursor, element.m_Name))
            {
                return Fail(cursor, error, "missing element name");
            }
            bool isSelfClosing = false;
            if (const char* message = ReadAttributes(cursor, element, isSelfClosing))
            {
                return Fail(cursor, error, message);
            }
            if (document.m_Root != INVALID_ELEMENT && openElements.empty())
            {
                return Fail(cursor, error, "more than one root element");
            }
            if (openElements.size() >= MAX_XML_DEPTH)
            {
                return Fail(cursor, error, "elements nested too deeply");
            }
            const u32 index = static_cast<u32>(document.m_Elements.size());
            element.m_Parent = openElements.empty() ? INVALID_ELEMENT : openElements.back();
            if (element.m_Parent != INVALID_ELEMENT)
            {
                document.m_Elements[element.m_Parent].m_Children.push_back(index);
            }
            else
            {
                document.m_Root = index;
            }
            document.m_Elements.push_back(std::move(element));
            if (!isSelfClosing)
            {
                openElements.push_back(index);
            }
            else if (index == document.m_Root)
            {
                break;  // a self-closing root
            }
        }
    }
    if (!openElements.empty())
    {
        return Fail(cursor, error, "unexpected end of file inside an element");
    }
    if (document.m_Root == INVALID_ELEMENT)
    {
        return Fail(cursor, error, "no root element");
    }
    return true;
}

const std::string* FindAttribute(const Element& element, std::string_view name)
{
    for (const Attribute& attribute : element.m_Attributes)
    {
        if (attribute.m_Name == name)
        {
            return &attribute.m_Value;
        }
    }
    return nullptr;
}

std::string_view AttributeOr(const Element& element, std::string_view name, std::string_view fallback)
{
    const std::string* value = FindAttribute(element, name);
    return value ? std::string_view(*value) : fallback;
}

std::string EscapeAttribute(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (const char c : text)
    {
        switch (c)
        {
            case '&':
                out += "&amp;";
                break;
            case '<':
                out += "&lt;";
                break;
            case '>':
                out += "&gt;";
                break;
            case '"':
                out += "&quot;";
                break;
            case APOSTROPHE:
                out += "&apos;";
                break;
            default:
                out += c;
                break;
        }
    }
    return out;
}
}  // namespace material::xml
