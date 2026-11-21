// engine/reflect/Registry.cpp
// Type registry: builtin types, registration (hot-reload safe), Finalize (field type resolution and size checks),
// lookups.
#include <cstring>
#include <string>

#include <reflect/Registry.h>

namespace reflect
{
namespace
{
constexpr TypeInfo MakeBuiltinType(const char* name, TypeCode kind, u32 size, u32 align)
{
    TypeInfo type{};
    type.m_Name = name;
    type.m_Namespace = "";
    type.m_Id = TypeIdFromName(name);
    type.m_Type = kind;
    type.m_Size = size;
    type.m_AlignmentBytes = align;
    return type;
}

// Builtin element types, constant data (no mutable global; the registry points at these rows). The names are the ones TypeNameOf<T>() gives (Registry.h), so both variants agree on ids.
constexpr TypeInfo BUILTIN_TYPES[] = {
    MakeBuiltinType("bool", TypeCode::BOOL, sizeof(bool), alignof(bool)),
    MakeBuiltinType("i8", TypeCode::I8, 1, 1),
    MakeBuiltinType("i16", TypeCode::I16, 2, 2),
    MakeBuiltinType("i32", TypeCode::I32, 4, 4),
    MakeBuiltinType("i64", TypeCode::I64, 8, alignof(i64)),
    MakeBuiltinType("u8", TypeCode::U8, 1, 1),
    MakeBuiltinType("u16", TypeCode::U16, 2, 2),
    MakeBuiltinType("u32", TypeCode::U32, 4, 4),
    MakeBuiltinType("u64", TypeCode::U64, 8, alignof(u64)),
    MakeBuiltinType("f32", TypeCode::F32, 4, 4),
    MakeBuiltinType("f64", TypeCode::F64, 8, alignof(f64)),
    MakeBuiltinType("std::string", TypeCode::STRING, sizeof(std::string), alignof(std::string)),
};

const char* IntegerTypeName(bool isSigned, size_t size)
{
    switch (size)
    {
        case 1:
            return isSigned ? "i8" : "u8";
        case 2:
            return isSigned ? "i16" : "u16";
        case 4:
            return isSigned ? "i32" : "u32";
        default:
            return isSigned ? "i64" : "u64";
    }
}

void AddBuiltins(Registry& registry)
{
    for (const TypeInfo& builtin : BUILTIN_TYPES)
    {
        registry.m_TypesById[builtin.m_Id] = &builtin;
    }
    // Spellings a header may use for the builtins (the table variant resolves fields by spelled name).
    struct Alias
    {
        const char* m_Name;
        const char* m_BuiltinName;
    };
    const Alias aliases[] = {
        { "float", "f32" },
        { "double", "f64" },
        { "string", "std::string" },
        { "int8_t", "i8" },
        { "int16_t", "i16" },
        { "int32_t", "i32" },
        { "int64_t", "i64" },
        { "uint8_t", "u8" },
        { "uint16_t", "u16" },
        { "uint32_t", "u32" },
        { "uint64_t", "u64" },
        { "std::int8_t", "i8" },
        { "std::int16_t", "i16" },
        { "std::int32_t", "i32" },
        { "std::int64_t", "i64" },
        { "std::uint8_t", "u8" },
        { "std::uint16_t", "u16" },
        { "std::uint32_t", "u32" },
        { "std::uint64_t", "u64" },
        { "signed char", "i8" },
        { "unsigned char", "u8" },
        { "short", IntegerTypeName(true, sizeof(short)) },
        { "unsigned short", IntegerTypeName(false, sizeof(short)) },
        { "int", IntegerTypeName(true, sizeof(int)) },
        { "unsigned", IntegerTypeName(false, sizeof(unsigned)) },
        { "unsigned int", IntegerTypeName(false, sizeof(unsigned)) },
        { "long", IntegerTypeName(true, sizeof(long)) },
        { "unsigned long", IntegerTypeName(false, sizeof(unsigned long)) },
        { "long long", IntegerTypeName(true, sizeof(long long)) },
        { "unsigned long long", IntegerTypeName(false, sizeof(unsigned long long)) },
    };
    for (const Alias& alias : aliases)
    {
        registry.m_BuiltinIdsByAlias[alias.m_Name] = TypeIdFromName(alias.m_BuiltinName);
    }
}

const TypeInfo* ResolveTypeBySpelledName(const Registry& registry, const TypeInfo& owner, std::string_view spelledName)
{
    if (spelledName.substr(0, 2) == "::")
    {
        return FindType(registry, spelledName.substr(2));
    }
    // Like C++ lookup: the owner's namespace first, then each enclosing one, then the global namespace.
    std::string_view scope = owner.m_Namespace ? owner.m_Namespace : "";
    std::string candidate;
    while (true)
    {
        candidate.assign(scope);
        if (!candidate.empty())
        {
            candidate += "::";
        }
        candidate += spelledName;
        if (const TypeInfo* t = FindType(registry, candidate))
        {
            return t;
        }
        if (scope.empty())
        {
            return nullptr;
        }
        const size_t separatorIndex = scope.rfind("::");
        scope = separatorIndex == std::string_view::npos ? std::string_view() : scope.substr(0, separatorIndex);
    }
}

void AppendError(std::string* errors, const TypeInfo& owner, const FieldInfo& field, const std::string& message)
{
    if (!errors)
    {
        return;
    }
    *errors += owner.m_Name;
    *errors += "::";
    *errors += field.m_Name;
    *errors += ": ";
    *errors += message;
    *errors += '\n';
}
} // namespace

Registry MakeRegistry()
{
    Registry registry;
    AddBuiltins(registry);
    return registry;
}

void AddType(Registry& registry, TypeInfo* type)
{
    auto found = registry.m_TypesById.find(type->m_Id);
    if (found != registry.m_TypesById.end())
    {
        for (TypeInfo*& registeredType : registry.m_Types)
        {
            if (registeredType == found->second)
            {
                registeredType = type; // hot reload: the new module's tables replace the old ones
            }
        }
        found->second = type;
    }
    else
    {
        registry.m_TypesById.emplace(type->m_Id, type);
        registry.m_Types.push_back(type);
    }
    registry.m_IsFinalized = false;
}

void AddRecords(Registry& registry, const Record* records, u32 count)
{
    for (u32 i = 0; i < count; ++i)
    {
        bool wasReplaced = false;
        for (const Record*& record : registry.m_Records)
        {
            if (std::strcmp(record->m_Type, records[i].m_Type) == 0 &&
                std::strcmp(record->m_Name, records[i].m_Name) == 0)
            {
                record = &records[i];
                wasReplaced = true;
            }
        }
        if (!wasReplaced)
        {
            registry.m_Records.push_back(&records[i]);
        }
    }
}

void AddTypedRecords(Registry& registry, const char* kind, const void* rows, u32 count, u32 rowSize)
{
    for (TypedRecords& table : registry.m_TypedRecords)
    {
        if (table.m_Rows == rows)
        {
            table = { kind, rows, count, rowSize };
            return;
        }
    }
    registry.m_TypedRecords.push_back({ kind, rows, count, rowSize });
}

bool FinalizeRegistry(Registry& registry, std::string* errors)
{
    bool isValid = true;
    for (TypeInfo* type : registry.m_Types)
    {
        for (u32 i = 0; i < type->m_FieldCount; ++i)
        {
            FieldInfo& field = type->m_Fields[i];
            const TypeInfo* resolved = field.m_TypeId != 0
                                           ? FindTypeById(registry, field.m_TypeId)
                                           : ResolveTypeBySpelledName(registry, *type, field.m_TypeName);
            field.m_Type = resolved;
            if (!resolved)
            {
                isValid = false;
                AppendError
                (
                    errors,
                    *type,
                    field,
                    std::string("type '") + (field.m_TypeName ? field.m_TypeName : "?") +
                        "' is not reflected (tag it META_STRUCT/META_ENUM, or name the real type of an alias with "
                        "META_PROPERTY(type = ...))"
                );
                continue;
            }
            if (resolved->m_Size != field.m_ElementSize)
            {
                isValid = false;
                AppendError
                (
                    errors,
                    *type,
                    field,
                    "size " + std::to_string(field.m_ElementSize) + " does not match type '" + resolved->m_Name +
                        "' of size " + std::to_string(resolved->m_Size) + " (spelled '" + field.m_TypeName + "')"
                );
            }
            if (field.m_Container == ContainerType::VECTOR && !field.m_VectorOperations)
            {
                isValid = false;
                AppendError(errors, *type, field, "vector field without vector operations");
            }
        }
    }
    registry.m_IsFinalized = isValid;
    return isValid;
}

u64 LayoutHashOf(const TypeInfo& type)
{
    u64 hash = core::LayoutHashBegin(type.m_Size, type.m_AlignmentBytes);
    for (u32 i = 0; i < type.m_FieldCount; ++i)
    {
        const FieldInfo& field = type.m_Fields[i];
        hash = core::LayoutHashField(hash, field.m_Name, field.m_TypeName, field.m_Offset);
    }
    return hash;
}

const TypeInfo* FindType(const Registry& registry, std::string_view qualifiedName)
{
    if (const TypeInfo* t = FindTypeById(registry, TypeIdFromName(qualifiedName)))
    {
        if (std::string_view(t->m_Name) == qualifiedName)
        {
            return t;
        }
    }
    auto alias = registry.m_BuiltinIdsByAlias.find(std::string(qualifiedName));
    return alias != registry.m_BuiltinIdsByAlias.end() ? FindTypeById(registry, alias->second) : nullptr;
}

const TypeInfo* FindTypeById(const Registry& registry, u64 id)
{
    auto found = registry.m_TypesById.find(id);
    return found != registry.m_TypesById.end() ? found->second : nullptr;
}

const FieldInfo* FindField(const TypeInfo& type, std::string_view name)
{
    const u64 nameHash = core::Fnv1a64(name);
    for (u32 i = 0; i < type.m_FieldCount; ++i)
    {
        const FieldInfo& field = type.m_Fields[i];
        if (field.m_NameHash == nameHash && name == field.m_Name)
        {
            return &field;
        }
    }
    return nullptr;
}

const EnumValue* FindEnumValue(const TypeInfo& type, std::string_view name)
{
    for (u32 i = 0; i < type.m_EnumValueCount; ++i)
    {
        if (name == type.m_EnumValues[i].m_Name)
        {
            return &type.m_EnumValues[i];
        }
    }
    return nullptr;
}

const EnumValue* FindEnumValue(const TypeInfo& type, i64 value)
{
    for (u32 i = 0; i < type.m_EnumValueCount; ++i)
    {
        if (type.m_EnumValues[i].m_Value == value)
        {
            return &type.m_EnumValues[i];
        }
    }
    return nullptr;
}

namespace
{
    // ASCII case-insensitive equality: attribute keys are stored as written, and the two tag forms spell them differently
    // (META_PROPERTY(tooltip = ...) lower case, the comment form .Tooltip = ... as the meta::Property member name).
    bool AreKeysEqual(std::string_view a, std::string_view b)
    {
        if (a.size() != b.size())
        {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i)
        {
            const char x = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
            const char y = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
            if (x != y)
            {
                return false;
            }
        }
        return true;
    }
}  // namespace

const Attribute* FindAttribute(const Attribute* attributes, u32 count, std::string_view key)
{
    for (u32 i = 0; i < count; ++i)
    {
        if (AreKeysEqual(key, attributes[i].m_Key))
        {
            return &attributes[i];
        }
    }
    return nullptr;
}

std::vector<const Record*> FindRecords(const Registry& registry, std::string_view kind)
{
    std::vector<const Record*> matchingRecords;
    for (const Record* r : registry.m_Records)
    {
        if (kind == r->m_Type)
        {
            matchingRecords.push_back(r);
        }
    }
    return matchingRecords;
}

std::vector<TypedRecords> FindTypedTables(const Registry& registry, std::string_view kind, u32 rowSize)
{
    std::vector<TypedRecords> tables;
    for (const TypedRecords& table : registry.m_TypedRecords)
    {
        if (kind == table.m_Kind && table.m_RowSize == rowSize)
        {
            tables.push_back(table);
        }
    }
    return tables;
}

const MetaValue* FindEntry(const Record& record, std::string_view key)
{
    for (u32 i = 0; i < record.m_EntryCount; ++i)
    {
        if (key == record.m_Entries[i].m_Key)
        {
            return &record.m_Entries[i];
        }
    }
    return nullptr;
}

i64 ReadEnum(const void* value, const TypeInfo& type)
{
    switch (type.m_Size)
    {
        case 1:
        {
            u8 bits;
            std::memcpy(&bits, value, 1);
            return type.m_IsEnumSigned ? static_cast<i64>(static_cast<i8>(bits)) : static_cast<i64>(bits);
        }
        case 2:
        {
            u16 bits;
            std::memcpy(&bits, value, 2);
            return type.m_IsEnumSigned ? static_cast<i64>(static_cast<i16>(bits)) : static_cast<i64>(bits);
        }
        case 4:
        {
            u32 bits;
            std::memcpy(&bits, value, 4);
            return type.m_IsEnumSigned ? static_cast<i64>(static_cast<i32>(bits)) : static_cast<i64>(bits);
        }
        default:
        {
            i64 bits;
            std::memcpy(&bits, value, 8);
            return bits;
        }
    }
}

void WriteEnum(void* value, const TypeInfo& type, i64 number)
{
    // Little-endian on every target we build for: the low bytes are the value.
    std::memcpy(value, &number, type.m_Size <= 8 ? type.m_Size : 8);
}
} // namespace reflect
