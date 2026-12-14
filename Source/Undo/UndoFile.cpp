// Source/Undo/UndoFile.cpp
#include "Undo/UndoFile.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <type_traits>

#include "Core/Hash.h"
#include "Reflect/Registry.h"
#include "Undo/UndoReflect.h"

namespace
{
	using undo::ChangeDomain;
	using undo::IsPayloadValidForField;
	using undo::NO_STEP;
	using undo::PayloadEncoding;
	using undo::ROOT_STEP;
	using undo::UndoChange;
	using undo::UndoHistory;
	using undo::UndoStep;

	// Appends plain values to a byte vector (little-endian machines only: the same assumption as Reflect/Binary.h).
	struct Writer
	{
		std::vector<u8>& m_Bytes;

		template <typename T>
		void Put(T value)
		{
			static_assert(std::is_trivially_copyable_v<T>);
			const u8* const begin = reinterpret_cast<const u8*>(&value);
			m_Bytes.insert(m_Bytes.end(), begin, begin + sizeof(T));
		}

		void PutBytes(const void* data, std::size_t size)
		{
			const u8* const begin = static_cast<const u8*>(data);
			m_Bytes.insert(m_Bytes.end(), begin, begin + size);
		}
	};

	// Reads plain values; a read past the end sets m_IsFailed and returns zeros, so the caller checks once per record.
	struct Reader
	{
		std::span<const u8> m_Bytes;
		std::size_t m_Position = 0;
		bool m_IsFailed = false;

		template <typename T>
		T Get()
		{
			T value{};

			if (m_IsFailed || m_Bytes.size() - m_Position < sizeof(T))
			{
				m_IsFailed = true;

				return value;
			}

			std::memcpy(&value, m_Bytes.data() + m_Position, sizeof(T));
			m_Position += sizeof(T);

			return value;
		}

		// The next `size` bytes, or an empty span after setting m_IsFailed.
		std::span<const u8> GetBytes(std::size_t size)
		{
			if (m_IsFailed || m_Bytes.size() - m_Position < size)
			{
				m_IsFailed = true;

				return {};
			}

			const std::span<const u8> bytes = m_Bytes.subspan(m_Position, size);
			m_Position += size;

			return bytes;
		}
	};

	// a value type or field owner id of "none" (real ids are name hashes)
	constexpr u64 NO_ID = 0;

	// Index of `domain` in the caller's list, or the list size when it is not there.
	u32 IndexOfDomain(std::span<const ChangeDomain* const> domains, const ChangeDomain* domain)
	{
		for (u32 i = 0; i < domains.size(); ++i)
		{
			if (domains[i] == domain)
			{
				return i;
			}
		}

		return static_cast<u32>(domains.size());
	}

	// The reflected struct that owns `field`, and the field's index in it (false when the registry does not hold it).
	bool FindFieldOwner(
		const reflect::Registry& registry,
		const reflect::FieldInfo& field,
		const reflect::TypeInfo*& owner,
		u32& index
	)
	{
		for (const reflect::TypeInfo* type : registry.m_Types)
		{
			if (type->m_Fields != nullptr && &field >= type->m_Fields &&
				&field < type->m_Fields + type->m_FieldCount)
			{
				owner = type;
				index = static_cast<u32>(&field - type->m_Fields);

				return true;
			}
		}

		return false;
	}

	// True when the tree links of step `index` have the shape recording makes: a parent one level up, the children after
	// their step, the next sibling an older child of the same parent, Redo pointing at a child. Walks that follow these
	// links then end and stay inside the table. The parent of `index` is already known to come before it.
	bool IsTreeLinkValid(const std::vector<UndoStep>& steps, u32 index)
	{
		const UndoStep& step = steps[index];
		const bool isRoot = index == ROOT_STEP;

		if (step.m_Depth != (isRoot ? 0 : steps[step.m_Parent].m_Depth + 1))
		{
			return false;
		}

		const auto isChild = [&steps, index](u32 child)
		{
			return child == NO_STEP ||
				(child > index && child < steps.size() && steps[child].m_Parent == index);
		};

		const u32 sibling = step.m_NextSibling;
		const bool isSiblingValid = sibling == NO_STEP ||
			(!isRoot && sibling < index && sibling != ROOT_STEP &&
			 steps[sibling].m_Parent == step.m_Parent);

		return isChild(step.m_FirstChild) && isChild(step.m_RedoChild) && isSiblingValid;
	}

	// A vector payload holds whole elements; another size would be written past the end of the resized vector.
	bool IsVectorPayloadValid(const UndoChange& change)
	{
		if (change.m_Encoding != PayloadEncoding::VECTOR || change.m_Field == nullptr ||
			change.m_Field->m_VectorOperations == nullptr)
		{
			return true;
		}

		const u64 elementSize = change.m_Field->m_VectorOperations->m_ElementSize;

		return change.m_OldSize % elementSize == 0 && change.m_NewSize % elementSize == 0;
	}

	// A domain without its own m_Apply is written back by ApplyFieldChange, so both sides must suit the
	// field in their encoding; only a byte patch may go without a field, and its sides are equally long (one
	// range is written back and forth). The place inside the target is checked when it is applied: the file does
	// not say what the target is. A domain with m_Apply gives its payload its own meaning.
	bool IsFieldPayloadValid(const UndoChange& change)
	{
		if (change.m_Domain->m_Apply != nullptr)
		{
			return true;
		}

		if (change.m_Encoding == PayloadEncoding::BYTES && change.m_OldSize != change.m_NewSize)
		{
			return false;
		}

		if (change.m_Field == nullptr)
		{
			return change.m_Encoding == PayloadEncoding::BYTES;
		}

		return IsPayloadValidForField(*change.m_Field, change.m_Encoding, change.m_OldSize) &&
			IsPayloadValidForField(*change.m_Field, change.m_Encoding, change.m_NewSize);
	}

	// True when every index and range of the tables stays inside them, each step's changes follow the previous step's,
	// the tree has its parent before its children (PruneHistory and the navigation walks rely on all three) and the
	// step ids rise with the rows and stay below the next one (FindStepById).
	bool IsConsistent(const UndoHistory& history)
	{
		const u64 stepCount = history.m_Steps.size();
		const u64 changeCount = history.m_Changes.size();
		const u64 byteCount = history.m_Bytes.size();

		if (stepCount == 0 || history.m_Current >= stepCount ||
			(history.m_Saved != NO_STEP && history.m_Saved >= stepCount))
		{
			return false;
		}

		u64 changesBefore = 0;

		for (u32 i = 0; i < stepCount; ++i)
		{
			const UndoStep& step = history.m_Steps[i];
			const bool isParentValid =
				i == ROOT_STEP ? step.m_Parent == NO_STEP : step.m_Parent < i;
			const bool isIdValid = step.m_Id < history.m_NextStepId &&
				(i == ROOT_STEP || step.m_Id > history.m_Steps[i - 1].m_Id);

			if (!isParentValid || !isIdValid || !IsTreeLinkValid(history.m_Steps, i) ||
				step.m_FirstChange != changesBefore)
			{
				return false;
			}

			changesBefore += step.m_ChangeCount;
		}

		if (changesBefore != changeCount)
		{
			return false;
		}

		for (const UndoChange& change : history.m_Changes)
		{
			if (static_cast<u64>(change.m_OldBegin) + change.m_OldSize > byteCount ||
				static_cast<u64>(change.m_NewBegin) + change.m_NewSize > byteCount ||
				change.m_Encoding > PayloadEncoding::VECTOR || !IsVectorPayloadValid(change) ||
				!IsFieldPayloadValid(change) ||
				(change.m_Domain->m_OpCount > 0 && change.m_Op >= change.m_Domain->m_OpCount))
			{
				return false;
			}
		}

		return true;
	}

	// The resolved indices and ids of one change.
	struct ChangeIds
	{
		u32 m_DomainIndex = 0;
		u64 m_ValueTypeId = NO_ID;
		u64 m_FieldOwnerId = NO_ID;
		u32 m_FieldIndex = 0;
		u64 m_FieldNameHash = 0;
	};
} // namespace

namespace undo
{
	const char* GetUndoFileStatusName(UndoFileStatus status)
	{
		switch (status)
		{
		case UndoFileStatus::OK: return "OK";
		case UndoFileStatus::STEP_IS_OPEN: return "STEP_IS_OPEN";
		case UndoFileStatus::UNKNOWN_DOMAIN: return "UNKNOWN_DOMAIN";
		case UndoFileStatus::UNKNOWN_TYPE: return "UNKNOWN_TYPE";
		case UndoFileStatus::UNKNOWN_FIELD: return "UNKNOWN_FIELD";
		case UndoFileStatus::BAD_MAGIC: return "BAD_MAGIC";
		case UndoFileStatus::UNSUPPORTED_VERSION: return "UNSUPPORTED_VERSION";
		case UndoFileStatus::TRUNCATED: return "TRUNCATED";
		case UndoFileStatus::MALFORMED: return "MALFORMED";
		case UndoFileStatus::DOCUMENT_CHANGED: return "DOCUMENT_CHANGED";
		}

		return "";
	}

	UndoFileStatus WriteHistory(
		const UndoHistory& history,
		const UndoFileContext& context,
		std::vector<u8>& bytes
	)
	{
		if (IsStepOpen(history))
		{
			return UndoFileStatus::STEP_IS_OPEN;
		}

		// Resolve every pointer first, so a failure leaves nothing half written.
		std::vector<ChangeIds> ids(history.m_Changes.size());

		for (std::size_t i = 0; i < history.m_Changes.size(); ++i)
		{
			const UndoChange& change = history.m_Changes[i];
			ChangeIds& row = ids[i];
			row.m_DomainIndex = IndexOfDomain(context.m_Domains, change.m_Domain);

			if (row.m_DomainIndex == context.m_Domains.size())
			{
				return UndoFileStatus::UNKNOWN_DOMAIN;
			}

			if (change.m_ValueType != nullptr)
			{
				if (context.m_Registry == nullptr ||
					reflect::FindTypeById(*context.m_Registry, change.m_ValueType->m_Id) !=
						change.m_ValueType)
				{
					return UndoFileStatus::UNKNOWN_TYPE;
				}

				row.m_ValueTypeId = change.m_ValueType->m_Id;
			}

			if (change.m_Field != nullptr)
			{
				const reflect::TypeInfo* owner = nullptr;

				if (context.m_Registry == nullptr ||
					!FindFieldOwner(*context.m_Registry, *change.m_Field, owner, row.m_FieldIndex))
				{
					return UndoFileStatus::UNKNOWN_TYPE;
				}

				row.m_FieldOwnerId = owner->m_Id;
				row.m_FieldNameHash = change.m_Field->m_NameHash;
			}
		}

		std::vector<u8> file;
		Writer writer{ file };
		writer.Put<u32>(UNDO_FILE_MAGIC);
		writer.Put<u32>(UNDO_FILE_VERSION);
		writer.Put<u64>(context.m_DocumentHash);
		writer.Put<u32>(static_cast<u32>(history.m_Steps.size()));
		writer.Put<u32>(static_cast<u32>(history.m_Changes.size()));
		writer.Put<u32>(static_cast<u32>(history.m_Bytes.size()));
		writer.Put<u32>(history.m_Current);
		writer.Put<u32>(history.m_Saved);
		writer.Put<u32>(history.m_StepLimit);
		writer.Put<u32>(static_cast<u32>(context.m_Domains.size()));
		writer.Put<u32>(history.m_NextStepId);

		for (const ChangeDomain* domain : context.m_Domains)
		{
			const std::size_t length = std::strlen(domain->m_Name);
			writer.Put<u32>(static_cast<u32>(length));
			writer.PutBytes(domain->m_Name, length);
		}

		for (const UndoStep& step : history.m_Steps)
		{
			writer.PutBytes(step.m_Label, LABEL_CAPACITY);
			writer.Put<u32>(step.m_Parent);
			writer.Put<u32>(step.m_FirstChild);
			writer.Put<u32>(step.m_NextSibling);
			writer.Put<u32>(step.m_RedoChild);
			writer.Put<u32>(step.m_Depth);
			writer.Put<u32>(step.m_FirstChange);
			writer.Put<u32>(step.m_ChangeCount);
			writer.Put<u64>(step.m_TimeMs);
			writer.Put<u64>(step.m_CoalesceKey);
			writer.Put<u32>(step.m_Id);
		}

		for (std::size_t i = 0; i < history.m_Changes.size(); ++i)
		{
			const UndoChange& change = history.m_Changes[i];
			const ChangeIds& row = ids[i];
			writer.Put<u32>(row.m_DomainIndex);
			writer.Put<u16>(change.m_Op);
			writer.Put<u8>(static_cast<u8>(change.m_Encoding));
			writer.Put<u32>(change.m_TargetIndex);
			writer.Put<u32>(change.m_TargetGeneration);
			writer.Put<u64>(row.m_ValueTypeId);
			writer.Put<u64>(row.m_FieldOwnerId);
			writer.Put<u32>(row.m_FieldIndex);
			writer.Put<u64>(row.m_FieldNameHash);
			writer.PutBytes(change.m_Path, PATH_CAPACITY);
			writer.Put<u32>(change.m_Offset);
			writer.Put<u32>(change.m_OldBegin);
			writer.Put<u32>(change.m_OldSize);
			writer.Put<u32>(change.m_NewBegin);
			writer.Put<u32>(change.m_NewSize);
		}

		writer.PutBytes(history.m_Bytes.data(), history.m_Bytes.size());
		writer.Put<u64>(core::Fnv1a64(file.data(), file.size()));
		bytes = std::move(file);

		return UndoFileStatus::OK;
	}

	UndoFileStatus ReadHistory(
		std::span<const u8> bytes,
		const UndoFileContext& context,
		UndoHistory& history
	)
	{
		Reader reader{ .m_Bytes = bytes };

		if (reader.Get<u32>() != UNDO_FILE_MAGIC)
		{
			return reader.m_IsFailed ? UndoFileStatus::TRUNCATED : UndoFileStatus::BAD_MAGIC;
		}

		const u32 version = reader.Get<u32>();

		if (reader.m_IsFailed)
		{
			return UndoFileStatus::TRUNCATED;
		}

		if (version != UNDO_FILE_VERSION)
		{
			return UndoFileStatus::UNSUPPORTED_VERSION;
		}

		if (bytes.size() - reader.m_Position < UNDO_FILE_CHECKSUM_BYTES)
		{
			return UndoFileStatus::TRUNCATED;
		}

		// Everything but the checksum is parsed, and only after the checksum matched it.
		reader.m_Bytes = bytes.first(bytes.size() - UNDO_FILE_CHECKSUM_BYTES);
		u64 checksum = 0;
		std::memcpy(&checksum, bytes.data() + reader.m_Bytes.size(), UNDO_FILE_CHECKSUM_BYTES);

		if (checksum != core::Fnv1a64(reader.m_Bytes.data(), reader.m_Bytes.size()))
		{
			return UndoFileStatus::MALFORMED;
		}

		const u64 documentHash = reader.Get<u64>();
		const u32 stepCount = reader.Get<u32>();
		const u32 changeCount = reader.Get<u32>();
		const u32 byteCount = reader.Get<u32>();
		UndoHistory loaded;
		loaded.m_Current = reader.Get<u32>();
		loaded.m_Saved = reader.Get<u32>();
		loaded.m_StepLimit = reader.Get<u32>();
		const u32 domainCount = reader.Get<u32>();
		loaded.m_NextStepId = reader.Get<u32>();

		if (reader.m_IsFailed)
		{
			return UndoFileStatus::TRUNCATED;
		}

		if (documentHash != context.m_DocumentHash)
		{
			return UndoFileStatus::DOCUMENT_CHANGED;
		}

		// The counts come from the file: bound them by the bytes that are there before reserving anything.
		constexpr std::size_t MIN_STEP_BYTES = LABEL_CAPACITY + 8 * sizeof(u32) + 2 * sizeof(u64);
		constexpr std::size_t MIN_CHANGE_BYTES = PATH_CAPACITY + 30;

		if (stepCount > bytes.size() / MIN_STEP_BYTES ||
			changeCount > bytes.size() / MIN_CHANGE_BYTES || byteCount > bytes.size() ||
			domainCount > bytes.size())
		{
			return UndoFileStatus::MALFORMED;
		}

		// The file's domain table, resolved against this build's list by name.
		std::vector<const ChangeDomain*> fileDomains(domainCount, nullptr);

		for (u32 i = 0; i < domainCount; ++i)
		{
			const u32 length = reader.Get<u32>();

			if (length > UNDO_FILE_NAME_LIMIT)
			{
				return UndoFileStatus::MALFORMED;
			}

			const std::span<const u8> name = reader.GetBytes(length);

			if (reader.m_IsFailed)
			{
				return UndoFileStatus::TRUNCATED;
			}

			for (const ChangeDomain* known : context.m_Domains)
			{
				if (std::strlen(known->m_Name) == length &&
					std::memcmp(known->m_Name, name.data(), length) == 0)
				{
					fileDomains[i] = known;
					break;
				}
			}
		}

		loaded.m_Steps.resize(stepCount);

		for (UndoStep& step : loaded.m_Steps)
		{
			const std::span<const u8> label = reader.GetBytes(LABEL_CAPACITY);

			if (!label.empty())
			{
				std::memcpy(step.m_Label, label.data(), LABEL_CAPACITY);
				step.m_Label[LABEL_CAPACITY - 1] = '\0';
			}

			step.m_Parent = reader.Get<u32>();
			step.m_FirstChild = reader.Get<u32>();
			step.m_NextSibling = reader.Get<u32>();
			step.m_RedoChild = reader.Get<u32>();
			step.m_Depth = reader.Get<u32>();
			step.m_FirstChange = reader.Get<u32>();
			step.m_ChangeCount = reader.Get<u32>();
			step.m_TimeMs = reader.Get<u64>();
			step.m_CoalesceKey = reader.Get<u64>();
			step.m_Id = reader.Get<u32>();
		}

		loaded.m_Changes.resize(changeCount);

		for (UndoChange& change : loaded.m_Changes)
		{
			const u32 domainIndex = reader.Get<u32>();
			change.m_Op = reader.Get<u16>();
			change.m_Encoding = static_cast<PayloadEncoding>(reader.Get<u8>());
			change.m_TargetIndex = reader.Get<u32>();
			change.m_TargetGeneration = reader.Get<u32>();
			const u64 valueTypeId = reader.Get<u64>();
			const u64 fieldOwnerId = reader.Get<u64>();
			const u32 fieldIndex = reader.Get<u32>();
			const u64 fieldNameHash = reader.Get<u64>();
			const std::span<const u8> path = reader.GetBytes(PATH_CAPACITY);

			if (!path.empty())
			{
				std::memcpy(change.m_Path, path.data(), PATH_CAPACITY);
				change.m_Path[PATH_CAPACITY - 1] = '\0';
			}

			change.m_Offset = reader.Get<u32>();
			change.m_OldBegin = reader.Get<u32>();
			change.m_OldSize = reader.Get<u32>();
			change.m_NewBegin = reader.Get<u32>();
			change.m_NewSize = reader.Get<u32>();

			if (reader.m_IsFailed)
			{
				return UndoFileStatus::TRUNCATED;
			}

			if (domainIndex >= domainCount)
			{
				return UndoFileStatus::MALFORMED;
			}

			change.m_Domain = fileDomains[domainIndex];

			if (change.m_Domain == nullptr)
			{
				return UndoFileStatus::UNKNOWN_DOMAIN;
			}

			if (valueTypeId != NO_ID)
			{
				change.m_ValueType = context.m_Registry != nullptr
					? reflect::FindTypeById(*context.m_Registry, valueTypeId)
					: nullptr;

				if (change.m_ValueType == nullptr)
				{
					return UndoFileStatus::UNKNOWN_TYPE;
				}
			}

			if (fieldOwnerId != NO_ID)
			{
				const reflect::TypeInfo* owner = context.m_Registry != nullptr
					? reflect::FindTypeById(*context.m_Registry, fieldOwnerId)
					: nullptr;

				if (owner == nullptr)
				{
					return UndoFileStatus::UNKNOWN_TYPE;
				}

				if (fieldIndex >= owner->m_FieldCount ||
					owner->m_Fields[fieldIndex].m_NameHash != fieldNameHash)
				{
					return UndoFileStatus::UNKNOWN_FIELD;
				}

				change.m_Field = &owner->m_Fields[fieldIndex];

				if (change.m_ValueType != nullptr && change.m_ValueType != change.m_Field->m_Type)
				{
					return UndoFileStatus::UNKNOWN_FIELD;
				}
			}
		}

		const std::span<const u8> payload = reader.GetBytes(byteCount);

		if (reader.m_IsFailed)
		{
			return UndoFileStatus::TRUNCATED;
		}

		if (reader.m_Position != reader.m_Bytes.size())
		{
			return UndoFileStatus::MALFORMED; // trailing bytes: not a file this version wrote
		}

		loaded.m_Bytes.assign(payload.begin(), payload.end());

		if (!IsConsistent(loaded))
		{
			return UndoFileStatus::MALFORMED;
		}

		// A fresh clock that starts after the last saved step, so the times of old and new steps stay in order.
		const UndoHistory fresh = CreateHistory();
		u64 lastTimeMs = 0;

		for (UndoStep& step : loaded.m_Steps)
		{
			lastTimeMs = std::max(lastTimeMs, step.m_TimeMs);
			// the drag that could merge into it ended before the file was read
			step.m_CoalesceKey = NO_COALESCE_KEY;
		}

		loaded.m_StartTicks = fresh.m_StartTicks - lastTimeMs;
		// a setting of the running program, not saved in the file
		loaded.m_ByteLimit = history.m_ByteLimit;
		history = std::move(loaded);

		return UndoFileStatus::OK;
	}
} // namespace undo
