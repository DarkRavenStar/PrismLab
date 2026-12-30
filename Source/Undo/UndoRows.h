// Source/Undo/UndoRows.h
// Undo for a table of plain rows (a std::vector<T> of trivially copyable T).
//
// How it works:
//   - Record what changed between a copy taken before an edit and the rows after it, and write one side back.
//   - Templates over the row type. The rows are the domain's own tables, the changes go into the undo tables.
//
// When to use:
//   - For row types that are not reflected (ui::NodeRow holds const char* titles).
//   - Reflected rows can use RecordReflectedDiff per row instead (UndoReflect.h).
//
// Rule: rows recorded as bytes may only hold pointers to static data (catalogue names, string literals).
//   - The bytes are copied back as they were.
//   - So a pointer into memory the document owns would dangle after it moved.
//
// USAGE (a domain whose m_Apply knows its tables by op):
//   const std::vector<LinkRow> before = rows.m_Links;
//   ... edit rows.m_Links ...
//   undo::RecordRowsDiff(history, &MY_ROWS, LINK_TABLE, "links", std::span<const LinkRow>(before), std::span<const LinkRow>(rows.m_Links));
//   // in m_Apply:  case LINK_TABLE: return undo::ApplyRowsChange(rows.m_Links, history, change, direction);
// Who calls it: editor::MockDocument (tables), editor::GraphDocument (rows by slot).

#pragma once

#include <cstdio>
#include <cstring>
#include <span>
#include <type_traits>
#include <vector>

#include "Undo/UndoHistory.h"

namespace undo
{
	// UndoChange::m_TargetIndex of a change that replaces the whole table (the row count changed).
	inline constexpr u32 WHOLE_TABLE = 0xffffffffu;

	// Records the changed byte range of one row (`rowIndex` becomes the change's target) into the open step.
	// False when the two versions are equal.
	//
	// Who calls it:
	//   - RecordRowsDiff calls it per row.
	//   - A document whose rows live in slots calls it per edited slot.
	//
	// Padding:
	//   - The compare is over the object bytes, padding included.
	//   - Keep rows value-initialised (`Row row = {};`) so that padding is zero in both versions.
	//   - Differing padding only records a spurious change.
	//   - The changed range always runs from the first to the last differing byte, so a real change is never hidden.
	//   - std::has_unique_object_representations is no option: it is false for every row with a float member.
	template <typename T>
	bool RecordRowDiff
	(
		UndoHistory& history,
		const ChangeDomain* domain,
		u16 op,
		u32 rowIndex,
		const char* path,
		const T& before,
		const T& after
	)
	{
		static_assert(std::is_trivially_copyable_v<T>, "rows recorded as bytes must be trivially copyable");
		const u8* const oldBytes = reinterpret_cast<const u8*>(&before);
		const u8* const newBytes = reinterpret_cast<const u8*>(&after);
		u32 first = 0;

		while (first < sizeof(T) && oldBytes[first] == newBytes[first])
		{
			++first;
		}

		if (first == sizeof(T))
		{
			return false;
		}

		u32 end = sizeof(T);

		while (end > first && oldBytes[end - 1] == newBytes[end - 1])
		{
			--end;
		}

		ChangeDesc desc;
		desc.m_Domain = domain;
		desc.m_Op = op;
		desc.m_TargetIndex = rowIndex;
		desc.m_Offset = first;
		desc.m_Path = path;
		RecordChange(history, desc, { oldBytes + first, end - first }, { newBytes + first, end - first });

		return true;
	}

	// Writes one side of a RecordRowDiff change into `row`.
	template <typename T>
	UndoError ApplyRowChange(T& row, const UndoHistory& history, const UndoChange& change, ApplyDirection direction)
	{
		static_assert(std::is_trivially_copyable_v<T>, "rows recorded as bytes must be trivially copyable");
		const std::span<const u8> bytes = BytesToWrite(history, change, direction);

		if (change.m_Offset + bytes.size() > sizeof(T))
		{
			return UndoError::APPLY_FAILED;
		}

		std::memcpy(reinterpret_cast<u8*>(&row) + change.m_Offset, bytes.data(), bytes.size());

		return UndoError::NONE;
	}

	// Records the difference of two versions of a table into the open step (or its own step when none is open).
	// Same row count: one change per changed row, holding only its changed byte range. Another count: one change with the
	// whole table on both sides. `op` names the table for the domain; `tableName` goes into m_Path. Returns the change count.
	template <typename T>
	u32 RecordRowsDiff
	(
		UndoHistory& history,
		const ChangeDomain* domain,
		u16 op,
		const char* tableName,
		std::span<const T> before,
		std::span<const T> after
	)
	{
		static_assert(std::is_trivially_copyable_v<T>, "rows recorded as bytes must be trivially copyable");
		ChangeDesc desc;
		desc.m_Domain = domain;
		desc.m_Op = op;
		char path[PATH_CAPACITY];

		if (before.size() != after.size())
		{
			std::snprintf(path, sizeof(path), "%s (all %zu rows)", tableName, after.size());
			desc.m_TargetIndex = WHOLE_TABLE;
			desc.m_Path = path;
			RecordChange
			(
				history,
				desc,
				{ reinterpret_cast<const u8*>(before.data()), before.size_bytes() },
				{ reinterpret_cast<const u8*>(after.data()), after.size_bytes() }
			);

			return 1;
		}

		u32 count = 0;

		for (std::size_t row = 0; row < after.size(); ++row)
		{
			std::snprintf(path, sizeof(path), "%s[%zu]", tableName, row);
			count += RecordRowDiff(history, domain, op, static_cast<u32>(row), path, before[row], after[row])
				? 1
				: 0;
		}

		return count;
	}

	// Writes one side of a change recorded by RecordRowsDiff into `rows`.
	template <typename T>
	UndoError ApplyRowsChange
	(
		std::vector<T>& rows,
		const UndoHistory& history,
		const UndoChange& change,
		ApplyDirection direction
	)
	{
		static_assert(std::is_trivially_copyable_v<T>, "rows recorded as bytes must be trivially copyable");
		const std::span<const u8> bytes = BytesToWrite(history, change, direction);

		if (change.m_TargetIndex == WHOLE_TABLE)
		{
			if (bytes.size() % sizeof(T) != 0)
			{
				return UndoError::APPLY_FAILED; // part of a row would be written past the end
			}

			rows.resize(bytes.size() / sizeof(T));

			if (!bytes.empty())
			{
				std::memcpy(static_cast<void*>(rows.data()), bytes.data(), bytes.size());
			}

			return UndoError::NONE;
		}

		if (change.m_TargetIndex >= rows.size())
		{
			return UndoError::APPLY_FAILED;
		}

		return ApplyRowChange(rows[change.m_TargetIndex], history, change, direction);
	}
} // namespace undo
