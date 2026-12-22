// Source/Editor/NodeFieldEdit.cpp

#include "Editor/NodeFieldEdit.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <iterator>

#include "Editor/NodeSettings.h"
#include "Editor/NodeSettingsInspector.h"

namespace
{

	constexpr u64 FNV_OFFSET = 1469598103934665603ull;
	constexpr u64 FNV_PRIME = 1099511628211ull;
	// a flag (a bool field) applies to the whole selection; a plain one-byte field of another type (a future u8 or enum
	// field) must not, so the flags are named by their offsets instead of being guessed from the size of the edit
	constexpr u32 BOOL_FIELD_SIZE = 1;
	constexpr u32 FLAG_OFFSETS[] =
	{
		static_cast<u32>(offsetof(editor::NodeSettings, m_ShowThumbnail)),
		static_cast<u32>(offsetof(editor::NodeSettings, m_IsBypassed)),
		static_cast<u32>(offsetof(editor::NodeSettings, m_IsCollapsed)),
		static_cast<u32>(offsetof(editor::NodeSettings, m_IsActive)),
	};
	// Adding a field to NodeSettings fails here until the new field is classified (flag or not) in FLAG_OFFSETS.
	static_assert(
		sizeof(editor::NodeSettings) == sizeof(bool) * std::size(FLAG_OFFSETS) + sizeof(f32),
		"NodeSettings changed: list its new bool fields in FLAG_OFFSETS"
	);

	bool IsFlagEdit(const ui::FieldEdit& edit)
	{
		if (edit.m_NewBytes.size() != BOOL_FIELD_SIZE)
		{
			return false;
		}

		for (const u32 flagOffset : FLAG_OFFSETS)
		{
			if (flagOffset == edit.m_Offset)
			{
				return true;
			}
		}

		return false;
	}

	u64 HashText(const std::string& text, u64 seed)
	{
		u64 hash = seed;

		for (char character : text)
		{
			hash = (hash ^ static_cast<u8>(character)) * FNV_PRIME;
		}

		return hash;
	}

	std::string LabelOfPath(const std::string& fieldPath)
	{
		const size_t dot = fieldPath.rfind('.');

		return "Edit " +
			ui::InspectorLabel(fieldPath.substr(dot == std::string::npos ? 0 : dot + 1).c_str());
	}

	// Appends the change of one field of one node when the bytes differ from what the row holds now.
	// A typed "nan" passes the inspector's clamp (both of its comparisons are false): such a width is not stored.
	bool IsNotANumberWidth(u32 offset, const std::vector<u8>& newBytes)
	{
		const bool isWidth = offset == offsetof(editor::NodeSettings, m_Width);
		const bool isWholeFloat = newBytes.size() == sizeof(f32);

		if (!isWidth || !isWholeFloat)
		{
			return false;
		}

		f32 width = 0.0f;
		std::memcpy(&width, newBytes.data(), sizeof(width));

		return std::isnan(width);
	}

	void AddChange(
		editor::NodeFieldChanges& changes,
		const ui::NodeRow& row,
		u32 node,
		u32 offset,
		const std::vector<u8>& newBytes
	)
	{
		const editor::NodeSettings current = editor::ReadStoredNodeSettings(row);
		const u32 size = static_cast<u32>(newBytes.size());

		if (offset + size > sizeof(editor::NodeSettings))
		{
			return;
		}

		if (IsNotANumberWidth(offset, newBytes))
		{
			return;
		}

		const bool isUnchanged = std::memcmp(reinterpret_cast<const u8*>(&current) + offset, newBytes.data(), size) == 0;

		if (isUnchanged)
		{
			return;
		}

		editor::NodeFieldChange change;
		change.m_Node = node;
		change.m_Offset = offset;
		change.m_Size = size;
		change.m_ByteBegin = static_cast<u32>(changes.m_Bytes.size());
		const u8* oldBytes = reinterpret_cast<const u8*>(&current) + offset;
		changes.m_Bytes.insert(changes.m_Bytes.end(), oldBytes, oldBytes + size);
		changes.m_Bytes.insert(changes.m_Bytes.end(), newBytes.begin(), newBytes.end());
		changes.m_Changes.push_back(change);
	}

	// Appends the change of one field for every node in `nodes` except `target`.
	void AddChangeToOtherNodes(
		editor::NodeFieldChanges& changes,
		std::span<const ui::NodeRow> rows,
		std::span<const u32> nodes,
		u32 target,
		u32 offset,
		const std::vector<u8>& newBytes
	)
	{
		for (u32 other : nodes)
		{
			if (other != target)
			{
				AddChange(changes, rows[other], other, offset, newBytes);
			}
		}
	}

	// When the edit turns the "active" field of the target on, clears that field of every other live node.
	void ClearActiveOfOtherNodes(
		editor::NodeFieldChanges& changes,
		std::span<const ui::NodeRow> rows,
		std::span<const u32> liveNodes,
		u32 target,
		const ui::FieldEdit& edit
	)
	{
		if (edit.m_NewBytes.empty())
		{
			return;
		}

		const bool isNowActive = edit.m_NewBytes[0] != 0;

		if (!isNowActive)
		{
			return;
		}

		const std::vector<u8> cleared(edit.m_NewBytes.size(), 0);
		AddChangeToOtherNodes(changes, rows, liveNodes, target, edit.m_Offset, cleared);
	}
} // namespace

namespace editor
{
	editor::NodeFieldChanges PlanNodeFieldChanges(
		std::span<const ui::NodeRow> rows,
		std::span<const u32> liveNodes,
		u32 target,
		std::span<const u32> selectedNodes,
		std::span<const ui::FieldEdit> edits
	)
	{
		editor::NodeFieldChanges changes;

		for (const ui::FieldEdit& edit : edits)
		{
			changes.m_Label = LabelOfPath(edit.m_FieldPath);
			changes.m_CoalesceKey = HashText(edit.m_FieldPath, FNV_OFFSET ^ target);
			const bool isActiveField = edit.m_FieldPath == ACTIVE_FIELD_PATH;
			AddChange(changes, rows[target], target, edit.m_Offset, edit.m_NewBytes);

			if (isActiveField)
			{
				ClearActiveOfOtherNodes(changes, rows, liveNodes, target, edit);

				continue;
			}

			if (IsFlagEdit(edit))
			{
				AddChangeToOtherNodes(changes, rows, selectedNodes, target, edit.m_Offset, edit.m_NewBytes);
			}
		}

		if (edits.size() != 1)
		{
			changes.m_CoalesceKey = 0; // several fields at once: not one drag
		}

		return changes;
	}

	void ApplyNodeFieldChanges(std::span<ui::NodeRow> rows, const editor::NodeFieldChanges& changes, bool isForward)
	{
		// Backward replays in reverse so two changes of one field end on the oldest bytes.
		const size_t count = changes.m_Changes.size();

		for (size_t step = 0; step < count; ++step)
		{
			const editor::NodeFieldChange& change = changes.m_Changes[isForward ? step : count - 1 - step];
			editor::NodeSettings settings = editor::ReadStoredNodeSettings(rows[change.m_Node]);
			const u8* bytes = changes.m_Bytes.data() + change.m_ByteBegin + (isForward ? change.m_Size : 0);

			std::memcpy(reinterpret_cast<u8*>(&settings) + change.m_Offset, bytes, change.m_Size);
			WriteNodeSettings(rows[change.m_Node], settings);
		}
	}
} // namespace editor
