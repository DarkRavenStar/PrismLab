// engine/reflect/src/CommandLine.cpp
// Command-line parsing driven by the reflected type tables. See reflect/CommandLine.h.
#include <reflect/CommandLine.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace reflect
{
namespace
{
char LowerAscii(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (LowerAscii(a[i]) != LowerAscii(b[i]))
        {
            return false;
        }
    }
    return true;
}

bool IsUpperAscii(char c)
{
    return c >= 'A' && c <= 'Z';
}

std::vector<std::string_view> SplitPath(std::string_view text)
{
    std::vector<std::string_view> parts;
    size_t begin = 0;
    for (size_t i = 0; i <= text.size(); ++i)
    {
        if (i == text.size() || text[i] == '.')
        {
            parts.push_back(text.substr(begin, i - begin));
            begin = i + 1;
        }
    }
    return parts;
}

bool IsSettable(const FieldInfo& field)
{
    return field.m_Container == ContainerKind::NONE && field.m_Type != nullptr && (field.m_Flags & field_flags::TRANSIENT) == 0;
}

// A field located by a flag path: where it lives inside the target object, and its description.
struct FoundField
{
    const FieldInfo* m_Field = nullptr;
    void* m_Address = nullptr;
};

// Walks `path` (kebab-case segments) from `type` at `object`. Null field when a segment does not exist, or the walk ends on
// a struct or an unsupported container.
FoundField ResolvePath(const TypeInfo& type, void* object, std::span<const std::string_view> path, std::string* problem)
{
    if (path.empty())
    {
        *problem = "missing field name";
        return {};
    }
    for (const FieldInfo& field : Fields(type))
    {
        if (FlagNameOfField(field.m_Name) != path[0])
        {
            continue;
        }
        void* address = static_cast<unsigned char*>(object) + field.m_Offset;
        if (field.m_Container != ContainerKind::NONE)
        {
            *problem = std::string("flag for ") + field.m_Name + ": arrays and vectors are not supported";
            return {};
        }
        if (field.m_Type == nullptr)
        {
            *problem = std::string("flag for ") + field.m_Name + ": type not resolved (registry not finalized?)";
            return {};
        }
        if (path.size() > 1)
        {
            if (field.m_Type->m_Kind != TypeKind::STRUCT)
            {
                *problem = std::string(field.m_Name) + " has no sub-fields";
                return {};
            }
            return ResolvePath(*field.m_Type, address, path.subspan(1), problem);
        }
        if (field.m_Type->m_Kind == TypeKind::STRUCT)
        {
            *problem = std::string(field.m_Name) + " is a struct: name one of its fields";
            return {};
        }
        return { &field, address };
    }
    *problem = std::string("unknown field '") + std::string(path[0]) + "' in " + type.m_Name;
    return {};
}

bool ParseBool(std::string_view text, bool* out)
{
    if (EqualsIgnoreCase(text, "true") || text == "1" || EqualsIgnoreCase(text, "on") || EqualsIgnoreCase(text, "yes"))
    {
        *out = true;
        return true;
    }
    if (EqualsIgnoreCase(text, "false") || text == "0" || EqualsIgnoreCase(text, "off") || EqualsIgnoreCase(text, "no"))
    {
        *out = false;
        return true;
    }
    return false;
}

// Attribute value such as "160.0f" as a double (the C++ suffix is ignored).
bool AttributeNumber(const FieldInfo& field, const char* key, double* out)
{
    const Attribute* attribute = FindAttribute(field.m_Attributes, field.m_AttributeCount, key);
    if (attribute == nullptr || attribute->m_Value[0] == '\0')
    {
        return false;
    }
    *out = std::strtod(attribute->m_Value, nullptr);
    return true;
}

bool IsIntegerKind(TypeKind kind)
{
    return kind >= TypeKind::I8 && kind <= TypeKind::U64;
}

bool IsSignedKind(TypeKind kind)
{
    return kind >= TypeKind::I8 && kind <= TypeKind::I64;
}

// Smallest / largest value an integer kind holds, as doubles for the range message and long long / unsigned long long
// comparisons below.
bool FitsInteger(TypeKind kind, u32 size, bool isNegative, unsigned long long magnitude)
{
    const unsigned bits = size * 8;
    if (IsSignedKind(kind))
    {
        const unsigned long long limit = (1ull << (bits - 1)) - (isNegative ? 0ull : 1ull);
        return magnitude <= limit;
    }
    if (isNegative && magnitude != 0)
    {
        return false;
    }
    return bits >= 64 || magnitude < (1ull << bits);
}

bool StoreInteger(void* address, u32 size, long long value)
{
    switch (size)
    {
        case 1:
        {
            const i8 stored = static_cast<i8>(value);
            std::memcpy(address, &stored, sizeof stored);
            return true;
        }
        case 2:
        {
            const i16 stored = static_cast<i16>(value);
            std::memcpy(address, &stored, sizeof stored);
            return true;
        }
        case 4:
        {
            const i32 stored = static_cast<i32>(value);
            std::memcpy(address, &stored, sizeof stored);
            return true;
        }
        case 8:
        {
            const i64 stored = static_cast<i64>(value);
            std::memcpy(address, &stored, sizeof stored);
            return true;
        }
        default:
            return false;
    }
}

// Converts `text` and writes it into the field. On failure writes a one-line reason to `problem`.
bool SetFieldFromText(const FoundField& found, std::string_view text, std::string* problem)
{
    const FieldInfo& field = *found.m_Field;
    const TypeInfo& type = *field.m_Type;
    const std::string valueText(text);  // NUL-terminated for strtod / strtoll
    const std::string label = std::string("value for ") + field.m_Name + ": ";
    double minimum = 0.0;
    double maximum = 0.0;
    const bool hasMinimum = AttributeNumber(field, "min", &minimum);
    const bool hasMaximum = AttributeNumber(field, "max", &maximum);
    auto checkRange = [&](double value) -> bool
    {
        if ((hasMinimum && value < minimum) || (hasMaximum && value > maximum))
        {
            *problem = label + "'" + valueText + "' is outside [" + (hasMinimum ? std::to_string(minimum) : std::string("-inf")) + ", " +
                       (hasMaximum ? std::to_string(maximum) : std::string("inf")) + "]";
            return false;
        }
        return true;
    };
    switch (type.m_Kind)
    {
        case TypeKind::BOOL:
        {
            bool flag = false;
            if (!ParseBool(text, &flag))
            {
                *problem = label + "'" + valueText + "' is not true or false";
                return false;
            }
            const u8 stored = flag ? 1 : 0;
            std::memcpy(found.m_Address, &stored, sizeof stored);
            return true;
        }
        case TypeKind::F32:
        case TypeKind::F64:
        {
            char* end = nullptr;
            errno = 0;
            const double value = std::strtod(valueText.c_str(), &end);
            if (valueText.empty() || end != valueText.c_str() + valueText.size() || errno == ERANGE)
            {
                *problem = label + "'" + valueText + "' is not a number";
                return false;
            }
            if (!checkRange(value))
            {
                return false;
            }
            if (type.m_Kind == TypeKind::F32)
            {
                const f32 stored = static_cast<f32>(value);
                std::memcpy(found.m_Address, &stored, sizeof stored);
            }
            else
            {
                std::memcpy(found.m_Address, &value, sizeof value);
            }
            return true;
        }
        case TypeKind::STRING:
        {
            *static_cast<std::string*>(found.m_Address) = valueText;
            return true;
        }
        case TypeKind::ENUM:
        {
            for (u32 i = 0; i < type.m_EnumValueCount; ++i)
            {
                if (EqualsIgnoreCase(type.m_EnumValues[i].m_Name, text) ||
                    EqualsIgnoreCase(FlagNameOfField(std::string("m_") + type.m_EnumValues[i].m_Name), text))
                {
                    WriteEnum(found.m_Address, type, type.m_EnumValues[i].m_Value);
                    return true;
                }
            }
            char* end = nullptr;
            const long long number = std::strtoll(valueText.c_str(), &end, 10);
            if (!valueText.empty() && end == valueText.c_str() + valueText.size() && FindEnumValue(type, static_cast<i64>(number)))
            {
                WriteEnum(found.m_Address, type, static_cast<i64>(number));
                return true;
            }
            *problem = label + "'" + valueText + "' is not a value of " + type.m_Name;
            return false;
        }
        default:
            break;
    }
    if (IsIntegerKind(type.m_Kind))
    {
        const bool isNegative = !valueText.empty() && valueText[0] == '-';
        char* end = nullptr;
        errno = 0;
        const unsigned long long magnitude = std::strtoull(valueText.c_str() + (isNegative ? 1 : 0), &end, 10);
        if (valueText.size() <= (isNegative ? 1u : 0u) || end != valueText.c_str() + valueText.size() || errno == ERANGE)
        {
            *problem = label + "'" + valueText + "' is not an integer";
            return false;
        }
        if (!FitsInteger(type.m_Kind, type.m_Size, isNegative, magnitude))
        {
            *problem = label + "'" + valueText + "' does not fit " + type.m_Name;
            return false;
        }
        const double asDouble = isNegative ? -static_cast<double>(magnitude) : static_cast<double>(magnitude);
        if (!checkRange(asDouble))
        {
            return false;
        }
        // Unsigned 64-bit values above the signed range keep their bit pattern.
        const long long stored = isNegative ? -static_cast<long long>(magnitude) : static_cast<long long>(magnitude);
        return StoreInteger(found.m_Address, type.m_Size, stored);
    }
    *problem = label + "unsupported type " + type.m_Name;
    return false;
}

void AppendHelp(const TypeInfo& type, const std::string& path, std::string& out)
{
    for (const FieldInfo& field : Fields(type))
    {
        if (!IsSettable(field))
        {
            continue;
        }
        const std::string name = path + "." + FlagNameOfField(field.m_Name);
        if (field.m_Type->m_Kind == TypeKind::STRUCT)
        {
            AppendHelp(*field.m_Type, name, out);
            continue;
        }
        out += "  --" + name + "=<" + field.m_Type->m_Name + ">";
        double minimum = 0.0;
        double maximum = 0.0;
        const bool hasMinimum = AttributeNumber(field, "min", &minimum);
        const bool hasMaximum = AttributeNumber(field, "max", &maximum);
        if (hasMinimum || hasMaximum)
        {
            out += "  [" + (hasMinimum ? std::to_string(minimum) : std::string("-inf")) + " .. " +
                   (hasMaximum ? std::to_string(maximum) : std::string("inf")) + "]";
        }
        const Attribute* tooltip = FindAttribute(field.m_Attributes, field.m_AttributeCount, "tooltip");
        if (tooltip != nullptr && tooltip->m_Value[0] != '\0')
        {
            out += "  ";
            out += tooltip->m_Value;
        }
        out += '\n';
    }
}
}  // namespace

std::string FlagNameOfField(std::string_view fieldName)
{
    if (fieldName.substr(0, 2) == "m_")
    {
        fieldName.remove_prefix(2);
    }
    std::string name;
    for (size_t i = 0; i < fieldName.size(); ++i)
    {
        const char c = fieldName[i];
        if (IsUpperAscii(c) && !name.empty() && name.back() != '-')
        {
            name += '-';
        }
        name += LowerAscii(c);
    }
    return name;
}

CommandLineResult ParseCommandLine
(
    const Registry& registry,
    int argc,
    const char* const* argv,
    std::span<const CommandLineTarget> targets,
    std::span<const CommandLineAlias> aliases
)
{
    CommandLineResult result;
    auto fail = [&](const std::string& message) -> CommandLineResult
    {
        result.m_IsOk = false;
        result.m_Error = message;
        return result;
    };
    for (int i = 1; i < argc; ++i)
    {
        std::string_view argument = argv[i];
        if (argument.substr(0, 2) != "--")
        {
            result.m_Positional.emplace_back(argument);
            continue;
        }
        argument.remove_prefix(2);
        if (argument == "help")
        {
            result.m_WantsHelp = true;
            continue;
        }
        std::string_view name = argument;
        std::string_view value;
        bool hasValue = false;
        const size_t equals = argument.find('=');
        if (equals != std::string_view::npos)
        {
            name = argument.substr(0, equals);
            value = argument.substr(equals + 1);
            hasValue = true;
        }
        for (const CommandLineAlias& alias : aliases)
        {
            if (alias.m_Flag == name)
            {
                name = alias.m_Target;
                break;
            }
        }
        const std::vector<std::string_view> path = SplitPath(name);
        const CommandLineTarget* target = nullptr;
        for (const CommandLineTarget& candidate : targets)
        {
            if (candidate.m_Prefix == path[0])
            {
                target = &candidate;
                break;
            }
        }
        if (target == nullptr || path.size() < 2)
        {
            return fail("unknown flag --" + std::string(name));
        }
        const TypeInfo* type = FindType(registry, target->m_TypeName);
        if (type == nullptr)
        {
            return fail("type " + std::string(target->m_TypeName) + " is not registered");
        }
        std::string problem;
        const FoundField found = ResolvePath(*type, target->m_Object, std::span<const std::string_view>(path).subspan(1), &problem);
        if (found.m_Field == nullptr)
        {
            return fail("--" + std::string(name) + ": " + problem);
        }
        if (!hasValue)
        {
            if (found.m_Field->m_Type->m_Kind == TypeKind::BOOL)
            {
                value = "true";
            }
            else if (i + 1 < argc)
            {
                value = argv[++i];
            }
            else
            {
                return fail("--" + std::string(name) + " needs a value");
            }
        }
        if (!SetFieldFromText(found, value, &problem))
        {
            return fail(problem);
        }
    }
    return result;
}

std::string CommandLineHelp(const Registry& registry, std::span<const CommandLineTarget> targets)
{
    std::string text = "options:\n";
    for (const CommandLineTarget& target : targets)
    {
        const TypeInfo* type = FindType(registry, target.m_TypeName);
        if (type != nullptr)
        {
            AppendHelp(*type, std::string(target.m_Prefix), text);
        }
    }
    text += "  --help  print this list\n";
    return text;
}
}  // namespace reflect
