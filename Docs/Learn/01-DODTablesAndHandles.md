# Data-oriented tables and handles

This is the first guide because every other part of the engine is built from the two ideas here.
A table is a struct of arrays, and a handle is an index that knows if it went stale.

## The problem

A scene has thousands of objects, and each frame the code asks the same question of all of them ("which are inside the camera?").
The usual answer is a `std::vector<Object>` where `Object` holds everything: bounds, transform, mesh, material, name.
Checking the bounds then drags the whole object through the cache, and most of those bytes are not needed.

The second problem is naming a row.
A pointer into a vector dies when the vector grows.
A plain index survives growth, but after the row is freed and reused, an old index silently points at a different object.

## The idea

1. **Struct of arrays (SOA).**
   One array per field, all indexed by the same row.
   A loop that needs only the bounds reads only the bounds arrays.
2. **Generational handle.**
   The name of a row is `{ index, generation }`.
   Freeing the row bumps the generation, so every old copy of the handle fails the check instead of reading someone else's data.
3. **Free functions on plain data.**
   There is no class with hidden state.
   The table is a struct you can open in the debugger and read as rows.

```mermaid
flowchart LR
    subgraph pool["HandlePool of Thing"]
        direction TB
        items["m_Items<br/>the rows"]
        gens["m_Slots.m_Rows[i].m_Generation<br/>1, 1, 3, 1"]
        inuse["m_Slots.m_Rows[i].m_NextFreeOrState<br/>next free slot or IN USE"]
        free["m_Slots.m_FreeHead<br/>head of the free list"]
    end
    h1["handle A<br/>index 2, generation 3"] -->|"IsHandleValid:<br/>index in range, in use,<br/>generation equal"| items
    h2["old handle B<br/>index 2, generation 2"] -.->|"generation differs:<br/>stale, nullptr"| gens
    free -->|"AllocateHandle takes the head"| items
```

## A small example

This is the test that pins the behaviour ([HandlePoolTests.cpp](../../Source/Core/Tests/HandlePoolTests.cpp#L18)), shortened:

```cpp
HandlePool<Thing> pool = CreateHandlePool<Thing>(2, HeapAllocator());
Handle<Thing> first = AllocateHandle(pool, Thing{ .m_Id = 11 });   // { index 0, generation 1 }
FreeHandle(pool, first);                                           // generation of slot 0 becomes 2
FindHandlePoolItem(pool, first);                                   // nullptr: the handle is stale
Handle<Thing> second = AllocateHandle(pool, Thing{ .m_Id = 22 });  // same slot 0, generation 2
// first.m_Index == second.m_Index, but first.m_Generation != second.m_Generation
DestroyHandlePool(pool);
```

Generation 0 is never issued, so a default `Handle<T>{}` is the null handle ([`IsNullHandle`](../../Source/Core/HandlePool.h#L29)).
The type parameter makes `Handle<MeshRecord>` and `Handle<MaterialRecord>` different types, so mixing them is a compile error.

## The real code

### The pool

- [`Handle`](../../Source/Core/HandlePool.h#L20) is two `u32`: index and generation.
- [`HandlePool`](../../Source/Core/HandlePool.h#L37) is the rows (`m_Items`) plus a `SlotTable` (`m_Slots`): one `{ m_Generation, m_NextFreeOrState }` row per slot, where the second word holds the next free slot or the slot's state, and the head of the free list.
- [`AllocateHandle`](../../Source/Core/HandlePool.h#L141) pops the free-list head and returns `{ index, generation }`.
- [`IsHandleValid`](../../Source/Core/HandlePool.h#L156) is the whole stale check: index below capacity, slot in use, generation equal.
- [`FreeHandle`](../../Source/Core/HandlePool.h#L163) bumps the generation and pushes the slot on the free list; a slot whose generation would wrap to 0 is retired for good and never reused.

Out of memory is a value, not an exception:
`CreateHandlePool` returns an empty pool that behaves as full, and `AllocateHandle` returns a null handle when there is no free slot.
[`Pool`](../../Source/Core/Study/Pool.h#L20) is the same without generations, for rows nobody names from outside.

### Tables built on it

A table is a pool plus the columns that go with it.
Meshes and materials are named by handles because other code holds them across frames ([`MeshTable`](../../Source/Render/RenderTables.h#L103)).
The instance table is the SOA example: [`InstanceTable`](../../Source/Render/RenderTables.h#L231) keeps `m_BoundsX`, `m_BoundsY`, `m_BoundsZ`, `m_BoundsRadius` and `m_PassMask` apart from the rest, with the comment "the cull loop reads only these four arrays and the pass mask".

- [`AddInstance`](../../Source/Render/RenderTables.cpp#L453) checks the mesh handle first (a stale handle returns `INVALID_ROW`), then reuses a row from `m_FreeRows` or pushes one value onto every column.
- [`CullInstances`](../../Source/Render/Cull.cpp#L161) passes the four bounds columns straight to `core::CullSpheres`, which tests four or eight spheres per SIMD step.
  No object is ever assembled.

An instance is a plain **row index** rather than a handle:
rows stay put until `RemoveInstance`, and the column loop wants the cheapest possible name.
The rule of thumb is: handle when others keep the name across frames, row index inside one system's loop.

### A graph in tables

The node graph of the material editor uses the same shapes at larger scale.
[`NodeTable`](../../Source/Graph/Graph.h#L44), [`SocketTable`](../../Source/Graph/Graph.h#L55) and [`LinkTable`](../../Source/Graph/Graph.h#L68) are each a pool plus columns.
Links and sockets are connected by indices stored in columns (`m_FirstSocket`, `m_NextSocket`, `m_FirstFromLink`), so walking from a link to its node is a few array loads.
[`Graph`](../../Source/Graph/Graph.h#L118) keeps a version counter so derived data (the topological order) is a cache that rebuilds only when the version changed.

One more state exists for undo: a **retired** row.
[`RetireHandle`](../../Source/Graph/HandlePoolLifecycle.h#L77) marks the slot retired and keeps it off the free list, so every handle reads as stale, and yet [`ReviveHandle`](../../Source/Graph/HandlePoolLifecycle.h#L101) can bring the same handle back.
That is how undo restores a deleted node with its old identity (see [the undo guide](05-UndoTree.md)).

## Try it

- Read [HandlePoolTests.cpp](../../Source/Core/Tests/HandlePoolTests.cpp#L18); each test is a few lines.
- In the debugger, open a `MeshTable`: `m_Pool.m_Slots.m_Rows` is a plain array you can read as rows.
- Change `core::FreeSlot` to not bump the generation and run the tests; `HandleLifecycle` fails on the stale check.

## Without the VS Code extension

The extension only makes the links in this guide and the `// Guide:` comments in the code clickable.
Everything works without it.

- On GitHub, a link ending in `#L36` opens the file at that line.
- In VS Code, open the file with `Ctrl+P` and the path from the link, then jump with `Ctrl+G` and the line number.
- From a terminal, run `code -g Source/Core/HandlePool.h:37` from the repository root.
- In the code, a header line `// Guide: Docs/Learn/01-DODTablesAndHandles.md` is a plain path: copy it into `Ctrl+P`.
- `python -I Tools/CheckRepository.py --rule links` checks the targets and line numbers of the links in the guides, and that a link on a code name still finds it.

## Where next

[Metagen and reflection](02-MetagenAndReflection.md) shows how the engine learns the fields of a struct without a runtime parser; [The job system](03-JobSystem.md) shows how rows like these are processed in parallel.

