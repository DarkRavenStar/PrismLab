// engine/reflect/src/json.cpp
// JSON writer and reader over reflected types: the generic table walk (variant a) and the primitives the template
// variant's generated fast paths call. No DOM, no exceptions: errors are reader.m_Error.
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include <reflect/json.h>

namespace reflect
{
namespace
{
constexpr u32 MAX_DEPTH = 256;
constexpr u32 PRETTY_INDENT = 2;

void Newline(JsonWriter& w)
{
    if (w.m_Options.m_Pretty)
    {
        w.m_Out->push_back('\n');
        w.m_Out->append(static_cast<size_t>(w.m_Depth) * PRETTY_INDENT, ' ');
    }
}

// Comma and line break before an array element, a key or a top-level value; nothing right after a key.
void BeforeValue(JsonWriter& w)
{
    if (w.m_AfterKey)
    {
        w.m_AfterKey = false;
        return;
    }
    if (!w.m_First)
    {
        w.m_Out->push_back(',');
    }
    if (w.m_Depth > 0)
    {
        Newline(w);
    }
    w.m_First = false;
}

template <typename T>
void WriteNumber(JsonWriter& w, T value)
{
    BeforeValue(w);
    char buffer[64];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    w.m_Out->append(buffer, result.ptr);
}

template <typename T>
void WriteFloat(JsonWriter& w, T value)
{
    if (!std::isfinite(value))
    {
        BeforeValue(w);
        w.m_Out->append("null"); // JSON has no NaN or infinity; read back as NaN
        return;
    }
    WriteNumber(w, value); // shortest form that round-trips
}

bool Fail(JsonReader& r, const char* message)
{
    if (!r.m_Error)
    {
        r.m_Error = message;
    }
    return false;
}

bool IsSpace(char c)
{
    return c == ' ' || c == '\n' || c == '\r' || c == '\t';
}

void AppendUtf8(std::string& out, u32 code)
{
    if (code < 0x80)
    {
        out.push_back(static_cast<char>(code));
    }
    else if (code < 0x800)
    {
        out.push_back(static_cast<char>(0xC0 | (code >> 6)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
    else if (code < 0x10000)
    {
        out.push_back(static_cast<char>(0xE0 | (code >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0 | (code >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
}

bool ReadHex4(JsonReader& r, u32& out)
{
    if (r.m_Pos + 4 > r.m_Text.size())
    {
        return Fail(r, "truncated \\u escape");
    }
    out = 0;
    for (int i = 0; i < 4; ++i)
    {
        const char c = r.m_Text[r.m_Pos++];
        out <<= 4;
        if (c >= '0' && c <= '9')
        {
            out |= static_cast<u32>(c - '0');
        }
        else if (c >= 'a' && c <= 'f')
        {
            out |= static_cast<u32>(c - 'a' + 10);
        }
        else if (c >= 'A' && c <= 'F')
        {
            out |= static_cast<u32>(c - 'A' + 10);
        }
        else
        {
            return Fail(r, "bad \\u escape");
        }
    }
    return true;
}

// The span of a JSON number at the current position.
std::string_view NumberSpan(JsonReader& r)
{
    const size_t begin = r.m_Pos;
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
    if (r.m_Text.substr(r.m_Pos, word.size()) == word)
    {
        r.m_Pos += word.size();
        return true;
    }
    return false;
}

template <typename T>
bool StoreInt(JsonReader& r, void* value, i64 number, i64 low, i64 high)
{
    if (number < low || number > high)
    {
        return Fail(r, "integer out of range");
    }
    const T v = static_cast<T>(number);
    std::memcpy(value, &v, sizeof(T));
    return true;
}

template <typename T>
bool StoreUInt(JsonReader& r, void* value, u64 number, u64 high)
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

void JsonBeginObject(JsonWriter& w)
{
    BeforeValue(w);
    w.m_Out->push_back('{');
    ++w.m_Depth;
    w.m_First = true;
}

void JsonEndObject(JsonWriter& w)
{
    --w.m_Depth;
    if (!w.m_First)
    {
        Newline(w);
    }
    w.m_Out->push_back('}');
    w.m_First = false;
}

void JsonBeginArray(JsonWriter& w)
{
    BeforeValue(w);
    w.m_Out->push_back('[');
    ++w.m_Depth;
    w.m_First = true;
}

void JsonEndArray(JsonWriter& w)
{
    --w.m_Depth;
    if (!w.m_First)
    {
        Newline(w);
    }
    w.m_Out->push_back(']');
    w.m_First = false;
}

void JsonKey(JsonWriter& w, std::string_view key)
{
    JsonString(w, key);
    w.m_Out->append(w.m_Options.m_Pretty ? ": " : ":");
    w.m_AfterKey = true;
}

void JsonBool(JsonWriter& w, bool value)
{
    BeforeValue(w);
    w.m_Out->append(value ? "true" : "false");
}

void JsonInt(JsonWriter& w, i64 value)
{
    WriteNumber(w, value);
}

void JsonUInt(JsonWriter& w, u64 value)
{
    WriteNumber(w, value);
}

void JsonF32(JsonWriter& w, f32 value)
{
    WriteFloat(w, value);
}

void JsonF64(JsonWriter& w, f64 value)
{
    WriteFloat(w, value);
}

void JsonString(JsonWriter& w, std::string_view value)
{
    BeforeValue(w);
    std::string& out = *w.m_Out;
    out.push_back('"');
    size_t run = 0; // start of the current run of characters that need no escape
    for (size_t i = 0; i < value.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        if (c >= 0x20 && c != '"' && c != '\\')
        {
            continue;
        }
        out.append(value.data() + run, i - run);
        run = i + 1;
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
                static const char HEX[] = "0123456789abcdef";
                const char escape[] = { '\\', 'u', '0', '0', HEX[c >> 4], HEX[c & 15] };
                out.append(escape, sizeof(escape));
            }
        }
    }
    out.append(value.data() + run, value.size() - run);
    out.push_back('"');
}

void JsonWriteValue(JsonWriter& w, const void* value, const TypeInfo& type)
{
    switch (type.m_Kind)
    {
        case TypeKind::BOOL:
            JsonBool(w, *static_cast<const bool*>(value));
            break;
        case TypeKind::I8:
            JsonInt(w, *static_cast<const i8*>(value));
            break;
        case TypeKind::I16:
            JsonInt(w, *static_cast<const i16*>(value));
            break;
        case TypeKind::I32:
            JsonInt(w, *static_cast<const i32*>(value));
            break;
        case TypeKind::I64:
            JsonInt(w, *static_cast<const i64*>(value));
            break;
        case TypeKind::U8:
            JsonUInt(w, *static_cast<const u8*>(value));
            break;
        case TypeKind::U16:
            JsonUInt(w, *static_cast<const u16*>(value));
            break;
        case TypeKind::U32:
            JsonUInt(w, *static_cast<const u32*>(value));
            break;
        case TypeKind::U64:
            JsonUInt(w, *static_cast<const u64*>(value));
            break;
        case TypeKind::F32:
            JsonF32(w, *static_cast<const f32*>(value));
            break;
        case TypeKind::F64:
            JsonF64(w, *static_cast<const f64*>(value));
            break;
        case TypeKind::STRING:
            JsonString(w, *static_cast<const std::string*>(value));
            break;
        case TypeKind::ENUM:
        {
            const i64 number = ReadEnum(value, type);
            if (const EnumValue* named = FindEnumValue(type, number))
            {
                JsonString(w, named->m_Name);
            }
            else
            {
                JsonInt(w, number);
            }
            break;
        }
        case TypeKind::STRUCT:
            if (type.m_WriteJson && w.m_Options.m_UseFastPaths)
            {
                type.m_WriteJson(w, value, type);
                break;
            }
            JsonBeginObject(w);
            for (u32 i = 0; i < type.m_FieldCount; ++i)
            {
                const FieldInfo& field = type.m_Fields[i];
                if (field.m_Flags & FieldFlags::TRANSIENT)
                {
                    continue;
                }
                JsonKey(w, field.m_Name);
                JsonWriteField(w, value, field);
            }
            JsonEndObject(w);
            break;
        case TypeKind::NONE:
            BeforeValue(w);
            w.m_Out->append("null");
            break;
    }
}

void JsonWriteField(JsonWriter& w, const void* object, const FieldInfo& field)
{
    const char* base = static_cast<const char*>(object) + field.m_Offset;
    switch (field.m_Container)
    {
        case Container::NONE:
            JsonWriteValue(w, base, *field.m_Type);
            break;
        case Container::ARRAY:
            JsonBeginArray(w);
            for (u32 i = 0; i < field.m_Count; ++i)
            {
                JsonWriteValue(w, base + static_cast<size_t>(i) * field.m_ElementSize, *field.m_Type);
            }
            JsonEndArray(w);
            break;
        case Container::VECTOR:
        {
            void* vector = const_cast<char*>(base); // m_Data needs a non-const vector; nothing is modified
            const u64 size = field.m_Vector->m_Size(vector);
            const char* data = static_cast<const char*>(field.m_Vector->m_Data(vector));
            JsonBeginArray(w);
            for (u64 i = 0; i < size; ++i)
            {
                JsonWriteValue(w, data + i * field.m_ElementSize, *field.m_Type);
            }
            JsonEndArray(w);
            break;
        }
    }
}

void WriteJson(std::string& out, const void* object, const TypeInfo& type, const JsonOptions& options)
{
    out.clear();
    JsonWriter writer{ &out, options };
    JsonWriteValue(writer, object, type);
}

// ---------------------------------------------------------------- reader

bool JsonSkipSpace(JsonReader& r)
{
    while (r.m_Pos < r.m_Text.size() && IsSpace(r.m_Text[r.m_Pos]))
    {
        ++r.m_Pos;
    }
    return r.m_Pos < r.m_Text.size();
}

bool JsonExpect(JsonReader& r, char c)
{
    if (JsonSkipSpace(r) && r.m_Text[r.m_Pos] == c)
    {
        ++r.m_Pos;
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

bool JsonPeek(JsonReader& r, char c)
{
    return JsonSkipSpace(r) && r.m_Text[r.m_Pos] == c;
}

bool JsonReadString(JsonReader& r, std::string& value)
{
    if (!JsonSkipSpace(r) || r.m_Text[r.m_Pos] != '"')
    {
        return Fail(r, "expected a string");
    }
    ++r.m_Pos;
    value.clear();
    while (true)
    {
        // Copy the run up to the next quote or backslash in one append.
        size_t stop = r.m_Pos;
        while (stop < r.m_Text.size() && r.m_Text[stop] != '"' && r.m_Text[stop] != '\\')
        {
            ++stop;
        }
        value.append(r.m_Text.data() + r.m_Pos, stop - r.m_Pos);
        r.m_Pos = stop;
        if (r.m_Pos >= r.m_Text.size())
        {
            return Fail(r, "unterminated string");
        }
        if (r.m_Text[r.m_Pos] == '"')
        {
            ++r.m_Pos;
            return true;
        }
        ++r.m_Pos; // backslash
        if (r.m_Pos >= r.m_Text.size())
        {
            return Fail(r, "unterminated string");
        }
        const char e = r.m_Text[r.m_Pos++];
        switch (e)
        {
            case '"':
            case '\\':
            case '/':
                value.push_back(e);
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
                u32 code = 0;
                if (!ReadHex4(r, code))
                {
                    return false;
                }
                if (code >= 0xD800 && code < 0xDC00)
                {
                    u32 low = 0;
                    if (r.m_Text.substr(r.m_Pos, 2) != "\\u")
                    {
                        return Fail(r, "lone surrogate in \\u escape");
                    }
                    r.m_Pos += 2;
                    if (!ReadHex4(r, low) || low < 0xDC00 || low >= 0xE000)
                    {
                        return Fail(r, "bad surrogate pair");
                    }
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                }
                AppendUtf8(value, code);
                break;
            }
            default:
                return Fail(r, "bad escape in string");
        }
    }
}

bool JsonReadKey(JsonReader& r, std::string& key)
{
    return JsonReadString(r, key) && JsonExpect(r, ':');
}

bool JsonReadBool(JsonReader& r, bool& value)
{
    JsonSkipSpace(r);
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

bool JsonReadI64(JsonReader& r, i64& value)
{
    JsonSkipSpace(r);
    const std::string_view span = NumberSpan(r);
    const auto result = std::from_chars(span.data(), span.data() + span.size(), value);
    if (result.ec != std::errc() || result.ptr != span.data() + span.size() || span.empty())
    {
        return Fail(r, result.ec == std::errc::result_out_of_range ? "integer out of range" : "expected an integer");
    }
    r.m_Pos += span.size();
    return true;
}

bool JsonReadU64(JsonReader& r, u64& value)
{
    JsonSkipSpace(r);
    const std::string_view span = NumberSpan(r);
    const auto result = std::from_chars(span.data(), span.data() + span.size(), value);
    if (result.ec != std::errc() || result.ptr != span.data() + span.size() || span.empty())
    {
        return Fail
        (
            r,
            result.ec == std::errc::result_out_of_range ? "integer out of range" : "expected an unsigned integer"
        );
    }
    r.m_Pos += span.size();
    return true;
}

bool JsonReadF64(JsonReader& r, f64& value)
{
    JsonSkipSpace(r);
    if (ReadLiteral(r, "null"))
    {
        value = std::nan("");
        return true;
    }
    const std::string_view span = NumberSpan(r);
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
    r.m_Pos += span.size();
    return true;
}

bool JsonSkipValue(JsonReader& r)
{
    if (!JsonSkipSpace(r))
    {
        return Fail(r, "expected a value");
    }
    const char c = r.m_Text[r.m_Pos];
    if (c == '"')
    {
        return JsonReadString(r, r.m_Scratch);
    }
    if (c == '{' || c == '[')
    {
        if (++r.m_Depth > MAX_DEPTH)
        {
            return Fail(r, "nesting too deep");
        }
        const char close = c == '{' ? '}' : ']';
        ++r.m_Pos;
        bool first = true;
        while (true)
        {
            if (JsonPeek(r, close))
            {
                ++r.m_Pos;
                --r.m_Depth;
                return true;
            }
            if (!first && !JsonExpect(r, ','))
            {
                return false;
            }
            first = false;
            if (c == '{' && !JsonReadKey(r, r.m_Scratch))
            {
                return false;
            }
            if (!JsonSkipValue(r))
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
    return JsonReadF64(r, ignored);
}

bool JsonNextMember(JsonReader& r, bool first)
{
    if (!JsonSkipSpace(r))
    {
        return Fail(r, "unterminated object");
    }
    if (r.m_Text[r.m_Pos] == '}')
    {
        ++r.m_Pos;
        return false;
    }
    if (!first)
    {
        return JsonExpect(r, ',');
    }
    return true;
}

bool JsonReadValue(JsonReader& r, void* value, const TypeInfo& type)
{
    switch (type.m_Kind)
    {
        case TypeKind::BOOL:
            return JsonReadBool(r, *static_cast<bool*>(value));
        case TypeKind::I8:
        case TypeKind::I16:
        case TypeKind::I32:
        case TypeKind::I64:
        {
            i64 number = 0;
            if (!JsonReadI64(r, number))
            {
                return false;
            }
            switch (type.m_Kind)
            {
                case TypeKind::I8:
                    return StoreInt<i8>(r, value, number, INT8_MIN, INT8_MAX);
                case TypeKind::I16:
                    return StoreInt<i16>(r, value, number, INT16_MIN, INT16_MAX);
                case TypeKind::I32:
                    return StoreInt<i32>(r, value, number, INT32_MIN, INT32_MAX);
                default:
                    return StoreInt<i64>(r, value, number, INT64_MIN, INT64_MAX);
            }
        }
        case TypeKind::U8:
        case TypeKind::U16:
        case TypeKind::U32:
        case TypeKind::U64:
        {
            u64 number = 0;
            if (!JsonReadU64(r, number))
            {
                return false;
            }
            switch (type.m_Kind)
            {
                case TypeKind::U8:
                    return StoreUInt<u8>(r, value, number, UINT8_MAX);
                case TypeKind::U16:
                    return StoreUInt<u16>(r, value, number, UINT16_MAX);
                case TypeKind::U32:
                    return StoreUInt<u32>(r, value, number, UINT32_MAX);
                default:
                    return StoreUInt<u64>(r, value, number, UINT64_MAX);
            }
        }
        case TypeKind::F32:
        {
            f64 number = 0;
            if (!JsonReadF64(r, number))
            {
                return false;
            }
            *static_cast<f32*>(value) = static_cast<f32>(number);
            return true;
        }
        case TypeKind::F64:
            return JsonReadF64(r, *static_cast<f64*>(value));
        case TypeKind::STRING:
            return JsonReadString(r, *static_cast<std::string*>(value));
        case TypeKind::ENUM:
        {
            if (JsonPeek(r, '"'))
            {
                if (!JsonReadString(r, r.m_Scratch))
                {
                    return false;
                }
                const EnumValue* named = FindEnumValue(type, r.m_Scratch);
                if (!named)
                {
                    return Fail(r, "unknown enum value name");
                }
                WriteEnum(value, type, named->m_Value);
                return true;
            }
            i64 number = 0;
            if (!JsonReadI64(r, number))
            {
                return false;
            }
            WriteEnum(value, type, number);
            return true;
        }
        case TypeKind::STRUCT:
        {
            if (++r.m_Depth > MAX_DEPTH)
            {
                return Fail(r, "nesting too deep");
            }
            bool ok = true;
            if (type.m_ReadJson && r.m_Options.m_UseFastPaths)
            {
                ok = type.m_ReadJson(r, value, type);
            }
            else
            {
                ok = JsonExpect(r, '{');
                bool first = true;
                while (ok && JsonNextMember(r, first))
                {
                    first = false;
                    if (!JsonReadKey(r, r.m_Scratch))
                    {
                        ok = false;
                        break;
                    }
                    const FieldInfo* field = FindField(type, r.m_Scratch);
                    ok = (!field || (field->m_Flags & FieldFlags::TRANSIENT)) ? JsonSkipValue(r)
                                                                              : JsonReadField(r, value, *field);
                }
                ok = ok && !r.m_Error;
            }
            --r.m_Depth;
            return ok;
        }
        case TypeKind::NONE:
            return JsonSkipValue(r);
    }
    return Fail(r, "unknown type kind");
}

bool JsonReadField(JsonReader& r, void* object, const FieldInfo& field)
{
    char* base = static_cast<char*>(object) + field.m_Offset;
    if (field.m_Container == Container::NONE)
    {
        return JsonReadValue(r, base, *field.m_Type);
    }
    if (!JsonExpect(r, '['))
    {
        return false;
    }
    if (field.m_Container == Container::VECTOR)
    {
        field.m_Vector->m_Resize(base, 0);
    }
    u64 index = 0;
    while (true)
    {
        if (JsonPeek(r, ']'))
        {
            ++r.m_Pos;
            return true;
        }
        if (index > 0 && !JsonExpect(r, ','))
        {
            return false;
        }
        if (field.m_Container == Container::VECTOR)
        {
            field.m_Vector->m_Resize(base, index + 1);  // geometric growth inside std::vector keeps this amortised
            char* data = static_cast<char*>(field.m_Vector->m_Data(base));
            if (!JsonReadValue(r, data + index * field.m_ElementSize, *field.m_Type))
            {
                return false;
            }
        }
        else if (index < field.m_Count)
        {
            if (!JsonReadValue(r, base + index * field.m_ElementSize, *field.m_Type))
            {
                return false;
            }
        }
        else if (!JsonSkipValue(r))  // extra elements of a fixed array are ignored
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
    if (JsonReadValue(reader, object, type) && JsonSkipSpace(reader))
    {
        Fail(reader, "trailing characters after the value");
    }
    if (reader.m_Error)
    {
        result.m_Ok = false;
        result.m_Message = reader.m_Error;
    }
    result.m_Offset = static_cast<u32>(reader.m_Pos);
    return result;
}
}  // namespace reflect
