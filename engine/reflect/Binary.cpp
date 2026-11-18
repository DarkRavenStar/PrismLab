// engine/reflect/Binary.cpp
// Binary writer and reader over reflected types. The writer emits one schema block (every struct and enum reachable
// from the root) and then the values with no per-value tags. The reader parses the schema, binds each stored field to
// the current FieldInfo by name hash, and walks the values. Every length in the input is checked against the bytes
// that remain, so corrupt data ends in a status instead of a crash.
#include <bit>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>

#include <core/Hash.h>
#include <reflect/Binary.h>

namespace
{
    using reflect::BinaryStatus;
    using reflect::ContainerKind;
    using reflect::FieldInfo;
    using reflect::TypeInfo;
    using reflect::TypeKind;

    static_assert(std::endian::native == std::endian::little, "the format stores values as they are in memory");

    // TypeKind and ContainerKind numbers are stored in files: new values may only be appended.
    static_assert(static_cast<u8>(TypeKind::STRING) == 12 && static_cast<u8>(TypeKind::ENUM) == 13);
    static_assert(static_cast<u8>(TypeKind::STRUCT) == 14);
    static_assert(static_cast<u8>(ContainerKind::ARRAY) == 1 && static_cast<u8>(ContainerKind::VECTOR) == 2);

    constexpr u32 MAX_NESTING_DEPTH = 256;  // the same guard as the JSON reader
    constexpr u32 MAX_VARINT_BYTES = 10;  // a u64 in 7-bit groups
    constexpr u32 VARINT_PAYLOAD_BITS = 7;
    constexpr u8 VARINT_PAYLOAD_MASK = 0x7F;
    constexpr u8 VARINT_CONTINUE_BIT = 0x80;
    constexpr u64 MINIMUM_OUTPUT_CAPACITY = 256;
    constexpr u64 MAX_ZERO_WIRE_ELEMENTS = 1ull << 24;  // elements of an empty struct cost no bytes, so nothing else bounds them
    // A vector read from a file never allocates more local bytes than this. The wire bounds above count wire elements
    // and wire bytes; a small or empty wire element can stand for a large local one (a 1 KiB struct times 2^24 is 16 GiB
    // from a file of a few dozen bytes), so the local size needs its own bound. 1 GiB is far above any document vector.
    constexpr u64 MAX_VECTOR_LOCAL_BYTES = 1ull << 30;
    constexpr u64 SATURATED_BYTES = ~0ull;
    constexpr f64 TWO_POW_64 = 18446744073709551616.0;

    constexpr u32 HEADER_OFFSET_FORMAT_VERSION = 4;
    constexpr u32 HEADER_OFFSET_RESERVED = 6;
    constexpr u32 HEADER_OFFSET_DOCUMENT_VERSION = 8;
    constexpr u32 HEADER_OFFSET_SCHEMA_BYTES = 12;
    constexpr u32 HEADER_OFFSET_ROOT_TYPE_ID = 16;
    constexpr u32 HEADER_OFFSET_PAYLOAD_BYTES = 24;
    static_assert(HEADER_OFFSET_PAYLOAD_BYTES + sizeof(u64) == reflect::BINARY_HEADER_BYTES);

    bool IsNumberKind(TypeKind kind)
    {
        return kind >= TypeKind::I8 && kind <= TypeKind::F64;
    }

    bool IsIntegerKind(TypeKind kind)
    {
        return kind >= TypeKind::I8 && kind <= TypeKind::U64;
    }

    bool HasTypeIndex(TypeKind kind)
    {
        return kind == TypeKind::STRUCT || kind == TypeKind::ENUM;
    }

    u32 GetScalarBytes(TypeKind kind)
    {
        switch (kind)
        {
            case TypeKind::BOOL:
            case TypeKind::I8:
            case TypeKind::U8:
                return 1;
            case TypeKind::I16:
            case TypeKind::U16:
                return 2;
            case TypeKind::I32:
            case TypeKind::U32:
            case TypeKind::F32:
                return 4;
            case TypeKind::I64:
            case TypeKind::U64:
            case TypeKind::F64:
                return 8;
            default:
                return 0;
        }
    }

    // ---------------------------------------------------------------- writer

    struct WriteState
    {
        core::Array<u8>* m_Output = nullptr;
        core::Array<const TypeInfo*>* m_PackedStructs = nullptr;  // structs whose memory equals their stored form
        bool m_IsOutOfMemory = false;
    };

    // Extends the output by `bytes` and returns where to write them, or nullptr when out of memory.
    u8* ExtendOutput(WriteState& writer, u64 bytes)
    {
        core::Array<u8>& output = *writer.m_Output;
        const u64 newCount = output.m_Count + bytes;

        if (newCount > output.m_Capacity)
        {
            u64 capacity = output.m_Capacity * 2;
            capacity = capacity < newCount ? newCount : capacity;
            capacity = capacity < MINIMUM_OUTPUT_CAPACITY ? MINIMUM_OUTPUT_CAPACITY : capacity;

            if (!core::Reserve(output, capacity))
            {
                writer.m_IsOutOfMemory = true;
                return nullptr;
            }
        }

        u8* target = output.m_Items + output.m_Count;
        output.m_Count = newCount;
        return target;
    }

    void AppendBytes(WriteState& writer, const void* data, u64 bytes)
    {
        if (u8* target = ExtendOutput(writer, bytes))
        {
            std::memcpy(target, data, static_cast<size_t>(bytes));
        }
    }

    void AppendU8(WriteState& writer, u8 value)
    {
        AppendBytes(writer, &value, sizeof(value));
    }

    void AppendU64(WriteState& writer, u64 value)
    {
        AppendBytes(writer, &value, sizeof(value));
    }

    void AppendVarint(WriteState& writer, u64 value)
    {
        u8 encoded[MAX_VARINT_BYTES];
        u32 length = 0;

        while (value > VARINT_PAYLOAD_MASK)
        {
            encoded[length++] = static_cast<u8>((value & VARINT_PAYLOAD_MASK) | VARINT_CONTINUE_BIT);
            value >>= VARINT_PAYLOAD_BITS;
        }

        encoded[length++] = static_cast<u8>(value);
        AppendBytes(writer, encoded, length);
    }

    bool IsStoredAsInMemory(const TypeInfo& type);

    // True when the struct's memory is exactly its stored form, so a run of them can be copied in one call.
    bool IsPackedStruct(const TypeInfo& type)
    {
        if (type.m_Kind != TypeKind::STRUCT || type.m_FieldCount == 0)
        {
            return false;
        }

        u32 expectedOffset = 0;

        for (u32 i = 0; i < type.m_FieldCount; ++i)
        {
            const FieldInfo& field = type.m_Fields[i];
            const bool isTransient = (field.m_Flags & reflect::field_flags::TRANSIENT) != 0;

            if (isTransient || field.m_Container == ContainerKind::VECTOR || field.m_Offset != expectedOffset)
            {
                return false;
            }

            if (!IsStoredAsInMemory(*field.m_Type) || field.m_ElementSize != field.m_Type->m_Size)
            {
                return false;
            }

            expectedOffset += field.m_ElementSize * (field.m_Container == ContainerKind::ARRAY ? field.m_Count : 1);
        }

        return expectedOffset == type.m_Size;
    }

    bool IsStoredAsInMemory(const TypeInfo& type)
    {
        switch (type.m_Kind)
        {
            case TypeKind::NONE:
            case TypeKind::STRING:
                return false;
            case TypeKind::STRUCT:
                return IsPackedStruct(type);
            default:
                return true;
        }
    }

    bool ContainsType(const core::Array<const TypeInfo*>& types, const TypeInfo* type)
    {
        for (const TypeInfo* candidate : types)
        {
            if (candidate == type)
            {
                return true;
            }
        }

        return false;
    }

    u32 FindTypeIndex(const core::Array<const TypeInfo*>& types, const TypeInfo* type)
    {
        for (u32 i = 0; i < types.m_Count; ++i)
        {
            if (types.m_Items[i] == type)
            {
                return i;
            }
        }

        return 0;
    }

    // Lists every struct and enum reachable from `type` once; a type reached again (recursive vectors) stops the walk.
    bool CollectTypes(
        core::Array<const TypeInfo*>& types,
        core::Array<const TypeInfo*>& packedStructs,
        const TypeInfo& type
    )
    {
        if (!HasTypeIndex(type.m_Kind) || ContainsType(types, &type))
        {
            return true;
        }

        if (!core::Push(types, &type))
        {
            return false;
        }

        if (type.m_Kind == TypeKind::ENUM)
        {
            return true;
        }

        if (IsPackedStruct(type) && !core::Push(packedStructs, &type))
        {
            return false;
        }

        for (u32 i = 0; i < type.m_FieldCount; ++i)
        {
            const FieldInfo& field = type.m_Fields[i];

            if ((field.m_Flags & reflect::field_flags::TRANSIENT) != 0)
            {
                continue;
            }

            if (!CollectTypes(types, packedStructs, *field.m_Type))
            {
                return false;
            }
        }

        return true;
    }

    void AppendKindAndTypeIndex(WriteState& writer, const core::Array<const TypeInfo*>& types, const TypeInfo& type)
    {
        AppendU8(writer, static_cast<u8>(type.m_Kind));

        if (HasTypeIndex(type.m_Kind))
        {
            AppendVarint(writer, FindTypeIndex(types, &type));
        }
    }

    void AppendSchema(WriteState& writer, const core::Array<const TypeInfo*>& types, const TypeInfo& root)
    {
        AppendKindAndTypeIndex(writer, types, root);
        AppendVarint(writer, types.m_Count);

        for (const TypeInfo* type : types)
        {
            AppendU8(writer, static_cast<u8>(type->m_Kind));

            if (type->m_Kind == TypeKind::ENUM)
            {
                AppendU8(writer, static_cast<u8>(type->m_Size));
                AppendU8(writer, static_cast<u8>(type->m_IsEnumSigned));
                AppendVarint(writer, type->m_EnumValueCount);

                for (u32 i = 0; i < type->m_EnumValueCount; ++i)
                {
                    const reflect::EnumValue& value = type->m_EnumValues[i];
                    AppendU64(writer, core::Fnv1a64(std::string_view(value.m_Name)));
                    AppendU64(writer, static_cast<u64>(value.m_Value));
                }

                continue;
            }

            u32 storedFieldCount = 0;

            for (u32 i = 0; i < type->m_FieldCount; ++i)
            {
                storedFieldCount += (type->m_Fields[i].m_Flags & reflect::field_flags::TRANSIENT) == 0 ? 1 : 0;
            }

            AppendVarint(writer, storedFieldCount);

            for (u32 i = 0; i < type->m_FieldCount; ++i)
            {
                const FieldInfo& field = type->m_Fields[i];

                if ((field.m_Flags & reflect::field_flags::TRANSIENT) != 0)
                {
                    continue;
                }

                AppendU64(writer, field.m_NameHash);
                AppendU8(writer, static_cast<u8>(field.m_Container));

                if (field.m_Container == ContainerKind::ARRAY)
                {
                    AppendVarint(writer, field.m_Count);
                }

                AppendKindAndTypeIndex(writer, types, *field.m_Type);
            }
        }
    }

    void WriteField(WriteState& writer, const char* object, const FieldInfo& field);

    void WriteValue(WriteState& writer, const char* value, const TypeInfo& type)
    {
        switch (type.m_Kind)
        {
            case TypeKind::NONE:
                return;

            case TypeKind::STRING:
            {
                const std::string& text = *reinterpret_cast<const std::string*>(value);
                AppendVarint(writer, text.size());
                AppendBytes(writer, text.data(), text.size());
                return;
            }

            case TypeKind::STRUCT:
                for (u32 i = 0; i < type.m_FieldCount; ++i)
                {
                    const FieldInfo& field = type.m_Fields[i];

                    if ((field.m_Flags & reflect::field_flags::TRANSIENT) == 0)
                    {
                        WriteField(writer, value, field);
                    }
                }
                return;

            default:
                AppendBytes(writer, value, type.m_Size);  // numbers, bools and enums are stored as they are in memory
                return;
        }
    }

    bool CanCopyElements(const WriteState& writer, const FieldInfo& field)
    {
        const TypeInfo& element = *field.m_Type;

        if (field.m_ElementSize != element.m_Size)
        {
            return false;
        }

        if (element.m_Kind == TypeKind::STRUCT)
        {
            return ContainsType(*writer.m_PackedStructs, &element);
        }

        return element.m_Kind != TypeKind::STRING && element.m_Kind != TypeKind::NONE;
    }

    void WriteField(WriteState& writer, const char* object, const FieldInfo& field)
    {
        const char* address = object + field.m_Offset;

        if (field.m_Container == ContainerKind::NONE)
        {
            WriteValue(writer, address, *field.m_Type);
            return;
        }

        u64 count = field.m_Count;
        const char* elements = address;

        if (field.m_Container == ContainerKind::VECTOR)
        {
            void* vector = const_cast<char*>(address);  // m_Data needs a non-const vector; nothing is modified
            count = field.m_VectorOperations->m_ElementCount(vector);
            elements = static_cast<const char*>(field.m_VectorOperations->m_Data(vector));
            AppendVarint(writer, count);
        }

        if (count == 0)
        {
            return;
        }

        if (CanCopyElements(writer, field))
        {
            AppendBytes(writer, elements, count * field.m_ElementSize);
            return;
        }

        for (u64 i = 0; i < count; ++i)
        {
            WriteValue(writer, elements + i * field.m_ElementSize, *field.m_Type);
        }
    }

    void PutU16(u8* target, u16 value)
    {
        std::memcpy(target, &value, sizeof(value));
    }

    void PutU32(u8* target, u32 value)
    {
        std::memcpy(target, &value, sizeof(value));
    }

    void PutU64(u8* target, u64 value)
    {
        std::memcpy(target, &value, sizeof(value));
    }

    // ---------------------------------------------------------------- reader

    enum class SizeState : u8
    {
        NOT_VISITED,
        VISITING,
        DONE,
    };

    // A struct or enum as stored in the file. m_FirstItem and m_ItemCount select rows of m_Fields or m_EnumValues.
    struct WireType
    {
        u64 m_MinimumBytes = 0;  // the least one value occupies; exact when m_IsFixedSize
        const TypeInfo* m_BoundLocalType = nullptr;  // the current type the rows of m_LocalFields were bound to
        u32 m_FirstItem = 0;
        u32 m_ItemCount = 0;
        TypeKind m_Kind = TypeKind::NONE;
        u8 m_EnumBytes = 0;
        bool m_IsEnumSigned = false;
        bool m_IsEnumIdentity = false;  // every stored value has the same number in the current enum
        bool m_IsFixedSize = true;
        bool m_CanCopyWhole = false;  // stored form equals the bound current struct's memory
        SizeState m_SizeState = SizeState::NOT_VISITED;
    };

    struct WireField
    {
        u64 m_NameHash = 0;
        u32 m_Count = 1;
        u32 m_TypeIndex = 0;
        TypeKind m_Kind = TypeKind::NONE;
        ContainerKind m_Container = ContainerKind::NONE;
    };

    struct WireEnumValue
    {
        u64 m_NameHash = 0;
        i64 m_Value = 0;
    };

    struct ReadState
    {
        explicit ReadState(core::Allocator scratch)
            : m_Types(scratch)
            , m_Fields(scratch)
            , m_EnumValues(scratch)
            , m_LocalFields(scratch)
            , m_LocalEnumValues(scratch)
            , m_HasLocalEnumValue(scratch)
        {
        }

        const u8* m_Data = nullptr;
        u64 m_Position = 0;
        u64 m_End = 0;  // end of the block being read: the schema, then the payload
        BinaryStatus m_Status = BinaryStatus::OK;
        u32 m_Depth = 0;
        core::Array<WireType> m_Types;
        core::Array<WireField> m_Fields;
        core::Array<WireEnumValue> m_EnumValues;
        core::Array<const FieldInfo*> m_LocalFields;  // parallel to m_Fields; nullptr = skip the stored field
        core::Array<i64> m_LocalEnumValues;  // parallel to m_EnumValues
        core::Array<u8> m_HasLocalEnumValue;  // parallel to m_EnumValues
    };

    bool Fail(ReadState& reader, BinaryStatus status)
    {
        if (reader.m_Status == BinaryStatus::OK)
        {
            reader.m_Status = status;
        }

        return false;
    }

    u64 GetRemainingBytes(const ReadState& reader)
    {
        return reader.m_End - reader.m_Position;
    }

    bool TakeBytes(ReadState& reader, u64 bytes, const u8*& data)
    {
        if (bytes > GetRemainingBytes(reader))
        {
            return Fail(reader, BinaryStatus::TRUNCATED);
        }

        data = reader.m_Data + reader.m_Position;
        reader.m_Position += bytes;
        return true;
    }

    bool ReadU8(ReadState& reader, u8& value)
    {
        const u8* data = nullptr;

        if (!TakeBytes(reader, sizeof(value), data))
        {
            return false;
        }

        value = *data;
        return true;
    }

    bool ReadU64(ReadState& reader, u64& value)
    {
        const u8* data = nullptr;

        if (!TakeBytes(reader, sizeof(value), data))
        {
            return false;
        }

        std::memcpy(&value, data, sizeof(value));
        return true;
    }

    bool ReadVarint(ReadState& reader, u64& value)
    {
        value = 0;

        for (u32 i = 0; i < MAX_VARINT_BYTES; ++i)
        {
            u8 byte = 0;

            if (!ReadU8(reader, byte))
            {
                return false;
            }

            const u64 payload = byte & VARINT_PAYLOAD_MASK;
            const u32 shift = i * VARINT_PAYLOAD_BITS;

            if (shift == VARINT_PAYLOAD_BITS * (MAX_VARINT_BYTES - 1) && payload > 1)
            {
                return Fail(reader, BinaryStatus::MALFORMED);  // more than 64 bits
            }

            value |= payload << shift;

            if ((byte & VARINT_CONTINUE_BIT) == 0)
            {
                return true;
            }
        }

        return Fail(reader, BinaryStatus::MALFORMED);
    }

    bool ReadVarintU32(ReadState& reader, u32& value)
    {
        u64 wide = 0;

        if (!ReadVarint(reader, wide))
        {
            return false;
        }

        if (wide > ~0u)
        {
            return Fail(reader, BinaryStatus::MALFORMED);
        }

        value = static_cast<u32>(wide);
        return true;
    }

    bool ReadKind(ReadState& reader, TypeKind& kind)
    {
        u8 raw = 0;

        if (!ReadU8(reader, raw))
        {
            return false;
        }

        if (raw > static_cast<u8>(TypeKind::STRUCT))
        {
            return Fail(reader, BinaryStatus::MALFORMED);
        }

        kind = static_cast<TypeKind>(raw);
        return true;
    }

    bool ReadKindAndTypeIndex(ReadState& reader, TypeKind& kind, u32& typeIndex)
    {
        if (!ReadKind(reader, kind))
        {
            return false;
        }

        typeIndex = 0;
        return !HasTypeIndex(kind) || ReadVarintU32(reader, typeIndex);
    }

    bool ParseEnumType(ReadState& reader, WireType& type)
    {
        u8 isSigned = 0;

        if (!ReadU8(reader, type.m_EnumBytes) || !ReadU8(reader, isSigned) || !ReadVarintU32(reader, type.m_ItemCount))
        {
            return false;
        }

        const bool isValidSize = type.m_EnumBytes == 1 || type.m_EnumBytes == 2 || type.m_EnumBytes == 4 || type.m_EnumBytes == 8;

        if (!isValidSize)
        {
            return Fail(reader, BinaryStatus::MALFORMED);
        }

        type.m_IsEnumSigned = isSigned != 0;
        type.m_MinimumBytes = type.m_EnumBytes;
        type.m_SizeState = SizeState::DONE;
        type.m_FirstItem = static_cast<u32>(reader.m_EnumValues.m_Count);

        for (u32 i = 0; i < type.m_ItemCount; ++i)
        {
            WireEnumValue value;
            u64 number = 0;

            if (!ReadU64(reader, value.m_NameHash) || !ReadU64(reader, number))
            {
                return false;
            }

            value.m_Value = static_cast<i64>(number);

            if (!core::Push(reader.m_EnumValues, value))
            {
                return Fail(reader, BinaryStatus::OUT_OF_MEMORY);
            }
        }

        return true;
    }

    bool ParseStructType(ReadState& reader, WireType& type)
    {
        if (!ReadVarintU32(reader, type.m_ItemCount))
        {
            return false;
        }

        type.m_FirstItem = static_cast<u32>(reader.m_Fields.m_Count);

        for (u32 i = 0; i < type.m_ItemCount; ++i)
        {
            WireField field;
            u8 container = 0;

            if (!ReadU64(reader, field.m_NameHash) || !ReadU8(reader, container))
            {
                return false;
            }

            if (container > static_cast<u8>(ContainerKind::VECTOR))
            {
                return Fail(reader, BinaryStatus::MALFORMED);
            }

            field.m_Container = static_cast<ContainerKind>(container);

            if (field.m_Container == ContainerKind::ARRAY && !ReadVarintU32(reader, field.m_Count))
            {
                return false;
            }

            if (!ReadKindAndTypeIndex(reader, field.m_Kind, field.m_TypeIndex))
            {
                return false;
            }

            if (!core::Push(reader.m_Fields, field))
            {
                return Fail(reader, BinaryStatus::OUT_OF_MEMORY);
            }
        }

        return true;
    }

    bool IsValidTypeReference(const ReadState& reader, TypeKind kind, u32 typeIndex)
    {
        return !HasTypeIndex(kind) || (typeIndex < reader.m_Types.m_Count && reader.m_Types.m_Items[typeIndex].m_Kind == kind);
    }

    u64 MultiplySaturated(u64 a, u64 b)
    {
        return (a != 0 && b > SATURATED_BYTES / a) ? SATURATED_BYTES : a * b;
    }

    u64 AddSaturated(u64 a, u64 b)
    {
        return b > SATURATED_BYTES - a ? SATURATED_BYTES : a + b;
    }

    u64 GetElementMinimumBytes(const ReadState& reader, TypeKind kind, u32 typeIndex)
    {
        switch (kind)
        {
            case TypeKind::NONE:
                return 0;
            case TypeKind::STRING:
                return 1;  // the length
            case TypeKind::ENUM:
            case TypeKind::STRUCT:
                return reader.m_Types.m_Items[typeIndex].m_MinimumBytes;
            default:
                return GetScalarBytes(kind);
        }
    }

    bool IsElementFixedSize(const ReadState& reader, TypeKind kind, u32 typeIndex)
    {
        if (kind == TypeKind::STRING)
        {
            return false;
        }

        return kind != TypeKind::STRUCT || reader.m_Types.m_Items[typeIndex].m_IsFixedSize;
    }

    // Computes the minimum and fixed sizes. A struct can only contain itself through a vector, so a cycle through
    // by-value members can only come from a corrupt file; elements of vectors get their sizes from the outer loop.
    bool ComputeStructSizes(ReadState& reader, u32 typeIndex, u32 depth)
    {
        WireType& type = reader.m_Types.m_Items[typeIndex];

        if (type.m_SizeState == SizeState::DONE)
        {
            return true;
        }

        if (type.m_SizeState == SizeState::VISITING)
        {
            return Fail(reader, BinaryStatus::MALFORMED);
        }

        if (depth > MAX_NESTING_DEPTH)
        {
            return Fail(reader, BinaryStatus::NESTING_TOO_DEEP);
        }

        type.m_SizeState = SizeState::VISITING;
        u64 minimumBytes = 0;
        bool isFixedSize = true;

        for (u32 i = 0; i < type.m_ItemCount; ++i)
        {
            const WireField& field = reader.m_Fields.m_Items[type.m_FirstItem + i];

            if (field.m_Container == ContainerKind::VECTOR)
            {
                minimumBytes = AddSaturated(minimumBytes, 1);  // the count
                isFixedSize = false;
                continue;
            }

            if (field.m_Kind == TypeKind::STRUCT && !ComputeStructSizes(reader, field.m_TypeIndex, depth + 1))
            {
                return false;
            }

            const u64 elementBytes = GetElementMinimumBytes(reader, field.m_Kind, field.m_TypeIndex);
            minimumBytes = AddSaturated(minimumBytes, MultiplySaturated(elementBytes, field.m_Count));
            isFixedSize = isFixedSize && IsElementFixedSize(reader, field.m_Kind, field.m_TypeIndex);
        }

        type.m_MinimumBytes = minimumBytes;
        type.m_IsFixedSize = isFixedSize;
        type.m_SizeState = SizeState::DONE;
        return true;
    }

    bool ParseSchema(ReadState& reader, TypeKind& rootKind, u32& rootTypeIndex)
    {
        if (!ReadKindAndTypeIndex(reader, rootKind, rootTypeIndex))
        {
            return false;
        }

        u32 typeCount = 0;

        if (!ReadVarintU32(reader, typeCount))
        {
            return false;
        }

        if (typeCount > GetRemainingBytes(reader))
        {
            return Fail(reader, BinaryStatus::TRUNCATED);
        }

        if (!core::SetCount(reader.m_Types, typeCount))
        {
            return Fail(reader, BinaryStatus::OUT_OF_MEMORY);
        }

        for (u32 i = 0; i < typeCount; ++i)
        {
            WireType& type = reader.m_Types.m_Items[i];

            if (!ReadKind(reader, type.m_Kind))
            {
                return false;
            }

            if (!HasTypeIndex(type.m_Kind))
            {
                return Fail(reader, BinaryStatus::MALFORMED);
            }

            const bool isParsed = type.m_Kind == TypeKind::ENUM ? ParseEnumType(reader, type) : ParseStructType(reader, type);

            if (!isParsed)
            {
                return false;
            }
        }

        if (GetRemainingBytes(reader) != 0 || !IsValidTypeReference(reader, rootKind, rootTypeIndex))
        {
            return Fail(reader, BinaryStatus::MALFORMED);
        }

        for (const WireField& field : reader.m_Fields)
        {
            if (!IsValidTypeReference(reader, field.m_Kind, field.m_TypeIndex))
            {
                return Fail(reader, BinaryStatus::MALFORMED);
            }
        }

        for (u32 i = 0; i < typeCount; ++i)
        {
            if (!ComputeStructSizes(reader, i, 0))
            {
                return false;
            }
        }

        const bool isTableAllocated = core::SetCount(reader.m_LocalFields, reader.m_Fields.m_Count) &&
                                      core::SetCount(reader.m_LocalEnumValues, reader.m_EnumValues.m_Count) &&
                                      core::SetCount(reader.m_HasLocalEnumValue, reader.m_EnumValues.m_Count);
        return isTableAllocated || Fail(reader, BinaryStatus::OUT_OF_MEMORY);
    }

    const FieldInfo* FindLocalField(const TypeInfo& local, u64 nameHash, u32& searchStart)
    {
        for (u32 i = 0; i < local.m_FieldCount; ++i)
        {
            const u32 index = (searchStart + i) % local.m_FieldCount;
            const FieldInfo& field = local.m_Fields[index];

            if (field.m_NameHash == nameHash)
            {
                searchStart = index + 1;
                return (field.m_Flags & reflect::field_flags::TRANSIENT) != 0 ? nullptr : &field;
            }
        }

        return nullptr;
    }

    void BindStruct(ReadState& reader, u32 wireTypeIndex, const TypeInfo& local);

    // True when one stored field is, byte for byte, the current field at `expectedOffset`.
    bool IsCopyableField(ReadState& reader, const WireField& wire, const FieldInfo& local, u32 expectedOffset)
    {
        const TypeInfo& element = *local.m_Type;
        const bool isSameShape = wire.m_Kind == element.m_Kind && wire.m_Container == local.m_Container &&
                                 wire.m_Container != ContainerKind::VECTOR && wire.m_Count == local.m_Count &&
                                 local.m_Offset == expectedOffset && local.m_ElementSize == element.m_Size;

        if (!isSameShape)
        {
            return false;
        }

        if (element.m_Kind != TypeKind::STRUCT)
        {
            return IsNumberKind(element.m_Kind);  // bools are normalised and enums remapped one at a time
        }

        BindStruct(reader, wire.m_TypeIndex, element);
        return reader.m_Types.m_Items[wire.m_TypeIndex].m_CanCopyWhole;
    }

    void BindStruct(ReadState& reader, u32 wireTypeIndex, const TypeInfo& local)
    {
        WireType& type = reader.m_Types.m_Items[wireTypeIndex];

        if (type.m_BoundLocalType == &local)
        {
            return;
        }

        type.m_BoundLocalType = &local;
        bool canCopyWhole = type.m_IsFixedSize && type.m_ItemCount == local.m_FieldCount && type.m_ItemCount > 0;
        u32 expectedOffset = 0;
        u32 searchStart = 0;

        for (u32 i = 0; i < type.m_ItemCount; ++i)
        {
            const WireField& wire = reader.m_Fields.m_Items[type.m_FirstItem + i];
            const FieldInfo* field = FindLocalField(local, wire.m_NameHash, searchStart);
            reader.m_LocalFields.m_Items[type.m_FirstItem + i] = field;

            if (canCopyWhole)
            {
                canCopyWhole = field == &local.m_Fields[i] && IsCopyableField(reader, wire, *field, expectedOffset);
            }

            if (canCopyWhole)
            {
                expectedOffset += field->m_ElementSize * (field->m_Container == ContainerKind::ARRAY ? field->m_Count : 1);
            }
        }

        type.m_CanCopyWhole = canCopyWhole && expectedOffset == local.m_Size;
    }

    void BindEnum(ReadState& reader, u32 wireTypeIndex, const TypeInfo& local)
    {
        WireType& type = reader.m_Types.m_Items[wireTypeIndex];

        if (type.m_BoundLocalType == &local)
        {
            return;
        }

        type.m_BoundLocalType = &local;
        type.m_IsEnumIdentity = true;

        for (u32 i = 0; i < type.m_ItemCount; ++i)
        {
            const u32 row = type.m_FirstItem + i;
            const WireEnumValue& wire = reader.m_EnumValues.m_Items[row];
            bool isFound = false;

            for (u32 k = 0; k < local.m_EnumValueCount && !isFound; ++k)
            {
                if (core::Fnv1a64(std::string_view(local.m_EnumValues[k].m_Name)) == wire.m_NameHash)
                {
                    reader.m_LocalEnumValues.m_Items[row] = local.m_EnumValues[k].m_Value;
                    isFound = true;
                }
            }

            reader.m_HasLocalEnumValue.m_Items[row] = static_cast<u8>(isFound);
            type.m_IsEnumIdentity = type.m_IsEnumIdentity && isFound && reader.m_LocalEnumValues.m_Items[row] == wire.m_Value;
        }
    }

    // A stored number in its widest form.
    struct NumberValue
    {
        i64 m_Signed = 0;
        u64 m_Unsigned = 0;
        f64 m_Float = 0.0;
        bool m_IsFloat = false;
        bool m_IsSigned = false;
    };

    NumberValue DecodeNumber(TypeKind kind, const u8* data)
    {
        NumberValue number;
        number.m_IsFloat = kind == TypeKind::F32 || kind == TypeKind::F64;
        number.m_IsSigned = kind >= TypeKind::I8 && kind <= TypeKind::I64;

        if (kind == TypeKind::F32)
        {
            f32 value = 0.0f;
            std::memcpy(&value, data, sizeof(value));
            number.m_Float = value;
        }
        else if (kind == TypeKind::F64)
        {
            std::memcpy(&number.m_Float, data, sizeof(number.m_Float));
        }
        else
        {
            u64 raw = 0;
            std::memcpy(&raw, data, GetScalarBytes(kind));
            number.m_Unsigned = raw;

            if (number.m_IsSigned)
            {
                const u32 unusedBits = 64 - GetScalarBytes(kind) * 8;
                number.m_Signed = static_cast<i64>(raw << unusedBits) >> unusedBits;
            }
        }

        return number;
    }

    // Splits a number into sign and magnitude. False for a float with a fractional part or one too large for 64 bits.
    bool GetIntegerParts(const NumberValue& number, bool& isNegative, u64& magnitude)
    {
        if (number.m_IsFloat)
        {
            if (!std::isfinite(number.m_Float) || std::floor(number.m_Float) != number.m_Float)
            {
                return false;
            }

            const f64 absolute = std::fabs(number.m_Float);

            if (absolute >= TWO_POW_64)
            {
                return false;
            }

            isNegative = number.m_Float < 0.0;
            magnitude = static_cast<u64>(absolute);
            return true;
        }

        if (number.m_IsSigned)
        {
            isNegative = number.m_Signed < 0;
            magnitude = isNegative ? 0ull - static_cast<u64>(number.m_Signed) : static_cast<u64>(number.m_Signed);
            return true;
        }

        isNegative = false;
        magnitude = number.m_Unsigned;
        return true;
    }

    bool StoreNumber(ReadState& reader, const NumberValue& number, TypeKind kind, void* target)
    {
        if (kind == TypeKind::F32 || kind == TypeKind::F64)
        {
            f64 value = number.m_Float;

            if (!number.m_IsFloat)
            {
                value = number.m_IsSigned ? static_cast<f64>(number.m_Signed) : static_cast<f64>(number.m_Unsigned);
            }

            if (kind == TypeKind::F64)
            {
                std::memcpy(target, &value, sizeof(value));
            }
            else
            {
                const f32 narrowed = static_cast<f32>(value);
                std::memcpy(target, &narrowed, sizeof(narrowed));
            }

            return true;
        }

        bool isNegative = false;
        u64 magnitude = 0;

        if (!GetIntegerParts(number, isNegative, magnitude))
        {
            return Fail(reader, BinaryStatus::VALUE_OUT_OF_RANGE);
        }

        const u32 bytes = GetScalarBytes(kind);
        const u32 bits = bytes * 8;
        const bool isSignedTarget = kind >= TypeKind::I8 && kind <= TypeKind::I64;
        const u64 topBit = 1ull << (bits - 1);
        const u64 positiveLimit = isSignedTarget ? topBit - 1 : (bits == 64 ? ~0ull : (1ull << bits) - 1);
        const u64 negativeLimit = isSignedTarget ? topBit : 0;

        if (magnitude > (isNegative ? negativeLimit : positiveLimit))
        {
            return Fail(reader, BinaryStatus::VALUE_OUT_OF_RANGE);
        }

        const u64 stored = isNegative ? 0ull - magnitude : magnitude;
        std::memcpy(target, &stored, bytes);  // little-endian: the low bytes come first
        return true;
    }

    bool SkipElements(ReadState& reader, TypeKind kind, u32 typeIndex, u64 count);
    bool ReadField(ReadState& reader, const WireField& wire, char* object, const FieldInfo& local);

    bool SkipField(ReadState& reader, const WireField& wire)
    {
        u64 count = wire.m_Count;

        if (wire.m_Container == ContainerKind::VECTOR && !ReadVarint(reader, count))
        {
            return false;
        }

        return SkipElements(reader, wire.m_Kind, wire.m_TypeIndex, count);
    }

    bool SkipElements(ReadState& reader, TypeKind kind, u32 typeIndex, u64 count)
    {
        const u64 elementBytes = GetElementMinimumBytes(reader, kind, typeIndex);

        if (elementBytes == 0)
        {
            return true;  // nothing is stored for an empty struct
        }

        if (count > GetRemainingBytes(reader) / elementBytes)
        {
            return Fail(reader, BinaryStatus::TRUNCATED);
        }

        if (IsElementFixedSize(reader, kind, typeIndex))
        {
            reader.m_Position += count * elementBytes;
            return true;
        }

        if (kind == TypeKind::STRING)
        {
            for (u64 i = 0; i < count; ++i)
            {
                u64 length = 0;
                const u8* data = nullptr;

                if (!ReadVarint(reader, length) || !TakeBytes(reader, length, data))
                {
                    return false;
                }
            }

            return true;
        }

        if (++reader.m_Depth > MAX_NESTING_DEPTH)
        {
            return Fail(reader, BinaryStatus::NESTING_TOO_DEEP);
        }

        const WireType& type = reader.m_Types.m_Items[typeIndex];

        for (u64 i = 0; i < count; ++i)
        {
            for (u32 k = 0; k < type.m_ItemCount; ++k)
            {
                if (!SkipField(reader, reader.m_Fields.m_Items[type.m_FirstItem + k]))
                {
                    return false;
                }
            }
        }

        --reader.m_Depth;
        return true;
    }

    bool ReadEnumValue(ReadState& reader, TypeKind wireKind, u32 wireTypeIndex, void* target, const TypeInfo& local)
    {
        if (IsIntegerKind(wireKind))
        {
            const u8* data = nullptr;

            if (!TakeBytes(reader, GetScalarBytes(wireKind), data))
            {
                return false;
            }

            const NumberValue number = DecodeNumber(wireKind, data);
            reflect::WriteEnum(target, local, number.m_IsSigned ? number.m_Signed : static_cast<i64>(number.m_Unsigned));
            return true;
        }

        if (wireKind != TypeKind::ENUM)
        {
            return Fail(reader, BinaryStatus::KIND_MISMATCH);
        }

        BindEnum(reader, wireTypeIndex, local);
        const WireType& type = reader.m_Types.m_Items[wireTypeIndex];
        const u8* data = nullptr;

        if (!TakeBytes(reader, type.m_EnumBytes, data))
        {
            return false;
        }

        u64 raw = 0;
        std::memcpy(&raw, data, type.m_EnumBytes);
        i64 value = static_cast<i64>(raw);

        if (type.m_IsEnumSigned)
        {
            const u32 unusedBits = 64 - static_cast<u32>(type.m_EnumBytes) * 8;
            value = static_cast<i64>(raw << unusedBits) >> unusedBits;
        }

        if (!type.m_IsEnumIdentity)
        {
            for (u32 i = 0; i < type.m_ItemCount; ++i)
            {
                const u32 row = type.m_FirstItem + i;

                if (reader.m_EnumValues.m_Items[row].m_Value == value)
                {
                    if (reader.m_HasLocalEnumValue.m_Items[row] == 0)
                    {
                        return Fail(reader, BinaryStatus::UNKNOWN_ENUM_VALUE);
                    }

                    value = reader.m_LocalEnumValues.m_Items[row];
                    break;
                }
            }
        }

        reflect::WriteEnum(target, local, value);
        return true;
    }

    bool ReadStruct(ReadState& reader, u32 wireTypeIndex, char* object, const TypeInfo& local)
    {
        if (++reader.m_Depth > MAX_NESTING_DEPTH)
        {
            return Fail(reader, BinaryStatus::NESTING_TOO_DEEP);
        }

        const WireType& type = reader.m_Types.m_Items[wireTypeIndex];

        for (u32 i = 0; i < type.m_ItemCount; ++i)
        {
            // Rebinds when a nested value of a recursive type bound the same stored struct to another current type.
            BindStruct(reader, wireTypeIndex, local);
            const u32 row = type.m_FirstItem + i;
            const WireField& wire = reader.m_Fields.m_Items[row];
            const FieldInfo* field = reader.m_LocalFields.m_Items[row];
            const bool isRead = field ? ReadField(reader, wire, object, *field) : SkipField(reader, wire);

            if (!isRead)
            {
                return false;
            }
        }

        --reader.m_Depth;
        return true;
    }

    bool ReadValue(ReadState& reader, TypeKind wireKind, u32 wireTypeIndex, char* target, const TypeInfo& local)
    {
        switch (local.m_Kind)
        {
            case TypeKind::NONE:
                return SkipElements(reader, wireKind, wireTypeIndex, 1);

            case TypeKind::STRUCT:
                if (wireKind != TypeKind::STRUCT)
                {
                    return Fail(reader, BinaryStatus::KIND_MISMATCH);
                }

                return ReadStruct(reader, wireTypeIndex, target, local);

            case TypeKind::STRING:
            {
                if (wireKind != TypeKind::STRING)
                {
                    return Fail(reader, BinaryStatus::KIND_MISMATCH);
                }

                u64 length = 0;
                const u8* data = nullptr;

                if (!ReadVarint(reader, length) || !TakeBytes(reader, length, data))
                {
                    return false;
                }

                reinterpret_cast<std::string*>(target)->assign(reinterpret_cast<const char*>(data), static_cast<size_t>(length));
                return true;
            }

            case TypeKind::BOOL:
            {
                if (wireKind != TypeKind::BOOL)
                {
                    return Fail(reader, BinaryStatus::KIND_MISMATCH);
                }

                u8 value = 0;

                if (!ReadU8(reader, value))
                {
                    return false;
                }

                *reinterpret_cast<bool*>(target) = value != 0;
                return true;
            }

            case TypeKind::ENUM:
                return ReadEnumValue(reader, wireKind, wireTypeIndex, target, local);

            default:
                break;
        }

        if (!IsNumberKind(wireKind))
        {
            return Fail(reader, BinaryStatus::KIND_MISMATCH);
        }

        const u8* data = nullptr;

        if (!TakeBytes(reader, GetScalarBytes(wireKind), data))
        {
            return false;
        }

        if (wireKind == local.m_Kind)
        {
            std::memcpy(target, data, GetScalarBytes(wireKind));
            return true;
        }

        return StoreNumber(reader, DecodeNumber(wireKind, data), local.m_Kind, target);
    }

    bool CanCopyWireElements(ReadState& reader, const WireField& wire, const FieldInfo& local)
    {
        const TypeInfo& element = *local.m_Type;

        if (wire.m_Kind != element.m_Kind || local.m_ElementSize != element.m_Size)
        {
            return false;
        }

        if (element.m_Kind != TypeKind::STRUCT)
        {
            return IsNumberKind(element.m_Kind);
        }

        BindStruct(reader, wire.m_TypeIndex, element);
        return reader.m_Types.m_Items[wire.m_TypeIndex].m_CanCopyWhole;
    }

    bool ReadField(ReadState& reader, const WireField& wire, char* object, const FieldInfo& local)
    {
        char* address = object + local.m_Offset;

        if ((wire.m_Container == ContainerKind::NONE) != (local.m_Container == ContainerKind::NONE))
        {
            return Fail(reader, BinaryStatus::KIND_MISMATCH);
        }

        if (wire.m_Container == ContainerKind::NONE)
        {
            return ReadValue(reader, wire.m_Kind, wire.m_TypeIndex, address, *local.m_Type);
        }

        u64 count = wire.m_Count;

        if (wire.m_Container == ContainerKind::VECTOR && !ReadVarint(reader, count))
        {
            return false;
        }

        const u64 elementBytes = GetElementMinimumBytes(reader, wire.m_Kind, wire.m_TypeIndex);

        if (elementBytes == 0)
        {
            if (count > MAX_ZERO_WIRE_ELEMENTS)
            {
                return Fail(reader, BinaryStatus::MALFORMED);
            }
        }
        else if (count > GetRemainingBytes(reader) / elementBytes)
        {
            return Fail(reader, BinaryStatus::TRUNCATED);
        }

        char* elements = address;
        u64 readCount = count < local.m_Count ? count : local.m_Count;

        if (local.m_Container == ContainerKind::VECTOR)
        {
            if (local.m_ElementSize > 0 && count > MAX_VECTOR_LOCAL_BYTES / local.m_ElementSize)
            {
                return Fail(reader, BinaryStatus::MALFORMED);
            }

            // Two steps so that elements read from the file start from defaults, as in the JSON reader.
            local.m_VectorOperations->m_Resize(address, 0);
            local.m_VectorOperations->m_Resize(address, count);
            elements = static_cast<char*>(local.m_VectorOperations->m_Data(address));
            readCount = count;
        }

        if (readCount > 0 && elementBytes > 0)
        {
            if (CanCopyWireElements(reader, wire, local))
            {
                const u8* data = nullptr;

                if (!TakeBytes(reader, readCount * elementBytes, data))
                {
                    return false;
                }

                std::memcpy(elements, data, static_cast<size_t>(readCount * elementBytes));
            }
            else
            {
                for (u64 i = 0; i < readCount; ++i)
                {
                    if (!ReadValue(reader, wire.m_Kind, wire.m_TypeIndex, elements + i * local.m_ElementSize, *local.m_Type))
                    {
                        return false;
                    }
                }
            }
        }

        return SkipElements(reader, wire.m_Kind, wire.m_TypeIndex, count - readCount);
    }

    u32 GetU32(const u8* data)
    {
        u32 value = 0;
        std::memcpy(&value, data, sizeof(value));
        return value;
    }

    u16 GetU16(const u8* data)
    {
        u16 value = 0;
        std::memcpy(&value, data, sizeof(value));
        return value;
    }

    u64 GetU64(const u8* data)
    {
        u64 value = 0;
        std::memcpy(&value, data, sizeof(value));
        return value;
    }
}  // namespace

namespace reflect
{
    const char* GetBinaryStatusName(BinaryStatus status)
    {
        switch (status)
        {
            case BinaryStatus::OK:
                return "OK";
            case BinaryStatus::OUT_OF_MEMORY:
                return "OUT_OF_MEMORY";
            case BinaryStatus::BAD_MAGIC:
                return "BAD_MAGIC";
            case BinaryStatus::UNSUPPORTED_FORMAT_VERSION:
                return "UNSUPPORTED_FORMAT_VERSION";
            case BinaryStatus::TRUNCATED:
                return "TRUNCATED";
            case BinaryStatus::MALFORMED:
                return "MALFORMED";
            case BinaryStatus::KIND_MISMATCH:
                return "KIND_MISMATCH";
            case BinaryStatus::VALUE_OUT_OF_RANGE:
                return "VALUE_OUT_OF_RANGE";
            case BinaryStatus::UNKNOWN_ENUM_VALUE:
                return "UNKNOWN_ENUM_VALUE";
            case BinaryStatus::NESTING_TOO_DEEP:
                return "NESTING_TOO_DEEP";
        }

        return "UNKNOWN";
    }

    BinaryStatus WriteBinary(
        core::Array<u8>& output,
        const void* object,
        const TypeInfo& type,
        const BinaryWriteOptions& options,
        core::Allocator scratch
    )
    {
        core::Clear(output);
        core::Array<const TypeInfo*> types(scratch);
        core::Array<const TypeInfo*> packedStructs(scratch);

        if (!CollectTypes(types, packedStructs, type))
        {
            return BinaryStatus::OUT_OF_MEMORY;
        }

        WriteState writer;
        writer.m_Output = &output;
        writer.m_PackedStructs = &packedStructs;

        if (!ExtendOutput(writer, BINARY_HEADER_BYTES))
        {
            return BinaryStatus::OUT_OF_MEMORY;
        }

        AppendSchema(writer, types, type);
        const u64 schemaEnd = output.m_Count;
        WriteValue(writer, static_cast<const char*>(object), type);

        if (writer.m_IsOutOfMemory)
        {
            return BinaryStatus::OUT_OF_MEMORY;
        }

        const u64 schemaBytes = schemaEnd - BINARY_HEADER_BYTES;
        u8* header = output.m_Items;
        PutU32(header, BINARY_MAGIC);
        PutU16(header + HEADER_OFFSET_FORMAT_VERSION, BINARY_FORMAT_VERSION);
        PutU16(header + HEADER_OFFSET_RESERVED, 0);
        PutU32(header + HEADER_OFFSET_DOCUMENT_VERSION, options.m_DocumentVersion);
        PutU32(header + HEADER_OFFSET_SCHEMA_BYTES, static_cast<u32>(schemaBytes));
        PutU64(header + HEADER_OFFSET_ROOT_TYPE_ID, type.m_Id);
        PutU64(header + HEADER_OFFSET_PAYLOAD_BYTES, output.m_Count - schemaEnd);
        return BinaryStatus::OK;
    }

    BinaryStatus ReadBinaryHeader(std::span<const u8> bytes, BinaryHeader& header)
    {
        if (bytes.size() < BINARY_HEADER_BYTES)
        {
            return bytes.size() >= sizeof(u32) && GetU32(bytes.data()) != BINARY_MAGIC ? BinaryStatus::BAD_MAGIC : BinaryStatus::TRUNCATED;
        }

        const u8* data = bytes.data();

        if (GetU32(data) != BINARY_MAGIC)
        {
            return BinaryStatus::BAD_MAGIC;
        }

        header.m_FormatVersion = GetU16(data + HEADER_OFFSET_FORMAT_VERSION);
        header.m_DocumentVersion = GetU32(data + HEADER_OFFSET_DOCUMENT_VERSION);
        header.m_SchemaBytes = GetU32(data + HEADER_OFFSET_SCHEMA_BYTES);
        header.m_RootTypeId = GetU64(data + HEADER_OFFSET_ROOT_TYPE_ID);
        header.m_PayloadBytes = GetU64(data + HEADER_OFFSET_PAYLOAD_BYTES);
        return header.m_FormatVersion > BINARY_FORMAT_VERSION ? BinaryStatus::UNSUPPORTED_FORMAT_VERSION : BinaryStatus::OK;
    }

    BinaryReadResult ReadBinary(std::span<const u8> bytes, void* object, const TypeInfo& type, core::Allocator scratch)
    {
        BinaryReadResult result;
        BinaryHeader header;
        result.m_Status = ReadBinaryHeader(bytes, header);

        if (result.m_Status != BinaryStatus::OK)
        {
            return result;
        }

        result.m_DocumentVersion = header.m_DocumentVersion;
        const u64 schemaEnd = BINARY_HEADER_BYTES + static_cast<u64>(header.m_SchemaBytes);

        if (header.m_PayloadBytes > SATURATED_BYTES - schemaEnd || schemaEnd + header.m_PayloadBytes > bytes.size())
        {
            result.m_Status = BinaryStatus::TRUNCATED;
            return result;
        }

        const u64 fileEnd = schemaEnd + header.m_PayloadBytes;

        if (fileEnd != bytes.size())
        {
            result.m_Status = BinaryStatus::MALFORMED;
            result.m_Offset = fileEnd;
            return result;
        }

        ReadState reader(scratch);
        reader.m_Data = bytes.data();
        reader.m_Position = BINARY_HEADER_BYTES;
        reader.m_End = schemaEnd;
        TypeKind rootKind = TypeKind::NONE;
        u32 rootTypeIndex = 0;

        if (ParseSchema(reader, rootKind, rootTypeIndex))
        {
            reader.m_End = fileEnd;

            if (ReadValue(reader, rootKind, rootTypeIndex, static_cast<char*>(object), type) && reader.m_Position != fileEnd)
            {
                Fail(reader, BinaryStatus::MALFORMED);
            }
        }

        result.m_Status = reader.m_Status;
        result.m_Offset = reader.m_Position;
        return result;
    }
}  // namespace reflect
