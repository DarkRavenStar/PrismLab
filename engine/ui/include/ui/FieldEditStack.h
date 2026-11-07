// engine/ui/include/ui/FieldEditStack.h
// Undo history for inspector edits (ui::FieldEdit): compact records over one shared byte arena.
// Paradigm: DOD. Two plain arrays (records, bytes); no command objects. A record holds a type id, a byte offset and a size;
// its old and new bytes sit next to each other in the arena, so one edit costs sizeof(FieldEditRecord) + 2 * field size.
// Consecutive edits of the same field with the same coalesce key (one drag of a slider) merge into one step.
//
// USAGE:
//   ui::FieldEditStack stack;
//   for (const ui::FieldEdit& edit : edits) { ui::ApplyFieldEdit(&object, edit, true); ui::PushFieldEdit(stack, edit, dragId); }
//   ui::UndoFieldEdit(stack, &object);  ui::RedoFieldEdit(stack, &object);
// Who calls it: the editor's settings and inspector panels (one stack per edited object).
#pragma once

#include <vector>

#include <core/BasicTypes.h>
#include <ui/Inspector.h>

namespace ui
{
constexpr u64 NO_COALESCE_KEY = 0;  // every edit is its own undo step

struct FieldEditRecord
{
    u64 m_TypeId = 0;
    u64 m_CoalesceKey = NO_COALESCE_KEY;
    u32 m_Offset = 0;  // bytes from the root object
    u32 m_Size = 0;  // bytes of the field
    u32 m_ByteBegin = 0;  // arena index of the old bytes; the new bytes follow at m_ByteBegin + m_Size
};

struct FieldEditStack
{
    std::vector<FieldEditRecord> m_Records;
    std::vector<u8> m_Bytes;
    u32 m_UndoCount = 0;  // records [0, m_UndoCount) can be undone; the rest can be redone
};

// Drops the redo tail, then appends the edit; merges into the newest record when coalesceKey != NO_COALESCE_KEY and equals
// that record's key and field (the old bytes of the first edit stay, the new bytes are replaced).
void PushFieldEdit(FieldEditStack& stack, const FieldEdit& edit, u64 coalesceKey = NO_COALESCE_KEY);

// Writes the old / new bytes of one step into `object`. False when there is nothing to undo / redo.
bool UndoFieldEdit(FieldEditStack& stack, void* object);
bool RedoFieldEdit(FieldEditStack& stack, void* object);

inline bool CanUndoFieldEdit(const FieldEditStack& stack)
{
    return stack.m_UndoCount > 0;
}
inline bool CanRedoFieldEdit(const FieldEditStack& stack)
{
    return stack.m_UndoCount < stack.m_Records.size();
}

// Memory the history holds: records plus arena bytes.
u64 FieldEditStackBytes(const FieldEditStack& stack);

void ClearFieldEditStack(FieldEditStack& stack);
}  // namespace ui
