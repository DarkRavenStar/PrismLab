# engine/undo: the undo tree

Undo and redo for any data, stored as plain tables.
Undoing and then editing keeps the old branch, so every state ever reached can be visited again, the way Vim's undo tree works (`u`, `CTRL-R`, `g-`, `g+`, `:undo N`, `:earlier 10s`).

## The problem

A linear undo stack throws work away: undo three times, change one value, and the three undone edits are gone for good.
An editor also has several kinds of data (graph rows, layout rows, settings structs, scene nodes), and each kind used to come with its own stack.
This library is one history for all of them.
The data stays in its owner's tables, and the history stores only what changed.

## The idea in one picture

```
   [0] Original ── [1] Add node ── [2] Move ── [3] Edit Roughness      undone, kept as a branch
                                         └──── [4] Connect  (current)  made after undoing 3
```

Each box is a **step**: one state of the data and the edit that led to it.
A step's index is the order it was made in (Vim's sequence number).

| Call | Vim | From state 4 |
|---|---|---|
| `undo::Undo` | `u` | goes to 2 |
| `undo::Redo` | `CTRL-R` | from 2, goes back to 4: the branch undone last |
| `undo::JumpToStep(3)` | `:undo 3` | undoes 4, then redoes 3 |
| `undo::Earlier(1)` / `undo::Later(1)` | `g-` / `g+` | 3 / nothing newer |
| `undo::JumpToTime(t)` | `:earlier 10s` | the newest step made at or before `t` |

## The data ([UndoHistory.h](UndoHistory.h))

```cpp
struct UndoHistory
{
    std::vector<UndoStep> m_Steps;      // the states; [0] is the root
    std::vector<UndoChange> m_Changes;  // what each step changed, grouped by step
    std::vector<u8> m_Bytes;            // old and new values of every change
    u32 m_Current;                      // the state the data is in
    u32 m_Saved;                        // the state last saved: IsModified() compares the two
};
```

A **step** row holds its label (`char m_Label[48]`), its parent, its newest child, its next sibling, the child Redo follows, its depth, its time, and the range of its changes.

A **change** row holds:

- the domain that applies it (`m_Domain`, a pointer to a static `undo::ChangeDomain`, so the debugger shows `m_Domain->m_Name`);
- the operation (`m_Op`);
- the target (`m_TargetIndex`, `m_TargetGeneration`): a handle, a slot or a row;
- the value type (`m_ValueType`, a pointer to the reflected `TypeInfo`) when it is known;
- a readable path (`char m_Path[40]`, for example `m_Base.m_Green`);
- where its old and new bytes are in `m_Bytes`.

Nothing in a row needs a decoder to be read.

## Domains: who writes the bytes back

A domain is one kind of data.
It is a static constant with a name and up to three function pointers, the same idea as Blender's `UndoType` table:

```cpp
const undo::ChangeDomain GRAPH_CHANGES = {
    .m_Name = "graph",
    .m_OpNames = GRAPH_OP_NAMES, .m_OpCount = 6,
    .m_Apply = &ApplyGraphChange,     // write the old (REVERT) or new (APPLY) side
    .m_Release = &ReleaseGraphChange, // the history forgets the change: free what only it kept alive
};
```

A domain without `m_Apply` gets the generic byte patch (`undo::ApplyFieldChange`).
That copies the bytes, a string or a vector into the target at `m_Offset`.
`m_Resolve` turns the change's target into the object; without it, the bound context is the object.

The history never stores a pointer to the data.
Each call that walks the tree gets the data as **bindings**:

```cpp
const undo::DomainBinding bindings[] = { { &graph::GRAPH_CHANGES, &m_Graph }, { &DOCUMENT_CHANGES, this } };
undo::Undo(history, bindings);
```

A graph is a value that can move, so a stored pointer to it would dangle; a binding is made fresh for each call.
Before any byte is written, the walk checks that every domain on its path is bound (`UNBOUND_DOMAIN` otherwise), so a step is never half applied.

## Recording

```cpp
undo::BeginStep(history, "Move", coalesceKey);   // nests: the outermost Begin / End pair is the step
undo::RecordChange(history, desc, oldBytes, newBytes);
undo::EndStep(history);                          // an empty step is dropped
undo::CancelStep(history, bindings);             // a failed multi-part edit: revert and drop
```

Helpers do the comparing for you:

- [UndoReflect.h](UndoReflect.h): `RecordReflectedDiff(before, after)` walks the generated reflection and records one change per changed field.
  It handles builtins, enums, nested structs, fixed arrays, `std::string`, and `std::vector` of plain elements.
  A new field in a reflected struct is undoable with no new code.
  `RecordFieldChange` records one field the caller already knows (an inspector edit).
- [UndoRows.h](UndoRows.h): `RecordRowsDiff` and `ApplyRowsChange` for a `std::vector<T>` of plain rows that are not reflected.
  A changed row records only its changed byte range; a changed row count records the whole table.
  Rows recorded as bytes may only hold pointers to static data.

**Coalescing.** `BeginStep` with a nonzero key equal to the current step's key merges into that step.
That only happens while the step is the newest, has no branches and is not the saved state.
One slider drag is then one step.
Navigation and `EndCoalescing` (mouse release) end the merge.

## The debugger view

- [undo.natvis](undo.natvis) is linked into every PDB that uses `engine::undo` (Visual Studio, VS Code with `cppvsdbg`).
  `UndoHistory` expands to `current`, `[steps]` and `[changes]`, for example `[3] m_Base.m_Green: 0 -> 0.75`.
- [gdb/undo_printers.py](gdb/undo_printers.py) shows the same rows in GDB.
  Load it with `source engine/undo/gdb/undo_printers.py`, or in a VS Code `cppdbg` launch configuration:
  `"setupCommands": [{ "text": "source ${workspaceFolder}/engine/undo/gdb/undo_printers.py" }]`.
- Without either, the rows still read: labels and paths are char arrays, names are one pointer away.

## The history panel ([HistoryRows.h](HistoryRows.h))

![The History panel: state 9 on a second column beside the undone state 8](../../docs/screenshots/history_tour.png)


`BuildHistoryRows` turns the tree into rows for a panel, the layout of the `undotree` Vim plugin.
The newest step is at the top, with one column per branch and the parent's column for the connecting line.
The panel only draws them.

## Who uses it

| User | Domain | What it records |
|---|---|---|
| [engine/graph](../graph/README.md) | `graph::GRAPH_CHANGES` | node, socket and link rows (structural edits, handles kept) |
| the editor's graph document | `editor::GRAPH_DOCUMENT_CHANGES` | node layout, socket values, frames, node settings |
| the editor's plain-array document | `editor::MOCK_DOCUMENT_CHANGES` | its row tables (`RecordRowsDiff`) |
| a settings struct | `undo::OBJECT_FIELDS` | reflected fields |

## Limits

- No branch is ever dropped.
  Memory grows with the edits made until `ClearHistory`; there is no step limit yet.
  Payload offsets are 32-bit, so the arena must stay below 4 GB.
- The history is not saved with the document.
  It holds pointers to static domain and type tables, which are only valid in the running program.

## Tests

[tests/UndoTests.cpp](tests/UndoTests.cpp) covers:

- branches kept;
- Redo following the branch undone last;
- jumps across branches;
- Earlier and Later, and jumps by time;
- coalescing, including text of another length;
- cancel, unbound domains, and the saved state;
- release on clear;
- a reflected round trip of every field kind;
- rows diffs, the panel rows, and memory per edit.
