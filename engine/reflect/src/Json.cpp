// engine/reflect/src/Json.cpp
// JSON writer and reader over reflected types: the generic table walk (variant a) and the primitives the template
// variant's generated fast paths call. No DOM, no exceptions: errors are reader.m_Error.
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include <reflect/Json.h>

namespace reflect
{
namespace
{
constexpr u32 MAX_NESTING_DEPTH = 256;
constexpr u32 PRETTY_INDENT_SPACES = 2;

void WriteNewline(JsonWriter& writer)
{
    if (writer.m_Options.m_UsePrettyPrint)
    {
        writer.m_Output->push_back('\n');
        writer.m_Output->append(static_cast<size_t>(writer.m_Depth) * PRETTY_INDENT_SPACES, ' ');
    }
}

// Comma and line break before an array element, a key or a top-level value; nothing right after a key.
void WriteValueSeparator(JsonWriter& w)
{
    if (w.m_IsAfterKey)
    {
        w.m_IsAfterKey = false;
        return;
    }
    if (!w.m_IsFirstItem)
    {
        w.m_Output->push_back(',');
    }
    if (w.m_Depth > 0)
    {
        WriteNewline(w);
    }
    w.m_IsFirstItem = false;
}

template <typename T>
void WriteNumber(JsonWriter& w, T value)
{
    WriteValueSeparator(w);
    char buffer[64];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    w.m_Output->append(buffer, result.ptr);
}

template <typename T>
void WriteFloat(JsonWriter& w, T value)
{
    if (!std::isfinite(value))
    {
        WriteValueSeparator(w);
        w.m_Output->append("null"); // JSON has no NaN or infinity; read back as NaN
        return;
    }
    WriteNumber(w, value); // shortest form that round-trips
}

bool Fail(JsonReader& reader, const char* message)
{
    if (!reader.m_Error)
    {
        reader.m_Error = message;
    }
    return false;
}

bool IsJsonWhitespace(char c)
{
    return c == ' ' || c == '\n' || c == '\r' || c == '\t';
}

void AppendUtf8(std::string& out, u32 codePoint)
{
    if (codePoint < 0x80)
    {
        out.push_back(static_cast<char>(codePoint));
    }
    else if (codePoint < 0x800)
    {
        out.push_back(static_cast<char>(0xC0 | (codePoint >> 6)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    }
    else if (codePoint < 0x10000)
    {
        out.push_back(static_cast<char>(0xE0 | (codePoint >> 12)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0 | (codePoint >> 18)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    }
}

bool ReadFourHexDigits(JsonReader& r, u32& value)
{
    if (r.m_Position + 4 > r.m_Text.size())
    {
        return Fail(r, "truncated \\u escape");
    }
    value = 0;
    for (int i = 0; i < 4; ++i)
    {
        const char character = r.m_Text[r.m_Position++];
        value <<= 4;
        if (character >= '0' && character <= '9')
        {
            value |= static_cast<u32>(character - '0');
        }
        else if (character >= 'a' && character <= 'f')
        {
            value |= static_cast<u32>(character - 'a' + 10);
        }
        else if (character >= 'A' && character <= 'F')
        {
            value |= static_cast<u32>(character - 'A' + 10);
        }
        else
        {
            return Fail(r, "bad \\u escape");
        }
    }
    return true;
}

// The span of a JSON number at the current position.
std::string_view FindNumberSpan(JsonReader& r)
{
    const size_t begin = r.m_Position;
    size_t end = begin;
    while (end < r.m_Text.size())
    {
        const char c = r.m_Text[end];
        if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E')
        {
            ++end;
        }
        else
        {
            break;
        }
    }
    return r.m_Text.substr(begin, end - begin);
}

bool ReadLiteral(JsonReader& r, std::string_view word)
{
    if (r.m_Text.substr(r.m_Position, word.size()) == word)
    {
        r.m_Position += word.size();
        return true;
    }
    return false;
}

template <typename T>
bool StoreInteger(JsonReader& r, void* value, i64 number, i64 minimum, i64 maximum)
{
    if (number < minimum || number > maximum)
    {
        return Fail(r, "integer out of range");
    }
    const T converted = static_cast<T>(number);
    std::memcpy(value, &converted, sizeof(T));
    return true;
}

template <typename T>
bool StoreUnsignedInteger(JsonReader& r, void* value, u64 number, u64 high)
{
    if (number > high)
    {
        return Fail(r, "integer out of range");
    }
    const T v = static_cast<T>(number);
    std::memcpy(value, &v, sizeof(T));
    return true;
}
} // namespace

// ---------------------------------------------------------------- writer

void BeginJsonObject(JsonWriter& w)
{
    WriteValueSeparator(w);
    w.m_Output->push_back('{');
    ++w.m_Depth;
    w.m_IsFirstItem = true;
}

void EndJsonObject(JsonWriter& w)
{
    --w.m_Depth;
    if (!w.m_IsFirstItem)
    {
        WriteNewline(w);
    }
    w.m_Output->push_back('}');
    w.m_IsFirstItem = false;
}

void BeginJsonArray(JsonWriter& w)
{
    WriteValueSeparator(w);
    w.m_Output->push_back('[');
    ++w.m_Depth;
    w.m_IsFirstItem = true;
}

void EndJsonArray(JsonWriter& w)
{
    --w.m_Depth;
    if (!w.m_IsFirstItem)
    {
        WriteNewline(w);
    }
    w.m_Output->push_back(']');
    w.m_IsFirstItem = false;
}

void WriteJsonKey(JsonWriter& w, std::string_view key)
{
    WriteJsonString(w, key);
    w.m_Output->append(w.m_Options.m_UsePrettyPrint ? ": " : ":");
    w.m_IsAfterKey = true;
}

void WriteJsonBool(JsonWriter& w, bool value)
{
    WriteValueSeparator(w);
    w.m_Output->append(value ? "true" : "false");
}

void WriteJsonI64(JsonWriter& w, i64 value)
{
    WriteNumber(w, value);
}

void WriteJsonU64(JsonWriter& w, u64 value)
{
    WriteNumber(w, value);
}

void WriteJsonF32(JsonWriter& w, f32 value)
{
    WriteFloat(w, value);
}

void WriteJsonF64(JsonWriter& w, f64 value)
{
    WriteFloat(w, value);
}

void WriteJsonString(JsonWriter& w, std::string_view value)
{
    WriteValueSeparator(w);
    std::string& out = *w.m_Output;
    out.push_back('"');
    size_t runStart = 0; // start of the current run of characters that need no escape
    for (size_t i = 0; i < value.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        if (c >= 0x20 && c != '"' && c != '\\')
        {
            continue;
        }
        out.append(value.data() + runStart, i - runStart);
        runStart = i + 1;
        switch (c)
        {
            case '"':
                out.append("\\\"");
                break;
            case '\\':
                out.append("\\\\");
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            default:
            {
                static const char HEX_DIGITS[] = "0123456789abcdef";
                const char escape[] = { '\\', 'u', '0', '0', HEX_DIGITS[c >> 4], HEX_DIGITS[c & 15] };
                out.append(escape, sizeof(escape));
            }
        }
    }
    out.append(value.data() + runStart, value.size() - runStart);
    out.push_back('"');
}

void WriteJsonValue(JsonWriter& w, const void* value, const TypeInfo& type)
{
    switch (type.m_Kind)
    {
        case TypeKind::BOOL:
            WriteJsonBool(w, *static_cast<const bool*>(value));
            break;
        case TypeKind::I8:
            WriteJsonI64(w, *static_cast<const i8*>(value));
            break;
        case TypeKind::I16:
            WriteJsonI64(w, *static_cast<const i16*>(value));
            break;
        case TypeKind::I32:
            WriteJsonI64(w, *static_cast<const i32*>(value));
            break;
        case TypeKind::I64:
            WriteJsonI64(w, *static_cast<const i64*>(value));
            break;
        case TypeKind::U8:
            WriteJsonU64(w, *static_cast<const u8*>(value));
            break;
        case TypeKind::U16:
            WriteJsonU64(w, *static_cast<const u16*>(value));
            break;
        case TypeKind::U32:
            WriteJsonU64(w, *static_cast<const u32*>(value));
            break;
        case TypeKind::U64:
            WriteJsonU64(w, *static_cast<const u64*>(value));
            break;
        case TypeKind::F32:
            WriteJsonF32(w, *static_cast<const f32*>(value));
            break;
        case TypeKind::F64:
            WriteJsonF64(w, *static_cast<const f64*>(value));
            break;
        case TypeKind::STRING:
            WriteJsonString(w, *static_cast<const std::string*>(value));
            break;
        case TypeKind::ENUM:
        {
            const i64 number = ReadEnum(value, type);
            if (const EnumValue* namedValue = FindEnumValue(type, number))
            {
                WriteJsonString(w, namedValue->m_Name);
            }
            else
            {
                WriteJsonI64(w, number);
            }
            break;
        }
        case TypeKind::STRUCT:
            if (type.m_WriteJson && w.m_Options.m_UseFastPaths)
            {
                type.m_WriteJson(w, value, type);
                break;
            }
            BeginJsonObject(w);
            for (u32 i = 0; i < type.m_FieldCount; ++i)
            {
                const FieldInfo& field = type.m_Fields[i];
                if (field.m_Flags & field_flags::TRANSIENT)
                {
                    continue;
                }
                WriteJsonKey(w, field.m_Name);
                WriteJsonField(w, value, field);
            }
            EndJsonObject(w);
            break;
        case TypeKind::NONE:
            WriteValueSeparator(w);
            w.m_Output->append("null");
            break;
    }
}

void WriteJsonField(JsonWriter& w, const void* object, const FieldInfo& field)
{
    const char* fieldAddress = static_cast<const char*>(object) + field.m_Offset;
    switch (field.m_Container)
    {
        case ContainerKind::NONE:
            WriteJsonValue(w, fieldAddress, *field.m_Type);
            break;
        case ContainerKind::ARRAY:
            BeginJsonArray(w);
            for (u32 i = 0; i < field.m_Count; ++i)
            {
                WriteJsonValue(w, fieldAddress + static_cast<size_t>(i) * field.m_ElementSize, *field.m_Type);
            }
            EndJsonArray(w);
            break;
        case ContainerKind::VECTOR:
        {
            void* vector = const_cast<char*>(fieldAddress); // m_Data needs a non-const vector; nothing is modified
            const u64 count = field.m_VectorOperations->m_ElementCount(vector);
            const char* data = static_cast<const char*>(field.m_VectorOperations->m_Data(vector));
            BeginJsonArray(w);
            for (u64 i = 0; i < count; ++i)
            {
                WriteJsonValue(w, data + i * field.m_ElementSize, *field.m_Type);
            }
            EndJsonArray(w);
            break;
        }
    }
}

void WriteJson(std::string& out, const void* object, const TypeInfo& type, const JsonOptions& options)
{
    out.clear();
    JsonWriter writer{ &out, options };
    WriteJsonValue(writer, object, type);
}

// ---------------------------------------------------------------- reader

bool SkipJsonWhitespace(JsonReader& r)
{
    while (r.m_Position < r.m_Text.size() && IsJsonWhitespace(r.m_Text[r.m_Position]))
    {
        ++r.m_Position;
    }
    return r.m_Position < r.m_Text.size();
}

bool ExpectJsonCharacter(JsonReader& r, char c)
{
    if (SkipJsonWhitespace(r) && r.m_Text[r.m_Position] == c)
    {
        ++r.m_Position;
        return true;
    }
    switch (c)
    {
        case '{':
            return Fail(r, "expected '{'");
        case '[':
            return Fail(r, "expected '['");
        case ':':
            return Fail(r, "expected ':'");
        case ',':
            return Fail(r, "expected ','");
        default:
            return Fail(r, "unexpected character");
    }
}

bool PeekJsonCharacter(JsonReader& r, char c)
{
    return SkipJsonWhitespace(r) && r.m_Text[r.m_Position] == c;
}

bool ReadJsonString(JsonReader& r, std::string& value)
{
    if (!SkipJsonWhitespace(r) || r.m_Text[r.m_Position] != '"')
    {
        return Fail(r, "expected a string");
    }
    ++r.m_Position;
    value.clear();
    while (true)
    {
        // Copy the run up to the next quote or backslash in one append.
        size_t runEnd = r.m_Position;
        while (runEnd < r.m_Text.size() && r.m_Text[runEnd] != '"' && r.m_Text[runEnd] != '\\')
        {
            ++runEnd;
        }
        value.append(r.m_Text.data() + r.m_Position, runEnd - r.m_Position);
        r.m_Position = runEnd;
        if (r.m_Position >= r.m_Text.size())
        {
            return Fail(r, "unterminated string");
        }
        if (r.m_Text[r.m_Position] == '"')
        {
            ++r.m_Position;
            return true;
        }
        ++r.m_Position; // backslash
        if (r.m_Position >= r.m_Text.size())
        {
            return Fail(r, "unterminated string");
        }
        const char escapeCharacter = r.m_Text[r.m_Position++];
        switch (escapeCharacter)
        {
            case '"':
            case '\\':
            case '/':
                value.push_back(escapeCharacter);
                break;
            case 'n':
                value.push_back('\n');
                break;
            case 'r':
                value.push_back('\r');
                break;
            case 't':
                value.push_back('\t');
                break;
            case 'b':
                value.push_back('\b');
                break;
            case 'f':
                value.push_back('\f');
                break;
            case 'u':
            {
                u32 codePoint = 0;
                if (!ReadFourHexDigits(r, codePoint))
                {
                    return false;
                }
                if (codePoint >= 0xD800 && codePoint < 0xDC00)
                {
                    u32 lowSurrogate = 0;
                    if (r.m_Text.substr(r.m_Position, 2) != "\\u")
                    {
                        return Fail(r, "lone surrogate in \\u escape");
                    }
                    r.m_Position += 2;
                    if (!ReadFourHexDigits(r, lowSurrogate) || lowSurrogate < 0xDC00 || lowSurrogate >= 0xE000)
                    {
                        return Fail(r, "bad surrogate pair");
                    }
                    codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (lowSurrogate - 0xDC00);
                }
                AppendUtf8(value, codePoint);
                break;
            }
            default:
                return Fail(r, "bad escape in string");
        }
    }
}

bool ReadJsonKey(JsonReader& r, std::string& key)
{
    return ReadJsonString(r, key) && ExpectJsonCharacter(r, ':');
}

bool ReadJsonBool(JsonReader& r, bool& value)
{
    SkipJsonWhitespace(r);
    if (ReadLiteral(r, "true"))
    {
        value = true;
        return true;
    }
    if (ReadLiteral(r, "false"))
    {
        value = false;
        return true;
    }
    return Fail(r, "expected true or false");
}

bool ReadJsonI64(JsonReader& r, i64& value)
{
    SkipJsonWhitespace(r);
    const std::string_view span = FindNumberSpan(r);
    const auto result = std::from_chars(span.data(), span.data() + span.size(), value);
    if (result.ec != std::errc() || result.ptr != span.data() + span.size() || span.empty())
    {
        return Fail(r, result.ec == std::errc::result_out_of_range ? "integer out of range" : "expected an integer");
    }
    r.m_Position += span.size();
    return true;
}

bool ReadJsonU64(JsonReader& r, u64& value)
{
    SkipJsonWhitespace(r);
    const std::string_view span = FindNumberSpan(r);
    const auto result = std::from_chars(span.data(), span.data() + span.size(), value);
    if (result.ec != std::errc() || result.ptr != span.data() + span.size() || span.empty())
    {
        return Fail
        (
            r,
            result.ec == std::errc::result_out_of_range ? "integer out of range" : "expected an unsigned integer"
        );
    }
    r.m_Position += span.size();
    return true;
}

bool ReadJsonF64(JsonReader& r, f64& value)
{
    SkipJsonWhitespace(r);
    if (ReadLiteral(r, "null"))
    {
        value = std::nan("");
        return true;
    }
    const std::string_view span = FindNumberSpan(r);
    // strtod, not from_chars: libc++ before 20 (zig 0.13 ships 18) has no floating-point from_chars. strtod uses the
    // C locale unless the program calls setlocale, which the engine never does.
    char buffer[64];
    if (span.empty() || span.size() >= sizeof(buffer))
    {
        return Fail(r, "expected a number");
    }
    std::memcpy(buffer, span.data(), span.size());
    buffer[span.size()] = '\0';
    char* end = nullptr;
    value = std::strtod(buffer, &end);
    if (end != buffer + span.size())
    {
        return Fail(r, "expected a number");
    }
    r.m_Position += span.size();
    return true;
}

bool SkipJsonValue(JsonReader& r)
{
    if (!SkipJsonWhitespace(r))
    {
        return Fail(r, "expected a value");
    }
    const char c = r.m_Text[r.m_Position];
    if (c == '"')
    {
        return ReadJsonString(r, r.m_KeyBuffer);
    }
    if (c == '{' || c == '[')
    {
        if (++r.m_Depth > MAX_NESTING_DEPTH)
        {
            return Fail(r, "nesting too deep");
        }
        const char closingCharacter = c == '{' ? '}' : ']';
        ++r.m_Position;
        bool isFirst = true;
        while (true)
        {
            if (PeekJsonCharacter(r, closingCharacter))
            {
                ++r.m_Position;
                --r.m_Depth;
                return true;
            }
            if (!isFirst && !ExpectJsonCharacter(r, ','))
            {
                return false;
            }
            isFirst = false;
            if (c == '{' && !ReadJsonKey(r, r.m_KeyBuffer))
            {
                return false;
            }
            if (!SkipJsonValue(r))
            {
                return false;
            }
        }
    }
    if (ReadLiteral(r, "true") || ReadLiteral(r, "false") || ReadLiteral(r, "null"))
    {
        return true;
    }
    f64 ignored = 0;
    return ReadJsonF64(r, ignored);
}

bool AdvanceToNextJsonMember(JsonReader& r, bool first)
{
    if (!SkipJsonWhitespace(r))
    {
        return Fail(r, "unterminated object");
    }
    if (r.m_Text[r.m_Position] == '}')
    {
        ++r.m_Position;
        return false;
    }
    if (!first)
    {
        return ExpectJsonCharacter(r, ',');
    }
    return true;
}

bool ReadJsonValue(JsonReader& r, void* value, const TypeInfo& type)
{
    switch (type.m_Kind)
    {
        case TypeKind::BOOL:
            return ReadJsonBool(r, *static_cast<bool*>(value));
        case TypeKind::I8:
        case TypeKind::I16:
        case TypeKind::I32:
        case TypeKind::I64:
        {
            i64 number = 0;
            if (!ReadJsonI64(r, number))
            {
                return false;
            }
            switch (type.m_Kind)
            {
                case TypeKind::I8:
                    return StoreInteger<i8>(r, value, number, INT8_MIN, INT8_MAX);
                case TypeKind::I16:
                    return StoreInteger<i16>(r, value, number, INT16_MIN, INT16_MAX);
                case TypeKind::I32:
                    return StoreInteger<i32>(r, value, number, INT32_MIN, INT32_MAX);
                default:
                    return StoreInteger<i64>(r, value, number, INT64_MIN, INT64_MAX);
            }
        }
        case TypeKind::U8:
        case TypeKind::U16:
        case TypeKind::U32:
        case TypeKind::U64:
        {
            u64 number = 0;
            if (!ReadJsonU64(r, number))
            {
                return false;
            }
            switch (type.m_Kind)
            {
                case TypeKind::U8:
                    return StoreUnsignedInteger<u8>(r, value, number, UINT8_MAX);
                case TypeKind::U16:
                    return StoreUnsignedInteger<u16>(r, value, number, UINT16_MAX);
                case TypeKind::U32:
                    return StoreUnsignedInteger<u32>(r, value, number, UINT32_MAX);
                default:
                    return StoreUnsignedInteger<u64>(r, value, number, UINT64_MAX);
            }
        }
        case TypeKind::F32:
        {
            f64 number = 0;
            if (!ReadJsonF64(r, number))
            {
                return false;
            }
            *static_cast<f32*>(value) = static_cast<f32>(number);
            return true;
        }
        case TypeKind::F64:
            return ReadJsonF64(r, *static_cast<f64*>(value));
        case TypeKind::STRING:
            return ReadJsonString(r, *static_cast<std::string*>(value));
        case TypeKind::ENUM:
        {
            if (PeekJsonCharacter(r, '"'))
            {
                if (!ReadJsonString(r, r.m_KeyBuffer))
                {
                    return false;
                }
                const EnumValue* named = FindEnumValue(type, r.m_KeyBuffer);
                if (!named)
                {
                    return Fail(r, "unknown enum value name");
                }
                WriteEnum(value, type, named->m_Value);
                return true;
            }
            i64 number = 0;
            if (!ReadJsonI64(r, number))
            {
                return false;
            }
            WriteEnum(value, type, number);
            return true;
        }
        case TypeKind::STRUCT:
        {
            if (++r.m_Depth > MAX_NESTING_DEPTH)
            {
                return Fail(r, "nesting too deep");
            }
            bool isOk = true;
            if (type.m_ReadJson && r.m_Options.m_UseFastPaths)
            {
                isOk = type.m_ReadJson(r, value, type);
            }
            else
            {
                isOk = ExpectJsonCharacter(r, '{');
                bool first = true;
                while (isOk && AdvanceToNextJsonMember(r, first))
                {
                    first = false;
                    if (!ReadJsonKey(r, r.m_KeyBuffer))
                    {
                        isOk = false;
                        break;
                    }
                    const FieldInfo* field = FindField(type, r.m_KeyBuffer);
                    isOk = (!field || (field->m_Flags & field_flags::TRANSIENT)) ? SkipJsonValue(r)
                                                                                 : ReadJsonField(r, value, *field);
                }
                isOk = isOk && !r.m_Error;
            }
            --r.m_Depth;
            return isOk;
        }
        case TypeKind::NONE:
            return SkipJsonValue(r);
    }
    return Fail(r, "unknown type kind");
}

bool ReadJsonField(JsonReader& r, void* object, const FieldInfo& field)
{
    char* base = static_cast<char*>(object) + field.m_Offset;
    if (field.m_Container == ContainerKind::NONE)
    {
        return ReadJsonValue(r, base, *field.m_Type);
    }
    if (!ExpectJsonCharacter(r, '['))
    {
        return false;
    }
    if (field.m_Container == ContainerKind::VECTOR)
    {
        field.m_VectorOperations->m_Resize(base, 0);
    }
    u64 index = 0;
    while (true)
    {
        if (PeekJsonCharacter(r, ']'))
        {
            ++r.m_Position;
            return true;
        }
        if (index > 0 && !ExpectJsonCharacter(r, ','))
        {
            return false;
        }
        if (field.m_Container == ContainerKind::VECTOR)
        {
            field.m_VectorOperations->m_Resize
            (
                base,
                index + 1
            );  // geometric growth inside std::vector keeps this amortised
            char* data = static_cast<char*>(field.m_VectorOperations->m_Data(base));
            if (!ReadJsonValue(r, data + index * field.m_ElementSize, *field.m_Type))
            {
                return false;
            }
        }
        else if (index < field.m_Count)
        {
            if (!ReadJsonValue(r, base + index * field.m_ElementSize, *field.m_Type))
            {
                return false;
            }
        }
        else if (!SkipJsonValue(r))  // extra elements of a fixed array are ignored
        {
            return false;
        }
        ++index;
    }
}

JsonResult ReadJson(std::string_view text, void* object, const TypeInfo& type, const JsonOptions& options)
{
    JsonReader reader;
    reader.m_Text = text;
    reader.m_Options = options;
    JsonResult result;
    if (ReadJsonValue(reader, object, type) && SkipJsonWhitespace(reader))
    {
        Fail(reader, "trailing characters after the value");
    }
    if (reader.m_Error)
    {
        result.m_IsOk = false;
        result.m_Message = reader.m_Error;
    }
    result.m_Offset = static_cast<u32>(reader.m_Position);
    return result;
}
}  // namespace reflect
