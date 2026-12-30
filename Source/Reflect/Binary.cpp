// Source/Reflect/Binary.cpp
// Binary writer and reader over reflected types.
//
// How it works:
//   - The writer emits one schema block (every struct and enum reachable from the root), then the values.
//     The values have no per-value tags.
//   - The reader parses the schema, binds each stored field to the current FieldInfo by name hash, and walks the values.
//   - Every length in the input is checked against the bytes that remain, so corrupt data ends in a status, not a crash.

#include "Reflect/Binary.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>

#include "Core/Hash.h"

namespace
{

	static_assert(std::endian::native == std::endian::little, "the format stores values as they are in memory");

	// TypeCode and ContainerType numbers are stored in files: new values may only be appended.
	static_assert(static_cast<u8>(reflect::TypeCode::STRING) == 12 && static_cast<u8>(reflect::TypeCode::ENUM) == 13);
	static_assert(static_cast<u8>(reflect::TypeCode::STRUCT) == 14);
	static_assert(static_cast<u8>(reflect::ContainerType::ARRAY) == 1 && static_cast<u8>(reflect::ContainerType::VECTOR) == 2);

	constexpr u32 MAX_NESTING_DEPTH = 256; // the same guard as the JSON reader
	constexpr u32 MAX_VARINT_BYTES = 10; // a u64 in 7-bit groups
	constexpr u32 VARINT_PAYLOAD_BITS = 7;
	constexpr u8 VARINT_PAYLOAD_MASK = 0x7F;
	constexpr u8 VARINT_CONTINUE_BIT = 0x80;
	constexpr u64 MINIMUM_OUTPUT_CAPACITY = 256;
	constexpr u64 MAX_ZERO_WIRE_ELEMENTS = 1ull << 24; // elements of an empty struct cost no bytes, so nothing else bounds them
	// All vectors of one read together never allocate more local bytes than this. The wire bounds above count wire
	// elements and wire bytes; a small or empty wire element can stand for a large local one (a 1 KiB struct times 2^24
	// is 16 GiB from a file of a few dozen bytes), and nested vectors repeat that, so the local sum needs its own
	// bound. 1 GiB is far above any document.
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

	bool IsNumberType(reflect::TypeCode typeCode)
	{
		return typeCode >= reflect::TypeCode::I8 && typeCode <= reflect::TypeCode::F64;
	}

	bool IsIntegerType(reflect::TypeCode typeCode)
	{
		return typeCode >= reflect::TypeCode::I8 && typeCode <= reflect::TypeCode::U64;
	}

	bool HasTypeIndex(reflect::TypeCode typeCode)
	{
		return typeCode == reflect::TypeCode::STRUCT || typeCode == reflect::TypeCode::ENUM;
	}

	u32 GetScalarBytes(reflect::TypeCode typeCode)
	{
		switch (typeCode)
		{
			case reflect::TypeCode::BOOL:
			case reflect::TypeCode::I8:
			case reflect::TypeCode::U8: return 1;
			case reflect::TypeCode::I16:
			case reflect::TypeCode::U16: return 2;
			case reflect::TypeCode::I32:
			case reflect::TypeCode::U32:
			case reflect::TypeCode::F32: return 4;
			case reflect::TypeCode::I64:
			case reflect::TypeCode::U64:
			case reflect::TypeCode::F64: return 8;
			default: return 0;
		}
	}

	// ---------------------------------------------------------------- writer

	struct WriteState
	{
		core::Array<u8>* m_Output = nullptr;
		// structs whose memory equals their stored form
		core::Array<const reflect::TypeInfo*>* m_PackedStructs = nullptr;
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

	bool IsStoredAsInMemory(const reflect::TypeInfo& type);

	// True when the struct's memory is exactly its stored form, so a run of them can be copied in one call.
	bool IsPackedStruct(const reflect::TypeInfo& type)
	{
		if (type.m_Type != reflect::TypeCode::STRUCT || type.m_FieldCount == 0)
		{
			return false;
		}

		u32 expectedOffset = 0;

		for (u32 i = 0; i < type.m_FieldCount; ++i)
		{
			const reflect::FieldInfo& field = type.m_Fields[i];
			const bool isTransient = (field.m_Flags & reflect::field_flags::TRANSIENT) != 0;

			if (isTransient || field.m_Container == reflect::ContainerType::VECTOR || field.m_Offset != expectedOffset)
			{
				return false;
			}

			if (field.m_Type == nullptr)
			{
				return false;
			}

			const bool isStoredAsInMemory = IsStoredAsInMemory(*field.m_Type);

			if (!isStoredAsInMemory || field.m_ElementSize != field.m_Type->m_Size)
			{
				return false;
			}

			expectedOffset += field.m_ElementSize * (field.m_Container == reflect::ContainerType::ARRAY ? field.m_Count : 1);
		}

		return expectedOffset == type.m_Size;
	}

	bool IsStoredAsInMemory(const reflect::TypeInfo& type)
	{
		switch (type.m_Type)
		{
			case reflect::TypeCode::NONE:
			case reflect::TypeCode::STRING: return false;
			case reflect::TypeCode::STRUCT: return IsPackedStruct(type);
			default: return true;
		}
	}

	bool ContainsType(const core::Array<const reflect::TypeInfo*>& types, const reflect::TypeInfo* type)
	{
		for (const reflect::TypeInfo* candidate : types)
		{
			if (candidate == type)
			{
				return true;
			}
		}

		return false;
	}

	u32 FindTypeIndex(const core::Array<const reflect::TypeInfo*>& types, const reflect::TypeInfo* type)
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

	// Lists every struct and enum reachable from `type` once; a type reached again (recursive vectors) stops the walk. OK when
	// the list is complete, OUT_OF_MEMORY when it could not grow, UNRESOLVED_TYPE when a stored field has no element type yet
	// (the registry was not finalized): nothing reads or writes such a field.
	[[nodiscard]] reflect::BinaryStatus CollectTypes
	(
		core::Array<const reflect::TypeInfo*>& types,
		core::Array<const reflect::TypeInfo*>& packedStructs,
		const reflect::TypeInfo& type
	)
	{
		if (!HasTypeIndex(type.m_Type))
		{
			return reflect::BinaryStatus::OK;
		}

		const bool hasType = ContainsType(types, &type);

		if (hasType)
		{
			return reflect::BinaryStatus::OK;
		}

		if (!core::Push(types, &type))
		{
			return reflect::BinaryStatus::OUT_OF_MEMORY;
		}

		if (type.m_Type == reflect::TypeCode::ENUM)
		{
			return reflect::BinaryStatus::OK;
		}

		const bool isPackedStruct = IsPackedStruct(type);

		if (isPackedStruct)
		{
			const bool isPushed = core::Push(packedStructs, &type);

			if (!isPushed)
			{
				return reflect::BinaryStatus::OUT_OF_MEMORY;
			}
		}

		for (u32 i = 0; i < type.m_FieldCount; ++i)
		{
			const reflect::FieldInfo& field = type.m_Fields[i];

			if ((field.m_Flags & reflect::field_flags::TRANSIENT) != 0)
			{
				continue;
			}

			if (field.m_Type == nullptr)
			{
				return reflect::BinaryStatus::UNRESOLVED_TYPE;
			}

			const reflect::BinaryStatus status = CollectTypes(types, packedStructs, *field.m_Type);

			if (status != reflect::BinaryStatus::OK)
			{
				return status;
			}
		}

		return reflect::BinaryStatus::OK;
	}

	// The structs on the path from the root to the struct being checked, living on the call stack.
	struct TypePath
	{
		const reflect::TypeInfo* m_Type;
		const TypePath* m_Parent;
	};

	// UNRESOLVED_TYPE when a stored field reachable from `type` has no element type yet (the registry was not finalized), else
	// OK. It needs no memory: a struct met again on its own path (recursive vectors) ends that branch, so the walk stops.
	[[nodiscard]] reflect::BinaryStatus CheckFieldTypesResolved(const reflect::TypeInfo& type, const TypePath* parent)
	{
		if (type.m_Type != reflect::TypeCode::STRUCT)
		{
			return reflect::BinaryStatus::OK;
		}

		for (const TypePath* ancestor = parent; ancestor != nullptr; ancestor = ancestor->m_Parent)
		{
			if (ancestor->m_Type == &type)
			{
				return reflect::BinaryStatus::OK;
			}
		}

		const TypePath path = { .m_Type = &type, .m_Parent = parent };

		for (u32 i = 0; i < type.m_FieldCount; ++i)
		{
			const reflect::FieldInfo& field = type.m_Fields[i];

			if ((field.m_Flags & reflect::field_flags::TRANSIENT) != 0)
			{
				continue;
			}

			if (field.m_Type == nullptr)
			{
				return reflect::BinaryStatus::UNRESOLVED_TYPE;
			}

			const reflect::BinaryStatus status = CheckFieldTypesResolved(*field.m_Type, &path);

			if (status != reflect::BinaryStatus::OK)
			{
				return status;
			}
		}

		return reflect::BinaryStatus::OK;
	}

	void AppendTypeAndTypeIndex
	(
		WriteState& writer,
		const core::Array<const reflect::TypeInfo*>& types,
		const reflect::TypeInfo& type
	)
	{
		AppendU8(writer, static_cast<u8>(type.m_Type));

		if (HasTypeIndex(type.m_Type))
		{
			AppendVarint(writer, FindTypeIndex(types, &type));
		}
	}

	void AppendEnumSchema(WriteState& writer, const reflect::TypeInfo& type)
	{
		AppendU8(writer, static_cast<u8>(type.m_Size));
		AppendU8(writer, static_cast<u8>(type.m_IsEnumSigned));
		AppendVarint(writer, type.m_EnumValueCount);

		for (u32 i = 0; i < type.m_EnumValueCount; ++i)
		{
			const reflect::EnumValue& value = type.m_EnumValues[i];
			AppendU64(writer, core::Fnv1a64(std::string_view(value.m_Name)));
			AppendU64(writer, static_cast<u64>(value.m_Value));
		}
	}

	void AppendStructSchema
	(
		WriteState& writer,
		const core::Array<const reflect::TypeInfo*>& types,
		const reflect::TypeInfo& type
	)
	{
		u32 storedFieldCount = 0;

		for (u32 i = 0; i < type.m_FieldCount; ++i)
		{
			storedFieldCount += (type.m_Fields[i].m_Flags & reflect::field_flags::TRANSIENT) == 0 ? 1 : 0;
		}

		AppendVarint(writer, storedFieldCount);

		for (u32 i = 0; i < type.m_FieldCount; ++i)
		{
			const reflect::FieldInfo& field = type.m_Fields[i];

			if ((field.m_Flags & reflect::field_flags::TRANSIENT) != 0)
			{
				continue;
			}

			AppendU64(writer, field.m_NameHash);
			AppendU8(writer, static_cast<u8>(field.m_Container));

			if (field.m_Container == reflect::ContainerType::ARRAY)
			{
				AppendVarint(writer, field.m_Count);
			}

			AppendTypeAndTypeIndex(writer, types, *field.m_Type);
		}
	}

	void AppendSchema(WriteState& writer, const core::Array<const reflect::TypeInfo*>& types, const reflect::TypeInfo& root)
	{
		AppendTypeAndTypeIndex(writer, types, root);
		AppendVarint(writer, types.m_Count);

		for (const reflect::TypeInfo* type : types)
		{
			AppendU8(writer, static_cast<u8>(type->m_Type));

			if (type->m_Type == reflect::TypeCode::ENUM)
			{
				AppendEnumSchema(writer, *type);

				continue;
			}

			AppendStructSchema(writer, types, *type);
		}
	}

	void WriteField(WriteState& writer, const char* object, const reflect::FieldInfo& field);

	void WriteStructFields(WriteState& writer, const char* value, const reflect::TypeInfo& type)
	{
		for (u32 i = 0; i < type.m_FieldCount; ++i)
		{
			const reflect::FieldInfo& field = type.m_Fields[i];

			if ((field.m_Flags & reflect::field_flags::TRANSIENT) == 0)
			{
				WriteField(writer, value, field);
			}
		}
	}

	void WriteValue(WriteState& writer, const char* value, const reflect::TypeInfo& type)
	{
		switch (type.m_Type)
		{
			case reflect::TypeCode::NONE: return;

			case reflect::TypeCode::STRING:
			{
				const std::string& text = *reinterpret_cast<const std::string*>(value);
				AppendVarint(writer, text.size());
				AppendBytes(writer, text.data(), text.size());

				return;
			}

			case reflect::TypeCode::STRUCT: WriteStructFields(writer, value, type); return;

			default:
				// numbers, bools and enums are stored as they are in memory
				AppendBytes(writer, value, type.m_Size);

				return;
		}
	}

	bool CanCopyElements(const WriteState& writer, const reflect::FieldInfo& field)
	{
		const reflect::TypeInfo& element = *field.m_Type;

		if (field.m_ElementSize != element.m_Size)
		{
			return false;
		}

		if (element.m_Type == reflect::TypeCode::STRUCT)
		{
			return ContainsType(*writer.m_PackedStructs, &element);
		}

		return element.m_Type != reflect::TypeCode::STRING && element.m_Type != reflect::TypeCode::NONE;
	}

	void WriteField(WriteState& writer, const char* object, const reflect::FieldInfo& field)
	{
		const char* address = object + field.m_Offset;

		if (field.m_Container == reflect::ContainerType::NONE)
		{
			WriteValue(writer, address, *field.m_Type);

			return;
		}

		u64 count = field.m_Count;
		const char* elements = address;

		if (field.m_Container == reflect::ContainerType::VECTOR)
		{
			// m_Data needs a non-const vector; nothing is modified
			void* vector = const_cast<char*>(address);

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
		u64 m_MinimumBytes = 0; // the least one value occupies; exact when m_IsFixedSize
		// the current type the rows of m_LocalFields were bound to
		const reflect::TypeInfo* m_BoundLocalType = nullptr;
		u32 m_FirstItem = 0;
		u32 m_ItemCount = 0;
		reflect::TypeCode m_Type = reflect::TypeCode::NONE;
		u8 m_EnumBytes = 0;
		bool m_IsEnumSigned = false;
		bool m_IsEnumIdentity = false; // every stored value has the same number in the current enum
		bool m_IsFixedSize = true;
		bool m_CanCopyWhole = false; // stored form equals the bound current struct's memory
		SizeState m_SizeState = SizeState::NOT_VISITED;
	};

	struct WireField
	{
		u64 m_NameHash = 0;
		u32 m_Count = 1;
		u32 m_TypeIndex = 0;
		reflect::TypeCode m_Type = reflect::TypeCode::NONE;
		reflect::ContainerType m_Container = reflect::ContainerType::NONE;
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
		u64 m_End = 0; // end of the block being read: the schema, then the payload
		reflect::BinaryStatus m_Status = reflect::BinaryStatus::OK;
		u32 m_Depth = 0;
		u64 m_VectorLocalBytes = 0; // allocated by the vectors read so far (MAX_VECTOR_LOCAL_BYTES)
		core::Array<WireType> m_Types;
		core::Array<WireField> m_Fields;
		core::Array<WireEnumValue> m_EnumValues;
		// parallel to m_Fields; nullptr = skip the stored field
		core::Array<const reflect::FieldInfo*> m_LocalFields;
		core::Array<i64> m_LocalEnumValues; // parallel to m_EnumValues
		core::Array<u8> m_HasLocalEnumValue; // parallel to m_EnumValues
	};

	bool Fail(ReadState& reader, reflect::BinaryStatus status)
	{
		if (reader.m_Status == reflect::BinaryStatus::OK)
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
			return Fail(reader, reflect::BinaryStatus::TRUNCATED);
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
				return Fail(reader, reflect::BinaryStatus::MALFORMED); // more than 64 bits
			}

			value |= payload << shift;

			if ((byte & VARINT_CONTINUE_BIT) == 0)
			{
				return true;
			}
		}

		return Fail(reader, reflect::BinaryStatus::MALFORMED);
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
			return Fail(reader, reflect::BinaryStatus::MALFORMED);
		}

		value = static_cast<u32>(wide);

		return true;
	}

	bool ReadType(ReadState& reader, reflect::TypeCode& typeCode)
	{
		u8 raw = 0;

		if (!ReadU8(reader, raw))
		{
			return false;
		}

		if (raw > static_cast<u8>(reflect::TypeCode::STRUCT))
		{
			return Fail(reader, reflect::BinaryStatus::MALFORMED);
		}

		typeCode = static_cast<reflect::TypeCode>(raw);

		return true;
	}

	bool ReadTypeAndTypeIndex(ReadState& reader, reflect::TypeCode& typeCode, u32& typeIndex)
	{
		if (!ReadType(reader, typeCode))
		{
			return false;
		}

		typeIndex = 0;

		if (!HasTypeIndex(typeCode))
		{
			return true;
		}

		const bool isTypeIndexRead = ReadVarintU32(reader, typeIndex);

		return isTypeIndexRead;
	}

	bool ParseEnumType(ReadState& reader, WireType& type)
	{
		u8 isSigned = 0;

		const bool hasEnumBytes = ReadU8(reader, type.m_EnumBytes);

		if (!hasEnumBytes)
		{
			return false;
		}

		const bool hasIsSigned = ReadU8(reader, isSigned);

		if (!hasIsSigned)
		{
			return false;
		}

		const bool hasItemCount = ReadVarintU32(reader, type.m_ItemCount);

		if (!hasItemCount)
		{
			return false;
		}

		const bool isValidSize =
			type.m_EnumBytes == 1 || type.m_EnumBytes == 2 || type.m_EnumBytes == 4 || type.m_EnumBytes == 8;

		if (!isValidSize)
		{
			return Fail(reader, reflect::BinaryStatus::MALFORMED);
		}

		type.m_IsEnumSigned = isSigned != 0;
		type.m_MinimumBytes = type.m_EnumBytes;
		type.m_SizeState = SizeState::DONE;
		type.m_FirstItem = static_cast<u32>(reader.m_EnumValues.m_Count);

		for (u32 i = 0; i < type.m_ItemCount; ++i)
		{
			WireEnumValue value;
			u64 number = 0;

			const bool hasNameHash = ReadU64(reader, value.m_NameHash);

			if (!hasNameHash)
			{
				return false;
			}

			const bool hasNumber = ReadU64(reader, number);

			if (!hasNumber)
			{
				return false;
			}

			value.m_Value = static_cast<i64>(number);

			if (!core::Push(reader.m_EnumValues, value))
			{
				return Fail(reader, reflect::BinaryStatus::OUT_OF_MEMORY);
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

			const bool hasNameHash = ReadU64(reader, field.m_NameHash);

			if (!hasNameHash)
			{
				return false;
			}

			const bool hasContainer = ReadU8(reader, container);

			if (!hasContainer)
			{
				return false;
			}

			if (container > static_cast<u8>(reflect::ContainerType::VECTOR))
			{
				return Fail(reader, reflect::BinaryStatus::MALFORMED);
			}

			field.m_Container = static_cast<reflect::ContainerType>(container);

			bool isCountRead = true;

			if (field.m_Container == reflect::ContainerType::ARRAY)
			{
				isCountRead = ReadVarintU32(reader, field.m_Count);
			}

			if (!isCountRead)
			{
				return false;
			}

			if (!ReadTypeAndTypeIndex(reader, field.m_Type, field.m_TypeIndex))
			{
				return false;
			}

			if (!core::Push(reader.m_Fields, field))
			{
				return Fail(reader, reflect::BinaryStatus::OUT_OF_MEMORY);
			}
		}

		return true;
	}

	bool IsValidTypeReference(const ReadState& reader, reflect::TypeCode typeCode, u32 typeIndex)
	{
		const bool hasTypeIndex = HasTypeIndex(typeCode);

		if (!hasTypeIndex)
		{
			return true;
		}

		return typeIndex < reader.m_Types.m_Count && reader.m_Types.m_Items[typeIndex].m_Type == typeCode;
	}

	u64 MultiplySaturated(u64 a, u64 b)
	{
		return (a != 0 && b > SATURATED_BYTES / a) ? SATURATED_BYTES : a * b;
	}

	u64 AddSaturated(u64 a, u64 b)
	{
		return b > SATURATED_BYTES - a ? SATURATED_BYTES : a + b;
	}

	u64 GetElementMinimumBytes(const ReadState& reader, reflect::TypeCode typeCode, u32 typeIndex)
	{
		switch (typeCode)
		{
			case reflect::TypeCode::NONE: return 0;
			case reflect::TypeCode::STRING: return 1; // the length
			case reflect::TypeCode::ENUM:
			case reflect::TypeCode::STRUCT: return reader.m_Types.m_Items[typeIndex].m_MinimumBytes;
			default: return GetScalarBytes(typeCode);
		}
	}

	bool IsElementFixedSize(const ReadState& reader, reflect::TypeCode typeCode, u32 typeIndex)
	{
		if (typeCode == reflect::TypeCode::STRING)
		{
			return false;
		}

		return typeCode != reflect::TypeCode::STRUCT || reader.m_Types.m_Items[typeIndex].m_IsFixedSize;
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
			return Fail(reader, reflect::BinaryStatus::MALFORMED);
		}

		if (depth > MAX_NESTING_DEPTH)
		{
			return Fail(reader, reflect::BinaryStatus::NESTING_TOO_DEEP);
		}

		type.m_SizeState = SizeState::VISITING;
		u64 minimumBytes = 0;
		bool isFixedSize = true;

		for (u32 i = 0; i < type.m_ItemCount; ++i)
		{
			const WireField& field = reader.m_Fields.m_Items[type.m_FirstItem + i];

			if (field.m_Container == reflect::ContainerType::VECTOR)
			{
				minimumBytes = AddSaturated(minimumBytes, 1); // the count
				isFixedSize = false;
				continue;
			}

			bool areStructSizesComputed = true;

			if (field.m_Type == reflect::TypeCode::STRUCT)
			{
				areStructSizesComputed = ComputeStructSizes(reader, field.m_TypeIndex, depth + 1);
			}

			if (!areStructSizesComputed)
			{
				return false;
			}

			const u64 elementBytes = GetElementMinimumBytes(reader, field.m_Type, field.m_TypeIndex);

			minimumBytes = AddSaturated(minimumBytes, MultiplySaturated(elementBytes, field.m_Count));

			isFixedSize = isFixedSize && IsElementFixedSize(reader, field.m_Type, field.m_TypeIndex);
		}

		type.m_MinimumBytes = minimumBytes;
		type.m_IsFixedSize = isFixedSize;
		type.m_SizeState = SizeState::DONE;

		return true;
	}

	bool ParseSchema(ReadState& reader, reflect::TypeCode& rootType, u32& rootTypeIndex)
	{
		if (!ReadTypeAndTypeIndex(reader, rootType, rootTypeIndex))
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
			return Fail(reader, reflect::BinaryStatus::TRUNCATED);
		}

		if (!core::SetCount(reader.m_Types, typeCount))
		{
			return Fail(reader, reflect::BinaryStatus::OUT_OF_MEMORY);
		}

		for (u32 i = 0; i < typeCount; ++i)
		{
			WireType& type = reader.m_Types.m_Items[i];

			if (!ReadType(reader, type.m_Type))
			{
				return false;
			}

			if (!HasTypeIndex(type.m_Type))
			{
				return Fail(reader, reflect::BinaryStatus::MALFORMED);
			}

			const bool isParsed =
				type.m_Type == reflect::TypeCode::ENUM
					? ParseEnumType(reader, type)
					: ParseStructType(reader, type);

			if (!isParsed)
			{
				return false;
			}
		}

		if (GetRemainingBytes(reader) != 0)
		{
			return Fail(reader, reflect::BinaryStatus::MALFORMED);
		}

		const bool isRootValid = IsValidTypeReference(reader, rootType, rootTypeIndex);

		if (!isRootValid)
		{
			return Fail(reader, reflect::BinaryStatus::MALFORMED);
		}

		for (const WireField& field : reader.m_Fields)
		{
			if (!IsValidTypeReference(reader, field.m_Type, field.m_TypeIndex))
			{
				return Fail(reader, reflect::BinaryStatus::MALFORMED);
			}
		}

		for (u32 i = 0; i < typeCount; ++i)
		{
			if (!ComputeStructSizes(reader, i, 0))
			{
				return false;
			}
		}

		const bool isLocalFieldsAllocated = core::SetCount(reader.m_LocalFields, reader.m_Fields.m_Count);

		if (!isLocalFieldsAllocated)
		{
			return Fail(reader, reflect::BinaryStatus::OUT_OF_MEMORY);
		}

		const bool isLocalEnumValuesAllocated = core::SetCount(reader.m_LocalEnumValues, reader.m_EnumValues.m_Count);

		if (!isLocalEnumValuesAllocated)
		{
			return Fail(reader, reflect::BinaryStatus::OUT_OF_MEMORY);
		}

		const bool isEnumValueFlagsAllocated = core::SetCount(reader.m_HasLocalEnumValue, reader.m_EnumValues.m_Count);

		if (!isEnumValueFlagsAllocated)
		{
			return Fail(reader, reflect::BinaryStatus::OUT_OF_MEMORY);
		}

		return true;
	}

	const reflect::FieldInfo* FindLocalField(const reflect::TypeInfo& local, u64 nameHash, u32& searchStart)
	{
		for (u32 i = 0; i < local.m_FieldCount; ++i)
		{
			const u32 index = (searchStart + i) % local.m_FieldCount;
			const reflect::FieldInfo& field = local.m_Fields[index];

			if (field.m_NameHash == nameHash)
			{
				searchStart = index + 1;

				return (field.m_Flags & reflect::field_flags::TRANSIENT) != 0 ? nullptr : &field;
			}
		}

		return nullptr;
	}

	void BindStruct(ReadState& reader, u32 wireTypeIndex, const reflect::TypeInfo& local);

	// True when one stored field is, byte for byte, the current field at `expectedOffset`.
	bool IsCopyableField(ReadState& reader, const WireField& wire, const reflect::FieldInfo& local, u32 expectedOffset)
	{
		const reflect::TypeInfo& element = *local.m_Type;
		const bool isSameShape = wire.m_Type == element.m_Type &&
			wire.m_Container == local.m_Container &&
			wire.m_Container != reflect::ContainerType::VECTOR &&
			wire.m_Count == local.m_Count &&
			local.m_Offset == expectedOffset &&
			local.m_ElementSize == element.m_Size;

		if (!isSameShape)
		{
			return false;
		}

		if (element.m_Type != reflect::TypeCode::STRUCT)
		{
			// bools are normalised and enums remapped one at a time
			return IsNumberType(element.m_Type);
		}

		BindStruct(reader, wire.m_TypeIndex, element);

		return reader.m_Types.m_Items[wire.m_TypeIndex].m_CanCopyWhole;
	}

	void BindStruct(ReadState& reader, u32 wireTypeIndex, const reflect::TypeInfo& local)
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
			const reflect::FieldInfo* field = FindLocalField(local, wire.m_NameHash, searchStart);
			reader.m_LocalFields.m_Items[type.m_FirstItem + i] = field;

			if (canCopyWhole)
			{
				canCopyWhole = field == &local.m_Fields[i] &&
					IsCopyableField(reader, wire, *field, expectedOffset);
			}

			if (canCopyWhole)
			{
				expectedOffset +=
					field->m_ElementSize * (field->m_Container == reflect::ContainerType::ARRAY ? field->m_Count : 1);
			}
		}

		type.m_CanCopyWhole = canCopyWhole && expectedOffset == local.m_Size;
	}

	// The first enum value of `local` whose name hashes to `nameHash`; false when there is none.
	bool FindLocalEnumValue(const reflect::TypeInfo& local, u64 nameHash, u32& valueIndex)
	{
		for (u32 k = 0; k < local.m_EnumValueCount; ++k)
		{
			if (core::Fnv1a64(std::string_view(local.m_EnumValues[k].m_Name)) == nameHash)
			{
				valueIndex = k;

				return true;
			}
		}

		return false;
	}

	void BindEnum(ReadState& reader, u32 wireTypeIndex, const reflect::TypeInfo& local)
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
			u32 localValueIndex = 0;
			const bool isFound = FindLocalEnumValue(local, wire.m_NameHash, localValueIndex);

			if (isFound)
			{
				reader.m_LocalEnumValues.m_Items[row] = local.m_EnumValues[localValueIndex].m_Value;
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

	NumberValue DecodeNumber(reflect::TypeCode typeCode, const u8* data)
	{
		NumberValue number;
		number.m_IsFloat = typeCode == reflect::TypeCode::F32 || typeCode == reflect::TypeCode::F64;
		number.m_IsSigned = typeCode >= reflect::TypeCode::I8 && typeCode <= reflect::TypeCode::I64;

		if (typeCode == reflect::TypeCode::F32)
		{
			f32 value = 0.0f;
			std::memcpy(&value, data, sizeof(value));
			number.m_Float = value;
		}
		else if (typeCode == reflect::TypeCode::F64)
		{
			std::memcpy(&number.m_Float, data, sizeof(number.m_Float));
		}
		else
		{
			u64 raw = 0;
			std::memcpy(&raw, data, GetScalarBytes(typeCode));
			number.m_Unsigned = raw;

			if (number.m_IsSigned)
			{
				const u32 unusedBits = 64 - GetScalarBytes(typeCode) * 8;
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
			const bool isFinite = std::isfinite(number.m_Float);

			if (!isFinite)
			{
				return false;
			}

			const f64 floored = std::floor(number.m_Float);

			if (floored != number.m_Float)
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
			magnitude = isNegative
				? 0ull - static_cast<u64>(number.m_Signed)
				: static_cast<u64>(number.m_Signed);

			return true;
		}

		isNegative = false;
		magnitude = number.m_Unsigned;

		return true;
	}

	bool StoreNumber(ReadState& reader, const NumberValue& number, reflect::TypeCode typeCode, void* target)
	{
		if (typeCode == reflect::TypeCode::F32 || typeCode == reflect::TypeCode::F64)
		{
			f64 value = number.m_Float;

			if (!number.m_IsFloat)
			{
				value = number.m_IsSigned
					? static_cast<f64>(number.m_Signed)
					: static_cast<f64>(number.m_Unsigned);
			}

			if (typeCode == reflect::TypeCode::F64)
			{
				std::memcpy(target, &value, sizeof(value));

				return true;
			}

			if (!reflect::DoesNumberFitF32(value))
			{
				return Fail(reader, reflect::BinaryStatus::VALUE_OUT_OF_RANGE);
			}

			const f32 narrowed = static_cast<f32>(value);
			std::memcpy(target, &narrowed, sizeof(narrowed));

			return true;
		}

		bool isNegative = false;
		u64 magnitude = 0;

		if (!GetIntegerParts(number, isNegative, magnitude))
		{
			return Fail(reader, reflect::BinaryStatus::VALUE_OUT_OF_RANGE);
		}

		const u32 bytes = GetScalarBytes(typeCode);
		const u32 bits = bytes * 8;
		const bool isSignedTarget = typeCode >= reflect::TypeCode::I8 && typeCode <= reflect::TypeCode::I64;
		const u64 topBit = 1ull << (bits - 1);
		const u64 fullRange = bits == 64 ? ~0ull : (1ull << bits) - 1;
		const u64 positiveLimit = isSignedTarget ? topBit - 1 : fullRange;
		const u64 negativeLimit = isSignedTarget ? topBit : 0;

		if (magnitude > (isNegative ? negativeLimit : positiveLimit))
		{
			return Fail(reader, reflect::BinaryStatus::VALUE_OUT_OF_RANGE);
		}

		const u64 stored = isNegative ? 0ull - magnitude : magnitude;
		std::memcpy(target, &stored, bytes); // little-endian: the low bytes come first

		return true;
	}

	bool SkipElements(ReadState& reader, reflect::TypeCode typeCode, u32 typeIndex, u64 count);
	bool ReadField(ReadState& reader, const WireField& wire, char* object, const reflect::FieldInfo& local);

	bool SkipField(ReadState& reader, const WireField& wire)
	{
		u64 count = wire.m_Count;
		bool isCountRead = true;

		if (wire.m_Container == reflect::ContainerType::VECTOR)
		{
			isCountRead = ReadVarint(reader, count);
		}

		if (!isCountRead)
		{
			return false;
		}

		return SkipElements(reader, wire.m_Type, wire.m_TypeIndex, count);
	}

	bool SkipStrings(ReadState& reader, u64 count)
	{
		for (u64 i = 0; i < count; ++i)
		{
			u64 length = 0;
			const u8* data = nullptr;

			const bool hasLength = ReadVarint(reader, length);

			if (!hasLength)
			{
				return false;
			}

			const bool hasBytes = TakeBytes(reader, length, data);

			if (!hasBytes)
			{
				return false;
			}
		}

		return true;
	}

	bool SkipStructFields(ReadState& reader, const WireType& type)
	{
		for (u32 k = 0; k < type.m_ItemCount; ++k)
		{
			if (!SkipField(reader, reader.m_Fields.m_Items[type.m_FirstItem + k]))
			{
				return false;
			}
		}

		return true;
	}

	bool SkipStructs(ReadState& reader, const WireType& type, u64 count)
	{
		for (u64 i = 0; i < count; ++i)
		{
			if (!SkipStructFields(reader, type))
			{
				return false;
			}
		}

		return true;
	}

	bool SkipElements(ReadState& reader, reflect::TypeCode typeCode, u32 typeIndex, u64 count)
	{
		const u64 elementBytes = GetElementMinimumBytes(reader, typeCode, typeIndex);

		if (elementBytes == 0)
		{
			return true; // nothing is stored for an empty struct
		}

		if (count > GetRemainingBytes(reader) / elementBytes)
		{
			return Fail(reader, reflect::BinaryStatus::TRUNCATED);
		}

		if (IsElementFixedSize(reader, typeCode, typeIndex))
		{
			reader.m_Position += count * elementBytes;

			return true;
		}

		if (typeCode == reflect::TypeCode::STRING)
		{
			return SkipStrings(reader, count);
		}

		if (++reader.m_Depth > MAX_NESTING_DEPTH)
		{
			return Fail(reader, reflect::BinaryStatus::NESTING_TOO_DEEP);
		}

		const WireType& type = reader.m_Types.m_Items[typeIndex];

		const bool areStructsSkipped = SkipStructs(reader, type, count);

		if (!areStructsSkipped)
		{
			return false;
		}

		--reader.m_Depth;

		return true;
	}

	// The integer type an enum is stored as, for the range check of a number that goes into it.
	reflect::TypeCode GetEnumStorageType(const reflect::TypeInfo& type)
	{
		switch (type.m_Size)
		{
			case 1: return type.m_IsEnumSigned ? reflect::TypeCode::I8 : reflect::TypeCode::U8;
			case 2: return type.m_IsEnumSigned ? reflect::TypeCode::I16 : reflect::TypeCode::U16;
			case 4: return type.m_IsEnumSigned ? reflect::TypeCode::I32 : reflect::TypeCode::U32;
			default: return type.m_IsEnumSigned ? reflect::TypeCode::I64 : reflect::TypeCode::U64;
		}
	}

	// Maps a stored enum number to the current enum's value of the same name (`isRenumbered` tells whether a stored value
	// matched). False, with the status set, when the stored value has no current counterpart.
	bool RenumberEnumValue(ReadState& reader, const WireType& type, i64& value, bool& isRenumbered)
	{
		if (type.m_IsEnumIdentity)
		{
			return true;
		}

		for (u32 i = 0; i < type.m_ItemCount; ++i)
		{
			const u32 row = type.m_FirstItem + i;

			if (reader.m_EnumValues.m_Items[row].m_Value != value)
			{
				continue;
			}

			if (reader.m_HasLocalEnumValue.m_Items[row] == 0)
			{
				return Fail(reader, reflect::BinaryStatus::UNKNOWN_ENUM_VALUE);
			}

			value = reader.m_LocalEnumValues.m_Items[row];
			isRenumbered = true;

			return true;
		}

		return true;
	}

	bool ReadEnumValue
	(
		ReadState& reader,
		reflect::TypeCode wireType,
		u32 wireTypeIndex,
		void* target,
		const reflect::TypeInfo& local
	)
	{
		if (IsIntegerType(wireType))
		{
			const u8* data = nullptr;

			if (!TakeBytes(reader, GetScalarBytes(wireType), data))
			{
				return false;
			}

			return StoreNumber(reader, DecodeNumber(wireType, data), GetEnumStorageType(local), target);
		}

		if (wireType != reflect::TypeCode::ENUM)
		{
			return Fail(reader, reflect::BinaryStatus::TYPE_MISMATCH);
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

		bool isRenumbered = false;
		const bool isMapped = RenumberEnumValue(reader, type, value, isRenumbered);

		if (!isMapped)
		{
			return false;
		}

		if (isRenumbered)
		{
			reflect::WriteEnum(target, local, value); // one of the current type's own values

			return true;
		}

		// The stored number is kept (with or without a name), so it has to fit the current type.
		const NumberValue number
		{
			.m_Signed = value,
			.m_Unsigned = raw,
			.m_IsSigned = type.m_IsEnumSigned,
		};

		return StoreNumber(reader, number, GetEnumStorageType(local), target);
	}

	bool ReadStruct(ReadState& reader, u32 wireTypeIndex, char* object, const reflect::TypeInfo& local)
	{
		if (++reader.m_Depth > MAX_NESTING_DEPTH)
		{
			return Fail(reader, reflect::BinaryStatus::NESTING_TOO_DEEP);
		}

		const WireType& type = reader.m_Types.m_Items[wireTypeIndex];

		for (u32 i = 0; i < type.m_ItemCount; ++i)
		{
			// Rebinds when a nested value of a recursive type bound the same stored struct to another current type.
			BindStruct(reader, wireTypeIndex, local);
			const u32 row = type.m_FirstItem + i;
			const WireField& wire = reader.m_Fields.m_Items[row];
			const reflect::FieldInfo* field = reader.m_LocalFields.m_Items[row];
			const bool isRead = field ? ReadField(reader, wire, object, *field) : SkipField(reader, wire);

			if (!isRead)
			{
				return false;
			}
		}

		--reader.m_Depth;

		return true;
	}

	bool ReadValue
	(
		ReadState& reader,
		reflect::TypeCode wireType,
		u32 wireTypeIndex,
		char* target,
		const reflect::TypeInfo& local
	)
	{
		switch (local.m_Type)
		{
			case reflect::TypeCode::NONE: return SkipElements(reader, wireType, wireTypeIndex, 1);

			case reflect::TypeCode::STRUCT:
				if (wireType != reflect::TypeCode::STRUCT)
				{
					return Fail(reader, reflect::BinaryStatus::TYPE_MISMATCH);
				}

				return ReadStruct(reader, wireTypeIndex, target, local);

			case reflect::TypeCode::STRING:
			{
				if (wireType != reflect::TypeCode::STRING)
				{
					return Fail(reader, reflect::BinaryStatus::TYPE_MISMATCH);
				}

				u64 length = 0;
				const u8* data = nullptr;

				const bool hasLength = ReadVarint(reader, length);

				if (!hasLength)
				{
					return false;
				}

				const bool hasBytes = TakeBytes(reader, length, data);

				if (!hasBytes)
				{
					return false;
				}

				reinterpret_cast<std::string*>(target)->assign
				(
					reinterpret_cast<const char*>(data),
					static_cast<size_t>(length)
				);

				return true;
			}

			case reflect::TypeCode::BOOL:
			{
				if (wireType != reflect::TypeCode::BOOL)
				{
					return Fail(reader, reflect::BinaryStatus::TYPE_MISMATCH);
				}

				u8 value = 0;

				if (!ReadU8(reader, value))
				{
					return false;
				}

				*reinterpret_cast<bool*>(target) = value != 0;

				return true;
			}

			case reflect::TypeCode::ENUM: return ReadEnumValue(reader, wireType, wireTypeIndex, target, local);

			default: break;
		}

		if (!IsNumberType(wireType))
		{
			return Fail(reader, reflect::BinaryStatus::TYPE_MISMATCH);
		}

		const u8* data = nullptr;

		if (!TakeBytes(reader, GetScalarBytes(wireType), data))
		{
			return false;
		}

		if (wireType == local.m_Type)
		{
			std::memcpy(target, data, GetScalarBytes(wireType));

			return true;
		}

		return StoreNumber(reader, DecodeNumber(wireType, data), local.m_Type, target);
	}

	bool CanCopyWireElements(ReadState& reader, const WireField& wire, const reflect::FieldInfo& local)
	{
		const reflect::TypeInfo& element = *local.m_Type;

		if (wire.m_Type != element.m_Type || local.m_ElementSize != element.m_Size)
		{
			return false;
		}

		if (element.m_Type != reflect::TypeCode::STRUCT)
		{
			return IsNumberType(element.m_Type);
		}

		BindStruct(reader, wire.m_TypeIndex, element);

		return reader.m_Types.m_Items[wire.m_TypeIndex].m_CanCopyWhole;
	}

	// Reads `readCount` stored elements (each at least `elementBytes` on the wire) into `elements`: one memcpy when the
	// wire layout equals the local one, otherwise element by element through ReadValue.
	bool ReadElements
	(
		ReadState& reader,
		const WireField& wire,
		const reflect::FieldInfo& local,
		char* elements,
		u64 readCount,
		u64 elementBytes
	)
	{
		if (CanCopyWireElements(reader, wire, local))
		{
			const u8* data = nullptr;

			if (!TakeBytes(reader, readCount * elementBytes, data))
			{
				return false;
			}

			std::memcpy(elements, data, static_cast<size_t>(readCount * elementBytes));

			return true;
		}

		for (u64 i = 0; i < readCount; ++i)
		{
			if (!ReadValue(reader, wire.m_Type, wire.m_TypeIndex, elements + i * local.m_ElementSize, *local.m_Type))
			{
				return false;
			}
		}

		return true;
	}

	bool ReadField(ReadState& reader, const WireField& wire, char* object, const reflect::FieldInfo& local)
	{
		char* address = object + local.m_Offset;

		if ((wire.m_Container == reflect::ContainerType::NONE) != (local.m_Container == reflect::ContainerType::NONE))
		{
			return Fail(reader, reflect::BinaryStatus::TYPE_MISMATCH);
		}

		if (wire.m_Container == reflect::ContainerType::NONE)
		{
			return ReadValue(reader, wire.m_Type, wire.m_TypeIndex, address, *local.m_Type);
		}

		u64 count = wire.m_Count;
		bool isCountRead = true;

		if (wire.m_Container == reflect::ContainerType::VECTOR)
		{
			isCountRead = ReadVarint(reader, count);
		}

		if (!isCountRead)
		{
			return false;
		}

		const u64 elementBytes = GetElementMinimumBytes(reader, wire.m_Type, wire.m_TypeIndex);

		if (elementBytes == 0)
		{
			if (count > MAX_ZERO_WIRE_ELEMENTS)
			{
				return Fail(reader, reflect::BinaryStatus::MALFORMED);
			}
		}
		else if (count > GetRemainingBytes(reader) / elementBytes)
		{
			return Fail(reader, reflect::BinaryStatus::TRUNCATED);
		}

		char* elements = address;
		u64 readCount = count < local.m_Count ? count : local.m_Count;

		if (local.m_Container == reflect::ContainerType::VECTOR)
		{
			const u64 bytesLeft = MAX_VECTOR_LOCAL_BYTES - reader.m_VectorLocalBytes;

			if (local.m_ElementSize > 0 && count > bytesLeft / local.m_ElementSize)
			{
				return Fail(reader, reflect::BinaryStatus::MALFORMED);
			}

			reader.m_VectorLocalBytes += count * local.m_ElementSize;

			// Two steps so that elements read from the file start from defaults, as in the JSON reader.
			local.m_VectorOperations->m_Resize(address, 0);
			local.m_VectorOperations->m_Resize(address, count);

			elements = static_cast<char*>(local.m_VectorOperations->m_Data(address));
			readCount = count;
		}

		if (elementBytes == 0)
		{
			// Elements without bytes (empty structs) are not visited, so the type check ReadValue makes happens here:
			// only a struct can come from them.
			const reflect::TypeCode localType = local.m_Type->m_Type;
			const bool isConvertible = localType == reflect::TypeCode::NONE ||
				(localType == reflect::TypeCode::STRUCT && wire.m_Type == reflect::TypeCode::STRUCT);

			if (readCount > 0 && !isConvertible)
			{
				return Fail(reader, reflect::BinaryStatus::TYPE_MISMATCH);
			}
		}
		else if (readCount > 0)
		{
			const bool areElementsRead = ReadElements(reader, wire, local, elements, readCount, elementBytes);

			if (!areElementsRead)
			{
				return false;
			}
		}

		return SkipElements(reader, wire.m_Type, wire.m_TypeIndex, count - readCount);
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
} // namespace

namespace reflect
{
	const char* GetBinaryStatusName(reflect::BinaryStatus status)
	{
		switch (status)
		{
			case reflect::BinaryStatus::OK: return "OK";
			case reflect::BinaryStatus::OUT_OF_MEMORY: return "OUT_OF_MEMORY";
			case reflect::BinaryStatus::BAD_MAGIC: return "BAD_MAGIC";
			case reflect::BinaryStatus::UNSUPPORTED_FORMAT_VERSION: return "UNSUPPORTED_FORMAT_VERSION";
			case reflect::BinaryStatus::TRUNCATED: return "TRUNCATED";
			case reflect::BinaryStatus::MALFORMED: return "MALFORMED";
			case reflect::BinaryStatus::TYPE_MISMATCH: return "TYPE_MISMATCH";
			case reflect::BinaryStatus::VALUE_OUT_OF_RANGE: return "VALUE_OUT_OF_RANGE";
			case reflect::BinaryStatus::UNKNOWN_ENUM_VALUE: return "UNKNOWN_ENUM_VALUE";
			case reflect::BinaryStatus::NESTING_TOO_DEEP: return "NESTING_TOO_DEEP";
			case reflect::BinaryStatus::UNRESOLVED_TYPE: return "UNRESOLVED_TYPE";
		}

		return "UNKNOWN";
	}

	reflect::BinaryStatus WriteBinary
	(
		core::Array<u8>& output,
		const void* object,
		const reflect::TypeInfo& type,
		const BinaryWriteOptions& options,
		core::Allocator scratch
	)
	{
		core::Clear(output);
		core::Array<const reflect::TypeInfo*> types(scratch);
		core::Array<const reflect::TypeInfo*> packedStructs(scratch);

		const reflect::BinaryStatus collectStatus = CollectTypes(types, packedStructs, type);

		if (collectStatus != reflect::BinaryStatus::OK)
		{
			return collectStatus;
		}

		WriteState writer;
		writer.m_Output = &output;
		writer.m_PackedStructs = &packedStructs;

		if (!ExtendOutput(writer, BINARY_HEADER_BYTES))
		{
			return reflect::BinaryStatus::OUT_OF_MEMORY;
		}

		AppendSchema(writer, types, type);
		const u64 schemaEnd = output.m_Count;
		WriteValue(writer, static_cast<const char*>(object), type);

		if (writer.m_IsOutOfMemory)
		{
			core::Clear(output); // the header is not written yet: return nothing, not a partial file

			return reflect::BinaryStatus::OUT_OF_MEMORY;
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

		return reflect::BinaryStatus::OK;
	}

	reflect::BinaryStatus ReadBinaryHeader(std::span<const u8> bytes, BinaryHeader& header)
	{
		if (bytes.size() < BINARY_HEADER_BYTES)
		{
			if (bytes.size() < sizeof(u32))
			{
				return reflect::BinaryStatus::TRUNCATED;
			}

			const u32 magic = GetU32(bytes.data());

			return magic != BINARY_MAGIC ? reflect::BinaryStatus::BAD_MAGIC : reflect::BinaryStatus::TRUNCATED;
		}

		const u8* data = bytes.data();

		if (GetU32(data) != BINARY_MAGIC)
		{
			return reflect::BinaryStatus::BAD_MAGIC;
		}

		header.m_FormatVersion = GetU16(data + HEADER_OFFSET_FORMAT_VERSION);
		header.m_DocumentVersion = GetU32(data + HEADER_OFFSET_DOCUMENT_VERSION);
		header.m_SchemaBytes = GetU32(data + HEADER_OFFSET_SCHEMA_BYTES);
		header.m_RootTypeId = GetU64(data + HEADER_OFFSET_ROOT_TYPE_ID);
		header.m_PayloadBytes = GetU64(data + HEADER_OFFSET_PAYLOAD_BYTES);

		return header.m_FormatVersion > BINARY_FORMAT_VERSION
			? reflect::BinaryStatus::UNSUPPORTED_FORMAT_VERSION
			: reflect::BinaryStatus::OK;
	}

	BinaryReadResult ReadBinary(std::span<const u8> bytes, void* object, const reflect::TypeInfo& type, core::Allocator scratch)
	{
		BinaryReadResult result;
		BinaryHeader header;
		result.m_Status = ReadBinaryHeader(bytes, header);

		if (result.m_Status != reflect::BinaryStatus::OK)
		{
			return result;
		}

		result.m_DocumentVersion = header.m_DocumentVersion;
		const u64 schemaEnd = BINARY_HEADER_BYTES + static_cast<u64>(header.m_SchemaBytes);

		const u64 byteCount = bytes.size();

		if (header.m_PayloadBytes > SATURATED_BYTES - schemaEnd || schemaEnd + header.m_PayloadBytes > byteCount)
		{
			result.m_Status = reflect::BinaryStatus::TRUNCATED;

			return result;
		}

		const u64 fileEnd = schemaEnd + header.m_PayloadBytes;

		if (fileEnd != bytes.size())
		{
			result.m_Status = reflect::BinaryStatus::MALFORMED;
			result.m_Offset = fileEnd;

			return result;
		}

		// A field without a resolved type would be dereferenced while reading: refuse the whole read first.
		result.m_Status = CheckFieldTypesResolved(type, nullptr);

		if (result.m_Status != reflect::BinaryStatus::OK)
		{
			return result;
		}

		ReadState reader(scratch);
		reader.m_Data = bytes.data();
		reader.m_Position = BINARY_HEADER_BYTES;
		reader.m_End = schemaEnd;
		reflect::TypeCode rootType = reflect::TypeCode::NONE;
		u32 rootTypeIndex = 0;

		if (ParseSchema(reader, rootType, rootTypeIndex))
		{
			reader.m_End = fileEnd;

			const bool isRootRead = ReadValue(reader, rootType, rootTypeIndex, static_cast<char*>(object), type);

			if (isRootRead && reader.m_Position != fileEnd)
			{
				Fail(reader, reflect::BinaryStatus::MALFORMED);
			}
		}

		result.m_Status = reader.m_Status;
		result.m_Offset = reader.m_Position;

		return result;
	}
} // namespace reflect
