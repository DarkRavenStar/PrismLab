# The undo tree

Every edit of the graph goes into one history; the Outliner's scene has a history of its own, of the same kind.
Undoing and then editing keeps the old edits as a branch, so they stay reachable until the history's limits prune the oldest steps.

## The problem

A linear undo stack throws work away:
undo three times, change one value, and the three undone edits are gone.

An editor also holds several kinds of data (graph rows, layout rows, settings structs, scene nodes).
When each kind has its own stack, "undo" has to guess which stack to pop, and one undo step cannot cover an edit that touches two kinds.

A third problem is identity.
If undo of "delete node" creates a *new* node, every later step that mentions the old node's handle points at nothing.

## The idea

1. **A tree of steps.**
   Each edit is a *step*; a step has one parent.
   Undo moves to the parent.
   An edit made after an undo adds a second child, so the old branch stays.
2. **Plain tables.**
   Steps, changes and one byte arena for the old and new values are three vectors in one struct.
   There are no command objects and no virtual calls.
3. **Domains.**
   What a change *means* is told by its `ChangeDomain`, a static table of function pointers, one per kind of data.
   The caller binds each domain to its data for every call, so the history never stores a pointer that could dangle when a graph moves.
4. **Same handle back.**
   Deleting a row only *retires* it (see [the tables guide](01-DODTablesAndHandles.md)), so undo revives the same handle.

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

From the header comment of [UndoHistory.h](../../Source/Undo/UndoHistory.h#L18):

```cpp
undo::UndoHistory history = undo::CreateHistory();
undo::BeginStep(history, "Move", undo::NO_COALESCE_KEY);
undo::RecordFieldChange(history, &undo::OBJECT_FIELDS, {}, ...);    // or RecordChange / RecordRowsDiff / a domain's own
undo::EndStep(history);

// which data each domain edits, for this call (the object, its size and, for strings and vectors, its reflected type)
const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, object, objectType) };
undo::Undo(history, bindings);
undo::Redo(history, bindings);
undo::JumpToStep(history, bindings, 3);
```

`NO_COALESCE_KEY` means every step is separate.
A non-zero key merges consecutive edits with the same key into one step, which is how a slider drag becomes one undo step instead of sixty.

## The real code

### The tables

- [`UndoStep`](../../Source/Undo/UndoHistory.h#L160):
  label, parent, first child, next sibling, redo child, depth, the range of its changes, its time and an id that pruning keeps.
  A step's index is the order it was made in, so the History panel is a plain loop.
- [`UndoChange`](../../Source/Undo/UndoHistory.h#L180):
  the domain, an operation number, the target index and generation, the reflected type and field when known, a text path for people, and where the old and new bytes sit in the arena.
- [`UndoHistory`](../../Source/Undo/UndoHistory.h#L210): the three vectors plus `m_Current`, `m_Saved` and the open step.
  Nothing is removed until `ClearHistory`, or `PruneHistory` once the history is past `m_StepLimit` or `m_ByteLimit`: it drops the oldest states and the branches made from them, and the next-oldest state becomes the root.
  The newest edit keeps its undo while the current state and its redo side fit under the limits below the state before it, and always while it is the newest step: then the oldest branches beside the current one go instead.
- [`ChangeDomain`](../../Source/Undo/UndoHistory.h#L123): a name, op names, and the functions `m_Apply`, `m_Resolve`, `m_Release` and `m_Validate`.
  A null `m_Apply` means "patch these bytes into the resolved target", which is enough for plain structs and reflected objects.
- [`DomainBinding`](../../Source/Undo/UndoHistory.h#L137):
  a domain and the pointer to its data for one call; for a domain without `m_Apply`, the object's size and type too.

The tree can be saved beside its document and loaded again ([UndoFile.h](../../Source/Undo/UndoFile.h)): pointers become names and ids, and a hash of the document keeps a stale history from patching the wrong data.

Rows read in the debugger without help, since labels and paths are character arrays and the domain and value type are one pointer away.
[Undo.natvis](../../Source/Undo/Undo.natvis) and [UndoPrinters.py](../../Source/Undo/GDB/UndoPrinters.py) show the tree as rows for Visual Studio and GDB.

### Recording and moving

- [`BeginStep`](../../Source/Undo/UndoHistory.cpp#L1401) and [`EndStep`](../../Source/Undo/UndoHistory.cpp#L1446) bracket an edit; nested pairs make one step.
  An empty step is dropped.
- [`RecordChange`](../../Source/Undo/UndoHistory.cpp#L1616) appends a row and copies the old and new bytes into the arena.
- [`Undo`](../../Source/Undo/UndoHistory.cpp#L1705) reverts the current step and moves to the parent, remembering the child it left so `Redo` follows it.
- [`JumpToStep`](../../Source/Undo/UndoHistory.cpp#L1762) is the tree part:
  find the common ancestor with [`CommonAncestor`](../../Source/Undo/UndoHistory.cpp#L1943), undo up to it, then redo down the path.
- [`ApplyFieldChange`](../../Source/Undo/UndoHistory.cpp#L2037) is the generic patch:
  it writes only what fits the target object and its reflected type.
- Before a step writes any byte, every domain it touches must have a binding; an unbound domain returns `UNBOUND_DOMAIN` and that step changes nothing (a jump stops there) ([`UnboundDomainChangesNothing`](../../Source/Undo/Tests/UndoTests.cpp#L1027)).
  A generic patch that does not suit its target refuses the whole step the same way, with `APPLY_FAILED`.

### How the graph uses it

[`graph::Graph`](../../Source/Graph/Graph.h#L117) owns an `undo::UndoHistory` and one domain, [`GRAPH_CHANGES`](../../Source/Graph/Graph.cpp#L1668).
Its operations are [`GraphOp`](../../Source/Graph/Graph.h#L99): `ADD_NODE`, `REMOVE_NODE`, `ADD_SOCKET`, `ADD_LINK`, `REMOVE_LINK`, `SET_NODE_DATA`, each with the record structs of [GraphTypes.h](../../Source/Graph/GraphTypes.h) as its bytes.
[`ApplyGraphChange`](../../Source/Graph/Graph.cpp#L750) is the domain's `m_Apply`.
Reverting `REMOVE_NODE` calls [`ReviveHandle`](../../Source/Graph/Graph.cpp#L485), so the node comes back with the same index and generation, and the later steps that name it still work.
`m_Release` frees the retired rows when the history is cleared.
Several edits can be one step: `BeginCommandGroup`, `EndCommandGroup`, or `CancelCommandGroup` to abandon a half-failed multi-part edit without leaving a step.
Cancelling can be refused, for example when the group also holds changes of a domain that is not bound there: the group is then closed with its changes kept as a normal step, and the call returns an error.

### Guided tours

A tour is a list of steps played on a fresh document, and it uses the tree directly: going back one tour step is `JumpToStep` to the state before it.
[`StartTour`](../../Source/Editor/Tour.cpp#L807) refuses with `NEEDS_SAVE_DECISION` when the document has unsaved changes, because a tour replaces the document.
The state is `IsModified` against `m_Saved`.

## Try it

- Read [UndoTests.cpp](../../Source/Undo/Tests/UndoTests.cpp#L283): `UndoAfterEditKeepsTheOldBranch` is the picture above as `CHECK` lines.
- Open a `UndoHistory` in the debugger with the natvis; click through `m_Steps` and `m_Changes`.
- Delete a node in a test graph, undo, and compare the handle before and after: it is equal, not just equivalent.

## Without the VS Code extension

The extension only makes the links in this guide and the `// Guide:` comments in the code clickable.
Everything works without it.

- On GitHub, a link ending in `#L1003` opens the file at that line.
- In VS Code, open the file with `Ctrl+P` and the path from the link, then jump with `Ctrl+G` and the line number.
- From a terminal, run `code -g Source/Undo/UndoHistory.cpp:1003` from the repository root.
- A header line `// Guide: Docs/Learn/05-UndoTree.md` is a plain path: copy it into `Ctrl+P`.
- Without Visual Studio or GDB, read the tables as plain rows: print `history.m_Steps` and `history.m_Changes` with any debugger.
- `python -I Tools/CheckRepository.py --rule links` checks the targets and line numbers of the links in the guides, and that a link on a code name still finds it.

## Where next

[Importing assets](06-AssetImport.md) is the last guide: how a glTF model or a MaterialX file becomes tables.
