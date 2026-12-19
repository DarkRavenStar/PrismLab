# Source/Undo: the undo tree

This page explains `Source/Undo`, one undo and redo history for every kind of editor data, stored as plain tables.
Read it before you record an edit, add a data domain, or change the history panel.
Undoing and then editing keeps the old branch, so retained states can be visited again, the way Vim's undo tree works (`u`, `CTRL-R`, `g-`, `g+`, `:undo N`, `:earlier 10s`).

## The problem

A linear undo stack throws work away:
undo three times, change one value, and the three undone edits are gone for good.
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
| `undo::JumpToTime(t)` | `:earlier 10s` | the newest step made at or before `t`, in milliseconds since `CreateHistory`; `undo::TimeAgoMs(history, 10000)` is `t` for ten seconds ago |

## The data ([UndoHistory.h](../../Source/Undo/UndoHistory.h))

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
- a readable path (`char m_Path[40]`, for example `m_Base.g`);
- where its old and new bytes are in `m_Bytes`.

Nothing in a row needs a decoder to be read.

## Domains: who writes the bytes back

A domain is one kind of data.
It is a static constant with a name and up to three function pointers, a table of operations per kind of data:

```cpp
const undo::ChangeDomain GRAPH_CHANGES = {
    .m_Name = "graph",
    .m_OpNames = GRAPH_OP_NAMES, .m_OpCount = 6,
    .m_Apply = &ApplyGraphChange,     // write the old (REVERT) or new (APPLY) side
    .m_Release = &ReleaseGraphChange, // the history forgets the change: free what only it kept alive
};
```

A domain without `m_Apply` gets the generic patch (`undo::ApplyFieldChange`).
That copies the bytes, a string or a vector into the target at `m_Offset`.
The target is an `undo::PatchTarget`: the object, its size and, when it is reflected, its type.
`m_Resolve` turns the change's target into one; without it, the bound context is the object, and the binding gives its size and type (`undo::BindObject`).
A step is checked before it is written: where a generic patch does not suit its object, the call returns `APPLY_FAILED` and nothing of the step changes (the exceptions are listed below).

The patch is checked against the target before anything is written, and refused with `APPLY_FAILED` unless:

- a byte patch ends inside the object, and with a field it holds no more than that field, which is plain data;
- a string or vector patch names a `std::string` field, or a `std::vector` field of plain elements (whole elements only);
- in a reflected target, the field is where `m_Offset` says (nested structs and arrays of structs included), and a byte patch without a field needs a type that is plain data as a whole;
- a target without a type takes byte patches only.

A domain with its own `m_Apply` gives its payload its own meaning and checks it itself.

The history never stores a pointer to the data.
Each call that walks the tree gets the data as **bindings**:

```cpp
const undo::DomainBinding bindings[] = { { &graph::GRAPH_CHANGES, &m_Graph }, { &DOCUMENT_CHANGES, this } };
undo::Undo(history, bindings);

// A domain without m_Apply: the binding also says how large the object is, and its type for strings and vectors.
const undo::DomainBinding objectBindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, settings, settingsType) };
```

A graph is a value that can move, so a stored pointer to it would dangle; a binding is made fresh for each call.
Before a step writes any byte, the walk checks the whole step:
every domain the step touches is bound (`UNBOUND_DOMAIN` otherwise), and every generic patch suits its target (`APPLY_FAILED` otherwise).
A step refused by this check changes nothing.
A jump stops at that step, and the steps it has already walked stay walked.
Two kinds of change are not checked ahead: those of a domain with its own `m_Apply`, and, in a step that holds such a change, those of a domain with `m_Resolve`, because `m_Apply` may create what `m_Resolve` looks up.
A change refused while it is applied (a domain bug or a damaged history) is asserted, and the walk stops there without rolling back the changes already written.

## Recording

```cpp
undo::BeginStep(history, "Move", coalesceKey);   // nests: the outermost Begin / End pair is the step
undo::RecordChange(history, desc, oldBytes, newBytes);
undo::EndStep(history);                          // an empty step is dropped
undo::CancelStep(history, bindings);             // instead of EndStep, after a failed multi-part edit: revert and drop
undo::DropUnchangedStep(history, bindings);      // a drag is over: drop its step if it ended where it began
```

`CancelStep` reverts the open step's changes, drops the step and closes every nesting level.
A reopened (coalescing) step is not dropped: it stays as it was before the cancelled edit.
It can refuse, so check the `UndoError` it returns.
What it is about to write is checked first, as for a walk: on `UNBOUND_DOMAIN` or `APPLY_FAILED` from that check nothing is written and the step stays open.
A change the check cannot see into may still be refused while it is written (a bug, asserted), and the data may then be left part way:
the step stays open when a revert is refused, and is closed, holding its changes from before this edit, when a kept change of a reopened step is refused as it is applied again.

Helpers do the comparing for you:

- [UndoReflect.h](../../Source/Undo/UndoReflect.h):
  `RecordReflectedDiff(before, after)` walks the generated reflection and records one change per changed field.
  It handles builtins, enums, nested structs, fixed arrays, `std::string`, and `std::vector` of plain elements.
  A new field in a reflected struct is undoable with no new code.
  `RecordFieldChange` records one field the caller already knows (an inspector edit).
- [UndoRows.h](../../Source/Undo/UndoRows.h): `RecordRowsDiff` and `ApplyRowsChange` for a `std::vector<T>` of plain rows that are not reflected.
  A changed row records only its changed byte range; a changed row count records the whole table.
  Rows recorded as bytes may only hold pointers to static data.

**Coalescing.** `BeginStep` with a nonzero key equal to the current step's key merges into that step.
That only happens while the step is the newest, has no branches and is not the saved state.
One slider drag is then one step.
Navigation and `EndCoalescing` (mouse release) end the merge.

**A drag that ends where it began** leaves no step when `DropUnchangedStep` runs before `EndCoalescing`.
It looks only at a step that could still merge, and compares the recorded bytes: every byte the step wrote must end on the value it had before the step.
Nothing is written, because the data holds that value already.
The step's changes are released (`m_Release`, so every domain of the step must be bound), and Redo follows the branch it followed before the step was made.
For a domain with its own `m_Apply` this relies on old and new bytes that say what undo and redo leave behind; a change of such a domain without any byte keeps its step.

## The debugger view

- [undo.natvis](../../Source/Undo/undo.natvis) is linked into every PDB that uses `engine::undo` (Visual Studio, VS Code with `cppvsdbg`).
  `UndoHistory` expands to `current`, `[steps]` and `[changes]`, for example `[3] m_Base.g: 0 -> 0.75`.
- [Gdb/undo_printers.py](../../Source/Undo/Gdb/undo_printers.py) shows the same rows in GDB.
  Load it with `source Source/Undo/Gdb/undo_printers.py`, or in a VS Code `cppdbg` launch configuration:
  `"setupCommands": [{ "text": "source ${workspaceFolder}/Source/Undo/Gdb/undo_printers.py" }]`.
- [Lldb/undo_formatters.py](../../Source/Undo/Lldb/undo_formatters.py) shows the same rows in LLDB (macOS, Android Studio, CodeLLDB, lldb-dap).
  Load it with `command script import Source/Undo/Lldb/undo_formatters.py`, or for CodeLLDB in a launch configuration:
  `"initCommands": ["command script import ${workspaceFolder}/Source/Undo/Lldb/undo_formatters.py"]`.
  It reads libc++, libstdc++ and MSVC STL vectors through their members; `python -I Source/Undo/Lldb/undo_formatters.py --selftest` checks the row texts without a debugger.
- Without either, the rows still read:
  labels and paths are char arrays, names are one pointer away.

## The history panel ([HistoryRows.h](../../Source/Undo/HistoryRows.h))

![The History panel: state 9 on a second column beside the undone state 8](../Screenshots/history_tour.png)


`BuildHistoryRows` turns the tree into rows for a panel, the layout of the `undotree` Vim plugin.
The newest step is at the top, with one column per branch and the parent's column for the connecting line.
`RefreshHistoryRows` keeps them between frames and builds them again only when the tree, the current state or the saved state changes.
The panel only draws the rows in view.

## Who uses it

- **[Source/Graph](Graph.md)**: `graph::GRAPH_CHANGES`. What it records: node, socket and link rows (structural edits, handles kept).
- **[Source/Scene](Scene.md)**: `scene::SCENE_CHANGES`. What it records: node name, parent, local transform and visibility.
- **the editor's graph document**: `editor::GRAPH_DOCUMENT_CHANGES`. What it records: node layout, socket values, frames, node settings.
- **the editor's plain-array document**: `editor::MOCK_DOCUMENT_CHANGES`. What it records: its row tables (`RecordRowsDiff`).
- **a settings struct**: `undo::OBJECT_FIELDS`. What it records: reflected fields.

## Limits

- Branches are dropped only by pruning.
  `m_StepLimit` (`SetStepLimit`, `CreateHistory(limit)`; 0 = unlimited, `DEFAULT_STEP_LIMIT` = 1000 like Vim's `undolevels`) caps the steps besides the root.
  `m_ByteLimit` (`SetByteLimit`; `DEFAULT_BYTE_LIMIT` = 256 MiB) caps `HistoryBytes`: the step rows, the change rows and the payload arena.
  `PruneHistory(history, bindings)` runs after `EndStep`: while the history is above either limit, it drops the oldest state (the root with every branch made from it, releasing each change through `m_Release`), makes the next state on the way to the current one the root, and rebuilds the rows and the byte arena, so memory comes back and step numbers change.
  A history above the byte limit is pruned to three quarters of it (`BYTE_PRUNE_SLACK_DIVISOR`), so one rebuild pays for many edits; what must survive is judged against the limit itself.
  The state before the current one stays while the current state and its redo side fit under the limits below it, so the newest edit can still be undone: the oldest branches beside the current one are dropped instead.
  When the current state is the newest step, it keeps its undo even if it alone is above the byte limit.
  It never drops below the current state, so a tree whose current state is near the root can stay above a limit.
  Above the byte limit, the holes a coalesced drag leaves in the arena are packed away, with or without dropped steps.
  Code that remembers a state across edits keeps its `UndoStep::m_Id`, which pruning keeps, and asks `FindStepByID` for the row.
  The scene, the plain-array document and the graph use the default limits.
  A `graph::Graph` on its own prunes once its steps are past the step limit by a slack or its bytes past the byte limit; the editor's graph document calls `PruneHistory` after each of its edit steps.
  While pruning, `m_IsPruning` is set: a `m_Release` must keep what a surviving change can still bring back, and asks `IsChangeApplied` which side of the current state a change is on.
  Payload offsets are 32-bit, so the arena must stay below 4 GB (pruning to the byte limit keeps it there).
- The saved form ([UndoFile.h](../../Source/Undo/UndoFile.h), Vim's undofile) fits only the document state it was saved with.
  A live history holds pointers to static domain and type tables; the file stores domain names, type ids and field indexes with a name hash, and the reader looks them up again (`UndoFileContext`).
  A change names a row, slot or handle of the data, so the file also carries a hash of the saved document (`m_DocumentHash`) and is refused with `DOCUMENT_CHANGED` when the document is not the same.
  The file ends with a checksum of its bytes, so accidental damage is `MALFORMED` before anything is parsed, and a file of another format version is `UNSUPPORTED_VERSION`.
  The reader also checks every index and range of the tables and, for a domain without `m_Apply`, that both payloads of a change suit its field in their encoding (`MALFORMED` otherwise).
  Offsets are checked when a change is applied, because the file does not say what the target is.
  The values themselves are not checked: bytes patched into a `bool`, an enum or a domain's own rows are written as the file holds them.
  File > Save and File > Open of the editor use them (`editor::SaveUndoFile`, `LoadUndoFile`: `wall.prismdoc.undo` beside the document, [DocumentFile.cpp](../../Source/Editor/DocumentFile.cpp)). `UndoFileContext::m_DocumentHash` is `HashDocumentState` of the document as saved, so a file edited outside the editor refuses the history (`DOCUMENT_CHANGED`) and Open keeps the empty one.
  The material graph's changes name graph slots and generations, which a graph rebuilt from the file reproduces only when no node, socket or link was ever freed; Save therefore writes the undo file only for such a graph and removes an older one otherwise.

## Tests

[Tests/UndoTests.cpp](../../Source/Undo/Tests/UndoTests.cpp) covers:

- branches kept;
- Redo following the branch undone last;
- jumps across branches;
- Earlier and Later, and jumps by time;
- coalescing, including text of another length;
- cancel, unbound domains, and the saved state;
- dropped drags:
  which steps are dropped, the redo branch (also after pruning), the bytes of row and table changes;
- release on clear;
- pruning:
  the oldest states and their branches go, the redo side stays, releases are counted;
- the byte limit:
  the oldest steps and branches go, a newest step larger than the limit stays, few rebuilds under small edits, the byte count after undo, redo, branches, cancelled and coalesced steps, and a packed arena;
- the saved form:
  round trip with branches, a changed document, an old build, every truncation, a reflected type and field, a payload that does not suit its field;
- refused patches:
  past or across the end of the object, a field that is not at the offset, a whole table of part rows;
- a reflected round trip of every field kind;
- rows diffs, the panel rows, and memory per edit.
