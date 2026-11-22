# The undo tree

Every edit in the editor goes into one history.
Undoing and then editing keeps the old edits as a branch, so no state you ever reached is lost.

## The problem

A linear undo stack throws work away: undo three times, change one value, and the three undone edits are gone.

An editor also holds several kinds of data (graph rows, layout rows, settings structs, scene nodes).
When each kind has its own stack, "undo" has to guess which stack to pop, and one undo step cannot cover an edit that touches two kinds.

A third problem is identity.
If undo of "delete node" creates a *new* node, every later step that mentions the old node's handle points at nothing.

## The idea

1. **A tree of steps.** Each edit is a *step*; a step has one parent.
   Undo moves to the parent.
   An edit made after an undo adds a second child, so the old branch stays.
2. **Plain tables.** Steps, changes and one byte arena for the old and new values are three vectors in one struct.
   There are no command objects and no virtual calls.
3. **Domains.** What a change *means* is told by its `ChangeDomain`, a static table of function pointers, one per kind of data.
   The caller binds each domain to its data for every call, so the history never stores a pointer that could dangle when a graph moves.
4. **Same handle back.** Deleting a row only *retires* it (see [guide 1](01-dod-tables-and-handles.md)), so undo revives the same handle.

```mermaid
flowchart TB
    r["0 root"] --> s1["1 Add node"]
    s1 --> s2["2 Move"]
    s2 --> s3["3 Edit Roughness<br/>undone, kept as a branch"]
    s2 --> s4["4 Connect<br/>current"]
    subgraph changes["each step owns rows in m_Changes"]
        c1["UndoChange<br/>domain GRAPH_CHANGES, op ADD_LINK,<br/>target handle, old bytes, new bytes"]
    end
    s4 -.-> c1
```

Undo from 4 goes to 2; Redo from 2 goes back to 4 (the branch you came from); `JumpToStep(3)` undoes 4, then redoes 3.
`Earlier(1)` from 4 is step 3, the one made just before it in time, even though it is on another branch (Vim's `g-`).

## A small example

From the header comment of [UndoHistory.h](../../engine/undo/UndoHistory.h#L18):

```cpp
undo::UndoHistory history = undo::CreateHistory();
undo::BeginStep(history, "Move", undo::NO_COALESCE_KEY);
undo::RecordFieldChange(history, &undo::OBJECT_FIELDS, 0, ...);    // or RecordChange / RecordRowsDiff / a domain's own
undo::EndStep(history);

const undo::DomainBinding bindings[] = { { &undo::OBJECT_FIELDS, &object } };   // which data each domain edits, for this call
undo::Undo(history, bindings);
undo::Redo(history, bindings);
undo::JumpToStep(history, bindings, 3);
```

`NO_COALESCE_KEY` means every step is separate.
A non-zero key merges consecutive edits with the same key into one step, which is how a slider drag becomes one undo step instead of sixty.

## The real code

### The tables

- [`UndoStep`](../../engine/undo/UndoHistory.h#L110): label, parent, first child, next sibling, redo child, depth, the range of its changes and its time.
  A step's index is the order it was made in, so the History panel is a plain loop.
- [`UndoChange`](../../engine/undo/UndoHistory.h#L125): the domain, an operation number, the target index and generation, the reflected type and field when known, a text path for people, and where the old and new bytes sit in the arena.
- [`UndoHistory`](../../engine/undo/UndoHistory.h#L142): the three vectors plus `m_Current`, `m_Saved` and the open step.
  Nothing is removed until `ClearHistory`, or `PruneHistory` when `m_StepLimit` is set: it drops the oldest states and the branches made from them, and the next-oldest state becomes the root.
- [`ChangeDomain`](../../engine/undo/UndoHistory.h#L91): a name, op names, and the functions `m_Apply`, `m_Resolve`, `m_Release`.
  A null `m_Apply` means "patch these bytes into the resolved target", which is enough for plain structs.
- [`DomainBinding`](../../engine/undo/UndoHistory.h#L100): a domain and the pointer to its data for one call.

The tree can be saved beside its document and loaded again ([UndoFile.h](../../engine/undo/UndoFile.h)): pointers become names and ids, and a hash of the document keeps a stale history from patching the wrong data.

Rows read in the debugger without help, since labels and paths are character arrays and the domain and value type are one pointer away.
[undo.natvis](../../engine/undo/undo.natvis) and [undo_printers.py](../../engine/undo/gdb/undo_printers.py) show the tree as rows for Visual Studio and GDB.

### Recording and moving

- [`BeginStep`](../../engine/undo/UndoHistory.cpp#L215) and [`EndStep`](../../engine/undo/UndoHistory.cpp#L252) bracket an edit; nested pairs make one step.
  An empty step is dropped.
- [`RecordChange`](../../engine/undo/UndoHistory.cpp#L321) appends a row and copies the old and new bytes into the arena.
- [`Undo`](../../engine/undo/UndoHistory.cpp#L380) reverts the current step and moves to the parent, remembering the child it left so `Redo` follows it.
- [`JumpToStep`](../../engine/undo/UndoHistory.cpp#L424) is the tree part: find the common ancestor with [`CommonAncestor`](../../engine/undo/UndoHistory.cpp#L548), undo up to it, then redo down the path.
- [`ApplyFieldChange`](../../engine/undo/UndoHistory.cpp#L616) is the generic byte patch.
- Before any byte is written, every domain on the path must have a binding; an unbound domain returns `UNBOUND_DOMAIN` and changes nothing ([`UnboundDomainChangesNothing`](../../engine/undo/tests/UndoTests.cpp#L273)).

### How the graph uses it

[`graph::Graph`](../../engine/graph/Graph.h#L111) owns an `undo::UndoHistory` and one domain, [`GRAPH_CHANGES`](../../engine/graph/Graph.cpp#L934).
Its operations are [`GraphOp`](../../engine/graph/Graph.h#L95): `ADD_NODE`, `REMOVE_NODE`, `ADD_SOCKET`, `ADD_LINK`, `REMOVE_LINK`, `SET_NODE_DATA`, each with the record structs of [GraphTypes.h](../../engine/graph/GraphTypes.h) as its bytes.
[`ApplyGraphChange`](../../engine/graph/Graph.cpp#L355) is the domain's `m_Apply`.
Reverting `REMOVE_NODE` calls [`ReviveHandle`](../../engine/graph/Graph.cpp#L310), so the node comes back with the same index and generation, and the later steps that name it still work.
`m_Release` frees the retired rows when the history is cleared.
Several edits can be one step: `BeginCommandGroup`, `EndCommandGroup`, or `CancelCommandGroup` to abandon a half-failed multi-part edit without leaving a step.

### Guided tours

A tour is a list of steps played on a fresh document, and it uses the tree directly: going back one tour step is `JumpToStep` to the state before it.
[`StartTour`](../../source/editor/Tour.cpp#L281) refuses with `NEEDS_SAVE_DECISION` when the document has unsaved changes, because a tour replaces the document.
The state is `IsModified` against `m_Saved`.

## Try it

- Read [UndoTests.cpp](../../engine/undo/tests/UndoTests.cpp#L95): `UndoAfterEditKeepsTheOldBranch` is the picture above as `TEST_CHECK` lines.
- Open a `UndoHistory` in the debugger with the natvis; click through `m_Steps` and `m_Changes`.
- Delete a node in a test graph, undo, and compare the handle before and after: it is equal, not just equivalent.

## Without the VS Code extension

The extension only makes the links in this guide and the `// Guide:` comments in the code clickable.
Everything works without it.

- On GitHub, a link ending in `#L424` opens the file at that line.
- In VS Code, open the file with `Ctrl+P` and the path from the link, then jump with `Ctrl+G` and the line number.
- From a terminal, run `code -g engine/undo/UndoHistory.cpp:424` from the repository root.
- A header line `// Guide: docs/learn/06-undo-tree.md` is a plain path: copy it into `Ctrl+P`.
- Without Visual Studio or GDB, read the tables as plain rows: print `history.m_Steps` and `history.m_Changes` with any debugger.
- `python -I tools/check_doc_links.py` checks that every link in the guides still points at the code it names.

## Where next

[Importing assets](07-asset-import.md) is the last guide: how a glTF model or a MaterialX file becomes tables.
