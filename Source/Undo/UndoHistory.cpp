// Source/Undo/UndoHistory.cpp

#include "Undo/UndoHistory.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Reflect/Registry.h"
#include "Undo/UndoReflect.h"
#include "Undo/UndoRows.h"

namespace
{

	u64 SteadyMs()
	{
		const auto now = std::chrono::steady_clock::now().time_since_epoch();

		return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
	}

	void CopyText(char* destination, u32 capacity, const char* text)
	{
		if (text == nullptr)
		{
			text = "";
		}

		std::size_t length = std::strlen(text);

		if (length >= capacity)
		{
			length = capacity - 1;
		}

		std::memcpy(destination, text, length);
		destination[length] = '\0';
	}

	undo::UndoStep MakeRoot()
	{
		undo::UndoStep root;
		CopyText(root.m_Label, undo::LABEL_CAPACITY, "Original");

		return root;
	}

	const undo::DomainBinding* FindBinding(std::span<const undo::DomainBinding> bindings, const undo::ChangeDomain* domain)
	{
		for (const undo::DomainBinding& binding : bindings)
		{
			if (binding.m_Domain == domain)
			{
				return &binding;
			}
		}

		return nullptr;
	}

	// True when `type` holds `field` where a patch of `size` bytes at `offset` expects it: at any depth of
	// nested structs and in the elements of fixed arrays of structs. A byte patch may cover a part of the field;
	// a string or a vector starts where the field does.
	bool HasFieldAt
	(
		const reflect::TypeInfo& type,
		const reflect::FieldInfo& field,
		undo::PayloadEncoding encoding,
		u32 offset,
		u64 size
	)
	{
		for (const reflect::FieldInfo& member : reflect::Fields(type))
		{
			if (offset < member.m_Offset)
			{
				continue;
			}

			const u32 inMember = offset - member.m_Offset;

			// The elements of a vector are not inside the object: only the vector itself can be patched.
			const bool isVector = member.m_Container == reflect::ContainerType::VECTOR;
			const bool isVectorPatched = isVector && &member == &field && inMember == 0;

			if (isVectorPatched)
			{
				return true;
			}

			if (isVector)
			{
				continue;
			}

			const u64 memberSize = static_cast<u64>(member.m_ElementSize) * member.m_Count;

			if (&member == &field &&
				(encoding == undo::PayloadEncoding::BYTES
					? inMember + size <= memberSize
					: inMember == 0))
			{
				return true;
			}

			const bool isInStruct =
				member.m_Type != nullptr && member.m_Type->m_Type == reflect::TypeCode::STRUCT && inMember < memberSize;

			if (!isInStruct)
			{
				continue;
			}

			const bool hasNestedField = HasFieldAt(*member.m_Type, field, encoding, inMember % member.m_ElementSize, size);

			if (hasNestedField)
			{
				return true;
			}
		}

		return false;
	}

	// True when writing `size` payload bytes of `change` stays inside the target, and writes a string or a
	// vector only where the reflected type of the target has that field (the rules of ApplyFieldChange).
	bool IsPatchValid(const undo::PatchTarget& target, const undo::UndoChange& change, u64 size)
	{
		if (target.m_Object == nullptr ||
			change.m_Offset > target.m_Size ||
			(target.m_Type != nullptr && target.m_Type->m_Size > target.m_Size))
		{
			return false;
		}

		const bool isBytes = change.m_Encoding == undo::PayloadEncoding::BYTES;

		if (isBytes && size > target.m_Size - change.m_Offset)
		{
			return false;
		}

		if (change.m_Field == nullptr)
		{
			if (!isBytes)
			{
				return false;
			}

			if (target.m_Type == nullptr)
			{
				return true;
			}

			return undo::IsTriviallyCopyable(*target.m_Type);
		}

		if (!undo::IsPayloadValidForField(*change.m_Field, change.m_Encoding, size))
		{
			return false;
		}

		if (target.m_Type == nullptr)
		{
			return isBytes;
		}

		return HasFieldAt(*target.m_Type, *change.m_Field, change.m_Encoding, change.m_Offset, size);
	}

	// The object a generic patch of `change` writes: the resolved one, else the bound one.
	undo::PatchTarget ResolveTarget(const undo::DomainBinding& binding, const undo::UndoChange& change)
	{
		if (change.m_Domain->m_Resolve != nullptr)
		{
			return change.m_Domain->m_Resolve(binding.m_Context, change);
		}

		return
		{
			.m_Object = binding.m_Context,
			.m_Size = binding.m_ObjectSize,
			.m_Type = binding.m_ObjectType,
		};
	}

	undo::UndoError ApplyChange
	(
		const undo::UndoHistory& history,
		std::span<const undo::DomainBinding> bindings,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		const undo::DomainBinding* binding = FindBinding(bindings, change.m_Domain);

		if (binding == nullptr)
		{
			return undo::UndoError::UNBOUND_DOMAIN;
		}

		const undo::ChangeDomain& domain = *change.m_Domain;

		if (domain.m_Apply != nullptr)
		{
			return domain.m_Apply(binding->m_Context, history, change, direction);
		}

		return undo::ApplyFieldChange(ResolveTarget(*binding, change), history, change, direction);
	}

	bool HasOwnApply(std::span<const undo::UndoChange> changes)
	{
		return std::any_of
		(
			changes.begin(),
			changes.end(),
			[](const undo::UndoChange& change)
			{
				return change.m_Domain->m_Apply != nullptr;
			}
		);
	}

	// Checks the changes before any of them is written, so they are never left half applied: every domain is bound,
	// and every generic patch suits its target. Where they, or the changes `writtenAlongside` them, hold a domain with
	// its own m_Apply, which may create what a later m_Resolve looks up, only the patches of bound objects are checked
	// here.
	undo::UndoError CheckChanges
	(
		const undo::UndoHistory& history,
		std::span<const undo::DomainBinding> bindings,
		std::span<const undo::UndoChange> changes,
		undo::ApplyDirection direction,
		std::span<const undo::UndoChange> writtenAlongside = {}
	)
	{
		bool hasOwnApply = HasOwnApply(writtenAlongside);

		for (const undo::UndoChange& change : changes)
		{
			if (FindBinding(bindings, change.m_Domain) == nullptr)
			{
				return undo::UndoError::UNBOUND_DOMAIN;
			}

			hasOwnApply = hasOwnApply || change.m_Domain->m_Apply != nullptr;
		}

		for (const undo::UndoChange& change : changes)
		{
			const undo::ChangeDomain& domain = *change.m_Domain;

			if (domain.m_Apply != nullptr || (domain.m_Resolve != nullptr && hasOwnApply))
			{
				continue;
			}

			const undo::PatchTarget target = ResolveTarget(*FindBinding(bindings, change.m_Domain), change);

			if (!IsPatchValid(target, change, BytesToWrite(history, change, direction).size()))
			{
				return undo::UndoError::APPLY_FAILED;
			}
		}

		return undo::UndoError::NONE;
	}

	// Applies the rollback `changes` (the ones a failed walk had already written) in the order given, in the direction given.
	// Every one is tried even when an earlier one is refused, so as much as possible is put back; true when all were taken.
	bool WasRollbackApplied
	(
		const undo::UndoHistory& history,
		std::span<const undo::DomainBinding> bindings,
		std::span<const undo::UndoChange> changes,
		bool isNewestFirst,
		undo::ApplyDirection direction
	)
	{
		bool wasApplied = true;

		for (std::size_t i = 0; i < changes.size(); ++i)
		{
			const undo::UndoChange& change = isNewestFirst ? changes[changes.size() - 1 - i] : changes[i];
			wasApplied = ApplyChange(history, bindings, change, direction) == undo::UndoError::NONE && wasApplied;
		}

		return wasApplied;
	}

	// Reverts the changes, newest first. They are checked first, but a domain's own m_Apply may still refuse one (a
	// well sized payload that names an invalid target). The walk then stops and the changes already reverted are applied
	// again, so a failed step leaves the state as it found it. When that rollback is refused too the state is neither side
	// of the step: ROLLBACK_FAILED says so, instead of handing back the first refusal as if the state had been kept.
	undo::UndoError RevertChanges
	(
		const undo::UndoHistory& history,
		std::span<const undo::DomainBinding> bindings,
		std::span<const undo::UndoChange> changes
	)
	{
		for (std::size_t i = changes.size(); i > 0; --i)
		{
			const undo::UndoError error = ApplyChange(history, bindings, changes[i - 1], undo::ApplyDirection::REVERT);

			if (error != undo::UndoError::NONE)
			{
				const bool wasRolledBack =
					WasRollbackApplied(history, bindings, changes.subspan(i), false, undo::ApplyDirection::APPLY);

				return wasRolledBack ? error : undo::UndoError::ROLLBACK_FAILED;
			}
		}

		return undo::UndoError::NONE;
	}

	// Applies the changes, oldest first (same failure rule as RevertChanges: the ones already applied are reverted again,
	// and a refused rollback is ROLLBACK_FAILED).
	undo::UndoError ApplyChanges
	(
		const undo::UndoHistory& history,
		std::span<const undo::DomainBinding> bindings,
		std::span<const undo::UndoChange> changes
	)
	{
		for (std::size_t i = 0; i < changes.size(); ++i)
		{
			const undo::UndoError error = ApplyChange(history, bindings, changes[i], undo::ApplyDirection::APPLY);

			if (error != undo::UndoError::NONE)
			{
				const bool wasRolledBack =
					WasRollbackApplied(history, bindings, changes.first(i), true, undo::ApplyDirection::REVERT);

				return wasRolledBack ? error : undo::UndoError::ROLLBACK_FAILED;
			}
		}

		return undo::UndoError::NONE;
	}

	undo::UndoError RevertStep(const undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings, u32 step)
	{
		const std::span<const undo::UndoChange> changes = StepChanges(history, step);
		const undo::UndoError checked = CheckChanges(history, bindings, changes, undo::ApplyDirection::REVERT);

		if (checked != undo::UndoError::NONE)
		{
			return checked;
		}

		return RevertChanges(history, bindings, changes);
	}

	undo::UndoError ApplyStep(const undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings, u32 step)
	{
		const std::span<const undo::UndoChange> changes = StepChanges(history, step);
		const undo::UndoError checked = CheckChanges(history, bindings, changes, undo::ApplyDirection::APPLY);

		if (checked != undo::UndoError::NONE)
		{
			return checked;
		}

		return ApplyChanges(history, bindings, changes);
	}

	void ReleaseChanges
	(
		const undo::UndoHistory& history,
		std::span<const undo::DomainBinding> bindings,
		std::span<const undo::UndoChange> changes
	)
	{
		for (const undo::UndoChange& change : changes)
		{
			const undo::DomainBinding* binding = FindBinding(bindings, change.m_Domain);

			if (binding != nullptr && change.m_Domain->m_Release != nullptr)
			{
				change.m_Domain->m_Release(binding->m_Context, history, change);
			}
		}
	}

	// Unlinks the newest step (it must have no children and be the last row) and drops its rows and bytes.
	void DropNewestStep(undo::UndoHistory& history)
	{
		const u32 step = static_cast<u32>(history.m_Steps.size()) - 1;
		const undo::UndoStep& row = history.m_Steps[step];
		undo::UndoStep& parent = history.m_Steps[row.m_Parent];
		// The newest step is always the parent's first child (children are pushed at the front).
		parent.m_FirstChild = row.m_NextSibling;

		if (parent.m_RedoChild == step)
		{
			// Redo keeps following the branch it followed before this step was opened.
			parent.m_RedoChild = history.m_RedoChildBeforeOpenStep;
		}

		if (history.m_Current == step)
		{
			history.m_Current = row.m_Parent;
		}

		if (history.m_Saved == step)
		{
			history.m_Saved = row.m_ChangeCount == 0 ? row.m_Parent : undo::NO_STEP;
		}

		u32 byteEnd = static_cast<u32>(history.m_Bytes.size());

		if (row.m_ChangeCount > 0)
		{
			const undo::UndoChange& first = history.m_Changes[row.m_FirstChange];
			byteEnd = std::min(first.m_OldBegin, first.m_NewBegin);
		}

		history.m_Changes.resize(row.m_FirstChange);
		history.m_Bytes.resize(byteEnd);
		history.m_NextStepId = row.m_Id; // never a state anyone could return to
		history.m_Steps.pop_back();
	}

	// Offsets into the byte arena are u32: RecordChange refuses a change that would pass this, and a history is pruned
	// (PruneHistory) before its payload gets close.
	constexpr u64 MAX_ARENA_BYTES = 0xffffffffull;

	u32 AppendBytes(undo::UndoHistory& history, std::span<const u8> bytes)
	{
		CORE_ASSERT(history.m_Bytes.size() + bytes.size() < MAX_ARENA_BYTES);
		const u32 begin = static_cast<u32>(history.m_Bytes.size());
		history.m_Bytes.insert(history.m_Bytes.end(), bytes.begin(), bytes.end());

		return begin;
	}

	// A change too large for the arena is not recorded. The caller has already changed the document, so it no longer matches
	// the saved file: the history stops counting as saved.
	void RefuseOversizedChange(undo::UndoHistory& history)
	{
		CORE_LOG_ERROR("undo: the history payload would pass 4 GB; this change is not recorded and cannot be undone");
		history.m_Saved = undo::NO_STEP;
		++history.m_RefusedChangeCount;
	}

	// Copies the new side of a kept change of the reopened step, once per edit, before the edit writes over it.
	void KeepReopenedChange(undo::UndoHistory& history, u32 changeIndex)
	{
		for (const undo::ReopenedChange& saved : history.m_ReopenedChanges)
		{
			if (saved.m_Change == changeIndex)
			{
				return;
			}
		}

		const undo::UndoChange& change = history.m_Changes[changeIndex];
		const std::span<const u8> bytes = NewBytes(history, change);
		const undo::ReopenedChange saved =
		{
			.m_Change = changeIndex,
			.m_NewBegin = change.m_NewBegin,
			.m_NewSize = change.m_NewSize,
			.m_SavedBegin = static_cast<u32>(history.m_ReopenedBytes.size()),
		};

		history.m_ReopenedBytes.insert(history.m_ReopenedBytes.end(), bytes.begin(), bytes.end());

		history.m_ReopenedChanges.push_back(saved);
	}

	// The first change, counted from the start of the reopened step, that the open edit wrote over; `keptCount` when
	// it wrote over none.
	u32 FirstRewrittenChange(const undo::UndoHistory& history, u32 step, u32 keptCount)
	{
		const u32 firstChange = history.m_Steps[step].m_FirstChange;
		u32 first = keptCount;

		for (const undo::ReopenedChange& saved : history.m_ReopenedChanges)
		{
			first = std::min(first, saved.m_Change - firstChange);
		}

		return first;
	}

	// Copies of the reopened step's changes [first, keptCount), counted from its start, as RestoreReopenedBytes will
	// leave them: with the new bytes they had before the open edit. `first` is at most the first one written over.
	std::vector<undo::UndoChange> ChangesBeforeEdit(const undo::UndoHistory& history, u32 step, u32 first, u32 keptCount)
	{
		const std::span<const undo::UndoChange> changes = StepChanges(history, step).subspan(first, keptCount - first);

		std::vector<undo::UndoChange> before(changes.begin(), changes.end());
		const u32 firstCopied = history.m_Steps[step].m_FirstChange + first;

		for (const undo::ReopenedChange& saved : history.m_ReopenedChanges)
		{
			undo::UndoChange& change = before[saved.m_Change - firstCopied];
			change.m_NewBegin = saved.m_NewBegin;
			change.m_NewSize = saved.m_NewSize;
		}

		return before;
	}

	// Gives every kept change the open edit wrote over its earlier new bytes again (in the history only).
	void RestoreReopenedBytes(undo::UndoHistory& history)
	{
		for (const undo::ReopenedChange& saved : history.m_ReopenedChanges)
		{
			undo::UndoChange& change = history.m_Changes[saved.m_Change];
			change.m_NewBegin = saved.m_NewBegin;
			change.m_NewSize = saved.m_NewSize;

			if (saved.m_NewSize > 0)
			{
				std::memcpy
				(
					history.m_Bytes.data() + saved.m_NewBegin,
					history.m_ReopenedBytes.data() + saved.m_SavedBegin,
					saved.m_NewSize
				);
			}
		}
	}

	constexpr u32 NO_CHANGE = 0xffffffffu;

	// A change that overwrites a byte range of its target, with as many old bytes as new ones. The range can differ from
	// frame to frame of one drag (undo::RecordRowDiff records only the bytes that changed).
	bool IsBytePatch(undo::PayloadEncoding encoding, u32 oldSize, u32 newSize)
	{
		return encoding == undo::PayloadEncoding::BYTES && oldSize == newSize && newSize > 0;
	}

	bool IsSameTarget(const undo::UndoChange& change, const undo::ChangeDesc& desc)
	{
		return change.m_Domain == desc.m_Domain &&
			change.m_Op == desc.m_Op &&
			change.m_TargetIndex == desc.m_TargetIndex &&
			change.m_TargetGeneration == desc.m_TargetGeneration &&
			change.m_Encoding == desc.m_Encoding;
	}

	bool OverlapsRange(const undo::UndoChange& change, u32 begin, u32 end)
	{
		return change.m_Offset < end && begin < change.m_Offset + change.m_NewSize;
	}

	// The first change of the reopened step an edit may merge into. A change of a whole table and a change of one row
	// of the same domain and op depend on their order (the row count), so a merge never reaches back past the other.
	u32 FirstMergeableChange(const undo::UndoHistory& history, const undo::UndoStep& row, const undo::ChangeDesc& desc)
	{
		const bool isWholeTable = desc.m_TargetIndex == undo::WHOLE_TABLE;

		for (u32 i = row.m_FirstChange + row.m_ChangeCount; i > row.m_FirstChange; --i)
		{
			const undo::UndoChange& change = history.m_Changes[i - 1];

			if (change.m_Domain == desc.m_Domain &&
				change.m_Op == desc.m_Op &&
				(change.m_TargetIndex == undo::WHOLE_TABLE) != isWholeTable)
			{
				return i;
			}
		}

		return row.m_FirstChange;
	}

	// The change of the reopened step, from `first` on, that an edit meets, or NO_CHANGE. For a byte patch: the newest
	// patch whose range it touches. Otherwise: the change at the same place. The old sizes are not compared there:
	// during a drag the caller's "old" value is the previous frame's, which for text has another length than the value
	// before the drag.
	u32 FindMergeTarget
	(
		const undo::UndoHistory& history,
		const undo::UndoStep& row,
		u32 first,
		const undo::ChangeDesc& desc,
		u32 oldSize,
		u32 newSize
	)
	{
		const bool isPatch = IsBytePatch(desc.m_Encoding, oldSize, newSize);

		for (u32 i = row.m_FirstChange + row.m_ChangeCount; i > first; --i)
		{
			const undo::UndoChange& change = history.m_Changes[i - 1];

			if (!IsSameTarget(change, desc))
			{
				continue;
			}

			const bool isChangePatch = IsBytePatch(change.m_Encoding, change.m_OldSize, change.m_NewSize);
			const bool arePatches = isPatch && isChangePatch;

			if (arePatches
				? OverlapsRange(change, desc.m_Offset, desc.m_Offset + newSize)
				: change.m_Offset == desc.m_Offset)
			{
				return i - 1;
			}
		}

		return NO_CHANGE;
	}

	// True when a change recorded after `target` in the step overlaps it (two overlapping patches of one edit). Writing
	// into `target` would then be undone wrongly by CancelStep, which writes its whole kept range back.
	bool IsCoveredLater(const undo::UndoHistory& history, const undo::UndoStep& row, u32 target, const undo::ChangeDesc& desc)
	{
		const undo::UndoChange& covered = history.m_Changes[target];

		for (u32 i = target + 1; i < row.m_FirstChange + row.m_ChangeCount; ++i)
		{
			const undo::UndoChange& change = history.m_Changes[i];

			const bool isSameTarget = IsSameTarget(change, desc);
			const bool isOverlapping = OverlapsRange(change, covered.m_Offset, covered.m_Offset + covered.m_NewSize);

			if (isSameTarget && isOverlapping)
			{
				return true;
			}
		}

		return false;
	}

	// True when `change` is a byte patch of the target of `desc` that touches the range [begin, end).
	bool IsPatchTouching(const undo::UndoChange& change, const undo::ChangeDesc& desc, u32 begin, u32 end)
	{
		const bool isSameTarget = IsSameTarget(change, desc);
		const bool isPatch = IsBytePatch(change.m_Encoding, change.m_OldSize, change.m_NewSize);
		const bool isOverlapping = OverlapsRange(change, begin, end);

		return isSameTarget && isPatch && isOverlapping;
	}

	// One pass over `changes` that widens [begin, end) over every touching patch that reaches outside it; true when it grew.
	bool WidenRangeOnce(std::span<const undo::UndoChange> changes, const undo::ChangeDesc& desc, u32& begin, u32& end)
	{
		bool hasGrown = false;

		for (const undo::UndoChange& change : changes)
		{
			const u32 changeEnd = change.m_Offset + change.m_NewSize;
			const bool isTouched = IsPatchTouching(change, desc, begin, end);

			if (isTouched && (change.m_Offset < begin || changeEnd > end))
			{
				begin = std::min(begin, change.m_Offset);
				end = std::max(end, changeEnd);
				hasGrown = true;
			}
		}

		return hasGrown;
	}

	struct WidenedPatch
	{
		u32 m_Offset = 0;
		std::vector<u8> m_Old;
		std::vector<u8> m_New;
	};

	// For a patch that reaches outside the change it meets.
	//
	// How it works:
	//   - It makes one patch over its range and every patch of `changes` it touches.
	//     The data as it is now goes on the old side.
	//   - That is appended as one more change.
	//   - So a revert in reverse order and an apply in order both stay exact, and no earlier change is written over.
	//
	// False:
	//   - When a touched patch names another field: one patch could not name what it writes.
	//   - The edit is then appended as it was recorded.
	bool WidenPatch
	(
		const undo::UndoHistory& history,
		std::span<const undo::UndoChange> changes,
		const undo::ChangeDesc& desc,
		std::span<const u8> oldBytes,
		std::span<const u8> newBytes,
		WidenedPatch& patch
	)
	{
		u32 begin = desc.m_Offset;
		u32 end = begin + static_cast<u32>(newBytes.size());
		bool hasGrown = true;

		while (hasGrown)
		{
			hasGrown = WidenRangeOnce(changes, desc, begin, end);
		}

		for (const undo::UndoChange& change : changes)
		{
			const bool isTouched = IsPatchTouching(change, desc, begin, end);

			if (isTouched && change.m_Field != desc.m_Field)
			{
				return false;
			}
		}

		patch.m_Offset = begin;
		patch.m_Old.resize(end - begin);

		// In order, so the newest change of a byte wins: its new side is what the data holds now.
		for (const undo::UndoChange& change : changes)
		{
			const bool isTouched = IsPatchTouching(change, desc, begin, end);

			if (isTouched)
			{
				const std::span<const u8> bytes = NewBytes(history, change);
				std::memcpy(patch.m_Old.data() + (change.m_Offset - begin), bytes.data(), bytes.size());
			}
		}

		std::memcpy(patch.m_Old.data() + (desc.m_Offset - begin), oldBytes.data(), oldBytes.size());

		patch.m_New = patch.m_Old;
		std::memcpy(patch.m_New.data() + (desc.m_Offset - begin), newBytes.data(), newBytes.size());

		return true;
	}

	// The current step may take another edit of its key: it has one, it is the newest step, no branch was made from it
	// and it is not the saved state (changing that one under the same step would leave IsModified false).
	bool CanStillMerge(const undo::UndoHistory& history)
	{
		const u32 current = history.m_Current;
		const undo::UndoStep& row = history.m_Steps[current];

		const std::size_t stepCount = history.m_Steps.size();

		return current != undo::ROOT_STEP &&
			row.m_CoalesceKey != undo::NO_COALESCE_KEY &&
			current + 1 == stepCount &&
			row.m_FirstChild == undo::NO_STEP &&
			history.m_Saved != current;
	}

	// True for a byte patch of one row or object; false for a change of a whole table, of text or of a vector, which is
	// replaced as a whole.
	bool IsPatchOfOneTarget(const undo::UndoChange& change)
	{
		const bool isPatch = IsBytePatch(change.m_Encoding, change.m_OldSize, change.m_NewSize);

		return isPatch && change.m_TargetIndex != undo::WHOLE_TABLE;
	}

	bool WritesSameTarget(const undo::UndoChange& first, const undo::UndoChange& second)
	{
		return first.m_Domain == second.m_Domain &&
			first.m_Op == second.m_Op &&
			first.m_TargetIndex == second.m_TargetIndex &&
			first.m_TargetGeneration == second.m_TargetGeneration;
	}

	bool CoversByte(const undo::UndoChange& patch, u32 offset)
	{
		return offset >= patch.m_Offset && offset - patch.m_Offset < patch.m_NewSize;
	}

	// True when `other` is a patch of the same target as `change` that covers the byte at `offset`.
	bool IsWriteOfByte(const undo::UndoChange& change, const undo::UndoChange& other, u32 offset)
	{
		const bool isPatchOfOneTarget = IsPatchOfOneTarget(other);
		const bool isSameTarget = WritesSameTarget(change, other);
		const bool isCovering = CoversByte(other, offset);

		return isPatchOfOneTarget && isSameTarget && isCovering;
	}

	// The value the byte at `offset` holds after the last of `laterChanges` that writes it (0 when none does).
	u8 LastWrittenByte
	(
		const undo::UndoHistory& history,
		std::span<const undo::UndoChange> laterChanges,
		const undo::UndoChange& change,
		u32 offset
	)
	{
		u8 last = 0;

		for (const undo::UndoChange& other : laterChanges)
		{
			if (IsWriteOfByte(change, other, offset))
			{
				last = NewBytes(history, other)[offset - other.m_Offset];
			}
		}

		return last;
	}

	// True when every byte of the patch changes[index] wrote ends, after the last patch that covers it, on the value
	// it held before (`before`, the old bytes of that patch). A byte an earlier patch covers is compared there.
	bool AreRewrittenBytesRestored
	(
		const undo::UndoHistory& history,
		std::span<const undo::UndoChange> changes,
		std::size_t index,
		std::span<const u8> before
	)
	{
		const undo::UndoChange& change = changes[index];

		for (u32 position = 0; position < change.m_OldSize; ++position)
		{
			const u32 offset = change.m_Offset + position;
			const auto isWriteOfByte = [&change, offset](const undo::UndoChange& other)
			{
				return IsWriteOfByte(change, other, offset);
			};

			const std::span<const undo::UndoChange> earlier = changes.first(index);

			if (std::any_of(earlier.begin(), earlier.end(), isWriteOfByte))
			{
				continue; // compared at the first patch that covers the byte
			}

			const u8 last = LastWrittenByte(history, changes.subspan(index), change, offset);

			if (last != before[position])
			{
				return false;
			}
		}

		return true;
	}

	// True when the change changes[index] of a step leaves nothing behind once the whole step is written. Every byte of a patch
	// must hold, after the last patch of the step that covers it, what it held before the first one. Any other change must end
	// on its own old bytes.
	bool IsChangeUnchanged(const undo::UndoHistory& history, std::span<const undo::UndoChange> changes, std::size_t index)
	{
		const undo::UndoChange& change = changes[index];

		// Without a single byte, nothing says what a domain's own apply did.
		if (change.m_Domain->m_Apply != nullptr && change.m_OldSize == 0 && change.m_NewSize == 0)
		{
			return false;
		}

		const std::span<const u8> before = OldBytes(history, change);

		if (IsPatchOfOneTarget(change))
		{
			return AreRewrittenBytesRestored(history, changes, index, before);
		}

		const std::span<const u8> after = NewBytes(history, change);

		return std::equal(before.begin(), before.end(), after.begin(), after.end());
	}

	bool IsUnchanged(const undo::UndoHistory& history, std::span<const undo::UndoChange> changes)
	{
		for (std::size_t index = 0; index < changes.size(); ++index)
		{
			const bool isChangeUnchanged = IsChangeUnchanged(history, changes, index);

			if (!isChangeUnchanged)
			{
				return false;
			}
		}

		return true;
	}

	// What a part of the tree holds once PruneHistory has rebuilt it (with a packed arena).
	struct TreeCost
	{
		u32 m_StepCount = 0; // its root included
		u64 m_ByteCount = 0; // step rows, change rows and payload, as HistoryBytes counts them
	};

	// The size a tree may have: UndoHistory's limits, or the lower byte mark a prune goes down to.
	struct PruneLimits
	{
		u32 m_StepLimit = undo::NO_STEP_LIMIT;
		u64 m_ByteLimit = undo::DEFAULT_BYTE_LIMIT;
	};

	TreeCost AddCost(const TreeCost& first, const TreeCost& second)
	{
		return
		{
			.m_StepCount = first.m_StepCount + second.m_StepCount,
			.m_ByteCount = first.m_ByteCount + second.m_ByteCount,
		};
	}

	// True when a tree of this cost is within the step limit (which does not count the root) and the byte limit.
	bool IsWithinLimits(const PruneLimits& limits, const TreeCost& tree)
	{
		const bool isWithinStepLimit = limits.m_StepLimit == undo::NO_STEP_LIMIT || tree.m_StepCount - 1 <= limits.m_StepLimit;

		return isWithinStepLimit && tree.m_ByteCount <= limits.m_ByteLimit;
	}

	// The bytes of one step's change rows and of their old and new values.
	u64 StepChangeBytes(const undo::UndoHistory& history, u32 step)
	{
		u64 byteCount = 0;

		for (const undo::UndoChange& change : StepChanges(history, step))
		{
			byteCount += sizeof(undo::UndoChange) + change.m_OldSize + change.m_NewSize;
		}

		return byteCount;
	}

	// The tree that stays when `root` becomes the root: its subtree without its own changes, which are forgotten.
	TreeCost CostAsRoot(const undo::UndoHistory& history, std::span<const TreeCost> subtrees, u32 root)
	{
		return
		{
			.m_StepCount = subtrees[root].m_StepCount,
			.m_ByteCount = subtrees[root].m_ByteCount - StepChangeBytes(history, root),
		};
	}

	// Unlinks from `parent`, the state before the current one, the branches that do not fit under the limits beside
	// the current state's: newer branches are kept first, and from the first that does not fit all older ones go.
	// `kept` is the cost of `parent` as the root with only the current state's branch.
	// Returns one flag per step, set on the first step of each unlinked branch.
	std::vector<u8> UnlinkOldestBranches
	(
		undo::UndoHistory& history,
		u32 parent,
		std::span<const TreeCost> subtrees,
		const PruneLimits& limits,
		TreeCost kept
	)
	{
		std::vector<u8> isUnlinked(history.m_Steps.size(), 0);
		bool isFull = false;
		u32 lastKept = undo::NO_STEP;
		u32 child = history.m_Steps[parent].m_FirstChild; // newest first
		history.m_Steps[parent].m_FirstChild = undo::NO_STEP;

		while (child != undo::NO_STEP)
		{
			const u32 next = history.m_Steps[child].m_NextSibling;
			const bool isCurrent = child == history.m_Current;
			const TreeCost withChild = AddCost(kept, subtrees[child]);
			isFull = isFull || (!isCurrent && !IsWithinLimits(limits, withChild));

			if (isCurrent || !isFull)
			{
				kept = isCurrent ? kept : withChild;
				u32& link =
					lastKept == undo::NO_STEP
						? history.m_Steps[parent].m_FirstChild
						: history.m_Steps[lastKept].m_NextSibling;
				link = child;
				history.m_Steps[child].m_NextSibling = undo::NO_STEP;
				lastKept = child;
			}
			else
			{
				isUnlinked[child] = 1;
			}

			child = next;
		}

		u32& redoChild = history.m_Steps[parent].m_RedoChild;

		if (redoChild != undo::NO_STEP && isUnlinked[redoChild])
		{
			redoChild = history.m_Current;
		}

		return isUnlinked;
	}

	// Merges a new value into the existing change `target` of a reopened step when it can be done in place: its old
	// bytes (the value before the drag) stay, the new ones are replaced. False when the patch has to be widened instead.
	bool TryMergeIntoChange
	(
		undo::UndoHistory& history,
		const undo::UndoStep& row,
		u32 target,
		const undo::ChangeDesc& desc,
		std::span<const u8> newBytes,
		u32 oldSize,
		u32 newSize,
		u32 offset
	)
	{
		undo::UndoChange& change = history.m_Changes[target];
		const bool isDescPatch = IsBytePatch(desc.m_Encoding, oldSize, newSize);
		const bool isChangePatch = IsBytePatch(change.m_Encoding, change.m_OldSize, change.m_NewSize);
		const bool arePatches = isDescPatch && isChangePatch;
		const bool isInsideRange = offset >= change.m_Offset && offset + newSize <= change.m_Offset + change.m_NewSize;

		if (arePatches && !isInsideRange)
		{
			return false;
		}

		if (arePatches)
		{
			const bool isCoveredLater = IsCoveredLater(history, row, target, desc);

			if (isCoveredLater)
			{
				return false;
			}
		}

		if (target < row.m_FirstChange + history.m_ReopenedChangeCount)
		{
			KeepReopenedChange(history, target);
		}

		if (arePatches || newSize == change.m_NewSize)
		{
			if (newSize > 0)
			{
				const u32 skipped = arePatches ? offset - change.m_Offset : 0;
				std::memcpy(history.m_Bytes.data() + change.m_NewBegin + skipped, newBytes.data(), newSize);
			}

			return true;
		}

		// Another size (text being typed): the new bytes go to the end of the arena, which belongs to this
		// step since the reopened step is the newest. The previous new bytes stay as a hole until it is
		// dropped or the edit is cancelled.
		change.m_NewBegin = AppendBytes(history, newBytes);
		change.m_NewSize = newSize;

		return true;
	}

	// An edit to a reopened step. True when it was merged into an existing change of the step, so nothing is left to
	// append. Otherwise a patch that reaches outside the change it meets is widened (isWidened) and the byte spans,
	// sizes and offset then describe the widened patch, which `widened` owns.
	bool MergeIntoReopenedStep
	(
		undo::UndoHistory& history,
		u32 step,
		const undo::ChangeDesc& desc,
		std::span<const u8>& oldBytes,
		std::span<const u8>& newBytes,
		u32& oldSize,
		u32& newSize,
		u32& offset,
		WidenedPatch& widened,
		bool& isWidened
	)
	{
		const undo::UndoStep& row = history.m_Steps[step];
		const u32 first = FirstMergeableChange(history, row, desc);
		const u32 target = FindMergeTarget(history, row, first, desc, oldSize, newSize);

		if (target == NO_CHANGE)
		{
			return false;
		}

		const bool isMerged = TryMergeIntoChange(history, row, target, desc, newBytes, oldSize, newSize, offset);

		if (isMerged)
		{
			return true;
		}

		const std::span<const undo::UndoChange> mergeable =
			std::span(history.m_Changes).subspan(first, row.m_FirstChange + row.m_ChangeCount - first);

		isWidened = WidenPatch(history, mergeable, desc, oldBytes, newBytes, widened);

		if (!isWidened)
		{
			return false;
		}

		offset = widened.m_Offset;
		oldBytes = widened.m_Old;
		newBytes = widened.m_New;
		oldSize = static_cast<u32>(oldBytes.size());
		newSize = static_cast<u32>(newBytes.size());

		return false;
	}

	// The cost of the subtree of every step: steps are appended after their parent, so one backward pass adds them up.
	std::vector<TreeCost> SumSubtreeCosts(const undo::UndoHistory& history)
	{
		const u32 stepCount = static_cast<u32>(history.m_Steps.size());
		std::vector<TreeCost> subtrees(stepCount);

		for (u32 step = 0; step < stepCount; ++step)
		{
			subtrees[step] =
			{
				.m_StepCount = 1,
				.m_ByteCount = sizeof(undo::UndoStep) + StepChangeBytes(history, step),
			};
		}

		for (u32 step = stepCount - 1; step > undo::ROOT_STEP; --step)
		{
			TreeCost& parent = subtrees[history.m_Steps[step].m_Parent];
			parent = AddCost(parent, subtrees[step]);
		}

		return subtrees;
	}

	// The way from the root to the current state, root first.
	std::vector<u32> PathToCurrent(const undo::UndoHistory& history)
	{
		std::vector<u32> path;

		for (u32 step = history.m_Current; step != undo::NO_STEP; step = history.m_Steps[step].m_Parent)
		{
			path.push_back(step);
		}

		std::reverse(path.begin(), path.end());

		return path;
	}

	// The index in `path` of the new root: the first state on the path whose subtree fits; when none does, the current
	// state itself. It stops one state short when the current state and its redo side fit under the limits below that
	// state, and always when the current state is the newest step: the current state then keeps its undo, and branches
	// beside its own go instead.
	std::size_t ChooseNewRootIndex
	(
		const undo::UndoHistory& history,
		std::span<const TreeCost> subtrees,
		const std::vector<u32>& path,
		const PruneLimits& limits,
		const PruneLimits& target,
		const TreeCost& currentBelowParent
	)
	{
		const bool isCurrentNewest = history.m_Current == history.m_Steps.size() - 1;
		const std::size_t deepestIndex = isCurrentNewest && path.size() > 1 ? path.size() - 2 : path.size() - 1;
		std::size_t pathIndex = 0;

		const bool isCurrentWithinLimits = IsWithinLimits(limits, currentBelowParent);

		while (pathIndex < deepestIndex)
		{
			const TreeCost rootCost = CostAsRoot(history, subtrees, path[pathIndex]);
			const bool isRootWithinTarget = IsWithinLimits(target, rootCost);

			if (isRootWithinTarget)
			{
				break;
			}

			const bool isNextCurrent = pathIndex + 2 == path.size();

			if (isNextCurrent && isCurrentWithinLimits)
			{
				break;
			}

			++pathIndex;
		}

		return pathIndex;
	}

	// Old step -> new step, NO_STEP when dropped; `keptCount` receives the number of steps that stay.
	std::vector<u32> MapKeptSteps
	(
		const undo::UndoHistory& history,
		u32 newRoot,
		const std::vector<u8>& isDroppedBranch,
		u32& keptCount
	)
	{
		const u32 stepCount = static_cast<u32>(history.m_Steps.size());
		std::vector<u32> newIndex(stepCount, undo::NO_STEP);
		keptCount = 0;

		for (u32 step = newRoot; step < stepCount; ++step)
		{
			if (step == newRoot ||
				(!isDroppedBranch[step] && newIndex[history.m_Steps[step].m_Parent] != undo::NO_STEP))
			{
				newIndex[step] = keptCount++;
			}
		}

		return newIndex;
	}

	// Copies the changes of `step` into `pruned`, with their bytes, counting them in `row`.
	void MoveStepChanges(const undo::UndoHistory& history, u32 step, undo::UndoHistory& pruned, undo::UndoStep& row)
	{
		for (const undo::UndoChange& old : StepChanges(history, step))
		{
			undo::UndoChange moved = old;
			moved.m_OldBegin = AppendBytes(pruned, OldBytes(history, old));
			moved.m_NewBegin = AppendBytes(pruned, NewBytes(history, old));
			pruned.m_Changes.push_back(moved);
			++row.m_ChangeCount;
		}
	}

	// Copies the kept steps, from the new root on, into `pruned` with their links moved to the new indices.
	void CopyKeptSteps
	(
		const undo::UndoHistory& history,
		const std::vector<u32>& newIndex,
		u32 newRoot,
		u32 keptCount,
		undo::UndoHistory& pruned
	)
	{
		const u32 stepCount = static_cast<u32>(history.m_Steps.size());
		pruned.m_Steps.reserve(keptCount);
		const u32 rootDepth = history.m_Steps[newRoot].m_Depth;
		const auto remap = [&newIndex](u32 old)
		{
			return old == undo::NO_STEP ? undo::NO_STEP : newIndex[old];
		};

		for (u32 step = newRoot; step < stepCount; ++step)
		{
			if (newIndex[step] == undo::NO_STEP)
			{
				continue;
			}

			undo::UndoStep row = history.m_Steps[step];
			const bool isNewRoot = step == newRoot;
			row.m_Parent = isNewRoot ? undo::NO_STEP : remap(row.m_Parent);
			row.m_FirstChild = remap(row.m_FirstChild);
			row.m_NextSibling = isNewRoot ? undo::NO_STEP : remap(row.m_NextSibling);
			row.m_RedoChild = remap(row.m_RedoChild);
			row.m_Depth -= rootDepth;
			row.m_FirstChange = static_cast<u32>(pruned.m_Changes.size());
			row.m_ChangeCount = 0;

			if (isNewRoot)
			{
				CopyText(row.m_Label, undo::LABEL_CAPACITY, "Original");
				row.m_CoalesceKey = undo::NO_COALESCE_KEY;
			}
			else
			{
				MoveStepChanges(history, step, pruned, row);
			}

			pruned.m_Steps.push_back(row);
		}
	}
} // namespace

namespace undo
{
	const undo::ChangeDomain OBJECT_FIELDS = { .m_Name = "object fields" };

	undo::UndoHistory CreateHistory(u32 stepLimit)
	{
		undo::UndoHistory history;
		history.m_StepLimit = stepLimit;
		history.m_Steps.push_back(MakeRoot());
		history.m_StartTicks = SteadyMs();

		return history;
	}

	void ClearHistory(undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings)
	{
		ReleaseChanges(history, bindings, history.m_Changes);
		const bool wasModified = IsModified(history);
		const u64 startTicks = history.m_StartTicks;
		const u32 stepLimit = history.m_StepLimit;
		const u64 byteLimit = history.m_ByteLimit;
		u32 nextStepId = history.m_NextStepId;
		undo::UndoStep root = MakeRoot();

		if (nextStepId > 1)
		{
			// steps were made: the new root must not answer to the id of a forgotten state
			root.m_Id = nextStepId++;
		}

		history = undo::UndoHistory{};
		history.m_Steps.push_back(root);
		history.m_NextStepId = nextStepId;
		history.m_StartTicks = startTicks;
		history.m_StepLimit = stepLimit;
		history.m_ByteLimit = byteLimit;
		history.m_Steps[undo::ROOT_STEP].m_TimeMs = NowMs(history);

		if (wasModified)
		{
			history.m_Saved = undo::NO_STEP; // the data the new root stands for was never saved
		}
	}

	void SetStepLimit(undo::UndoHistory& history, u32 limit)
	{
		history.m_StepLimit = limit;
	}

	void SetByteLimit(undo::UndoHistory& history, u64 limit)
	{
		history.m_ByteLimit = limit;
	}

	u32 PruneHistory(undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings)
	{
		const u32 stepCount = static_cast<u32>(history.m_Steps.size());
		const TreeCost held = { .m_StepCount = stepCount, .m_ByteCount = HistoryBytes(history) };
		const PruneLimits limits =
		{
			.m_StepLimit = history.m_StepLimit,
			.m_ByteLimit = history.m_ByteLimit,
		};

		const bool isHeldWithinLimits = IsWithinLimits(limits, held);

		if (history.m_OpenDepth > 0 || isHeldWithinLimits)
		{
			return 0;
		}

		// What the tree is cut down to: below the byte limit once that is passed, so rebuilds stay rare.
		PruneLimits target = limits;

		if (held.m_ByteCount > limits.m_ByteLimit)
		{
			target.m_ByteLimit -= limits.m_ByteLimit / BYTE_PRUNE_SLACK_DIVISOR;
		}

		const std::vector<TreeCost> subtrees = SumSubtreeCosts(history);
		const std::vector<u32> path = PathToCurrent(history);
		const TreeCost parentRow = { .m_StepCount = 1, .m_ByteCount = sizeof(undo::UndoStep) };
		const TreeCost currentBelowParent = AddCost(parentRow, subtrees[history.m_Current]);
		const u32 newRoot = path[ChooseNewRootIndex(history, subtrees, path, limits, target, currentBelowParent)];
		std::vector<u8> isDroppedBranch(stepCount, 0);

		const bool isNewRootParent = newRoot == history.m_Steps[history.m_Current].m_Parent;

		if (isNewRootParent)
		{
			const bool isRootWithinTarget = IsWithinLimits(target, CostAsRoot(history, subtrees, newRoot));

			if (!isRootWithinTarget)
			{
				isDroppedBranch = UnlinkOldestBranches(history, newRoot, subtrees, target, currentBelowParent);
			}
		}

		u32 keptCount = 0;
		const std::vector<u32> newIndex = MapKeptSteps(history, newRoot, isDroppedBranch, keptCount);

		// A drag over a value that changes its size leaves holes in the arena: pack only when their cost is larger than
		// one quarter of the packed history, so small edits do not rebuild the arena on every keystroke.
		const u64 packedBytes = subtrees[undo::ROOT_STEP].m_ByteCount;
		const u64 holeBytes = held.m_ByteCount - packedBytes;
		const bool hasHolesToPack =
			held.m_ByteCount > history.m_ByteLimit &&
			holeBytes > packedBytes / BYTE_PRUNE_SLACK_DIVISOR;

		if (keptCount == stepCount && !hasHolesToPack)
		{
			return 0;
		}

		// Forget what is dropped, and the new root's own changes (their effect is now the data the history starts from).
		history.m_IsPruning = true;

		for (u32 step = 0; step < stepCount; ++step)
		{
			if (newIndex[step] == undo::NO_STEP || step == newRoot)
			{
				ReleaseChanges(history, bindings, StepChanges(history, step));
			}
		}

		undo::UndoHistory pruned; // replaces `history` below, so m_IsPruning is false again
		CopyKeptSteps(history, newIndex, newRoot, keptCount, pruned);
		pruned.m_Current = newIndex[history.m_Current];
		pruned.m_Saved = history.m_Saved == undo::NO_STEP ? undo::NO_STEP : newIndex[history.m_Saved];
		pruned.m_StartTicks = history.m_StartTicks;
		pruned.m_StepLimit = history.m_StepLimit;
		pruned.m_ByteLimit = history.m_ByteLimit;
		pruned.m_NextStepId = history.m_NextStepId;
		pruned.m_RefusedChangeCount = history.m_RefusedChangeCount; // those edits still cannot be undone
		const u32 redoChildBeforeOpen = history.m_RedoChildBeforeOpenStep;
		pruned.m_RedoChildBeforeOpenStep = redoChildBeforeOpen == undo::NO_STEP || redoChildBeforeOpen >= stepCount
			? undo::NO_STEP
			: newIndex[redoChildBeforeOpen];
		history = std::move(pruned);

		return stepCount - keptCount;
	}

	bool IsChangeApplied(const undo::UndoHistory& history, const undo::UndoChange& change)
	{
		const u32 index = static_cast<u32>(&change - history.m_Changes.data());

		for (u32 step = history.m_Current; step != undo::NO_STEP; step = history.m_Steps[step].m_Parent)
		{
			const undo::UndoStep& row = history.m_Steps[step];

			if (index >= row.m_FirstChange && index < row.m_FirstChange + row.m_ChangeCount)
			{
				return true;
			}
		}

		return false;
	}

	void BeginStep(undo::UndoHistory& history, const char* label, u64 coalesceKey)
	{
		if (history.m_OpenDepth++ > 0)
		{
			return;
		}

		const u32 current = history.m_Current;
		const undo::UndoStep& currentRow = history.m_Steps[current];
		const bool hasSameKey = currentRow.m_CoalesceKey == coalesceKey;
		const bool canMerge = CanStillMerge(history);
		const bool canReopen = hasSameKey && canMerge;

		if (canReopen)
		{
			history.m_OpenStep = current;
			history.m_IsReopened = true;
			history.m_ReopenedChangeCount = currentRow.m_ChangeCount;
			history.m_ReopenedByteCount = static_cast<u32>(history.m_Bytes.size());
			history.m_ReopenedChanges.clear();
			history.m_ReopenedBytes.clear();

			return;
		}

		const u32 step = static_cast<u32>(history.m_Steps.size());
		undo::UndoStep row;
		CopyText(row.m_Label, undo::LABEL_CAPACITY, label);
		row.m_Parent = current;
		row.m_Depth = currentRow.m_Depth + 1;
		row.m_FirstChange = static_cast<u32>(history.m_Changes.size());
		row.m_TimeMs = NowMs(history);
		row.m_CoalesceKey = coalesceKey;
		row.m_Id = history.m_NextStepId++;
		row.m_NextSibling = currentRow.m_FirstChild;
		history.m_Steps.push_back(row);
		undo::UndoStep& parent = history.m_Steps[current];
		history.m_RedoChildBeforeOpenStep = parent.m_RedoChild;
		parent.m_FirstChild = step;
		parent.m_RedoChild = step;
		history.m_Current = step;
		history.m_OpenStep = step;
		history.m_IsReopened = false;
	}

	undo::UndoError EndStep(undo::UndoHistory& history)
	{
		if (history.m_OpenDepth == 0)
		{
			return undo::UndoError::NO_OPEN_STEP;
		}

		if (--history.m_OpenDepth > 0)
		{
			return undo::UndoError::NONE;
		}

		const u32 step = history.m_OpenStep;
		history.m_OpenStep = undo::NO_STEP;

		if (!history.m_IsReopened && history.m_Steps[step].m_ChangeCount == 0)
		{
			DropNewestStep(history);
		}

		history.m_IsReopened = false;

		return undo::UndoError::NONE;
	}

	undo::UndoError CancelStep(undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings)
	{
		if (history.m_OpenDepth == 0)
		{
			return undo::UndoError::NO_OPEN_STEP;
		}

		const u32 step = history.m_OpenStep;
		const bool wasReopened = history.m_IsReopened;
		// A reopened (coalescing) step keeps the changes it had before this edit: the ones appended since are dropped,
		// and the ones this edit merged new bytes into get their earlier bytes back.
		const u32 keep = wasReopened ? history.m_ReopenedChangeCount : 0;
		// Kept changes from the first one written over are reverted and applied again too: a later one may depend on it
		// (a row written after its table was resized).
		const u32 firstReverted = wasReopened ? FirstRewrittenChange(history, step, keep) : 0;
		const std::span<const undo::UndoChange> changes = StepChanges(history, step);
		const std::span<const undo::UndoChange> reverted = changes.subspan(firstReverted);
		undo::UndoError error = CheckChanges(history, bindings, reverted, undo::ApplyDirection::REVERT);

		if (error == undo::UndoError::NONE && wasReopened)
		{
			// The kept ones among them are applied again below: they are checked now too, with the bytes they get back.
			const std::vector<undo::UndoChange> kept = ChangesBeforeEdit(history, step, firstReverted, keep);

			error = CheckChanges(history, bindings, kept, undo::ApplyDirection::APPLY, reverted);
		}

		if (error != undo::UndoError::NONE)
		{
			return error; // nothing is written and the step stays open
		}

		error = RevertChanges(history, bindings, reverted);

		if (error != undo::UndoError::NONE)
		{
			return error;
		}

		if (wasReopened)
		{
			// A save made during this edit saw values that are taken back here.
			const std::size_t changeCount = changes.size();
			const bool hasReopenedChanges = !history.m_ReopenedChanges.empty();
			const bool hasEdited = changeCount > keep || hasReopenedChanges;

			if (hasEdited && history.m_Saved == step)
			{
				history.m_Saved = undo::NO_STEP;
			}

			RestoreReopenedBytes(history);
			// Only a change the check cannot see into can be refused here: a bug, asserted. The step is closed all the same,
			// as the changes this edit added are reverted already and leave the history below.
			error = ApplyChanges(history, bindings, changes.subspan(firstReverted, keep - firstReverted));
		}

		// Released after that: applying the kept changes again may bring back what a reverted one had retired.
		ReleaseChanges(history, bindings, changes.subspan(keep));
		history.m_OpenDepth = 0;
		history.m_OpenStep = undo::NO_STEP;
		history.m_IsReopened = false;

		if (wasReopened)
		{
			undo::UndoStep& row = history.m_Steps[step];
			history.m_Changes.resize(row.m_FirstChange + keep);
			row.m_ChangeCount = keep;
			history.m_Bytes.resize(history.m_ReopenedByteCount);

			return error;
		}

		DropNewestStep(history);

		return undo::UndoError::NONE;
	}

	bool IsStepOpen(const undo::UndoHistory& history)
	{
		return history.m_OpenDepth > 0;
	}

	void EndCoalescing(undo::UndoHistory& history)
	{
		if (history.m_OpenDepth == 0)
		{
			history.m_Steps[history.m_Current].m_CoalesceKey = undo::NO_COALESCE_KEY;
		}
	}

	bool DropUnchangedStep(undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings)
	{
		const bool isStepOpen = IsStepOpen(history);

		if (isStepOpen)
		{
			return false;
		}

		const bool canStillMerge = CanStillMerge(history);

		if (!canStillMerge)
		{
			return false;
		}

		const u32 step = history.m_Current;
		const std::span<const undo::UndoChange> changes = StepChanges(history, step);
		const auto isBound = [bindings](const undo::UndoChange& change)
		{
			return FindBinding(bindings, change.m_Domain) != nullptr;
		};

		const bool areAllBound = std::all_of(changes.begin(), changes.end(), isBound);

		if (!areAllBound)
		{
			return false;
		}

		const bool isUnchanged = IsUnchanged(history, changes);

		if (!isUnchanged)
		{
			return false;
		}

		// The branch Redo goes back to was noted when the step was made; a later step that was dropped may have replaced
		// the note, and then the newest older branch is taken.
		const undo::UndoStep& row = history.m_Steps[step];
		const u32 noted = history.m_RedoChildBeforeOpenStep;

		if (noted >= step || history.m_Steps[noted].m_Parent != row.m_Parent)
		{
			history.m_RedoChildBeforeOpenStep = row.m_NextSibling;
		}

		// Nothing is reverted: the data holds the old side already.
		ReleaseChanges(history, bindings, changes);
		DropNewestStep(history);

		return true;
	}

	void RecordChange
	(
		undo::UndoHistory& history,
		const undo::ChangeDesc& desc,
		std::span<const u8> oldBytes,
		std::span<const u8> newBytes
	)
	{
		// Offsets into the byte arena are u32. A change that would take the arena past 4 GB is refused (and logged) instead of
		// wrapping its offsets; twice the sizes leaves room for a widened patch that copies both sides.
		const u64 requiredBytes = static_cast<u64>(history.m_Bytes.size()) + 2ull * (oldBytes.size() + newBytes.size());

		if (requiredBytes >= MAX_ARENA_BYTES)
		{
			RefuseOversizedChange(history);

			return;
		}

		const bool isOwnStep = history.m_OpenDepth == 0;

		if (isOwnStep)
		{
			BeginStep(history, desc.m_Path, undo::NO_COALESCE_KEY);
		}

		const u32 step = history.m_OpenStep;

		if (history.m_Saved == step)
		{
			// saved during this step: the data now moves past what was saved
			history.m_Saved = undo::NO_STEP;
		}

		u32 oldSize = static_cast<u32>(oldBytes.size());
		u32 newSize = static_cast<u32>(newBytes.size());
		u32 offset = desc.m_Offset;
		WidenedPatch widened; // owns the bytes of a widened patch until they are in the arena
		bool isWidened = false;

		if (history.m_IsReopened)
		{
			const bool isMerged =
				MergeIntoReopenedStep(history, step, desc, oldBytes, newBytes, oldSize, newSize, offset, widened, isWidened);

			if (isMerged)
			{
				return;
			}

			// A change the drag had not touched yet: append it. The step is the newest, so its rows are the last ones.
		}

		// a widened patch can be larger than the edit the first check measured
		if (static_cast<u64>(history.m_Bytes.size()) + oldBytes.size() + newBytes.size() >= MAX_ARENA_BYTES)
		{
			RefuseOversizedChange(history);

			if (isOwnStep)
			{
				EndStep(history);
			}

			return;
		}

		undo::UndoChange change;
		change.m_Domain = desc.m_Domain;
		change.m_Op = desc.m_Op;
		change.m_Encoding = desc.m_Encoding;
		change.m_TargetIndex = desc.m_TargetIndex;
		change.m_TargetGeneration = desc.m_TargetGeneration;
		// A widened patch without a field covers bytes that are not one value of one type.
		change.m_ValueType = isWidened && desc.m_Field == nullptr ? nullptr : desc.m_ValueType;
		change.m_Field = desc.m_Field;
		CopyText(change.m_Path, PATH_CAPACITY, desc.m_Path);
		change.m_Offset = offset;
		change.m_OldSize = oldSize;
		change.m_NewSize = newSize;
		change.m_OldBegin = AppendBytes(history, oldBytes);
		change.m_NewBegin = AppendBytes(history, newBytes);
		history.m_Changes.push_back(change);
		++history.m_Steps[step].m_ChangeCount;

		if (isOwnStep)
		{
			EndStep(history);
		}
	}

	undo::UndoError Undo(undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings)
	{
		if (history.m_OpenDepth > 0)
		{
			return undo::UndoError::STEP_IS_OPEN;
		}

		const u32 current = history.m_Current;

		if (current == undo::ROOT_STEP)
		{
			return undo::UndoError::NOTHING_TO_UNDO;
		}

		const undo::UndoError error = RevertStep(history, bindings, current);

		if (error != undo::UndoError::NONE)
		{
			return error;
		}

		const u32 parent = history.m_Steps[current].m_Parent;
		history.m_Steps[parent].m_RedoChild = current;
		history.m_Current = parent;
		// a drag never continues into a state reached by undo
		history.m_Steps[parent].m_CoalesceKey = undo::NO_COALESCE_KEY;

		return undo::UndoError::NONE;
	}

	undo::UndoError Redo(undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings)
	{
		if (history.m_OpenDepth > 0)
		{
			return undo::UndoError::STEP_IS_OPEN;
		}

		const u32 child = history.m_Steps[history.m_Current].m_RedoChild;

		if (child == undo::NO_STEP)
		{
			return undo::UndoError::NOTHING_TO_REDO;
		}

		const undo::UndoError error = ApplyStep(history, bindings, child);

		if (error != undo::UndoError::NONE)
		{
			return error;
		}

		history.m_Current = child;
		history.m_Steps[child].m_CoalesceKey = undo::NO_COALESCE_KEY; // nor into one reached by redo

		return undo::UndoError::NONE;
	}

	undo::UndoError JumpToStep(undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings, u32 step)
	{
		if (history.m_OpenDepth > 0)
		{
			return undo::UndoError::STEP_IS_OPEN;
		}

		if (step >= history.m_Steps.size())
		{
			return undo::UndoError::NO_SUCH_STEP;
		}

		const u32 ancestor = CommonAncestor(history, history.m_Current, step);

		// Up: revert from the current state to the common ancestor. Each Undo also points the parent's redo child back
		// down the branch we leave, as Vim does.
		while (history.m_Current != ancestor)
		{
			const undo::UndoError error = Undo(history, bindings);

			if (error != undo::UndoError::NONE)
			{
				return error;
			}
		}

		// Down: collect the path ancestor -> step, then apply it oldest first.
		std::vector<u32> path;

		for (u32 s = step; s != ancestor; s = history.m_Steps[s].m_Parent)
		{
			path.push_back(s);
		}

		for (std::size_t i = path.size(); i > 0; --i)
		{
			const u32 next = path[i - 1];
			const u32 leftBranch = history.m_Steps[history.m_Current].m_RedoChild;
			history.m_Steps[history.m_Current].m_RedoChild = next;
			const undo::UndoError error = Redo(history, bindings);

			if (error != undo::UndoError::NONE)
			{
				// The redo did not happen: the step keeps pointing down the branch it pointed down before the jump.
				history.m_Steps[history.m_Current].m_RedoChild = leftBranch;

				return error;
			}
		}

		return undo::UndoError::NONE;
	}

	undo::UndoError Earlier(undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings, u32 count)
	{
		const u32 current = history.m_Current;

		if (current == undo::ROOT_STEP)
		{
			return undo::UndoError::NOTHING_TO_UNDO;
		}

		return JumpToStep(history, bindings, count >= current ? undo::ROOT_STEP : current - count);
	}

	undo::UndoError Later(undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings, u32 count)
	{
		const u32 last = static_cast<u32>(history.m_Steps.size()) - 1;
		const u32 current = history.m_Current;

		if (current == last)
		{
			return undo::UndoError::NOTHING_TO_REDO;
		}

		return JumpToStep(history, bindings, count >= last - current ? last : current + count);
	}

	undo::UndoError JumpToTime(undo::UndoHistory& history, std::span<const undo::DomainBinding> bindings, u64 timeMs)
	{
		// Steps are in creation order, so their times only grow: binary search for the last one at or before timeMs.
		const auto after = std::upper_bound
		(
			history.m_Steps.begin(),
			history.m_Steps.end(),
			timeMs,
			[](u64 time, const undo::UndoStep& row)
			{
				return time < row.m_TimeMs;
			}
		);

		const u32 step =
			after == history.m_Steps.begin()
				? undo::ROOT_STEP
				: static_cast<u32>(after - history.m_Steps.begin()) - 1;

		return JumpToStep(history, bindings, step);
	}

	undo::UndoError SelectRedoChild(undo::UndoHistory& history, u32 step, u32 child)
	{
		const std::size_t stepCount = history.m_Steps.size();

		if (step >= stepCount || child >= stepCount || history.m_Steps[child].m_Parent != step)
		{
			return undo::UndoError::NO_SUCH_STEP;
		}

		history.m_Steps[step].m_RedoChild = child;

		return undo::UndoError::NONE;
	}

	bool CanUndo(const undo::UndoHistory& history)
	{
		return history.m_Current != undo::ROOT_STEP;
	}

	bool CanRedo(const undo::UndoHistory& history)
	{
		return history.m_Steps[history.m_Current].m_RedoChild != undo::NO_STEP;
	}

	const char* UndoLabel(const undo::UndoHistory& history)
	{
		return CanUndo(history) ? history.m_Steps[history.m_Current].m_Label : "";
	}

	const char* RedoLabel(const undo::UndoHistory& history)
	{
		const u32 child = history.m_Steps[history.m_Current].m_RedoChild;

		return child == undo::NO_STEP ? "" : history.m_Steps[child].m_Label;
	}

	u32 StepCount(const undo::UndoHistory& history)
	{
		return static_cast<u32>(history.m_Steps.size());
	}

	u32 FindStepByID(const undo::UndoHistory& history, u32 id)
	{
		// Rows are in creation order and ids rise with them.
		const auto found = std::lower_bound
		(
			history.m_Steps.begin(),
			history.m_Steps.end(),
			id,
			[](const undo::UndoStep& step, u32 wanted)
			{
				return step.m_Id < wanted;
			}
		);

		if (found == history.m_Steps.end())
		{
			return undo::NO_STEP;
		}

		if (found->m_Id != id)
		{
			return undo::NO_STEP;
		}

		return static_cast<u32>(found - history.m_Steps.begin());
	}

	u32 ChildCount(const undo::UndoHistory& history, u32 step)
	{
		u32 count = 0;

		for (u32 child = history.m_Steps[step].m_FirstChild; child != undo::NO_STEP;
			 child = history.m_Steps[child].m_NextSibling)
		{
			++count;
		}

		return count;
	}

	u32 CommonAncestor(const undo::UndoHistory& history, u32 first, u32 second)
	{
		while (history.m_Steps[first].m_Depth > history.m_Steps[second].m_Depth)
		{
			first = history.m_Steps[first].m_Parent;
		}

		while (history.m_Steps[second].m_Depth > history.m_Steps[first].m_Depth)
		{
			second = history.m_Steps[second].m_Parent;
		}

		while (first != second)
		{
			first = history.m_Steps[first].m_Parent;
			second = history.m_Steps[second].m_Parent;
		}

		return first;
	}

	std::span<const undo::UndoChange> StepChanges(const undo::UndoHistory& history, u32 step)
	{
		const undo::UndoStep& row = history.m_Steps[step];

		return { history.m_Changes.data() + row.m_FirstChange, row.m_ChangeCount };
	}

	std::span<const u8> OldBytes(const undo::UndoHistory& history, const undo::UndoChange& change)
	{
		return { history.m_Bytes.data() + change.m_OldBegin, change.m_OldSize };
	}

	std::span<const u8> NewBytes(const undo::UndoHistory& history, const undo::UndoChange& change)
	{
		return { history.m_Bytes.data() + change.m_NewBegin, change.m_NewSize };
	}

	std::span<const u8> BytesToWrite
	(
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		if (direction == undo::ApplyDirection::REVERT)
		{
			const std::span<const u8> oldBytes = OldBytes(history, change);

			return oldBytes;
		}

		const std::span<const u8> newBytes = NewBytes(history, change);

		return newBytes;
	}

	const char* OpName(const undo::UndoChange& change)
	{
		if (change.m_Domain == nullptr || change.m_Domain->m_OpNames == nullptr || change.m_Op >= change.m_Domain->m_OpCount)
		{
			return "";
		}

		return change.m_Domain->m_OpNames[change.m_Op];
	}

	u64 NowMs(const undo::UndoHistory& history)
	{
		return SteadyMs() - history.m_StartTicks;
	}

	u64 TimeAgoMs(const undo::UndoHistory& history, u64 durationMs)
	{
		const u64 nowMs = NowMs(history);

		return durationMs < nowMs ? nowMs - durationMs : 0;
	}

	u64 HistoryBytes(const undo::UndoHistory& history)
	{
		return history.m_Steps.size() * sizeof(undo::UndoStep) + history.m_Changes.size() * sizeof(undo::UndoChange) +
			history.m_Bytes.size();
	}

	void MarkSaved(undo::UndoHistory& history)
	{
		history.m_Saved = history.m_Current;
	}

	bool IsModified(const undo::UndoHistory& history)
	{
		return history.m_Saved != history.m_Current;
	}

	undo::UndoError ApplyFieldChange
	(
		const undo::PatchTarget& target,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		const std::span<const u8> bytes = BytesToWrite(history, change, direction);

		if (!IsPatchValid(target, change, bytes.size()))
		{
			return undo::UndoError::APPLY_FAILED;
		}

		u8* const destination = static_cast<u8*>(target.m_Object) + change.m_Offset;

		switch (change.m_Encoding)
		{
			case undo::PayloadEncoding::BYTES:
				if (!bytes.empty())
				{
					std::memcpy(destination, bytes.data(), bytes.size());
				}

				return undo::UndoError::NONE;
			case undo::PayloadEncoding::STRING:
				reinterpret_cast<std::string*>(destination)->assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());

				return undo::UndoError::NONE;
			case undo::PayloadEncoding::VECTOR:
			{
				const reflect::VectorOperations& operations = *change.m_Field->m_VectorOperations;
				const u64 count = bytes.size() / operations.m_ElementSize;
				operations.m_Resize(destination, count);

				if (count > 0)
				{
					std::memcpy(operations.m_Data(destination), bytes.data(), bytes.size());
				}

				return undo::UndoError::NONE;
			}
		}

		return undo::UndoError::APPLY_FAILED;
	}
} // namespace undo
