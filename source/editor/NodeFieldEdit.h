// source/editor/NodeFieldEdit.h
// Field-level edits of node settings. The inspector (ui::DrawInspector) returns byte records, ui::FieldEdit, one per changed
// field of the reflected editor::NodeSettings. A document turns them into NodeFieldChanges: for every node the edit reaches, the
// offset and size of the field and its old and new bytes in one arena (the layout of ui::FieldEditStack, per node). Undo and redo
// write the bytes back through the NodeSettings view of the node row, so a new field in NodeSettings.h is undoable with no
// document code; only the row <-> settings mapping (NodeSettingsInspector.cpp) names the fields.
// Paradigm: DOD. Two plain arrays (changes, bytes), free functions, no command objects.
//
// USAGE (a document):
//   NodeFieldChanges changes = PlanNodeFieldChanges(rows, liveNodes, target, selectedNodes, edits);
//   if (!changes.m_Changes.empty()) { ApplyNodeFieldChanges(rows, changes, true); /* keep `changes` on the undo stack */ }
//   ApplyNodeFieldChanges(rows, changes, false);   // undo
// Who calls it: GraphDocument and MockDocument (EditNodeFields).
#pragma once

#include <span>
#include <string>
#include <vector>

#include <core/BasicTypes.h>
#include <ui/GraphView.h>
#include <ui/Inspector.h>

namespace editor
{
// One field of one node: `m_Size` old bytes at m_ByteBegin, the new bytes right after them.
struct NodeFieldChange
{
    u32 m_Node = 0;  // index into the rows the plan was made against
    u32 m_Offset = 0;  // bytes from the start of NodeSettings
    u32 m_Size = 0;
    u32 m_ByteBegin = 0;
};

struct NodeFieldChanges
{
    std::vector<NodeFieldChange> m_Changes;
    std::vector<u8> m_Bytes;
    std::string m_Label;  // "Edit Card Width": what the undo menu shows
    u64 m_CoalesceKey = 0;  // equal keys on consecutive edits merge into one undo step (one drag); 0 = never merge
};

// Reflected path of the field that is exclusive across the document (at most one node is the active one).
constexpr const char* ACTIVE_FIELD_PATH = "m_IsActive";

// Plans `edits` for the node `target`. A one-byte (bool) field also reaches every node of `selectedNodes`; the active field
// reaches `target` only and clears the flag on the other nodes of `liveNodes`. Changes that would not alter the stored bytes
// are left out. `rows` is indexed by node; every index in the spans must be valid.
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

// True when `second` changes the same fields of the same nodes as `first`, so its new bytes can replace those of `first`.
bool CanMergeNodeFieldChanges(const NodeFieldChanges& first, const NodeFieldChanges& second);
// Replaces the new bytes of `first` with those of `second` (CanMergeNodeFieldChanges must hold).
void MergeNodeFieldChanges(NodeFieldChanges& first, const NodeFieldChanges& second);
}  // namespace editor
