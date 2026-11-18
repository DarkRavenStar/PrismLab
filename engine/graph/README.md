# engine::graph

Generic typed node graph.
It provides:

- nodes, sockets and links as data tables with generational handles
- socket type rules
- a cycle check
- a cached topological order
- validation
- command-based undo/redo

Link with `target_link_libraries(app PRIVATE engine::graph)` and include `<graph/Graph.h>`.
Everything is in `namespace graph`.
Style: public data structs plus free functions, and no exceptions.
Every fallible call returns a `graph::Error`, where `NONE` means success.

| Target | Folder | Namespace | What |
|---|---|---|---|
| `engine::graph` | [graph](.) | `graph::` | graph tables, shared types, command stack |
| `engine_graph_tests` | [tests](tests) | | CTest |
| `graph_bench` | [bench](bench/GraphBench.cpp) | | not a test; option `ENGINE_GRAPH_BENCH` (ON when the engine is the top-level project) |

## Files

| File | Content |
|---|---|
| [types.h](GraphTypes.h) | handles (`NodeHandle`, `SocketHandle`, `LinkHandle`), `Direction`, `Error`, `TypeRules`, `NodeDesc`, `GraphDesc`, row records, `ValidationIssue` |
| [Graph.h](Graph.h) | the `Graph` (tables `NodeTable`, `SocketTable`, `LinkTable`, `TopologicalOrderCache`) and the whole API |
| [CommandStack.h](CommandStack.h) | `CommandStack`: delta records, groups, redo truncation |
| [HandlePoolLifecycle.h](HandlePoolLifecycle.h) | `GrowHandlePool`, `AllocateHandleWithGrowth`, `ReserveFreeSlots`, and the retire / revive / release life cycle on `core::HandlePool` |

## Usage

### Create a graph and define socket types

```cpp
#include <graph/Graph.h>

constexpr graph::SocketTypeId FLOAT = 0;
constexpr graph::SocketTypeId VEC3 = 1;
constexpr graph::SocketTypeId COLOR = 2;

graph::TypeRules rules = graph::MakeTypeRules(3);          // 3 types, each accepts only itself; one link per input
graph::AllowTypeConversion(rules, FLOAT, VEC3);          // a float output may feed a vec3 input (broadcast)
graph::AllowTypeConversion(rules, COLOR, VEC3);

graph::Graph g = graph::CreateGraph({ .nodeCapacity = 256, .rules = rules });   // tables grow by doubling
...
graph::DestroyGraph(g);
```

`GraphDesc` has these fields:

- `nodeCapacity`, `socketCapacity`, `linkCapacity`: initial sizes.
- `rules`: the socket type rules.
- `recordHistory`: default true. False means no undo, and removed rows are freed at once.

`MakeTypeRules(count, false)` allows several links into one input, the "multi-input" sockets.
The same pair twice is still `LINK_EXISTS`.

### Add nodes, sockets and links

```cpp
const graph::SocketTypeId inputs[] = { FLOAT, VEC3 };
const graph::SocketTypeId outputs[] = { COLOR };
graph::NodeHandle mix;
if (graph::AddNode(g, { .kind = MIX_TYPE, .param = 0.5f, .inputs = inputs, .outputs = outputs }, &mix) != graph::Error::NONE)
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
graph::SetNodeType(g, node, OTHER_TYPE);
graph::SetNodeParameter(g, node, 2.0f);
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
if (graph::TopologicalOrder(g, &order) == graph::Error::NONE)
{
    for (graph::NodeHandle node : order) { Evaluate(node); }   // every link goes from an earlier to a later node
}
```

The order is cached.
It is rebuilt with Kahn's algorithm, and only when `StructureVersion(g)` changed since the last build.
`TopologicalOrderRebuildCount(g)` counts rebuilds.
Adding or removing nodes, sockets or links bumps the structure version.
`SetNodeType` and `SetNodeParameter` bump only `DataVersion(g)` and keep the cache.
Ready nodes are taken smallest slot index first.
So the order depends only on the graph's content.
The same graph built twice, or undone and redone, gives the same order.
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

`Validate` reports:

- `DANGLING_LINK`: an end socket no longer exists.
- `DIRECTION_MISMATCH`.
- `TYPE_MISMATCH`: for example after `SetTypeRules` tightened the rules.
- `INPUT_OCCUPIED`: with `node` set to the input's node.
- `CYCLE`: one issue, with `node` on or behind the cycle.

Graphs edited only through `AddLink` stay valid.
The checks matter for the loader path:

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

graph::BeginCommandGroup(g);       // a multi-step edit whose last step fails:
graph::RemoveLink(g, oldLink);
if (graph::AddLink(g, newFrom, to, nullptr) != graph::Error::NONE)
{
    graph::CancelCommandGroup(g);  // reverts the removal and leaves no undo step; closes the group
}

graph::ClearHistory(g);            // frees the rows the history kept; old handles stay stale
```

Each edit is one command record holding the rows it touched, a delta.
The kinds are:

- `ADD_NODE`: the node and its sockets.
- `REMOVE_NODE`: the node, its sockets and every removed link.
- `ADD_SOCKET`
- `ADD_LINK`
- `REMOVE_LINK`
- `SET_NODE_DATA`: before and after.

History memory grows with the size of the edits, not of the graph.
Undo restores the exact rows **with the same handles**.
`CancelCommandGroup` does the same for an edit that failed half way: it reverts the open group's commands and drops them, so there is nothing to undo or redo for it.
The redo steps that the group's first edit already dropped do not come back.
A removed row is *retired* until no command can bring it back.
A retired row's handle reads as stale, but the slot is kept off the free list.
Then the row is *released*: the generation is bumped and the slot is reusable.
So a handle stored in the redo stack, in the UI or in a later command still names the same object after undo/redo.
An old handle can never alias a new object.
The order of links inside a socket's adjacency list is not part of the state and may differ after undo.

### Add a socket type or a conversion

1. Pick the next `SocketTypeId`.
   `MAX_SOCKET_TYPES` is 64.
   Widen `TypeRules::accepts` from `u64` to raise it.
2. Create the rules with the new count: `MakeTypeRules(count)`.
3. Allow conversions with `AllowTypeConversion(rules, from, to)`.
   A type always accepts itself.
4. Changing the rules of a live graph: `SetTypeRules(g, rules)`, then `Validate` lists the links the new rules reject.

### Extend

- **A new node column**, such as position, size, flags or title:
  - add a `std::vector` to `NodeTable`
  - resize it in `ResizeNodeColumns`
  - write it in `AddNode`
  - add it to `NodeRecord` if undo must restore it, and then `GetNode`, `ReviveNodeRows` and `RemoveNode` copy it
- **A new command**, such as move node or set socket default:
  - add a `CommandType`
  - push its before/after records in the edit function
  - handle it in `RevertCommand` and `ApplyCommand`
  - handle it in `FreeUndoneCommandRows` and `FreeAppliedCommandRows` if it retires rows
- **A new table**, such as frames or parameters: one `core::HandlePool<Tag>` plus columns.
  It uses the same retire/revive/release life cycle as the others, in `HandlePoolLifecycle.h`.

## Levels and parallel evaluation ([Graph.h](Graph.h), [GraphJobs.h](GraphJobs.h))

`TopologicalLevels(graph, &levels)` groups the nodes by dependency level: nodes of one level never depend on each other.
`ForEachNodeByLevel(jobSystem, levels, minimumItemsPerJob, fn)` calls `fn(node, level)` for every node, one `ParallelFor` per level, levels one after another.
The function reads what earlier levels wrote and writes only data of its own node, so the result does not depend on the worker count.


## Tests

`engine_graph_tests` (CTest) runs [api_tests.cpp](tests/api_tests.cpp) and [SupportTests.cpp](tests/SupportTests.cpp).
The API tests cover:

- stale handles after removal and after slot reuse
- every type-rule and link error
- cycle rejection, also self loops, with the graph left unchanged
- links removed with their node
- topological order valid on a random 300-node DAG
- cache rebuilt only on structural change
- deterministic order (twin graph, undo)
- undo/redo of every command type restoring the exact rows and handles (snapshot per step)
- redo cleared by a new command
- command groups
- a cancelled group leaving the state, the undo count and the redo stack as before
- every `Validate` error
- no-history mode
- table growth from capacity 1 to 2000 nodes

```
cmake --preset msvc && cmake --build --preset msvc --target engine_graph_tests && ctest --preset msvc -R graph
```

## Benchmarks

`graph_bench` measures insert, delete, validate and topological sort of layered DAGs (1k, 10k and 100k nodes).
`graph_dod_parallel_bench` measures what `jobs::JobSystem::ParallelFor` gives the read-only passes.
Run the Release build: `build/<preset>/graph/Release/graph_bench` (options `--repeat N`, `--sizes 1000,10000`).
