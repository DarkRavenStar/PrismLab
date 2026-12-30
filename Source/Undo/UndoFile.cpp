// Source/Undo/UndoFile.cpp

#include "Undo/UndoFile.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <type_traits>

#include "Core/Hash.h"
#include "Reflect/Registry.h"
#include "Undo/UndoReflect.h"

namespace
{
	// Step times of a file are wall-clock times. Older files hold the clock of their history, which starts at 0
	// and would need 31 years to come this far.
	constexpr u64 FIRST_WALL_CLOCK_TIME_MS = 1'000'000'000'000ull; // September 2001

	// Milliseconds since 1970.
	u64 WallClockMs()
	{
		const auto now = std::chrono::system_clock::now().time_since_epoch();

		return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
	}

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

			const std::size_t remainingBytes = m_Bytes.size() - m_Position;

			if (m_IsFailed || remainingBytes < sizeof(T))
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
			const std::size_t remainingBytes = m_Bytes.size() - m_Position;

			if (m_IsFailed || remainingBytes < size)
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
	u32 IndexOfDomain(std::span<const undo::ChangeDomain* const> domains, const undo::ChangeDomain* domain)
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
	bool FindFieldOwner
	(
		const reflect::Registry& registry,
		const reflect::FieldInfo& field,
		const reflect::TypeInfo*& owner,
		u32& index
	)
	{
		for (const reflect::TypeInfo* type : registry.m_Types)
		{
			if (type->m_Fields != nullptr && &field >= type->m_Fields && &field < type->m_Fields + type->m_FieldCount)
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
	bool IsTreeLinkValid(const std::vector<undo::UndoStep>& steps, u32 index)
	{
		const undo::UndoStep& step = steps[index];
		const bool isRoot = index == undo::ROOT_STEP;

		if (step.m_Depth != (isRoot ? 0 : steps[step.m_Parent].m_Depth + 1))
		{
			return false;
		}

		const std::size_t stepCount = steps.size();
		const auto isChild = [&steps, stepCount, index](u32 child)
		{
			return child == undo::NO_STEP ||
				(child > index && child < stepCount && steps[child].m_Parent == index);
		};

		const u32 sibling = step.m_NextSibling;
		const bool isSiblingValid = sibling == undo::NO_STEP ||
			(!isRoot && sibling < index && sibling != undo::ROOT_STEP && steps[sibling].m_Parent == step.m_Parent);

		const bool isFirstChildValid = isChild(step.m_FirstChild);
		const bool isRedoChildValid = isChild(step.m_RedoChild);

		return isFirstChildValid && isRedoChildValid && isSiblingValid;
	}

	// Walks the child chain of `parent`, marking each child in `visited` and counting it; false when a child was already
	// marked. `foundRedo` becomes true when the redo child of `parent` is on the chain.
	bool VisitChildren
	(
		const std::vector<undo::UndoStep>& steps,
		u32 parent,
		std::vector<u8>& visited,
		u32& visitedCount,
		bool& foundRedo
	)
	{
		const u32 redoChild = steps[parent].m_RedoChild;

		for (u32 child = steps[parent].m_FirstChild; child != undo::NO_STEP; child = steps[child].m_NextSibling)
		{
			if (visited[child] != 0)
			{
				return false;
			}

			visited[child] = 1;
			++visitedCount;
			foundRedo = foundRedo || child == redoChild;
		}

		return true;
	}

	// Every non-root step must appear exactly once in its parent's m_FirstChild / m_NextSibling chain,
	// and m_RedoChild (when present) must belong to that chain. Assumes IsTreeLinkValid has already passed
	// so every sibling link strictly decreases and cannot cycle.
	bool AreChildChainsComplete(const std::vector<undo::UndoStep>& steps)
	{
		const u32 stepCount = static_cast<u32>(steps.size());
		std::vector<u8> visited(stepCount, 0);
		u32 visitedCount = 0;

		for (u32 parent = 0; parent < stepCount; ++parent)
		{
			bool foundRedo = steps[parent].m_RedoChild == undo::NO_STEP;
			const bool areChildrenNew = VisitChildren(steps, parent, visited, visitedCount, foundRedo);

			if (!areChildrenNew)
			{
				return false;
			}

			if (!foundRedo)
			{
				return false;
			}
		}

		return visitedCount == stepCount - 1;
	}

	// A vector payload holds whole elements; another size would be written past the end of the resized vector.
	bool IsVectorPayloadValid(const undo::UndoChange& change)
	{
		if (change.m_Encoding != undo::PayloadEncoding::VECTOR ||
			change.m_Field == nullptr ||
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
	bool IsFieldPayloadValid(const undo::UndoChange& change)
	{
		if (change.m_Domain->m_Apply != nullptr)
		{
			return true;
		}

		if (change.m_Encoding == undo::PayloadEncoding::BYTES && change.m_OldSize != change.m_NewSize)
		{
			return false;
		}

		if (change.m_Field == nullptr)
		{
			return change.m_Encoding == undo::PayloadEncoding::BYTES;
		}

		if (!undo::IsPayloadValidForField(*change.m_Field, change.m_Encoding, change.m_OldSize))
		{
			return false;
		}

		const bool isNewPayloadValid = undo::IsPayloadValidForField(*change.m_Field, change.m_Encoding, change.m_NewSize);

		return isNewPayloadValid;
	}

	bool IsChangeConsistent(const undo::UndoHistory& history, const undo::UndoChange& change, u64 byteCount)
	{
		if (static_cast<u64>(change.m_OldBegin) + change.m_OldSize > byteCount ||
			static_cast<u64>(change.m_NewBegin) + change.m_NewSize > byteCount ||
			change.m_Encoding > undo::PayloadEncoding::VECTOR)
		{
			return false;
		}

		const bool isVectorValid = IsVectorPayloadValid(change);

		if (!isVectorValid)
		{
			return false;
		}

		const bool isFieldValid = IsFieldPayloadValid(change);

		if (!isFieldValid)
		{
			return false;
		}

		if (change.m_Domain->m_Validate != nullptr)
		{
			const bool isDomainValid = change.m_Domain->m_Validate(history, change);

			if (!isDomainValid)
			{
				return false;
			}
		}

		if (change.m_Domain->m_OpCount > 0 && change.m_Op >= change.m_Domain->m_OpCount)
		{
			return false;
		}

		return true;
	}

	// True when every index and range of the tables stays inside them, each step's changes follow the previous step's,
	// the tree has its parent before its children (PruneHistory and the navigation walks rely on all three) and the
	// step ids rise with the rows and stay below the next one (FindStepByID).
	bool IsConsistent(const undo::UndoHistory& history)
	{
		const u64 stepCount = history.m_Steps.size();
		const u64 changeCount = history.m_Changes.size();
		const u64 byteCount = history.m_Bytes.size();

		if (stepCount == 0 ||
			history.m_Current >= stepCount ||
			(history.m_Saved != undo::NO_STEP && history.m_Saved >= stepCount))
		{
			return false;
		}

		u64 changesBefore = 0;

		for (u32 i = 0; i < stepCount; ++i)
		{
			const undo::UndoStep& step = history.m_Steps[i];
			const bool isParentValid = i == undo::ROOT_STEP ? step.m_Parent == undo::NO_STEP : step.m_Parent < i;
			const bool isIdValid =
				step.m_Id < history.m_NextStepId &&
				(i == undo::ROOT_STEP || step.m_Id > history.m_Steps[i - 1].m_Id);

			if (!isParentValid || !isIdValid)
			{
				return false;
			}

			const bool isTreeLinkValid = IsTreeLinkValid(history.m_Steps, i);

			if (!isTreeLinkValid || step.m_FirstChange != changesBefore)
			{
				return false;
			}

			changesBefore += step.m_ChangeCount;
		}

		if (changesBefore != changeCount)
		{
			return false;
		}

		const bool areChainsComplete = AreChildChainsComplete(history.m_Steps);

		if (!areChainsComplete)
		{
			return false;
		}

		for (const undo::UndoChange& change : history.m_Changes)
		{
			const bool isChangeConsistent = IsChangeConsistent(history, change, byteCount);

			if (!isChangeConsistent)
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

	// Resolves the pointers of one change to the indices and ids the file stores.
	undo::UndoFileStatus ResolveChangeIDs(const undo::UndoChange& change, const undo::UndoFileContext& context, ChangeIds& row)
	{
		row.m_DomainIndex = IndexOfDomain(context.m_Domains, change.m_Domain);

		if (row.m_DomainIndex == context.m_Domains.size())
		{
			return undo::UndoFileStatus::UNKNOWN_DOMAIN;
		}

		if (change.m_ValueType != nullptr)
		{
			if (context.m_Registry == nullptr)
			{
				return undo::UndoFileStatus::UNKNOWN_TYPE;
			}

			const reflect::TypeInfo* registered = reflect::FindTypeByID(*context.m_Registry, change.m_ValueType->m_Id);

			if (registered != change.m_ValueType)
			{
				return undo::UndoFileStatus::UNKNOWN_TYPE;
			}

			row.m_ValueTypeId = change.m_ValueType->m_Id;
		}

		if (change.m_Field != nullptr)
		{
			const reflect::TypeInfo* owner = nullptr;

			if (context.m_Registry == nullptr)
			{
				return undo::UndoFileStatus::UNKNOWN_TYPE;
			}

			const bool isOwnerFound = FindFieldOwner(*context.m_Registry, *change.m_Field, owner, row.m_FieldIndex);

			if (!isOwnerFound)
			{
				return undo::UndoFileStatus::UNKNOWN_TYPE;
			}

			row.m_FieldOwnerId = owner->m_Id;
			row.m_FieldNameHash = change.m_Field->m_NameHash;
		}

		return undo::UndoFileStatus::OK;
	}

	// The fixed header of the file.
	void WriteFileHeader(Writer& writer, const undo::UndoHistory& history, const undo::UndoFileContext& context)
	{
		writer.Put<u32>(undo::UNDO_FILE_MAGIC);
		writer.Put<u32>(context.m_Version);
		writer.Put<u64>(context.m_DocumentHash);
		writer.Put<u32>(static_cast<u32>(history.m_Steps.size()));
		writer.Put<u32>(static_cast<u32>(history.m_Changes.size()));
		writer.Put<u32>(static_cast<u32>(history.m_Bytes.size()));
		writer.Put<u32>(history.m_Current);
		writer.Put<u32>(history.m_Saved);
		writer.Put<u32>(history.m_StepLimit);
		writer.Put<u32>(static_cast<u32>(context.m_Domains.size()));
		writer.Put<u32>(history.m_NextStepId);
	}

	void WriteFileSteps(Writer& writer, const undo::UndoHistory& history)
	{
		const u64 wallClockStartMs = WallClockMs() - undo::NowMs(history);

		for (const undo::UndoStep& step : history.m_Steps)
		{
			writer.PutBytes(step.m_Label, undo::LABEL_CAPACITY);
			writer.Put<u32>(step.m_Parent);
			writer.Put<u32>(step.m_FirstChild);
			writer.Put<u32>(step.m_NextSibling);
			writer.Put<u32>(step.m_RedoChild);
			writer.Put<u32>(step.m_Depth);
			writer.Put<u32>(step.m_FirstChange);
			writer.Put<u32>(step.m_ChangeCount);
			writer.Put<u64>(wallClockStartMs + step.m_TimeMs);
			writer.Put<u64>(step.m_CoalesceKey);
			writer.Put<u32>(step.m_Id);
		}
	}

	void WriteFileChanges(Writer& writer, const undo::UndoHistory& history, const std::vector<ChangeIds>& ids)
	{
		for (std::size_t i = 0; i < history.m_Changes.size(); ++i)
		{
			const undo::UndoChange& change = history.m_Changes[i];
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
			writer.PutBytes(change.m_Path, undo::PATH_CAPACITY);
			writer.Put<u32>(change.m_Offset);
			writer.Put<u32>(change.m_OldBegin);
			writer.Put<u32>(change.m_OldSize);
			writer.Put<u32>(change.m_NewBegin);
			writer.Put<u32>(change.m_NewSize);
		}
	}

	// The counts and ids of the header, as read.
	struct FileCounts
	{
		u64 m_DocumentHash = 0;
		u32 m_StepCount = 0;
		u32 m_ChangeCount = 0;
		u32 m_ByteCount = 0;
		u32 m_DomainCount = 0;
	};

	// Magic, version, length and checksum; on success `reader` covers everything but the checksum.
	undo::UndoFileStatus CheckFileEnvelope(Reader& reader, std::span<const u8> bytes, u32 expectedVersion)
	{
		if (reader.Get<u32>() != undo::UNDO_FILE_MAGIC)
		{
			return reader.m_IsFailed
				? undo::UndoFileStatus::TRUNCATED
				: undo::UndoFileStatus::BAD_MAGIC;
		}

		const u32 version = reader.Get<u32>();

		if (reader.m_IsFailed)
		{
			return undo::UndoFileStatus::TRUNCATED;
		}

		if (version != expectedVersion)
		{
			return undo::UndoFileStatus::UNSUPPORTED_VERSION;
		}

		if (bytes.size() - reader.m_Position < undo::UNDO_FILE_CHECKSUM_BYTES)
		{
			return undo::UndoFileStatus::TRUNCATED;
		}

		// Everything but the checksum is parsed, and only after the checksum matched it.
		reader.m_Bytes = bytes.first(bytes.size() - undo::UNDO_FILE_CHECKSUM_BYTES);
		u64 checksum = 0;
		std::memcpy(&checksum, bytes.data() + reader.m_Bytes.size(), undo::UNDO_FILE_CHECKSUM_BYTES);

		if (checksum != core::HashBytes64(reader.m_Bytes.data(), reader.m_Bytes.size()))
		{
			return undo::UndoFileStatus::MALFORMED;
		}

		return undo::UndoFileStatus::OK;
	}

	// The rest of the header after the version; also checks it is for this document and its counts are plausible.
	undo::UndoFileStatus ReadFileHeader
	(
		Reader& reader,
		const undo::UndoFileContext& context,
		std::size_t fileSize,
		undo::UndoHistory& loaded,
		FileCounts& counts
	)
	{
		counts.m_DocumentHash = reader.Get<u64>();
		counts.m_StepCount = reader.Get<u32>();
		counts.m_ChangeCount = reader.Get<u32>();
		counts.m_ByteCount = reader.Get<u32>();
		loaded.m_Current = reader.Get<u32>();
		loaded.m_Saved = reader.Get<u32>();
		loaded.m_StepLimit = reader.Get<u32>();
		counts.m_DomainCount = reader.Get<u32>();
		loaded.m_NextStepId = reader.Get<u32>();

		if (reader.m_IsFailed)
		{
			return undo::UndoFileStatus::TRUNCATED;
		}

		if (counts.m_DocumentHash != context.m_DocumentHash)
		{
			return undo::UndoFileStatus::DOCUMENT_CHANGED;
		}

		// The counts come from the file: bound them by the bytes that are there before reserving anything.
		constexpr std::size_t MIN_STEP_BYTES = undo::LABEL_CAPACITY + 8 * sizeof(u32) + 2 * sizeof(u64);

		constexpr std::size_t MIN_CHANGE_BYTES =
			undo::PATH_CAPACITY + 9 * sizeof(u32) + 3 * sizeof(u64) + sizeof(u16) + sizeof(u8);

		if (counts.m_StepCount > fileSize / MIN_STEP_BYTES ||
			counts.m_ChangeCount > fileSize / MIN_CHANGE_BYTES ||
			counts.m_ByteCount > fileSize ||
			counts.m_DomainCount > fileSize)
		{
			return undo::UndoFileStatus::MALFORMED;
		}

		return undo::UndoFileStatus::OK;
	}

	// The domain of this build whose name is the `length` bytes of `name`, or null.
	const undo::ChangeDomain* FindDomainByName(const undo::UndoFileContext& context, std::span<const u8> name, u32 length)
	{
		for (const undo::ChangeDomain* known : context.m_Domains)
		{
			const bool hasMatchingLength = std::strlen(known->m_Name) == length;

			if (!hasMatchingLength)
			{
				continue;
			}

			const bool hasMatchingBytes = std::memcmp(known->m_Name, name.data(), length) == 0;

			if (hasMatchingBytes)
			{
				return known;
			}
		}

		return nullptr;
	}

	// The file's domain table, resolved against this build's list by name.
	undo::UndoFileStatus ReadFileDomains
	(
		Reader& reader,
		const undo::UndoFileContext& context,
		std::vector<const undo::ChangeDomain*>& fileDomains
	)
	{
		for (std::size_t i = 0; i < fileDomains.size(); ++i)
		{
			const u32 length = reader.Get<u32>();

			if (length > undo::UNDO_FILE_NAME_LIMIT)
			{
				return undo::UndoFileStatus::MALFORMED;
			}

			const std::span<const u8> name = reader.GetBytes(length);

			if (reader.m_IsFailed)
			{
				return undo::UndoFileStatus::TRUNCATED;
			}

			const undo::ChangeDomain* known = FindDomainByName(context, name, length);

			if (known != nullptr)
			{
				fileDomains[i] = known;
			}
		}

		return undo::UndoFileStatus::OK;
	}

	// A string field stored with its full capacity: copied and terminated; `text` is unchanged when the file is too short.
	template <std::size_t CAPACITY>
	void ReadFixedString(Reader& reader, char (&text)[CAPACITY])
	{
		const std::span<const u8> bytes = reader.GetBytes(CAPACITY);

		if (bytes.empty())
		{
			return;
		}

		std::memcpy(text, bytes.data(), CAPACITY);
		text[CAPACITY - 1] = '\0';
	}

	void ReadFileSteps(Reader& reader, std::vector<undo::UndoStep>& steps)
	{
		for (undo::UndoStep& step : steps)
		{
			ReadFixedString(reader, step.m_Label);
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
	}

	// The file's indices and ids of one change, before they are resolved to pointers.
	struct RawChangeIDs
	{
		u32 m_DomainIndex = 0;
		u64 m_ValueTypeID = 0;
		u64 m_FieldOwnerID = 0;
		u32 m_FieldIndex = 0;
		u64 m_FieldNameHash = 0;
	};

	// Reads the plain values of one change into `change` and `raw`.
	void ReadFileChangeValues(Reader& reader, undo::UndoChange& change, RawChangeIDs& raw)
	{
		raw.m_DomainIndex = reader.Get<u32>();
		change.m_Op = reader.Get<u16>();
		change.m_Encoding = static_cast<undo::PayloadEncoding>(reader.Get<u8>());
		change.m_TargetIndex = reader.Get<u32>();
		change.m_TargetGeneration = reader.Get<u32>();
		raw.m_ValueTypeID = reader.Get<u64>();
		raw.m_FieldOwnerID = reader.Get<u64>();
		raw.m_FieldIndex = reader.Get<u32>();
		raw.m_FieldNameHash = reader.Get<u64>();
		ReadFixedString(reader, change.m_Path);
		change.m_Offset = reader.Get<u32>();
		change.m_OldBegin = reader.Get<u32>();
		change.m_OldSize = reader.Get<u32>();
		change.m_NewBegin = reader.Get<u32>();
		change.m_NewSize = reader.Get<u32>();
	}

	// Resolves the field of a loaded change from the registry.
	undo::UndoFileStatus ResolveLoadedField
	(
		undo::UndoChange& change,
		const RawChangeIDs& raw,
		const undo::UndoFileContext& context
	)
	{
		const reflect::TypeInfo* owner =
			context.m_Registry != nullptr
				? reflect::FindTypeByID(*context.m_Registry, raw.m_FieldOwnerID)
				: nullptr;

		if (owner == nullptr)
		{
			return undo::UndoFileStatus::UNKNOWN_TYPE;
		}

		if (raw.m_FieldIndex >= owner->m_FieldCount ||
			owner->m_Fields[raw.m_FieldIndex].m_NameHash != raw.m_FieldNameHash)
		{
			return undo::UndoFileStatus::UNKNOWN_FIELD;
		}

		change.m_Field = &owner->m_Fields[raw.m_FieldIndex];

		if (change.m_ValueType != nullptr && change.m_ValueType != change.m_Field->m_Type)
		{
			return undo::UndoFileStatus::UNKNOWN_FIELD;
		}

		return undo::UndoFileStatus::OK;
	}

	// Resolves the domain, value type and field of a loaded change.
	undo::UndoFileStatus ResolveLoadedChange
	(
		undo::UndoChange& change,
		const RawChangeIDs& raw,
		const std::vector<const undo::ChangeDomain*>& fileDomains,
		const undo::UndoFileContext& context
	)
	{
		if (raw.m_DomainIndex >= fileDomains.size())
		{
			return undo::UndoFileStatus::MALFORMED;
		}

		change.m_Domain = fileDomains[raw.m_DomainIndex];

		if (change.m_Domain == nullptr)
		{
			return undo::UndoFileStatus::UNKNOWN_DOMAIN;
		}

		if (raw.m_ValueTypeID != NO_ID)
		{
			change.m_ValueType =
				context.m_Registry != nullptr
					? reflect::FindTypeByID(*context.m_Registry, raw.m_ValueTypeID)
					: nullptr;

			if (change.m_ValueType == nullptr)
			{
				return undo::UndoFileStatus::UNKNOWN_TYPE;
			}
		}

		if (raw.m_FieldOwnerID != NO_ID)
		{
			return ResolveLoadedField(change, raw, context);
		}

		return undo::UndoFileStatus::OK;
	}

	undo::UndoFileStatus ReadFileChanges
	(
		Reader& reader,
		const std::vector<const undo::ChangeDomain*>& fileDomains,
		const undo::UndoFileContext& context,
		std::vector<undo::UndoChange>& changes
	)
	{
		for (undo::UndoChange& change : changes)
		{
			RawChangeIDs raw;
			ReadFileChangeValues(reader, change, raw);

			if (reader.m_IsFailed)
			{
				return undo::UndoFileStatus::TRUNCATED;
			}

			const undo::UndoFileStatus status = ResolveLoadedChange(change, raw, fileDomains, context);

			if (status != undo::UndoFileStatus::OK)
			{
				return status;
			}
		}

		return undo::UndoFileStatus::OK;
	}
} // namespace

namespace undo
{
	const char* GetUndoFileStatusName(undo::UndoFileStatus status)
	{
		switch (status)
		{
			case undo::UndoFileStatus::OK: return "OK";
			case undo::UndoFileStatus::STEP_IS_OPEN: return "STEP_IS_OPEN";
			case undo::UndoFileStatus::UNKNOWN_DOMAIN: return "UNKNOWN_DOMAIN";
			case undo::UndoFileStatus::UNKNOWN_TYPE: return "UNKNOWN_TYPE";
			case undo::UndoFileStatus::UNKNOWN_FIELD: return "UNKNOWN_FIELD";
			case undo::UndoFileStatus::BAD_MAGIC: return "BAD_MAGIC";
			case undo::UndoFileStatus::UNSUPPORTED_VERSION: return "UNSUPPORTED_VERSION";
			case undo::UndoFileStatus::TRUNCATED: return "TRUNCATED";
			case undo::UndoFileStatus::MALFORMED: return "MALFORMED";
			case undo::UndoFileStatus::TOO_LARGE: return "TOO_LARGE";
			case undo::UndoFileStatus::DOCUMENT_CHANGED: return "DOCUMENT_CHANGED";
		}

		return "";
	}

	undo::UndoFileStatus WriteHistory(const undo::UndoHistory& history, const UndoFileContext& context, std::vector<u8>& bytes)
	{
		if (IsStepOpen(history))
		{
			return undo::UndoFileStatus::STEP_IS_OPEN;
		}

		// The header and the tables store counts as u32: a larger history is an error.
		constexpr u64 MAX_U32_COUNT = 0xffffffffull;
		const bool isStepCountTooLarge = history.m_Steps.size() > MAX_U32_COUNT;
		const bool isChangeCountTooLarge = history.m_Changes.size() > MAX_U32_COUNT;
		const bool isPayloadTooLarge = history.m_Bytes.size() > MAX_U32_COUNT;

		if (isStepCountTooLarge || isChangeCountTooLarge || isPayloadTooLarge)
		{
			return undo::UndoFileStatus::TOO_LARGE;
		}

		// Resolve every pointer first, so a failure leaves nothing half written.
		std::vector<ChangeIds> ids(history.m_Changes.size());

		for (std::size_t i = 0; i < history.m_Changes.size(); ++i)
		{
			const undo::UndoFileStatus status = ResolveChangeIDs(history.m_Changes[i], context, ids[i]);

			if (status != undo::UndoFileStatus::OK)
			{
				return status;
			}
		}

		std::vector<u8> file;
		Writer writer{ file };
		WriteFileHeader(writer, history, context);

		for (const undo::ChangeDomain* domain : context.m_Domains)
		{
			const std::size_t length = std::strlen(domain->m_Name);
			writer.Put<u32>(static_cast<u32>(length));
			writer.PutBytes(domain->m_Name, length);
		}

		WriteFileSteps(writer, history);
		WriteFileChanges(writer, history, ids);
		writer.PutBytes(history.m_Bytes.data(), history.m_Bytes.size());
		writer.Put<u64>(core::HashBytes64(file.data(), file.size()));
		bytes = std::move(file);

		return undo::UndoFileStatus::OK;
	}

	undo::UndoFileStatus ReadHistory(std::span<const u8> bytes, const UndoFileContext& context, undo::UndoHistory& history)
	{
		Reader reader{ .m_Bytes = bytes };
		undo::UndoFileStatus status = CheckFileEnvelope(reader, bytes, context.m_Version);

		if (status != undo::UndoFileStatus::OK)
		{
			return status;
		}

		undo::UndoHistory loaded;
		FileCounts counts;
		status = ReadFileHeader(reader, context, bytes.size(), loaded, counts);

		if (status != undo::UndoFileStatus::OK)
		{
			return status;
		}

		std::vector<const undo::ChangeDomain*> fileDomains(counts.m_DomainCount, nullptr);
		status = ReadFileDomains(reader, context, fileDomains);

		if (status != undo::UndoFileStatus::OK)
		{
			return status;
		}

		loaded.m_Steps.resize(counts.m_StepCount);
		ReadFileSteps(reader, loaded.m_Steps);
		loaded.m_Changes.resize(counts.m_ChangeCount);
		status = ReadFileChanges(reader, fileDomains, context, loaded.m_Changes);

		if (status != undo::UndoFileStatus::OK)
		{
			return status;
		}

		const std::span<const u8> payload = reader.GetBytes(counts.m_ByteCount);

		if (reader.m_IsFailed)
		{
			return undo::UndoFileStatus::TRUNCATED;
		}

		if (reader.m_Position != reader.m_Bytes.size())
		{
			return undo::UndoFileStatus::MALFORMED; // trailing bytes: not a file this version wrote
		}

		loaded.m_Bytes.assign(payload.begin(), payload.end());

		if (!IsConsistent(loaded))
		{
			return undo::UndoFileStatus::MALFORMED;
		}

		// A fresh clock that starts after the last saved step, so the times of old and new steps stay in order.
		const undo::UndoHistory fresh = CreateHistory();
		u64 lastTimeMs = 0;

		for (undo::UndoStep& step : loaded.m_Steps)
		{
			lastTimeMs = std::max(lastTimeMs, step.m_TimeMs);
			// the drag that could merge into it ended before the file was read
			step.m_CoalesceKey = NO_COALESCE_KEY;
		}

		// The clock stood still while the file was closed: move it on by that time, never back behind the last step.
		const bool hasWallClockTimes = lastTimeMs >= FIRST_WALL_CLOCK_TIME_MS;
		const u64 nowMs = hasWallClockTimes ? std::max(WallClockMs(), lastTimeMs) : lastTimeMs + context.m_FileAgeMs;
		loaded.m_StartTicks = fresh.m_StartTicks - nowMs;
		// Settings of the running program: the file holds no byte limit, and its step limit is the one of the program that wrote it.
		loaded.m_StepLimit = history.m_StepLimit;
		loaded.m_ByteLimit = history.m_ByteLimit;
		history = std::move(loaded);

		return undo::UndoFileStatus::OK;
	}
} // namespace undo
