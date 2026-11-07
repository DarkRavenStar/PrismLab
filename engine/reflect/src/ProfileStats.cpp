// engine/reflect/src/ProfileStats.cpp
#include <reflect/ProfileStats.h>

#include <cstring>

#include <profile/Profile.h>

namespace reflect
{
namespace
{
template <typename T>
f64 ReadAs(const void* address)
{
    T value;
    std::memcpy(&value, address, sizeof value);
    return static_cast<f64>(value);
}

// False for kinds that are not numbers.
bool ReadNumber(const void* address, TypeKind kind, f64* out)
{
    switch (kind)
    {
        case TypeKind::BOOL:
            *out = ReadAs<u8>(address) != 0 ? 1.0 : 0.0;
            return true;
        case TypeKind::I8:
            *out = ReadAs<i8>(address);
            return true;
        case TypeKind::I16:
            *out = ReadAs<i16>(address);
            return true;
        case TypeKind::I32:
            *out = ReadAs<i32>(address);
            return true;
        case TypeKind::I64:
            *out = ReadAs<i64>(address);
            return true;
        case TypeKind::U8:
            *out = ReadAs<u8>(address);
            return true;
        case TypeKind::U16:
            *out = ReadAs<u16>(address);
            return true;
        case TypeKind::U32:
            *out = ReadAs<u32>(address);
            return true;
        case TypeKind::U64:
            *out = ReadAs<u64>(address);
            return true;
        case TypeKind::F32:
            *out = ReadAs<f32>(address);
            return true;
        case TypeKind::F64:
            *out = ReadAs<f64>(address);
            return true;
        default:
            return false;
    }
}

const char* NameOf(PlotNames& names, const TypeInfo& type, const FieldInfo& field)
{
    for (size_t i = 0; i < names.m_Fields.size(); ++i)
    {
        if (names.m_Fields[i] == &field)
        {
            return names.m_Names[i].c_str();
        }
    }
    names.m_Fields.push_back(&field);
    names.m_Names.push_back(std::string(type.m_Name) + "." + field.m_Name);
    return names.m_Names.back().c_str();
}
}  // namespace

u32 PlotStats(PlotNames& names, const TypeInfo& type, const void* object)
{
    u32 sent = 0;
    for (const FieldInfo& field : Fields(type))
    {
        if (field.m_Container != ContainerKind::NONE || field.m_Type == nullptr ||
            FindAttribute(field.m_Attributes, field.m_AttributeCount, "plot") == nullptr)
        {
            continue;
        }
        f64 value = 0.0;
        if (!ReadNumber(static_cast<const unsigned char*>(object) + field.m_Offset, field.m_Type->m_Kind, &value))
        {
            continue;
        }
        const char* name = NameOf(names, type, field);
        PROFILE_PLOT(name, value);
        MARK_UNUSED(name);
        MARK_UNUSED(value);
        ++sent;
    }
    return sent;
}
}  // namespace reflect
