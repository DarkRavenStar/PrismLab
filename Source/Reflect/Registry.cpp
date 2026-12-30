// Source/Reflect/Registry.cpp
// Type registry: builtin types, registration (hot-reload safe), Finalize (field type resolution and size checks),
// lookups.

#include "Reflect/Registry.h"

#include <cmath>
#include <cstring>
#include <string>

namespace
{

	// The smallest magnitude that rounds to infinity as an f32: the largest finite f32 plus half of its last step.
	constexpr f64 F32_OVERFLOW_MAGNITUDE = 0x1.ffffffp+127;

	constexpr reflect::TypeInfo MakeBuiltinType(const char* name, reflect::TypeCode typeCode, u32 size, u32 align)
	{
		reflect::TypeInfo type{};
		type.m_Name = name;
		type.m_Namespace = "";
		type.m_Id = reflect::TypeIDFromName(name);
		type.m_Type = typeCode;
		type.m_Size = size;
		type.m_AlignmentBytes = align;

		return type;
	}

	// Builtin element types, constant data (no mutable global; the registry points at these rows). The names are the ones TypeNameOf<T>() gives (Registry.h).
	constexpr reflect::TypeInfo BUILTIN_TYPES[] =
	{
		MakeBuiltinType("bool", reflect::TypeCode::BOOL, sizeof(bool), alignof(bool)),
		MakeBuiltinType("i8", reflect::TypeCode::I8, 1, 1),
		MakeBuiltinType("i16", reflect::TypeCode::I16, 2, 2),
		MakeBuiltinType("i32", reflect::TypeCode::I32, 4, 4),
		MakeBuiltinType("i64", reflect::TypeCode::I64, 8, alignof(i64)),
		MakeBuiltinType("u8", reflect::TypeCode::U8, 1, 1),
		MakeBuiltinType("u16", reflect::TypeCode::U16, 2, 2),
		MakeBuiltinType("u32", reflect::TypeCode::U32, 4, 4),
		MakeBuiltinType("u64", reflect::TypeCode::U64, 8, alignof(u64)),
		MakeBuiltinType("f32", reflect::TypeCode::F32, 4, 4),
		MakeBuiltinType("f64", reflect::TypeCode::F64, 8, alignof(f64)),
		MakeBuiltinType
		(
			"std::string",
			reflect::TypeCode::STRING,
			sizeof(std::string),
			alignof(std::string)
		),
	};

	const char* IntegerTypeName(bool isSigned, size_t size)
	{
		switch (size)
		{
			case 1: return isSigned ? "i8" : "u8";
			case 2: return isSigned ? "i16" : "u16";
			case 4: return isSigned ? "i32" : "u32";
			default: return isSigned ? "i64" : "u64";
		}
	}

	// A spelling of a builtin type name and the builtin it resolves to.
	struct Alias
	{
		const char* m_Name;
		const char* m_BuiltinName;
	};

	void AddBuiltins(reflect::Registry& registry)
	{
		for (const reflect::TypeInfo& builtin : BUILTIN_TYPES)
		{
			registry.m_TypesById.FindOrInsert(builtin.m_Id) = &builtin;
		}

		// Spellings a header may use for the builtins (generated fields resolve these names).
		const Alias aliases[] =
		{
			{ .m_Name = "float", .m_BuiltinName = "f32" },
			{ .m_Name = "double", .m_BuiltinName = "f64" },
			{ .m_Name = "string", .m_BuiltinName = "std::string" },
			{ .m_Name = "int8_t", .m_BuiltinName = "i8" },
			{ .m_Name = "int16_t", .m_BuiltinName = "i16" },
			{ .m_Name = "int32_t", .m_BuiltinName = "i32" },
			{ .m_Name = "int64_t", .m_BuiltinName = "i64" },
			{ .m_Name = "uint8_t", .m_BuiltinName = "u8" },
			{ .m_Name = "uint16_t", .m_BuiltinName = "u16" },
			{ .m_Name = "uint32_t", .m_BuiltinName = "u32" },
			{ .m_Name = "uint64_t", .m_BuiltinName = "u64" },
			{ .m_Name = "std::int8_t", .m_BuiltinName = "i8" },
			{ .m_Name = "std::int16_t", .m_BuiltinName = "i16" },
			{ .m_Name = "std::int32_t", .m_BuiltinName = "i32" },
			{ .m_Name = "std::int64_t", .m_BuiltinName = "i64" },
			{ .m_Name = "std::uint8_t", .m_BuiltinName = "u8" },
			{ .m_Name = "std::uint16_t", .m_BuiltinName = "u16" },
			{ .m_Name = "std::uint32_t", .m_BuiltinName = "u32" },
			{ .m_Name = "std::uint64_t", .m_BuiltinName = "u64" },
			{ .m_Name = "signed char", .m_BuiltinName = "i8" },
			{ .m_Name = "unsigned char", .m_BuiltinName = "u8" },
			{ .m_Name = "short", .m_BuiltinName = IntegerTypeName(true, sizeof(short)) },
			{
				.m_Name = "unsigned short",
				.m_BuiltinName = IntegerTypeName(false, sizeof(short)),
			},
			{ .m_Name = "int", .m_BuiltinName = IntegerTypeName(true, sizeof(int)) },
			{ .m_Name = "unsigned", .m_BuiltinName = IntegerTypeName(false, sizeof(u32)) },
			{
				.m_Name = "unsigned int",
				.m_BuiltinName = IntegerTypeName(false, sizeof(u32)),
			},
			{ .m_Name = "long", .m_BuiltinName = IntegerTypeName(true, sizeof(long)) },
			{
				.m_Name = "unsigned long",
				.m_BuiltinName = IntegerTypeName(false, sizeof(unsigned long)),
			},
			{
				.m_Name = "long long",
				.m_BuiltinName = IntegerTypeName(true, sizeof(long long)),
			},
			{
				.m_Name = "unsigned long long",
				.m_BuiltinName = IntegerTypeName(false, sizeof(unsigned long long)),
			},
		};

		for (const Alias& alias : aliases)
		{
			registry.m_BuiltinIdsByAlias.FindOrInsert(alias.m_Name) = reflect::TypeIDFromName(alias.m_BuiltinName);
		}
	}

	const reflect::TypeInfo* ResolveTypeBySpelledName
	(
		const reflect::Registry& registry,
		const reflect::TypeInfo& owner,
		std::string_view spelledName
	)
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

			if (const reflect::TypeInfo* t = FindType(registry, candidate))
			{
				return t;
			}

			if (scope.empty())
			{
				return nullptr;
			}

			const size_t separatorIndex = scope.rfind("::");
			scope = separatorIndex == std::string_view::npos
				? std::string_view()
				: scope.substr(0, separatorIndex);
		}
	}

	void AppendError
	(
		std::string* errors,
		const reflect::TypeInfo& owner,
		const reflect::FieldInfo& field,
		const std::string& message
	)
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

	// The checks on one resolved field that keep the consumers' byte arithmetic inside the struct.
	bool AreFieldBytesValid(std::string* errors, const reflect::TypeInfo& type, const reflect::FieldInfo& field)
	{
		bool isValid = true;

		// Consumers divide a byte count by the element size (undo diffs, array walks).
		if (field.m_ElementSize == 0)
		{
			isValid = false;
			AppendError(errors, type, field, "element size is zero");
		}

		if (field.m_Container == reflect::ContainerType::VECTOR && !field.m_VectorOperations)
		{
			isValid = false;
			AppendError(errors, type, field, "vector field without vector operations");
		}

		// Only an array holds several elements in place (FieldInfo::m_Count); the undo diff multiplies the element size
		// by the count for every container, so any other count would read past the field or compare nothing.
		if (field.m_Container != reflect::ContainerType::ARRAY && field.m_Count != 1)
		{
			isValid = false;
			AppendError(errors, type, field, "count " + std::to_string(field.m_Count) + " on a field that is not an array");
		}

		// The bytes the consumers touch must lie inside the struct: the elements of an array, the one member of a
		// plain field, and the std::vector object itself (the same size for every element type).
		u64 footprint = field.m_ElementSize;

		if (field.m_Container == reflect::ContainerType::ARRAY)
		{
			footprint = u64{ field.m_ElementSize } * field.m_Count;
		}
		else if (field.m_Container == reflect::ContainerType::VECTOR)
		{
			footprint = sizeof(std::vector<u8>);
		}

		if (u64{ field.m_Offset } + footprint > type.m_Size)
		{
			isValid = false;
			AppendError
			(
				errors,
				type,
				field,
				"offset " + std::to_string(field.m_Offset) + " and size " + std::to_string(footprint) +
					" extend beyond the struct of size " + std::to_string(type.m_Size)
			);
		}

		return isValid;
	}

	// Resolves the type of one field and checks it; false when the field is not valid (the reason goes to `errors`).
	bool FinalizeField
	(
		const reflect::Registry& registry,
		std::string* errors,
		const reflect::TypeInfo& type,
		reflect::FieldInfo& field
	)
	{
		const reflect::TypeInfo* resolved = field.m_TypeId != 0
			? reflect::FindTypeByID(registry, field.m_TypeId)
			: ResolveTypeBySpelledName(registry, type, field.m_TypeName);

		field.m_Type = resolved;

		if (!resolved)
		{
			AppendError
			(
				errors,
				type,
				field,
				std::string("type '") + (field.m_TypeName ? field.m_TypeName : "?") +
					"' is not reflected (tag it META_STRUCT/META_ENUM, or name the real type of an alias with "
					"META_PROPERTY(type = ...))"
			);

			return false;
		}

		bool isValid = true;

		if (resolved->m_Size != field.m_ElementSize)
		{
			isValid = false;
			AppendError
			(
				errors,
				type,
				field,
				"size " + std::to_string(field.m_ElementSize) + " does not match type '" + resolved->m_Name +
					"' of size " +
					std::to_string(resolved->m_Size) + " (spelled '" + field.m_TypeName + "')"
			);
		}

		const bool areBytesValid = AreFieldBytesValid(errors, type, field);

		return isValid && areBytesValid;
	}

	// Replaces the record with the same type and name as `newRecord`; true when one was replaced.
	bool ReplaceRecord(reflect::Registry& registry, const reflect::Record* newRecord)
	{
		bool wasReplaced = false;

		for (const reflect::Record*& record : registry.m_Records)
		{
			bool isSameRecord = std::strcmp(record->m_Type, newRecord->m_Type) == 0;

			if (isSameRecord)
			{
				isSameRecord = std::strcmp(record->m_Name, newRecord->m_Name) == 0;
			}

			if (isSameRecord)
			{
				record = newRecord;
				wasReplaced = true;
			}
		}

		return wasReplaced;
	}
} // namespace

namespace reflect
{
	reflect::Registry MakeRegistry()
	{
		reflect::Registry registry;
		AddBuiltins(registry);

		return registry;
	}

	void AddType(reflect::Registry& registry, reflect::TypeInfo* type)
	{
		registry.m_IsFinalized = false;
		const reflect::TypeInfo** found = registry.m_TypesById.Find(type->m_Id);

		if (found == nullptr)
		{
			registry.m_TypesById.FindOrInsert(type->m_Id) = type;
			registry.m_Types.push_back(type);

			return;
		}

		const bool isSameName = std::strcmp((*found)->m_Name, type->m_Name) == 0;

		if (!isSameName)
		{
			registry.m_RegistrationErrors.push_back
			(
				std::string("type '") + type->m_Name + "' collides on id " + std::to_string(type->m_Id) +
				" with already registered type '" + (*found)->m_Name + "'"
			);

			return;
		}

		for (reflect::TypeInfo*& registeredType : registry.m_Types)
		{
			if (registeredType == *found)
			{
				// hot reload: the new module's tables replace the old ones
				registeredType = type;
			}
		}

		*found = type;
	}

	void AddRecords(reflect::Registry& registry, const Record* records, u32 count)
	{
		for (u32 i = 0; i < count; ++i)
		{
			const bool wasReplaced = ReplaceRecord(registry, &records[i]);

			if (!wasReplaced)
			{
				registry.m_Records.push_back(&records[i]);
			}
		}
	}

	void AddTypedRecords(reflect::Registry& registry, const char* recordType, const void* rows, u32 count, u32 rowSize)
	{
		for (TypedRecords& table : registry.m_TypedRecords)
		{
			if (table.m_Rows == rows)
			{
				table =
				{
					.m_RecordType = recordType,
					.m_Rows = rows,
					.m_RowCount = count,
					.m_RowSize = rowSize,
				};

				return;
			}
		}

		registry.m_TypedRecords.push_back
		(
			{
				.m_RecordType = recordType,
				.m_Rows = rows,
				.m_RowCount = count,
				.m_RowSize = rowSize,
			}
		);
	}

	bool FinalizeRegistry(reflect::Registry& registry, std::string* errors)
	{
		bool isValid = registry.m_RegistrationErrors.empty();

		if (errors != nullptr)
		{
			for (const std::string& registrationError : registry.m_RegistrationErrors)
			{
				*errors += registrationError;
				*errors += '\n';
			}
		}

		for (reflect::TypeInfo* type : registry.m_Types)
		{
			for (u32 i = 0; i < type->m_FieldCount; ++i)
			{
				const bool isFieldValid = FinalizeField(registry, errors, *type, type->m_Fields[i]);
				isValid = isValid && isFieldValid;
			}
		}

		registry.m_IsFinalized = isValid;

		return isValid;
	}

	u64 LayoutHashOf(const reflect::TypeInfo& type)
	{
		u64 hash = core::LayoutHashBegin(type.m_Size, type.m_AlignmentBytes);

		for (u32 i = 0; i < type.m_FieldCount; ++i)
		{
			const reflect::FieldInfo& field = type.m_Fields[i];
			hash = core::LayoutHashField(hash, field.m_Name, field.m_TypeName, field.m_Offset);
		}

		return hash;
	}

	const reflect::TypeInfo* FindType(const reflect::Registry& registry, std::string_view qualifiedName)
	{
		if (const reflect::TypeInfo* t = FindTypeByID(registry, reflect::TypeIDFromName(qualifiedName)))
		{
			if (std::string_view(t->m_Name) == qualifiedName)
			{
				return t;
			}
		}

		const u64* alias = registry.m_BuiltinIdsByAlias.Find(qualifiedName);

		return alias != nullptr ? FindTypeByID(registry, *alias) : nullptr;
	}

	const reflect::TypeInfo* FindTypeByID(const reflect::Registry& registry, u64 id)
	{
		const reflect::TypeInfo* const* found = registry.m_TypesById.Find(id);

		return found != nullptr ? *found : nullptr;
	}

	const reflect::FieldInfo* FindField(const reflect::TypeInfo& type, std::string_view name)
	{
		const u64 nameHash = core::Fnv1a64(name);

		for (u32 i = 0; i < type.m_FieldCount; ++i)
		{
			const reflect::FieldInfo& field = type.m_Fields[i];

			if (field.m_NameHash == nameHash && name == field.m_Name)
			{
				return &field;
			}
		}

		return nullptr;
	}

	const EnumValue* FindEnumValue(const reflect::TypeInfo& type, std::string_view name)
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

	const EnumValue* FindEnumValue(const reflect::TypeInfo& type, i64 value)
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

	std::vector<const Record*> FindRecords(const reflect::Registry& registry, std::string_view recordType)
	{
		std::vector<const Record*> matchingRecords;

		for (const Record* r : registry.m_Records)
		{
			if (recordType == r->m_Type)
			{
				matchingRecords.push_back(r);
			}
		}

		return matchingRecords;
	}

	std::vector<TypedRecords> FindTypedTables(const reflect::Registry& registry, std::string_view recordType, u32 rowSize)
	{
		std::vector<TypedRecords> tables;

		for (const TypedRecords& table : registry.m_TypedRecords)
		{
			if (recordType == table.m_RecordType && table.m_RowSize == rowSize)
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

	i64 ReadEnum(const void* value, const reflect::TypeInfo& type)
	{
		switch (type.m_Size)
		{
			case 1:
			{
				u8 bits;
				std::memcpy(&bits, value, 1);

				return type.m_IsEnumSigned
					? static_cast<i64>(static_cast<i8>(bits))
					: static_cast<i64>(bits);
			}
			case 2:
			{
				u16 bits;
				std::memcpy(&bits, value, 2);

				return type.m_IsEnumSigned
					? static_cast<i64>(static_cast<i16>(bits))
					: static_cast<i64>(bits);
			}
			case 4:
			{
				u32 bits;
				std::memcpy(&bits, value, 4);

				return type.m_IsEnumSigned
					? static_cast<i64>(static_cast<i32>(bits))
					: static_cast<i64>(bits);
			}
			default:
			{
				i64 bits;
				std::memcpy(&bits, value, 8);

				return bits;
			}
		}
	}

	void WriteEnum(void* value, const reflect::TypeInfo& type, i64 number)
	{
		// Little-endian on every target we build for: the low bytes are the value.
		std::memcpy(value, &number, type.m_Size <= 8 ? type.m_Size : 8);
	}

	bool DoesNumberFitEnum(const reflect::TypeInfo& type, i64 number)
	{
		if (type.m_Size >= sizeof(i64))
		{
			return true;
		}

		const u32 bits = type.m_Size * 8;
		const i64 minimum = type.m_IsEnumSigned ? -(i64{ 1 } << (bits - 1)) : 0;
		const i64 maximum = type.m_IsEnumSigned ? (i64{ 1 } << (bits - 1)) - 1 : (i64{ 1 } << bits) - 1;

		return number >= minimum && number <= maximum;
	}

	bool DoesNumberFitF32(f64 number)
	{
		const bool isFinite = std::isfinite(number);
		const f64 magnitude = std::fabs(number);

		return !isFinite || magnitude < F32_OVERFLOW_MAGNITUDE;
	}
} // namespace reflect
