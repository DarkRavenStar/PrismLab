# Source/Undo: the undo tree

This page explains `Source/Undo`, one undo and redo history for every kind of editor data, stored as plain tables.
Read it before you record an edit, add a data domain, or change the history panel.
Undoing and then editing keeps the old branch, so retained states can be visited again, the way Vim's undo tree works (`u`, `CTRL-R`, `g-`, `g+`, `:undo N`, `:earlier 10s`).

## The problem

A linear undo stack throws work away:
undo three times, change one value, and the three undone edits are gone for good.
An editor also has several kinds of data (graph rows, layout rows, settings structs, scene nodes), and each kind would otherwise need its own stack.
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

A **step** row holds its label (`char m_Label[48]`), its parent, its newest child, its next sibling, the child Redo follows, its depth, its time, the range of its changes, its coalescing key and its id (`m_Id`, which pruning keeps).

A **change** row holds:

- the domain that applies it (`m_Domain`, a pointer to a static `undo::ChangeDomain`, so the debugger shows `m_Domain->m_Name`);
- the operation (`m_Op`) and how the bytes are written back (`m_Encoding`: plain `BYTES`, a `STRING` or a `VECTOR`);
- the target (`m_TargetIndex`, `m_TargetGeneration`): a handle, a slot or a row;
- the value type (`m_ValueType`, a pointer to the reflected `TypeInfo`) and the reflected field (`m_Field`) when they are known;
- a readable path (`char m_Path[40]`, for example `m_Base.g`);
- where its old and new bytes are in `m_Bytes`.

Nothing in a row needs a decoder to be read.

## How the tree is stored and walked

The tree is not a pointer graph.
Every step is one row in `m_Steps`, and the links are row numbers (`u32`, `NO_STEP` for none).
This is the table of the picture above, with state 4 current:

| Step | Parent | Newest child | Next older sibling | Redo child | Depth |
|---|---|---|---|---|---|
| 0 | none | 1 | none | 1 | 0 |
| 1 | 0 | 2 | none | 2 | 1 |
| 2 | 1 | 4 | none | 4 | 2 |
| 3 | 2 | none | none | none | 3 |
| 4 | 2 | none | 3 | none | 3 |

```mermaid
flowchart LR
    s0["0 Original"] --> s1["1 Add node"] --> s2["2 Move"]
    s2 --> s3["3 Edit Roughness (undone)"]
    s2 --> s4["4 Connect (current)"]
    s2 -. "m_FirstChild" .-> s4
    s4 -. "m_NextSibling" .-> s3
```

What each call does, from [UndoHistory.cpp](../../Source/Undo/UndoHistory.cpp):

- **`BeginStep`** appends a row:
  parent is the current state, depth is the parent's plus one, the time is taken, and the row is put in front of the parent's child list (so the list is newest first).
  The parent's redo child is set to the new step; the previous value is remembered so that a step that ends up empty can put it back ([L1292](../../Source/Undo/UndoHistory.cpp#L1292)).
- **`RecordChange`** appends one change row and copies the old and the new bytes into the byte arena.
  The history does not apply anything when it records: the caller has already changed its data and says what the old and new bytes were.
- **`EndStep`** closes the outermost pair; a step with no change is dropped again ([L1300](../../Source/Undo/UndoHistory.cpp#L1300)).
- **`Undo`** first checks the step (see "Domains": every domain bound, every generic patch fits), then reverts its changes newest first by writing each change's old bytes through its domain.
  It sets the parent's redo child to the step it left and makes the parent current ([L1575](../../Source/Undo/UndoHistory.cpp#L1576)).
- **`Redo`** applies the changes of the redo child oldest first ([L1605](../../Source/Undo/UndoHistory.cpp#L1606)).
- **`JumpToStep`** finds the common ancestor of the current and the target step by walking up the deeper one with the depths, undoes up to it, then redoes down the path to the target and sets the redo child at every hop ([L1632](../../Source/Undo/UndoHistory.cpp#L1633), [L1803](../../Source/Undo/UndoHistory.cpp#L1804)).
- **`Earlier` and `Later`** count in creation order, as Vim's `g-` and `g+` do, not along the tree:
  from state 4, `Earlier(1)` is state 3 even though 3 is on another branch.
- **`JumpToTime`** relies on the times only growing with the step number, so it binary-searches the rows for the last step made at or before the time ([L1710](../../Source/Undo/UndoHistory.cpp#L1711)).

Costs:

- One `Undo` or `Redo` costs the changes of one step: one domain call and the bytes of that change each.
- `JumpToStep` costs the depth distance to the common ancestor (the walk up needs no search), times the changes of the steps on the way.
- `JumpToTime` adds `O(log n)` to find the step.
- Memory is what is recorded:
  one step row per edit, one change row per changed field, and the old and new bytes of each.
  For one 4-byte value edit the tests count exactly `sizeof(UndoStep) + sizeof(UndoChange) + 2 * 4` bytes ([UndoTests.cpp](../../Source/Undo/Tests/UndoTests.cpp#L115)); `HistoryBytes` reports the total of the rows and the arena.
  An edit takes the memory of the field, not of the document.
  Every history has a limit of 256 MiB by default; the editor's histories also have a limit of 1000 steps (the library's own step limit is none); `PruneHistory` applies both (see "Limits").
- Undo, redo and recording are not timed; the test file has a memory-per-edit test but no benchmark target.

Why this design:

- A linear stack drops the redo side on the first new edit, which is the problem above.
- A command object per edit with a virtual `Undo()` needs one heap object and one class per kind of edit, and cannot be shown in a debugger as rows, saved as tables or pruned by rebuilding arrays.
  Here an edit is two byte ranges and a domain pointer, so a new field of a reflected struct is undoable with no new code.
- Storing a whole snapshot per edit costs the size of the document for every slider tick; storing the changed field costs a few bytes.
- Branches cost two `u32` per step (`m_NextSibling` and `m_RedoChild`), and `Redo` needs no search because `m_RedoChild` remembers the branch last left.

## Domains: who writes the bytes back

A domain is one kind of data.
It is a static constant with a name, operation names and up to four function pointers (`m_Apply`, `m_Resolve`, `m_Release`, `m_Validate`), a table of operations per kind of data:

```cpp
const undo::ChangeDomain GRAPH_CHANGES = {
    .m_Name = "graph",
    .m_OpNames = GRAPH_OP_NAMES, .m_OpCount = 6,
    .m_Apply = &ApplyGraphChange,     // write the old (REVERT) or new (APPLY) side
    .m_Release = &ReleaseGraphChange, // the history forgets the change: free what only it kept alive
    .m_Validate = &IsPayloadValid,    // check the bytes of a loaded change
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
A change refused while it is applied (a domain bug or a damaged history) stops the walk, and the changes of that step already written are put back (`ROLLBACK_FAILED` when a domain refuses that too).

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
  `RecordReflectedDiff(history, domain, target, type, &before, &after)` walks the generated reflection and records one change per changed field.
  It handles builtins, enums, nested structs, fixed arrays, `std::string`, and `std::vector` of plain elements.
  A `std::vector` whose elements hold strings or vectors cannot be copied as bytes: it is skipped and counted in `RecordedDiff::m_SkippedCount` ([UndoReflect.h](../../Source/Undo/UndoReflect.h#L36-L41)).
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
- [GDB/UndoPrinters.py](../../Source/Undo/GDB/UndoPrinters.py) is the GDB version of the same rows.
  Load it with `source Source/Undo/GDB/UndoPrinters.py`, or in a VS Code `cppdbg` launch configuration:
  `"setupCommands": [{ "text": "source ${workspaceFolder}/Source/Undo/GDB/UndoPrinters.py" }]`.
- [LLDB/UndoFormatters.py](../../Source/Undo/LLDB/UndoFormatters.py) is written for LLDB (for example on macOS, in Android Studio, CodeLLDB or lldb-dap).
  Its row texts are checked by `--selftest`.
  Load it with `command script import Source/Undo/LLDB/UndoFormatters.py`, or for CodeLLDB in a launch configuration:
  `"initCommands": ["command script import ${workspaceFolder}/Source/Undo/LLDB/UndoFormatters.py"]`.
  It reads libc++, libstdc++ and MSVC STL vectors through their members; `python -I Source/Undo/LLDB/UndoFormatters.py --selftest` checks the row texts without a debugger.
- Without either, the rows still read:
  labels and paths are char arrays, names are one pointer away.

## The history panel ([HistoryRows.h](../../Source/Undo/HistoryRows.h))

![The History panel: state 9 on a second column beside the undone state 8](../Screenshots/history_tour.png)


`BuildHistoryRows` turns the tree into rows for a panel, the layout of the `undotree` Vim plugin.
The newest step is at the top, with one column per branch and the parent's column for the connecting line.
`RefreshHistoryRows` keeps them between frames and builds them again only when the tree, the current state or the saved state changes.
The panel only draws the rows in view.

## Who uses it

- **[Source/Graph](Graph.md)**:
  `graph::GRAPH_CHANGES`.
  What it records: node, socket and link rows (structural edits, handles kept).
- **[Source/Scene](Scene.md)**:
  `scene::SCENE_CHANGES`.
  What it records: node name, parent, local transform and visibility.
- **the editor's graph document**:
  `editor::GRAPH_DOCUMENT_CHANGES`.
  What it records: node layout, socket values, frames, node settings.
- **the editor's plain-array document**:
  `editor::MOCK_DOCUMENT_CHANGES`.
  What it records: its row tables (`RecordRowsDiff`).
- **a settings struct**:
  `undo::OBJECT_FIELDS`.
  What it records: reflected fields.
  Only tests call it; the editor's node settings record byte patches through the document domain instead ([DocumentTables.cpp](../../Source/Editor/DocumentTables.cpp#L1321)).

## Limits

- Single branches are dropped only by pruning; `ClearHistory` forgets every step and makes a new root.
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
  File > Save and File > Open of the editor use them (`editor::SaveUndoFile`, `LoadUndoFile`: `wall.prismdoc.undo` beside the document, [DocumentFile.cpp](../../Source/Editor/DocumentFile.cpp)). `UndoFileContext::m_DocumentHash` is `HashDocumentState` of the document as saved, so a file edited outside the editor refuses the history (`DOCUMENT_CHANGED`) and Open keeps the empty one. A document picked on Android (a `content://` URI) gets no undo file: the permission covers the picked file alone.
  The material graph's changes name graph slots and generations, which a graph rebuilt from the file reproduces only when no node, socket or link was ever freed; Save therefore writes the undo file only for such a graph and removes an older one otherwise.
  Builds from before release 1.0 numbered the sockets of a graph that outgrew its first table (256 sockets) in another order, so such a graph writes format version 4 (`UNDO_FILE_VERSION_GROWN_TABLE`): neither side reads the history the other one wrote for it. Every other graph keeps version 3, which both read.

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
