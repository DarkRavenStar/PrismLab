# engine::graph

Generic typed node graph: nodes, sockets and links as DOD tables with generational handles, socket type rules, cycle check, cached topological order, validation and command-based undo/redo.
Link with `target_link_libraries(app PRIVATE engine::graph)`; include `<graph/graph.h>`; everything is in `namespace graph`.
Style: public data structs plus free functions; no exceptions; every fallible call returns a `graph::Error` (`NONE` = success).

A second implementation of the same API, `engine::graph_entity_variant` (`<graph/entity_variant/graph_entity_variant.h>`, `namespace graph::entity_variant`), stores the graph in [engine/entities](../entities/README.md): components are `ENTITIES_COMPONENT` structs, nodes, sockets and links are entities, structural changes go through the engine's command buffer.
It exists to compare the two layouts; use `engine::graph` for real work (verdict below).

| Target | Folder | Namespace | What |
|---|---|---|---|
| `engine::graph` | [include/graph](include/graph), [src](src) | `graph::` | DOD tables, shared types, command stack |
| `engine::graph_entity_variant` | [entity_variant](entity_variant) | `graph::entity_variant::` | same API on `engine::entities` (links `engine::graph` for the shared types and `engine::entities`) |
| `engine_graph_tests` | [tests](tests) | | CTest; [api_tests.inl](tests/api_tests.inl) runs against both flavours |
| `graph_bench` | [bench](bench/graph_bench.cpp) | | not a test; option `ENGINE_GRAPH_BENCH` (ON when the engine is the top-level project) |

## Files

| File | Content |
|---|---|
| [types.h](include/graph/types.h) | handles (`NodeHandle`, `SocketHandle`, `LinkHandle`), `Direction`, `Error`, `TypeRules`, `NodeDesc`, `GraphDesc`, row records, `ValidationIssue` |
| [graph.h](include/graph/graph.h) | the DOD `Graph` (tables `NodeTable`, `SocketTable`, `LinkTable`, `TopoCache`) and the whole API |
| [command.h](include/graph/command.h) | `CommandStack`: delta records, groups, redo truncation (shared by both flavours) |
| [handle_pool_ext.h](include/graph/handle_pool_ext.h) | `HandlePoolGrow`, `HandleAllocGrow`, `HandlePoolReserveFree`, and the retire / revive / release life cycle on `core::HandlePool` |
| [graph_entity_variant.h](entity_variant/include/graph/entity_variant/graph_entity_variant.h) | entity store variant: components (`NodeData`, `SocketLinks`, the `Retired` tag ...), archetype ids, column slots, the engine `Backend`, the same API |

## Usage

### Create a graph and define socket types

```cpp
#include <graph/graph.h>

constexpr graph::TypeId FLOAT = 0;
constexpr graph::TypeId VEC3 = 1;
constexpr graph::TypeId COLOR = 2;

graph::TypeRules rules = graph::TypeRulesCreate(3);          // 3 types, each accepts only itself; one link per input
graph::TypeRulesAllowConversion(rules, FLOAT, VEC3);          // a float output may feed a vec3 input (broadcast)
graph::TypeRulesAllowConversion(rules, COLOR, VEC3);

graph::Graph g = graph::GraphCreate({ .nodeCapacity = 256, .rules = rules });   // tables grow by doubling
...
graph::GraphDestroy(g);
```

`GraphDesc` fields: `nodeCapacity`, `socketCapacity`, `linkCapacity` (initial sizes), `rules`, `recordHistory` (default true; false = no undo, removed rows are freed at once).
`TypeRulesCreate(count, false)` allows several links into one input ("multi-input" sockets); the same pair twice is still `LINK_EXISTS`.

### Add nodes, sockets and links

```cpp
const graph::TypeId inputs[] = { FLOAT, VEC3 };
const graph::TypeId outputs[] = { COLOR };
graph::NodeHandle mix;
if (graph::AddNode(g, { .kind = MIX_KIND, .param = 0.5f, .inputs = inputs, .outputs = outputs }, &mix) != graph::Error::NONE)
{
    // INVALID_ARGUMENT (unknown type id) or OUT_OF_MEMORY
}
graph::SocketHandle extra;
graph::AddSocket(g, mix, graph::Direction::INPUT, FLOAT, &extra);   // appended: input slot 2

graph::SocketHandle from = graph::FindSocket(g, source, graph::Direction::OUTPUT, 0);
graph::SocketHandle to = graph::FindSocket(g, mix, graph::Direction::INPUT, 0);
graph::Error error = graph::CanLink(g, from, to);   // UI feedback while dragging, changes nothing
graph::LinkHandle link;
error = graph::AddLink(g, from, to, &link);
// STALE_HANDLE, DIRECTION_MISMATCH, TYPE_MISMATCH, INPUT_OCCUPIED, LINK_EXISTS or CYCLE: nothing was inserted

graph::RemoveLink(g, link);
graph::RemoveNode(g, mix);                     // also removes every link attached to its sockets
graph::SetNodeKind(g, node, OTHER_KIND);
graph::SetNodeParam(g, node, 2.0f);
```

Handles are 8 bytes (index + generation).
After a removal every copy of the handle fails `IsValid` and every call taking it returns `STALE_HANDLE`, also after the slot is reused.

### Query

```cpp
graph::IsValid(g, node);  graph::IsValid(g, socket);  graph::IsValid(g, link);
graph::NodeCount(g);  graph::SocketCount(g);  graph::LinkCount(g);
graph::NodeRecord n;   graph::GetNode(g, node, &n);      // n.kind, n.param
graph::SocketRecord s; graph::GetSocket(g, socket, &s);  // s.node, s.type, s.direction, s.slot
graph::LinkRecord l;   graph::GetLink(g, link, &l);      // l.from, l.to
std::vector<graph::NodeHandle> all; graph::ListNodes(g, all);   // also ListSockets, ListLinks; ascending index
```

The tables are public structs, so a system that needs speed reads the columns directly, for example `g.sockets.type[socket.index]` after an `IsValid` check.

### Topological order

```cpp
std::span<const graph::NodeHandle> order;
if (graph::TopoOrder(g, &order) == graph::Error::NONE)
{
    for (graph::NodeHandle node : order) { Evaluate(node); }   // every link goes from an earlier to a later node
}
```

The order is cached: it is rebuilt (Kahn's algorithm) only when `StructureVersion(g)` changed since the last build; `TopoRebuildCount(g)` counts rebuilds.
Adding or removing nodes, sockets or links bumps the structure version; `SetNodeKind` and `SetNodeParam` bump only `DataVersion(g)` and keep the cache.
Ready nodes are taken smallest slot index first, so the order depends only on the graph's content: the same graph built twice, or undone and redone, gives the same order.
A cyclic graph (possible only through `AddLinkUnchecked`) returns `CYCLE` and an empty span.
The span stays valid until the next structural edit.

### Validate

```cpp
graph::ValidationIssue issues[32];
const u32 count = graph::Validate(g, issues, 32);   // returns the total; writes at most 32
for (u32 i = 0; i < count && i < 32; ++i)
{
    Report(graph::ErrorName(issues[i].error), issues[i].link, issues[i].node);
}
```

Reported: `DANGLING_LINK` (an end socket no longer exists), `DIRECTION_MISMATCH`, `TYPE_MISMATCH` (for example after `SetTypeRules` tightened the rules), `INPUT_OCCUPIED` (with `node` = the input's node), `CYCLE` (one issue, `node` on or behind the cycle).
Graphs edited only through `AddLink` stay valid; the checks matter for the loader path:

```cpp
graph::AddLinkUnchecked(g, from, to, &link);   // bulk load: no per-link cycle search
const u32 problems = graph::Validate(g, nullptr, 0);   // one pass at the end
```

### Undo and redo

```cpp
graph::Undo(g);    // NOTHING_TO_UNDO when empty
graph::Redo(g);    // NOTHING_TO_REDO when empty; any new edit clears the redo stack
graph::CanUndo(g); graph::CanRedo(g);

graph::BeginCommandGroup(g);       // e.g. "replace the link into this input" = remove + add, one undo step
graph::RemoveLink(g, oldLink);
graph::AddLink(g, newFrom, to, nullptr);
graph::EndCommandGroup(g);         // groups nest; INVALID_ARGUMENT without a matching Begin

graph::ClearHistory(g);            // frees the rows the history kept; old handles stay stale
```

Each edit is one command record with the rows it touched (a delta): `ADD_NODE` (node + its sockets), `REMOVE_NODE` (node, sockets and every removed link), `ADD_SOCKET`, `ADD_LINK`, `REMOVE_LINK`, `SET_NODE_DATA` (before and after).
History memory grows with the size of the edits, not of the graph.
Undo restores the exact rows **with the same handles**: a removed row is *retired* (its handle reads as stale, but the slot is kept off the free list) until no command can bring it back; then it is *released* (generation bumped, slot reusable).
So a handle stored in the redo stack, in the UI or in a later command still names the same object after undo/redo, and an old handle can never alias a new object.
The order of links inside a socket's adjacency list is not part of the state and may differ after undo.

### Add a socket type or a conversion

1. Pick the next `TypeId` (`MAX_SOCKET_TYPES` is 64; widen `TypeRules::accepts` from `u64` to raise it).
2. Create the rules with the new count: `TypeRulesCreate(count)`.
3. Allow conversions with `TypeRulesAllowConversion(rules, from, to)`; a type always accepts itself.
4. Changing the rules of a live graph: `SetTypeRules(g, rules)`, then `Validate` lists the links the new rules reject.

### Extend

- **A new node column** (position, size, flags, title): add a `std::vector` to `NodeTable`, resize it in `FitNodeColumns`, write it in `AddNode`, and add it to `NodeRecord` if undo must restore it (then `GetNode`, `ReviveNodeRows`, `RemoveNode` copy it).
- **A new command** (move node, set socket default): add a `CommandType`, push its before/after records in the edit function, handle it in `RevertCommand`, `ApplyCommand`, and in `ReleaseUndone`/`ReleaseApplied` if it retires rows.
- **A new table** (frames, parameters): one `core::HandlePool<Tag>` plus columns, same retire/revive/release life cycle (`handle_pool_ext.h`).
- **The entity store variant** follows the same steps with a component instead of a column; keep both in step so the shared tests keep running.

## Tests

`engine_graph_tests` (CTest) runs [api_tests.inl](tests/api_tests.inl) twice, as `Dod*` and `EntityVariant*` tests, plus [support_tests.cpp](tests/support_tests.cpp).
[support_tests.cpp](tests/support_tests.cpp) adds one entity store-only check: a removed node's entity stays alive in the engine, in the `Retired` archetype, until the history releases it.
The shared tests cover: stale handles after removal and after slot reuse, every type-rule and link error, cycle rejection (also self loops) with the graph left unchanged, links removed with their node, topological order valid on a random 300-node DAG, cache rebuilt only on structural change, deterministic order (twin graph, undo), undo/redo of every command type restoring the exact rows and handles (snapshot per step), redo cleared by a new command, command groups, every `Validate` error, no-history mode, and table growth from capacity 1 to 2000 nodes.
The tests were checked to fail when undo restores the wrong record or when a released slot keeps its generation (2026-11-01, MSVC Debug, before the rebase on `engine/entities`).
After the rebase all 28 tests pass on MSVC (Debug), clang-cl (Release) and GCC 13.3 (Release, WSL).

```
cmake --preset msvc && cmake --build --preset msvc --target engine_graph_tests && ctest --preset msvc -R graph
```

## DOD vs entity store

Both flavours implement the same API with the same algorithms (intrusive adjacency lists, DFS cycle check with visit stamps, Kahn with a min-heap, the same command stack); functions in [graph.cpp](src/graph.cpp) and [graph_entity_variant.cpp](entity_variant/src/graph_entity_variant.cpp) have the same names and order so they can be read side by side.
Only the storage differs:

| | DOD tables (`graph::`) | entity store variant (`graph::entity_variant::`, on `engine::entities`) |
|---|---|---|
| storage | one `HandlePool` + SoA columns per table, indexed by the handle's slot | one `entities::EntityTable`; per archetype one block, rows 0..count |
| handles | `core::Handle`, generation from 1 | `entities::EntityHandle`, generation from 0; the graph handle is the entity handle with generation + 1 (0 stays "null") |
| a hop (link -> socket -> node) | `column[handle.index]`: one load | entity record (alive, archetype, row), archetype lookup, column offset, then `column[row]` |
| removed rows | holes; loops test `pool.inUse` | swap-remove keeps rows dense; loops have no test |
| retirement for undo | flip `inUse` back (slot was kept) | add the `Retired` tag (a move to the live signature + tag archetype); undo removes it; the columns keep their values |
| structural change | direct writes | recorded as engine commands, applied by `ArchetypeCore::FlushSetup`; one flush per graph edit |
| stale handles | generation check in the pool | `EntityTable::IsAlive` plus "is it in the live archetype of this kind" |
| strength | random access by handle, which is what graph traversal is | linear scans over everything of one kind, tags and queries, adding/removing components |

### What changed with the rebase on `engine/entities` (2026-11-01)

The variant first used a private archetype-column store (about 200 lines, deleted; see git history before commit `cc50b73`) that mimicked the engine's model.
Now it uses the engine itself:

- **Entities and rows**: `entities::EntityTable` (FIFO slot reuse, generation bump on release) and `entities::Archetype` blocks (one allocation per archetype, 64-byte aligned columns, capacity doubling from 64).
  The graph keeps the six archetype ids and the column slot of each component (`ColumnSlots`), so a hop does not search the column list.
- **Structural changes use command buffers, because the engine offers nothing else.**
  `engine/entities` has no immediate "add component" or "move entity" call: structure changes are `CommandBuffer` commands applied by the flush (`ArchetypeCore::FlushSetup`, the setup path "outside of systems").
  The public pieces `EntityTable::Create`, `ArchetypeManager::EnsureCapacity` and `SwapRemove` could be combined by hand into an immediate move, but that would re-implement the flush, so it was not done.
  Every graph edit therefore records its commands and flushes once: `AddNode` (node and all sockets), `AddLink`, `RemoveLink`, `RemoveNode` (all links, sockets and the node), each `Undo`/`Redo` step, and the release of the redo tail or of the history.
  The flush runs on an inline `jobs::JobSystem(0)` owned by the graph (`Backend`).
- **New entities** get their handle from `EntityTable::Create()` at once (the engine's `FutureEntityHandle` resolves only inside the flush) and their first values as `Add` payloads, so one flush both places the row and writes its data.
- **Retirement is the `Retired` tag** (an empty struct: a signature bit, no column) added through the command buffer; undo removes it.
  The private store moved rows into hand-made `*_RETIRED` archetypes that dropped columns (`LinkNext`, `NodeScratch`); now the retired archetype is the live one plus the tag, so nothing is dropped and revived rows keep their old values until the Finish step rewrites them.
- **Behaviour differences**: the variant no longer returns `OUT_OF_MEMORY` (the engine allocates with `operator new`); slot reuse is FIFO instead of LIFO, which no shared test depends on.
- Data reads (`Get<T>`) go through `EntityRecord`, `ArchetypeManager::Get` and `ArchetypeColumnPtr`, all public engine accessors; nothing in the engine was changed.

### Measurements

Machine: Intel Core i7-14700KF, 32 GB, Windows 11 (GCC run inside WSL 2 Ubuntu 24.04 on the same machine).
Build: Release with CMake's default flags (`/O2` for cl and clang-cl, `-O3` for GCC; `NDEBUG`), `graph_bench` best of 5, layered DAG 100 nodes wide, 2 inputs and 1 output per node, 2 links per node, delete = 10% of the nodes chosen by a seeded shuffle (each with its links, history on).
Date: 2026-11-01 (entity store flavour on `engine/entities`, commit `cc50b73`). Re-measure: `build/<preset>/graph/Release/graph_bench` (options `--repeat N`, `--sizes 1000,10000`).
ns/n = nanoseconds per graph node (delete: per removed node). Ratio = entity store time / DOD time.

MSVC 19.40 (`msvc` preset, Release):

| op | nodes | DOD ms | DOD ns/n | entity store ms | entity store ns/n | Entities/DOD |
|---|---:|---:|---:|---:|---:|---:|
| insert | 1k | 0.301 | 301 | 3.177 | 3177 | 10.54 |
| insert | 10k | 2.538 | 254 | 33.965 | 3397 | 13.38 |
| insert | 100k | 30.653 | 307 | 340.133 | 3401 | 11.10 |
| delete | 1k | 0.010 | 102 | 0.229 | 2289 | 22.44 |
| delete | 10k | 0.096 | 96 | 2.516 | 2516 | 26.12 |
| delete | 100k | 5.104 | 510 | 39.139 | 3914 | 7.67 |
| validate | 1k | 0.022 | 22 | 0.120 | 120 | 5.41 |
| validate | 10k | 0.274 | 27 | 1.334 | 133 | 4.87 |
| validate | 100k | 2.802 | 28 | 14.248 | 142 | 5.09 |
| topo | 1k | 0.022 | 22 | 0.106 | 106 | 4.80 |
| topo | 10k | 0.288 | 29 | 1.200 | 120 | 4.16 |
| topo | 100k | 2.995 | 30 | 12.921 | 129 | 4.31 |

clang-cl 19.1.5 (`clang-cl` preset, Release) and GCC 13.3 (`linux-gcc` preset in WSL, Release), 100k nodes:

| op | clang-cl DOD ms | clang-cl entity store ms | ratio | GCC DOD ms | GCC entity store ms | ratio |
|---|---:|---:|---:|---:|---:|---:|
| insert | 31.255 | 288.477 | 9.23 | 23.884 | 154.671 | 6.48 |
| delete | 5.518 | 33.943 | 6.15 | 4.263 | 23.427 | 5.50 |
| validate | 4.215 | 9.024 | 2.14 | 4.134 | 9.395 | 2.27 |
| topo | 4.297 | 8.284 | 1.93 | 3.727 | 7.487 | 2.01 |

At 1k and 10k nodes the clang-cl and GCC ratios are in the same range (insert 9.6-10.7, delete 5.0-27.8, validate and topo 1.8-2.1).
A cached `TopoOrder` (no structural change) costs nothing measurable in either flavour.

Before the rebase (private store, same machine, MSVC, 100k nodes) the ratios were: insert 1.85, delete 3.39, validate 3.41, topo 3.20; clang-cl 1.32 / 3.01 / 1.84 / 1.83; GCC 1.61 / 3.80 / 1.87 / 1.92.
Evidence: measured on the host build, one machine.

### Verdict

Use the DOD tables (`engine::graph`) for the node-graph document; the rebase on the real engine entity store makes the case stronger, not weaker.

- **Edits are 5-28x slower on the engine entity store** (insert 6.5-13x, delete 5.0-28x, all three compilers), against 1.3-2x (insert) and 1.9-4.5x (delete) with the private store.
  Cause: the engine applies structural changes only through the flush, and a graph edit needs its rows at once (handles, adjacency, the next hop), so every edit pays one flush.
  That is on the order of one microsecond per flush on this machine (one `AddNode` and two `AddLink` per inserted node make about 3.4 microseconds); the private store did the same work as a row copy.
  The flush is built for many commands from many systems per frame (gather, sort, parallel stages), not for one entity at a time.
  Not profiled; the split of that microsecond between the flush stages is unverified.
- **Reads are 1.8-2.3x slower on clang-cl and GCC, 4-5x on MSVC** (validate, topo), against 1.8-3.4x with the private store.
  Every hop is entity record, archetype lookup and column offset instead of one indexed load.
  Why MSVC loses more than the other two (validate 28 vs 142 ns/node on MSVC, 42 vs 90 on clang-cl) is unverified; the source is the same.
- The entity store strength, dense linear scans, still helps only the in-degree pass and the link loop of `Validate`; graph documents are small (a few thousand nodes), so holes in the DOD tables cost little.
- Undo in the editor goes through command deltas, so the engine's removal logs are not needed; retiring a row in place is cheaper than a tag add plus a tag remove, each a flush.
- Handles stay stable across undo in both flavours; DOD gets it by keeping the slot, entity store by keeping the entity alive under the `Retired` tag.
- entity store stays the better model where many systems scan many entities of one kind each frame and components come and go (the renderer's scene, the gallery stress scene), and where changes are batched per frame; that is `engine/entities`'s job, not the graph's.
- What would change the verdict: an immediate structural API in `engine/entities` (add or remove a component, move an entity, without a flush), or a graph API that batches edits.
  Neither is planned; the graph would still pay the entity-record hop on every read.

### Task notes

- `handle_pool_ext.h` (growth, retire/revive/release) is a candidate for `engine/core` once a second module needs it.
- Not built yet: frame and parameter tables, node positions and titles, an adjacency index rebuilt incrementally for large graphs.
- Idea, size small: add a `graph_bench` column that applies N edits per flush, to show how much of the entity store edit cost is the per-edit flush.
