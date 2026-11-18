// engine/reflect/TemplateReflection.h
// Template variant (b) of the generated reflection: metagen emits one type list per struct, e.g.
//
//   using Desc = reflect::tmpl::Struct<::Transform, "Transform", "", reflect::tmpl::NoAttributes,
//       reflect::tmpl::Field<&::Transform::m_Scale, "m_Scale", offsetof(::Transform, m_Scale), 0, Attrs3>>;
//   reflect::AddType(registry, &reflect::tmpl::TypeStorage<Desc>::INFO);
//
// and the templates here expand it: field tables (element type, container kind, sizes deduced from the member
// pointer; type ids from TypeIdOf<T>), plus per-type JSON writer and reader functions unrolled by fold expressions.
// Included by generated .meta.cpp files only, never by user headers (no header cascade).
// Compare with the table variant (a) in tools/metagen/RUNTIME_VARIANTS.md.
#pragma once

#include <array>
#include <cstddef>
#include <limits>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <reflect/Json.h>
#include <reflect/Registry.h>
#include <reflect/VectorOperations.h>

namespace reflect::tmpl
{
template <size_t Size>
struct FixedString
{
    char m_Text[Size];

    constexpr FixedString(const char (&text)[Size])
    {
        for (size_t i = 0; i < Size; ++i)
        {
            m_Text[i] = text[i];
        }
    }

    constexpr std::string_view View() const
    {
        return std::string_view(m_Text, Size - 1);
    }
};

struct NoAttributes
{
    static constexpr const Attribute* ITEMS = nullptr;
    static constexpr u32 STRING_COUNT = 0;
};

template <typename Pointer>
struct MemberPointer;

template <typename Owner, typename Member>
struct MemberPointer<Member Owner::*>
{
    using OwnerType = Owner;
    using MemberType = Member;
};

// NUL-terminated copy of TypeNameOf<T>() (the view points into a longer compiler signature).
template <typename T>
struct TypeNameText
{
    static constexpr std::string_view VIEW = TypeNameOf<T>();
    static constexpr std::array<char, VIEW.size() + 1> TEXT = []
    {
        std::array<char, VIEW.size() + 1> text{};
        for (size_t i = 0; i < VIEW.size(); ++i)
        {
            text[i] = VIEW[i];
        }
        return text;
    }();
};

// ContainerTraits type and container kind of a member type.
template <typename T>
struct ContainerTraits
{
    using Type = T;
    static constexpr ContainerType CONTAINER = ContainerType::NONE;
    static constexpr u32 STRING_COUNT = 1;
};

template <typename T, size_t Count>
struct ContainerTraits<T[Count]>
{
    using Type = T;
    static constexpr ContainerType CONTAINER = ContainerType::ARRAY;
    static constexpr u32 STRING_COUNT = static_cast<u32>(Count);
};

template <typename E, size_t N>
struct ContainerTraits<std::array<E, N>>
{
    using Type = E;
    static constexpr ContainerType CONTAINER = ContainerType::ARRAY;
    static constexpr u32 STRING_COUNT = static_cast<u32>(N);
};

template <typename E, typename Allocator>
struct ContainerTraits<std::vector<E, Allocator>>
{
    using Type = E;
    static constexpr ContainerType CONTAINER = ContainerType::VECTOR;
    static constexpr u32 STRING_COUNT = 1;
};

template <auto Pointer, FixedString Name, u32 Offset, u32 Flags = 0, typename Attributes = NoAttributes>
struct Field
{
    using MemberPointerTraits = MemberPointer<decltype(Pointer)>;
    using Member = typename MemberPointerTraits::MemberType;
    using ElementTraits = ContainerTraits<Member>;
    using ElementType = typename ElementTraits::Type;

    static constexpr auto MEMBER_POINTER = Pointer;
    static constexpr u32 FIELD_FLAGS = Flags;
    static constexpr std::string_view FIELD_NAME = Name.View();
    static constexpr u64 NAME_HASH = core::Fnv1a64(Name.View());

    static constexpr FieldInfo MakeInfo()
    {
        const VectorOperations* vectorOps = nullptr;
        if constexpr (ElementTraits::CONTAINER == ContainerType::VECTOR)
        {
            vectorOps = VectorOperationsFor<Member>();
        }
        return FieldInfo{
            .m_Name = FIELD_NAME.data(),
            .m_NameHash = NAME_HASH,
            .m_TypeName = TypeNameText<ElementType>::TEXT.data(),
            .m_TypeId = TypeIdOf<ElementType>(),
            .m_Offset = Offset,
            .m_ElementSize = static_cast<u32>(sizeof(ElementType)),
            .m_Count = ElementTraits::STRING_COUNT,
            .m_Container = ElementTraits::CONTAINER,
            .m_Flags = Flags,
            .m_VectorOperations = vectorOps,
            .m_Attributes = Attributes::ITEMS,
            .m_AttributeCount = Attributes::STRING_COUNT,
            .m_Type = nullptr,
        };
    }
};

template <typename T, FixedString NAME, FixedString Namespace, typename ATTRS, typename... Fields>
struct Struct
{
};

template <auto EnumeratorValue, FixedString NAME>
struct Enumerator
{
    static constexpr EnumValue Make()
    {
        return { NAME.View().data(), static_cast<i64>(EnumeratorValue) };
    }
};

template <typename E, FixedString NAME, FixedString NAMESPACE, typename ATTRS, typename... Values>
struct Enum
{
};

// ---- per-element JSON code, chosen at compile time ----

template <typename E>
void WriteElement(JsonWriter& writer, const E& value, const TypeInfo* type)
{
    if constexpr (std::is_same_v<E, bool>)
    {
        WriteJsonBool(writer, value);
    }
    else if constexpr (std::is_same_v<E, f32>)
    {
        WriteJsonF32(writer, value);
    }
    else if constexpr (std::is_same_v<E, f64>)
    {
        WriteJsonF64(writer, value);
    }
    else if constexpr (std::is_integral_v<E> && std::is_signed_v<E>)
    {
        WriteJsonI64(writer, value);
    }
    else if constexpr (std::is_integral_v<E>)
    {
        WriteJsonU64(writer, value);
    }
    else if constexpr (std::is_same_v<E, std::string>)
    {
        WriteJsonString(writer, value);
    }
    else
    {
        WriteJsonValue(writer, &value, *type); // enum or struct: through its TypeInfo (fast path when generated)
    }
}

template <typename E>
bool ReadElement(JsonReader& reader, E& value, const TypeInfo* type)
{
    if constexpr (std::is_same_v<E, bool>)
    {
        return ReadJsonBool(reader, value);
    }
    else if constexpr (std::is_floating_point_v<E>)
    {
        f64 number = 0;
        if (!ReadJsonF64(reader, number))
        {
            return false;
        }
        value = static_cast<E>(number);
        return true;
    }
    else if constexpr (std::is_integral_v<E> && std::is_signed_v<E>)
    {
        i64 number = 0;
        if (!ReadJsonI64(reader, number))
        {
            return false;
        }
        if (number < static_cast<i64>(std::numeric_limits<E>::min()) ||
            number > static_cast<i64>(std::numeric_limits<E>::max()))
        {
            reader.m_Error = "integer out of range";
            return false;
        }
        value = static_cast<E>(number);
        return true;
    }
    else if constexpr (std::is_integral_v<E>)
    {
        u64 number = 0;
        if (!ReadJsonU64(reader, number))
        {
            return false;
        }
        if (number > static_cast<u64>(std::numeric_limits<E>::max()))
        {
            reader.m_Error = "integer out of range";
            return false;
        }
        value = static_cast<E>(number);
        return true;
    }
    else if constexpr (std::is_same_v<E, std::string>)
    {
        return ReadJsonString(reader, value);
    }
    else
    {
        return ReadJsonValue(reader, &value, *type);
    }
}

template <typename M>
void WriteMember(JsonWriter& writer, const M& member, const TypeInfo* type)
{
    using MemberPointerTraits = ContainerTraits<M>;
    if constexpr (MemberPointerTraits::CONTAINER == ContainerType::NONE)
    {
        WriteElement(writer, member, type);
    }
    else
    {
        BeginJsonArray(writer);
        for (const auto& element : member)
        {
            WriteElement(writer, element, type);
        }
        EndJsonArray(writer);
    }
}

template <typename M>
bool ReadMember(JsonReader& reader, M& member, const TypeInfo* type)
{
    using MemberPointerTraits = ContainerTraits<M>;
    if constexpr (MemberPointerTraits::CONTAINER == ContainerType::NONE)
    {
        return ReadElement(reader, member, type);
    }
    else
    {
        if (!ExpectJsonCharacter(reader, '['))
        {
            return false;
        }
        size_t index = 0;
        if constexpr (MemberPointerTraits::CONTAINER == ContainerType::VECTOR)
        {
            member.clear();
        }
        bool isFirst = true;
        while (true)
        {
            if (PeekJsonCharacter(reader, ']'))
            {
                ++reader.m_Position;
                return true;
            }
            if (!isFirst && !ExpectJsonCharacter(reader, ','))
            {
                return false;
            }
            isFirst = false;
            if constexpr (MemberPointerTraits::CONTAINER == ContainerType::VECTOR)
            {
                member.emplace_back();
                if (!ReadElement(reader, member.back(), type))
                {
                    return false;
                }
            }
            else if (index < MemberPointerTraits::STRING_COUNT)
            {
                if (!ReadElement(reader, member[index], type))
                {
                    return false;
                }
            }
            else if (!SkipJsonValue(reader)) // extra elements of a fixed array are ignored
            {
                return false;
            }
            ++index;
        }
    }
}

template <typename Desc>
struct TypeStorage;

template <typename T, FixedString NAME, FixedString NAMESPACE, typename ATTRS, typename... SURFACE_FIELD_NAMES>
struct TypeStorage<Struct<T, NAME, NAMESPACE, ATTRS, SURFACE_FIELD_NAMES...>>
{
    static constexpr size_t FIELD_COUNT = sizeof...(SURFACE_FIELD_NAMES);
    using FieldTuple = std::tuple<SURFACE_FIELD_NAMES...>;

    template <typename FieldDesc>
    static void WriteField(JsonWriter& writer, const T& object, const FieldInfo& info)
    {
        if constexpr ((FieldDesc::FIELD_FLAGS & field_flags::TRANSIENT) == 0)
        {
            WriteJsonKey(writer, FieldDesc::FIELD_NAME);
            WriteMember(writer, object.*FieldDesc::MEMBER_POINTER, info.m_Type);
        }
    }

    template <size_t... Indices>
    static void WriteFields(JsonWriter& writer, const T& object, const TypeInfo& type, std::index_sequence<Indices...>)
    {
        (WriteField<std::tuple_element_t<Indices, FieldTuple>>(writer, object, type.m_Fields[Indices]), ...);
    }

    static void WriteJson(JsonWriter& writer, const void* object, const TypeInfo& type)
    {
        BeginJsonObject(writer);
        WriteFields(writer, *static_cast<const T*>(object), type, std::make_index_sequence<FIELD_COUNT>());
        EndJsonObject(writer);
    }

    template <typename FieldDesc>
    static bool TryReadField(JsonReader& reader, T& object, u64 keyHash, const FieldInfo& info)
    {
        if (keyHash != FieldDesc::NAME_HASH || reader.m_KeyBuffer != FieldDesc::FIELD_NAME)
        {
            return false;
        }
        if constexpr ((FieldDesc::FIELD_FLAGS & field_flags::TRANSIENT) != 0)
        {
            SkipJsonValue(reader);
        }
        else
        {
            ReadMember(reader, object.*FieldDesc::MEMBER_POINTER, info.m_Type);
        }
        return true;
    }

    template <size_t... Indices>
    static bool
    ReadMatchingField(JsonReader& reader, T& object, [[maybe_unused]] u64 keyHash, [[maybe_unused]] const TypeInfo& type, std::index_sequence<Indices...>)
    {
        bool wasHandled = false;
        ((wasHandled =
              wasHandled ||
              TryReadField<std::tuple_element_t<Indices, FieldTuple>>(reader, object, keyHash, type.m_Fields[Indices])),
         ...);
        return wasHandled;
    }

    static bool ReadJson(JsonReader& reader, void* object, const TypeInfo& type)
    {
        if (!ExpectJsonCharacter(reader, '{'))
        {
            return false;
        }
        T& target = *static_cast<T*>(object);
        bool first = true;
        while (AdvanceToNextJsonMember(reader, first))
        {
            first = false;
            if (!ReadJsonKey(reader, reader.m_KeyBuffer))
            {
                return false;
            }
            const u64 keyHash = core::Fnv1a64(reader.m_KeyBuffer);
            if (!ReadMatchingField(reader, target, keyHash, type, std::make_index_sequence<FIELD_COUNT>()) &&
                !SkipJsonValue(reader))
            {
                return false;
            }
            if (reader.m_Error)
            {
                return false;
            }
        }
        return reader.m_Error == nullptr;
    }

    static inline FieldInfo FIELD_TABLE[FIELD_COUNT > 0 ? FIELD_COUNT : 1] = { SURFACE_FIELD_NAMES::MakeInfo()... };

    static inline TypeInfo INFO = {
        .m_Name = NAME.View().data(),
        .m_Namespace = NAMESPACE.View().data(),
        .m_Id = TypeIdFromName(NAME.View()),
        .m_Type = TypeCode::STRUCT,
        .m_Size = static_cast<u32>(sizeof(T)),
        .m_AlignmentBytes = static_cast<u32>(alignof(T)),
        .m_Fields = FIELD_TABLE,
        .m_FieldCount = static_cast<u32>(FIELD_COUNT),
        .m_EnumValues = nullptr,
        .m_EnumValueCount = 0,
        .m_IsEnumSigned = false,
        .m_Attributes = ATTRS::ITEMS,
        .m_AttributeCount = ATTRS::STRING_COUNT,
        .m_WriteJson = &WriteJson,
        .m_ReadJson = &ReadJson,
        .m_SourceFile = nullptr,
    };

    // The qualified name metagen read must be the name the compiler gives T, or ids would not match.
    static_assert(TypeNameOf<T>() == NAME.View(), "metagen type name differs from the compiler's type name");
};

template <typename E, FixedString NAME, FixedString NAMESPACE, typename ATTRS, typename... VALUES>
struct TypeStorage<Enum<E, NAME, NAMESPACE, ATTRS, VALUES...>>
{
    static constexpr size_t VALUE_COUNT = sizeof...(VALUES);
    static inline const EnumValue VALUE_TABLE[VALUE_COUNT > 0 ? VALUE_COUNT : 1] = { VALUES::Make()... };

    static inline TypeInfo INFO = {
        .m_Name = NAME.View().data(),
        .m_Namespace = NAMESPACE.View().data(),
        .m_Id = TypeIdFromName(NAME.View()),
        .m_Type = TypeCode::ENUM,
        .m_Size = static_cast<u32>(sizeof(E)),
        .m_AlignmentBytes = static_cast<u32>(alignof(E)),
        .m_Fields = nullptr,
        .m_FieldCount = 0,
        .m_EnumValues = VALUE_TABLE,
        .m_EnumValueCount = static_cast<u32>(VALUE_COUNT),
        .m_IsEnumSigned = std::is_signed_v<std::underlying_type_t<E>>,
        .m_Attributes = ATTRS::ITEMS,
        .m_AttributeCount = ATTRS::STRING_COUNT,
        .m_WriteJson = nullptr,
        .m_ReadJson = nullptr,
        .m_SourceFile = nullptr,
    };

    static_assert(TypeNameOf<E>() == NAME.View(), "metagen type name differs from the compiler's type name");
};
} // namespace reflect::tmpl
