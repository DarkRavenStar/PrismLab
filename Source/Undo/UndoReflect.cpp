// Source/Undo/UndoReflect.cpp
#include "Undo/UndoReflect.h"

#include <cstring>
#include <span>
#include <string>

#include "Reflect/Registry.h"

namespace
{
	using undo::ChangeDesc;
	using undo::ChangeDomain;
	using undo::ChangeTarget;
	using undo::IsTriviallyCopyable;
	using undo::PayloadEncoding;
	using undo::RecordChange;
	using undo::RecordedDiff;
	using undo::UndoHistory;

	std::span<const u8> AsBytes(const void* data, std::size_t size)
	{
		return { static_cast<const u8*>(data), size };
	}

	bool IsFieldTriviallyCopyable(const reflect::FieldInfo& field)
	{
		return field.m_Container != reflect::ContainerType::VECTOR && field.m_Type != nullptr &&
			IsTriviallyCopyable(*field.m_Type);
	}

	// One field (not a nested struct to walk): compares and records. Returns 1 when recorded, 0 when equal, -1 when skipped.
	int RecordOneField(
		UndoHistory& history,
		const ChangeDomain* domain,
		ChangeTarget target,
		const reflect::FieldInfo& field,
		u32 offset,
		const void* oldValue,
		const void* newValue,
		const char* path
	)
	{
		ChangeDesc desc;
		desc.m_Domain = domain;
		desc.m_TargetIndex = target.m_Index;
		desc.m_TargetGeneration = target.m_Generation;
		desc.m_ValueType = field.m_Type;
		desc.m_Field = &field;
		desc.m_Path = path;
		desc.m_Offset = offset;

		if (field.m_Container == reflect::ContainerType::VECTOR)
		{
			if (field.m_VectorOperations == nullptr || field.m_Type == nullptr ||
				!IsTriviallyCopyable(*field.m_Type))
			{
				return -1;
			}

			const reflect::VectorOperations& operations = *field.m_VectorOperations;
			// m_Data takes a mutable vector; nothing is written
			void* const oldVector = const_cast<void*>(oldValue);
			void* const newVector = const_cast<void*>(newValue);
			const std::size_t oldSize =
				operations.m_ElementCount(oldVector) * operations.m_ElementSize;
			const std::size_t newSize =
				operations.m_ElementCount(newVector) * operations.m_ElementSize;
			const void* oldData = oldSize > 0 ? operations.m_Data(oldVector) : nullptr;
			const void* newData = newSize > 0 ? operations.m_Data(newVector) : nullptr;

			if (oldSize == newSize &&
				(oldSize == 0 || std::memcmp(oldData, newData, oldSize) == 0))
			{
				return 0;
			}

			desc.m_Encoding = PayloadEncoding::VECTOR;
			RecordChange(history, desc, AsBytes(oldData, oldSize), AsBytes(newData, newSize));

			return 1;
		}

		if (field.m_Type != nullptr && field.m_Type->m_Type == reflect::TypeCode::STRING &&
			field.m_Container == reflect::ContainerType::NONE)
		{
			const std::string& oldText = *static_cast<const std::string*>(oldValue);
			const std::string& newText = *static_cast<const std::string*>(newValue);

			if (oldText == newText)
			{
				return 0;
			}

			desc.m_Encoding = PayloadEncoding::STRING;
			RecordChange
			(
				history,
				desc,
				AsBytes(oldText.data(), oldText.size()),
				AsBytes(newText.data(), newText.size())
			);

			return 1;
		}

		if (!IsFieldTriviallyCopyable(field))
		{
			return -1; // a fixed array of strings, or an unresolved type
		}

		const std::size_t size = static_cast<std::size_t>(field.m_ElementSize) * field.m_Count;

		if (std::memcmp(oldValue, newValue, size) == 0)
		{
			return 0;
		}

		desc.m_Encoding = PayloadEncoding::BYTES;
		RecordChange(history, desc, AsBytes(oldValue, size), AsBytes(newValue, size));

		return 1;
	}

	void Walk(
		UndoHistory& history,
		const ChangeDomain* domain,
		ChangeTarget target,
		const reflect::TypeInfo& type,
		const u8* before,
		const u8* after,
		u32 baseOffset,
		const std::string& prefix,
		RecordedDiff& result
	)
	{
		for (const reflect::FieldInfo& field : reflect::Fields(type))
		{
			if ((field.m_Flags & reflect::field_flags::TRANSIENT) != 0)
			{
				continue;
			}

			const std::string path = prefix + field.m_Name;
			const u8* const oldValue = before + field.m_Offset;
			const u8* const newValue = after + field.m_Offset;
			const u32 offset = baseOffset + field.m_Offset;
			const bool isNestedStruct = field.m_Container == reflect::ContainerType::NONE &&
				field.m_Type != nullptr && field.m_Type->m_Type == reflect::TypeCode::STRUCT;

			if (isNestedStruct)
			{
				Walk
				(
					history,
					domain,
					target,
					*field.m_Type,
					oldValue,
					newValue,
					offset,
					path + ".",
					result
				);

				continue;
			}

			const int outcome = RecordOneField
			(
				history,
				domain,
				target,
				field,
				offset,
				oldValue,
				newValue,
				path.c_str()
			);

			if (outcome > 0)
			{
				++result.m_ChangeCount;
			}
			else if (outcome < 0)
			{
				++result.m_SkippedCount;
			}
		}
	}
} // namespace

namespace undo
{
	bool IsTriviallyCopyable(const reflect::TypeInfo& type)
	{
		switch (type.m_Type)
		{
		case reflect::TypeCode::STRING:
		case reflect::TypeCode::NONE: return false;
		case reflect::TypeCode::STRUCT:
			for (const reflect::FieldInfo& field : reflect::Fields(type))
			{
				if (!IsFieldTriviallyCopyable(field))
				{
					return false;
				}
			}

			return true;
		default: return true;
		}
	}

	bool IsPayloadValidForField(const reflect::FieldInfo& field, PayloadEncoding encoding, u64 size)
	{
		if (field.m_Type == nullptr)
		{
			return false;
		}

		switch (encoding)
		{
		case PayloadEncoding::BYTES:
			return IsFieldTriviallyCopyable(field) &&
				size <= static_cast<u64>(field.m_ElementSize) * field.m_Count;
		case PayloadEncoding::STRING:
			return field.m_Container == reflect::ContainerType::NONE &&
				field.m_Type->m_Type == reflect::TypeCode::STRING;
		case PayloadEncoding::VECTOR:
			return field.m_Container == reflect::ContainerType::VECTOR &&
				field.m_VectorOperations != nullptr && IsTriviallyCopyable(*field.m_Type) &&
				size % field.m_VectorOperations->m_ElementSize == 0;
		}

		return false;
	}

	RecordedDiff RecordReflectedDiff(
		UndoHistory& history,
		const ChangeDomain* domain,
		ChangeTarget target,
		const reflect::TypeInfo& type,
		const void* before,
		const void* after,
		u32 baseOffset,
		const char* pathPrefix
	)
	{
		RecordedDiff result;
		Walk
		(
			history,
			domain,
			target,
			type,
			static_cast<const u8*>(before),
			static_cast<const u8*>(after),
			baseOffset,
			pathPrefix != nullptr ? pathPrefix : "",
			result
		);

		return result;
	}

	bool RecordFieldChange(
		UndoHistory& history,
		const ChangeDomain* domain,
		ChangeTarget target,
		const reflect::FieldInfo& field,
		u32 offset,
		const void* oldValue,
		const void* newValue,
		const char* path
	)
	{
		return RecordOneField
			   (
				   history,
				   domain,
				   target,
				   field,
				   offset,
				   oldValue,
				   newValue,
				   path != nullptr ? path : field.m_Name
			   ) > 0;
	}
} // namespace undo
