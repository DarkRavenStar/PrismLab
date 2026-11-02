// engine/reflect/include/reflect/tmpl.h
// Template variant (b) of the generated reflection: metagen emits one type list per struct, e.g.
//
//   using Desc = reflect::tmpl::Struct<::Transform, "Transform", "", reflect::tmpl::NoAttributes,
//       reflect::tmpl::Field<&::Transform::m_Scale, "m_Scale", offsetof(::Transform, m_Scale), 0, Attrs3>>;
//   reflect::AddType(registry, &reflect::tmpl::TypeStorage<Desc>::INFO);
//
// and the templates here expand it: field tables (element type, container kind, sizes deduced from the member
// pointer; type ids from TypeIdOf<T>), plus per-type JSON writer and reader functions unrolled by fold expressions.
// Included by generated .meta.cpp files only, never by user headers (no header cascade).
// Compare with the table variant (a) in tools/metagen/COMPARISON.md.
#pragma once

#include <array>
#include <cstddef>
#include <limits>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <reflect/json.h>
#include <reflect/reflect.h>
#include <reflect/vector_ops.h>

namespace reflect::tmpl
{
template <size_t N>
struct FixedString
{
    char m_Text[N];

    constexpr FixedString(const char (&text)[N])
    {
        for (size_t i = 0; i < N; ++i)
        {
            m_Text[i] = text[i];
        }
    }

    constexpr std::string_view View() const
    {
        return std::string_view(m_Text, N - 1);
    }
};

struct NoAttributes
{
    static constexpr const Attribute* ITEMS = nullptr;
    static constexpr u32 COUNT = 0;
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

// Element type and container kind of a member type.
template <typename M>
struct Element
{
    using Type = M;
    static constexpr Container CONTAINER = Container::NONE;
    static constexpr u32 COUNT = 1;
};

template <typename E, size_t N>
struct Element<E[N]>
{
    using Type = E;
    static constexpr Container CONTAINER = Container::ARRAY;
    static constexpr u32 COUNT = static_cast<u32>(N);
};

template <typename E, size_t N>
struct Element<std::array<E, N>>
{
    using Type = E;
    static constexpr Container CONTAINER = Container::ARRAY;
    static constexpr u32 COUNT = static_cast<u32>(N);
};

template <typename E, typename A>
struct Element<std::vector<E, A>>
{
    using Type = E;
    static constexpr Container CONTAINER = Container::VECTOR;
    static constexpr u32 COUNT = 1;
};

template <auto POINTER, FixedString NAME, u32 OFFSET, u32 FLAGS = 0, typename ATTRS = NoAttributes>
struct Field
{
    using Traits = MemberPointer<decltype(POINTER)>;
    using Member = typename Traits::MemberType;
    using ElementTraits = Element<Member>;
    using ElementType = typename ElementTraits::Type;

    static constexpr auto MEMBER = POINTER;
    static constexpr u32 FIELD_FLAGS = FLAGS;
    static constexpr std::string_view FIELD_NAME = NAME.View();
    static constexpr u64 NAME_HASH = core::Fnv1a64(NAME.View());

    static constexpr FieldInfo MakeInfo()
    {
        const VectorOps* vectorOps = nullptr;
        if constexpr (ElementTraits::CONTAINER == Container::VECTOR)
        {
            vectorOps = VectorOpsFor<Member>();
        }
        return FieldInfo{
            .m_Name = FIELD_NAME.data(),
            .m_NameHash = NAME_HASH,
            .m_TypeName = TypeNameText<ElementType>::TEXT.data(),
            .m_TypeId = TypeIdOf<ElementType>(),
            .m_Offset = OFFSET,
            .m_ElementSize = static_cast<u32>(sizeof(ElementType)),
            .m_Count = ElementTraits::COUNT,
            .m_Container = ElementTraits::CONTAINER,
            .m_Flags = FLAGS,
            .m_Vector = vectorOps,
            .m_Attributes = ATTRS::ITEMS,
            .m_AttributeCount = ATTRS::COUNT,
            .m_Type = nullptr,
        };
    }
};

template <typename T, FixedString NAME, FixedString NAMESPACE, typename ATTRS, typename... FIELDS>
struct Struct
{
};

template <auto VALUE, FixedString NAME>
struct Value
{
    static constexpr EnumValue Make()
    {
        return { NAME.View().data(), static_cast<i64>(VALUE) };
    }
};

template <typename E, FixedString NAME, FixedString NAMESPACE, typename ATTRS, typename... VALUES>
struct Enum
{
};

// ---- per-element JSON code, chosen at compile time ----

template <typename E>
void WriteElement(JsonWriter& writer, const E& value, const TypeInfo* type)
{
    if constexpr (std::is_same_v<E, bool>)
    {
        JsonBool(writer, value);
    }
    else if constexpr (std::is_same_v<E, f32>)
    {
        JsonF32(writer, value);
    }
    else if constexpr (std::is_same_v<E, f64>)
    {
        JsonF64(writer, value);
    }
    else if constexpr (std::is_integral_v<E> && std::is_signed_v<E>)
    {
        JsonInt(writer, value);
    }
    else if constexpr (std::is_integral_v<E>)
    {
        JsonUInt(writer, value);
    }
    else if constexpr (std::is_same_v<E, std::string>)
    {
        JsonString(writer, value);
    }
    else
    {
        JsonWriteValue(writer, &value, *type); // enum or struct: through its TypeInfo (fast path when generated)
    }
}

template <typename E>
bool ReadElement(JsonReader& reader, E& value, const TypeInfo* type)
{
    if constexpr (std::is_same_v<E, bool>)
    {
        return JsonReadBool(reader, value);
    }
    else if constexpr (std::is_floating_point_v<E>)
    {
        f64 number = 0;
        if (!JsonReadF64(reader, number))
        {
            return false;
        }
        value = static_cast<E>(number);
        return true;
    }
    else if constexpr (std::is_integral_v<E> && std::is_signed_v<E>)
    {
        i64 number = 0;
        if (!JsonReadI64(reader, number))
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
        if (!JsonReadU64(reader, number))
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
        return JsonReadString(reader, value);
    }
    else
    {
        return JsonReadValue(reader, &value, *type);
    }
}

template <typename M>
void WriteMember(JsonWriter& writer, const M& member, const TypeInfo* type)
{
    using Traits = Element<M>;
    if constexpr (Traits::CONTAINER == Container::NONE)
    {
        WriteElement(writer, member, type);
    }
    else
    {
        JsonBeginArray(writer);
        for (const auto& element : member)
        {
            WriteElement(writer, element, type);
        }
        JsonEndArray(writer);
    }
}

template <typename M>
bool ReadMember(JsonReader& reader, M& member, const TypeInfo* type)
{
    using Traits = Element<M>;
    if constexpr (Traits::CONTAINER == Container::NONE)
    {
        return ReadElement(reader, member, type);
    }
    else
    {
        if (!JsonExpect(reader, '['))
        {
            return false;
        }
        size_t index = 0;
        if constexpr (Traits::CONTAINER == Container::VECTOR)
        {
            member.clear();
        }
        bool first = true;
        while (true)
        {
            if (JsonPeek(reader, ']'))
            {
                ++reader.m_Pos;
                return true;
            }
            if (!first && !JsonExpect(reader, ','))
            {
                return false;
            }
            first = false;
            if constexpr (Traits::CONTAINER == Container::VECTOR)
            {
                member.emplace_back();
                if (!ReadElement(reader, member.back(), type))
                {
                    return false;
                }
            }
            else if (index < Traits::COUNT)
            {
                if (!ReadElement(reader, member[index], type))
                {
                    return false;
                }
            }
            else if (!JsonSkipValue(reader)) // extra elements of a fixed array are ignored
            {
                return false;
            }
            ++index;
        }
    }
}

template <typename Desc>
struct TypeStorage;

template <typename T, FixedString NAME, FixedString NAMESPACE, typename ATTRS, typename... FIELDS>
struct TypeStorage<Struct<T, NAME, NAMESPACE, ATTRS, FIELDS...>>
{
    static constexpr size_t FIELD_COUNT = sizeof...(FIELDS);
    using FieldTuple = std::tuple<FIELDS...>;

    template <typename F>
    static void WriteField(JsonWriter& writer, const T& object, const FieldInfo& info)
    {
        if constexpr ((F::FIELD_FLAGS & FieldFlags::TRANSIENT) == 0)
        {
            JsonKey(writer, F::FIELD_NAME);
            WriteMember(writer, object.*F::MEMBER, info.m_Type);
        }
    }

    template <size_t... I>
    static void WriteFields(JsonWriter& writer, const T& object, const TypeInfo& type, std::index_sequence<I...>)
    {
        (WriteField<std::tuple_element_t<I, FieldTuple>>(writer, object, type.m_Fields[I]), ...);
    }

    static void WriteJson(JsonWriter& writer, const void* object, const TypeInfo& type)
    {
        JsonBeginObject(writer);
        WriteFields(writer, *static_cast<const T*>(object), type, std::make_index_sequence<FIELD_COUNT>());
        JsonEndObject(writer);
    }

    template <typename F>
    static bool TryReadField(JsonReader& reader, T& object, u64 keyHash, const FieldInfo& info)
    {
        if (keyHash != F::NAME_HASH || reader.m_Scratch != F::FIELD_NAME)
        {
            return false;
        }
        if constexpr ((F::FIELD_FLAGS & FieldFlags::TRANSIENT) != 0)
        {
            JsonSkipValue(reader);
        }
        else
        {
            ReadMember(reader, object.*F::MEMBER, info.m_Type);
        }
        return true;
    }

    template <size_t... I>
    static bool ReadField(JsonReader& reader, T& object, u64 keyHash, const TypeInfo& type, std::index_sequence<I...>)
    {
        bool handled = false;
        ((handled =
              handled || TryReadField<std::tuple_element_t<I, FieldTuple>>(reader, object, keyHash, type.m_Fields[I])),
         ...);
        return handled;
    }

    static bool ReadJson(JsonReader& reader, void* object, const TypeInfo& type)
    {
        if (!JsonExpect(reader, '{'))
        {
            return false;
        }
        T& target = *static_cast<T*>(object);
        bool first = true;
        while (JsonNextMember(reader, first))
        {
            first = false;
            if (!JsonReadKey(reader, reader.m_Scratch))
            {
                return false;
            }
            const u64 keyHash = core::Fnv1a64(reader.m_Scratch);
            if (!ReadField(reader, target, keyHash, type, std::make_index_sequence<FIELD_COUNT>()) &&
                !JsonSkipValue(reader))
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

    static inline FieldInfo FIELD_TABLE[FIELD_COUNT > 0 ? FIELD_COUNT : 1] = { FIELDS::MakeInfo()... };

    static inline TypeInfo INFO = {
        .m_Name = NAME.View().data(),
        .m_Namespace = NAMESPACE.View().data(),
        .m_Id = TypeIdFromName(NAME.View()),
        .m_Kind = TypeKind::STRUCT,
        .m_Size = static_cast<u32>(sizeof(T)),
        .m_Align = static_cast<u32>(alignof(T)),
        .m_Fields = FIELD_TABLE,
        .m_FieldCount = static_cast<u32>(FIELD_COUNT),
        .m_Values = nullptr,
        .m_ValueCount = 0,
        .m_EnumSigned = false,
        .m_Attributes = ATTRS::ITEMS,
        .m_AttributeCount = ATTRS::COUNT,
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
        .m_Kind = TypeKind::ENUM,
        .m_Size = static_cast<u32>(sizeof(E)),
        .m_Align = static_cast<u32>(alignof(E)),
        .m_Fields = nullptr,
        .m_FieldCount = 0,
        .m_Values = VALUE_TABLE,
        .m_ValueCount = static_cast<u32>(VALUE_COUNT),
        .m_EnumSigned = std::is_signed_v<std::underlying_type_t<E>>,
        .m_Attributes = ATTRS::ITEMS,
        .m_AttributeCount = ATTRS::COUNT,
        .m_WriteJson = nullptr,
        .m_ReadJson = nullptr,
        .m_SourceFile = nullptr,
    };

    static_assert(TypeNameOf<E>() == NAME.View(), "metagen type name differs from the compiler's type name");
};
} // namespace reflect::tmpl
