// Source/Editor/NodeFieldEdit.h
// Field-level edits of node settings.
//
// How it works:
//   - The inspector (ui::DrawInspector) returns byte records, ui::FieldEdit, one per changed field.
//   - The fields are those of the reflected editor::NodeSettings.
//   - A document turns them into NodeFieldChanges, for every node the edit reaches.
//
// Each change:
//   - Each holds the offset and size of the field and its old and new bytes in one arena.
//   - That is the byte-patch layout of the undo tree (Source/Undo).
//
// Undo:
//   - Undo and redo write the bytes back through the NodeSettings view of the node row.
//   - So a new field in NodeSettings.h is undoable with no document code.
//   - Only the row <-> settings mapping (NodeSettingsInspector.cpp) names the fields.
//
// Data: two plain arrays (changes, bytes), free functions, no command objects.
//
// USAGE (a document):
//   NodeFieldChanges changes = PlanNodeFieldChanges(rows, liveNodes, target, selectedNodes, edits);
//   if (!changes.m_Changes.empty()) { ApplyNodeFieldChanges(rows, changes, true); /* record each change in the undo tree */ }
//   ApplyNodeFieldChanges(rows, changes, false);   // undo
//
// Who calls it: GraphDocument and MockDocument (EditNodeFields).

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "UI/GraphView.h"
#include "UI/Inspector.h"

namespace editor
{
	// One field of one node: `m_Size` old bytes at m_ByteBegin, the new bytes right after them.
	struct NodeFieldChange
	{
		u32 m_Node = 0; // index into the rows the plan was made against
		u32 m_Offset = 0; // bytes from the start of NodeSettings
		u32 m_Size = 0;
		u32 m_ByteBegin = 0;
	};

	struct NodeFieldChanges
	{
		std::vector<NodeFieldChange> m_Changes;
		std::vector<u8> m_Bytes;
		std::string m_Label; // "Edit Card Width": what the undo menu shows
		// undo::BeginStep coalesce key: equal keys on consecutive edits are one undo step (one drag); 0 = never
		u64 m_CoalesceKey = 0;
	};

	// Reflected path of the field that is exclusive across the document (at most one node is the active one).
	inline constexpr const char* ACTIVE_FIELD_PATH = "m_IsActive";

	// Plans `edits` for the node `target`. A one-byte (bool) field also reaches every node of `selectedNodes`; the active field
	// reaches `target` only and, when set, clears the flag on the other nodes of `liveNodes`. Fields with unchanged bytes are left out.
	// `rows` is indexed by node; every index in the spans must be valid.
	NodeFieldChanges PlanNodeFieldChanges
	(
		std::span<const ui::NodeRow> rows,
		std::span<const u32> liveNodes,
		u32 target,
		std::span<const u32> selectedNodes,
		std::span<const ui::FieldEdit> edits
	);

	// Writes the new (isForward) or the old bytes of every change into the rows.
	void ApplyNodeFieldChanges(std::span<ui::NodeRow> rows, const NodeFieldChanges& changes, bool isForward);
} // namespace editor
