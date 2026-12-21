# engine::graph

This page explains `Source/Graph`, the generic typed node graph that the material editor is built on.
Read it to create a graph, define socket types, validate links or record edits for undo.
It provides:

- nodes, sockets and links as data tables with generational handles
- socket type rules
- a cycle check
- a cached topological order
- validation
- undo/redo through the undo tree ([Source/Undo](Undo.md)), branches kept

Link with `target_link_libraries(app PRIVATE engine::graph)` and include `<Graph/Graph.h>`.
Everything is in `namespace graph`.
Style: public data structs plus free functions, and no exceptions.
Every fallible call returns a `graph::Error`, where `NONE` means success.

- **`engine::graph`**:
  [graph](../../Source/Graph).
  - Namespace: `graph::`.
  - What: graph tables, shared types, undo/redo.
- **`engine_graph_tests`**:
  [Tests](../../Source/Graph/Tests).
  What: CTest.
- **`engine_graph_bench`**:
  [bench](../../Source/Graph/Bench/GraphBench.cpp).
  What: not a test; option `ENGINE_GRAPH_BENCH` (OFF by default).

## Files

- **[GraphTypes.h](../../Source/Graph/GraphTypes.h)**: handles (`NodeHandle`, `SocketHandle`, `LinkHandle`), `Direction`, `Error`, `TypeRules`, `NodeDesc`, `GraphDesc`, row records, `ValidationIssue`.
- **[Graph.h](../../Source/Graph/Graph.h)**: the `Graph` (tables `NodeTable`, `SocketTable`, `LinkTable`, `TopologicalOrderCache`) and the whole API.
- **[HandlePoolLifecycle.h](../../Source/Graph/HandlePoolLifecycle.h)**:
  `GrowHandlePool`, `AllocateHandleWithGrowth`, `ReserveFreeSlots`, and the retire / revive / release life cycle on `core::HandlePool` (the state changes are `core::SlotTable` functions).

## Usage

### Create a graph and define socket types

```cpp
#include <Graph/Graph.h>

constexpr graph::SocketTypeID FLOAT = 0;
constexpr graph::SocketTypeID VEC3 = 1;
constexpr graph::SocketTypeID COLOR = 2;

graph::TypeRules rules = graph::MakeTypeRules(3);          // 3 types, each accepts only itself; one link per input
graph::AllowTypeConversion(rules, FLOAT, VEC3);          // a float output may connect to a vec3 input
graph::AllowTypeConversion(rules, COLOR, VEC3);

graph::Graph g = graph::CreateGraph({ .m_NodeCapacity = 256, .m_TypeRules = rules });   // tables grow by doubling
...
graph::DestroyGraph(g);
```

`GraphDesc` has these fields:

- `m_NodeCapacity`, `m_SocketCapacity`, `m_LinkCapacity`: initial sizes.
- `m_TypeRules`: the socket type rules.
- `m_ShouldRecordHistory`:
  default true.
  False means no undo, and removed rows are freed at once.

`MakeTypeRules(count, false)` allows several links into one input, the "multi-input" sockets.
The same pair twice is still `LINK_EXISTS`.

### Add nodes, sockets and links

```cpp
const graph::SocketTypeID inputs[] = { FLOAT, VEC3 };
const graph::SocketTypeID outputs[] = { COLOR };
graph::NodeHandle mix;
if (graph::AddNode(g, { .m_Type = MIX_TYPE, .m_Parameter = 0.5f, .m_InputTypes = inputs, .m_OutputTypes = outputs }, &mix) != graph::Error::NONE)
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
// STALE_HANDLE, DIRECTION_MISMATCH, TYPE_MISMATCH, INPUT_OCCUPIED, LINK_EXISTS, CYCLE or OUT_OF_MEMORY: nothing was inserted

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
graph::NodeRecord n;   graph::FindNodeRecord(g, node, &n);      // n.m_Type, n.m_Parameter
graph::SocketRecord s; graph::FindSocketRecord(g, socket, &s);  // s.m_Node, s.m_Type, s.m_Direction, s.m_Position
graph::LinkRecord l;   graph::FindLinkRecord(g, link, &l);      // l.m_FromSocket, l.m_ToSocket
std::vector<graph::NodeHandle> all; graph::ListNodes(g, all);   // also ListSockets, ListLinks; ascending index
```

The tables are public structs, so a system that needs speed reads the columns directly, for example `g.m_Sockets.m_Type[socket.m_Index]` after an `IsValid` check.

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
    Report(graph::ErrorName(issues[i].m_Error), issues[i].m_Link, issues[i].m_Node);
}
```

`Validate` reports:

- `DANGLING_LINK`: an end socket no longer exists.
- `DIRECTION_MISMATCH`.
- `TYPE_MISMATCH`: for example after `SetTypeRules` tightened the rules.
- `INPUT_OCCUPIED`: with `m_Node` set to the input's node.
- `CYCLE`: one issue, with `m_Node` on or behind the cycle.

Graphs edited only through `AddLink` stay valid.
The checks matter for the loader path:

```cpp
graph::AddLinkUnchecked(g, from, to, &link);   // bulk load: no per-link cycle search
const u32 problems = graph::Validate(g, nullptr, 0);   // one pass at the end
```

### Undo and redo

```cpp
graph::Undo(g);    // NOTHING_TO_UNDO when empty
graph::Redo(g);    // NOTHING_TO_REDO when empty; follows the branch that was undone last
graph::CanUndo(g); graph::CanRedo(g);

graph::BeginCommandGroup(g, "Replace link");  // remove + add, one undo step
graph::RemoveLink(g, oldLink);
graph::AddLink(g, newFrom, to, nullptr);
graph::EndCommandGroup(g);         // groups nest; INVALID_ARGUMENT without a matching Begin

graph::BeginCommandGroup(g);       // a multi-step edit whose last step fails:
graph::RemoveLink(g, oldLink);
if (graph::AddLink(g, newFrom, to, nullptr) != graph::Error::NONE)
{
    graph::CancelCommandGroup(g);  // reverts the removal and leaves no undo step; closes the group
}
else
{
    graph::EndCommandGroup(g);
}

graph::ClearHistory(g);            // frees the rows the history kept; old handles stay stale
```

`g.m_History` is an undo tree (`undo::UndoHistory`, [Source/Undo](Undo.md)).
Each edit is one step holding the rows it touched as changes of the `graph::GRAPH_CHANGES` domain, a delta.
The operations (`graph::GraphOp`) are:

- `ADD_NODE`: the node and its sockets.
- `REMOVE_NODE`:
  the node and its sockets; every link it took with it is a `REMOVE_LINK` change recorded just before it.
- `ADD_SOCKET`
- `ADD_LINK`
- `REMOVE_LINK`
- `SET_NODE_DATA`: before and after.

An edit made after an undo starts a new branch; the undone branch stays, so `undo::JumpToStep` can go back to it.
A document that records its own changes into the same tree navigates it with the `undo::` functions and binds every domain (`{ &graph::GRAPH_CHANGES, &graph }` plus its own).

History memory grows with the size of the edits, not of the graph.
Undo restores the exact rows **with the same handles**.
`CancelCommandGroup` does the same for an edit that failed half way: it reverts the open group's changes and drops them, so there is nothing to undo or redo for it.
A graph without history has nothing to revert from: `CancelCommandGroup` closes the group, keeps its edits and returns `NO_HISTORY`.
Setting a node's type or parameter to the value it already has is no edit and records no step.
A removed row is *retired*: its handle reads as stale, but the slot is kept off the free list.
A retired row stays retired until the history *releases* it (`ClearHistory`, a cancelled group, or pruning past a limit): the slot is reusable again.
The history keeps `undo::DEFAULT_STEP_LIMIT` steps; older states can no longer be undone to.
The graph's own edits prune only when the history is an eighth of the limit past it, and then down to the limit, because pruning rebuilds the whole history.
They also prune when the history is past its byte limit (`undo::DEFAULT_BYTE_LIMIT`), down to a lower mark ([Source/Undo](Undo.md)).
So a handle stored on any branch of the history, in the UI or in a later change still names the same object after undo/redo.
An old handle never aliases a new object: after 2^32 - 1 releases of one slot, the slot is taken out of use for good instead of wrapping its 32-bit generation.
The order of links inside a socket's adjacency list is not part of the state and may differ after undo.

### Add a socket type or a conversion

1. Pick the next `SocketTypeID`.
   `MAX_SOCKET_TYPES` is 64.
   Widen `TypeRules::m_AcceptedTypeMasks` from `u64` to raise it.
2. Create the rules with the new count: `MakeTypeRules(count)`.
3. Allow conversions with `AllowTypeConversion(rules, from, to)`.
   A type always accepts itself.
4. Changing the rules of a live graph: `SetTypeRules(g, rules)`, then `Validate` lists the links the new rules reject.

### Extend

- **A new node column**, such as position, size, flags or title:
  - add a `std::vector` to `NodeTable`
  - resize it in `ResizeNodeColumns`
  - write it in `AddNode`
  - add it to `NodeRecord` if undo must restore it, and then `FindNodeRecord`, `ReviveNodeRows` and `RemoveNode` copy it
- **A new undoable operation**, such as move node or set socket default:
  - add a `GraphOp` and its name in `GRAPH_OP_NAMES`
  - record its before/after records with `RecordGraphChange` in the edit function
  - handle it in `ApplyGraphChange` (both directions)
  - handle it in `ReleaseGraphChange` if it retires rows
- **A new table**, such as frames or parameters: one `core::HandlePool<Tag>` plus columns.
  It uses the same retire/revive/release life cycle as the others, in `HandlePoolLifecycle.h`.

## Levels and parallel evaluation ([Graph.h](../../Source/Graph/Graph.h), [GraphJobs.h](../../Source/Graph/GraphJobs.h))

`TopologicalLevels(graph, &levels)` groups the nodes by dependency level: nodes of one level never depend on each other.
`ForEachNodeByLevel(jobSystem, levels, minimumItemsPerJob, fn)` calls `fn(node, level)` for every node, one `ParallelFor` per level, levels one after another.
The function reads what earlier levels wrote and writes only data of its own node, so the result does not depend on the worker count.

How the levels are made ([TopologicalLevels](../../Source/Graph/Graph.cpp#L1939-L1991)):

1. Take the cached topological order.
2. Walk it once.
   The level of a node is 1 plus the largest level among the nodes it takes input from, so each node pushes `level + 1` forward to the nodes its output links reach ([PushLevelsForward](../../Source/Graph/Graph.cpp#L1195-L1212)).
   A node without inputs is level 0.
3. Count the nodes per level, prefix-sum the counts into `m_LevelStart`, and place the nodes in ascending slot order inside each level (a counting sort).
   The result is therefore a function of the graph's content only.

Cost:
O(nodes + links) after the order exists, and no allocation beyond the output and two scratch vectors (one level per node slot, one cursor per level).
The time of a parallel pass is bounded by the number of levels, not the number of nodes, because the levels run one after the other: a long chain has one node per level and gets no speed-up, a wide shallow graph gets as many workers as it has nodes in a level.
Only the graph tests and `engine_graph_level_bench` call `TopologicalLevels` or `ForEachNodeByLevel` today.
The material compiler walks the plain topological order on one thread ([Material.md](Material.md)).

## How it works

### Data layout

Each table is a `core::HandlePool` (it keeps the generation, the in-use flag and the free list of a slot) plus one `std::vector` per column, all indexed by the slot number ([Graph.h](../../Source/Graph/Graph.h#L29-L74)).
A pass that needs only `m_Sockets.m_Node` touches only that column.
Removed rows leave holes that loops skip with `core::IsSlotInUse`.
Adjacency is stored inside the tables as intrusive singly linked lists of slot numbers, so a link change allocates nothing and a hop is one array load:

```mermaid
flowchart LR
    N["node row<br/>m_Type, m_Parameter,<br/>m_FirstSocket"] -->|m_FirstSocket| S0["socket row<br/>m_Node, m_Type, m_Direction,<br/>m_Position"]
    S0 -->|m_NextSocket| S1["next socket of the node<br/>(creation order)"]
    S0 -->|m_FirstFromLink| L0["link row<br/>m_FromSocket, m_ToSocket"]
    L0 -->|m_NextFromLink| L1["next link leaving<br/>this output socket"]
    L0 -.->|m_ToSocket| S2["input socket of another node<br/>m_FirstToLink = links entering it"]
```

### Adding a link and the cycle check

`AddLink` is `CanLink` and then the insert ([Graph.cpp](../../Source/Graph/Graph.cpp#L1578-L1634)).
`CanLink` checks in this order, and the first failure is returned:

1. both handles are current (`STALE_HANDLE`)
2. output to input (`DIRECTION_MISMATCH`)
3. the type rule (`TYPE_MISMATCH`):
   `m_AcceptedTypeMasks[to]` is a 64-bit mask with one bit per source type, so the test is one shift and one AND ([GraphTypes.cpp](../../Source/Graph/GraphTypes.cpp#L64-L69))
4. the input is free when the rules allow one link per input (`INPUT_OCCUPIED`), and the pair is new (`LINK_EXISTS`)
5. the new link would not close a cycle (`CYCLE`)

The cycle test relies on the graph being acyclic already.
A link from node A to node B closes a cycle exactly when A can already be reached from B by following links downstream.
`CanReach` ([Graph.cpp](../../Source/Graph/Graph.cpp#L872-L904)) is a depth-first walk with an explicit stack that starts at B and stops as soon as it meets A.
"Visited" is a per-node stamp compared with a counter that goes up by one per query, so no visited array is cleared between queries (the array is cleared only when the 32-bit counter wraps).
Cost: O(nodes and links reachable from B), worst case O(nodes + links), and nothing when A is B.
The editor calls `AddLink` when a link is dropped ([DocumentTables.cpp](../../Source/Editor/DocumentTables.cpp#L1004)), so the walk runs once per drop and a refused link changes nothing; while the link is still being dragged the canvas checks socket types only (`ui::CanConnectSockets`, [Canvas.h](../../Source/UI/Canvas.h#L380)).
The walk was chosen over "add the link, run the full topological sort and undo on failure", which would cost O(nodes + links) on every drop and write to the tables before knowing the answer.
`AddLinkUnchecked` skips the test for loaders, which then call `Validate` once.

### Topological order (Kahn)

[RebuildTopologicalOrder](../../Source/Graph/Graph.cpp#L941-L1010) does:

1. Compute the in-degree of every node: one pass over the link table, two dependent loads per link.
2. Put every node with in-degree 0 into a min-heap of slot numbers.
3. Pop the smallest slot, append it to the order, and decrement the in-degree of the node behind each of its links ([ReleaseSuccessors](../../Source/Graph/Graph.cpp#L928-L954)); a node that reaches 0 is pushed.
4. If fewer nodes came out than exist, the rest sit on or behind a cycle: the result is `CYCLE` with an empty span.
   `Validate` reads the leftover in-degrees to name a node of the cycle ([Graph.cpp](../../Source/Graph/Graph.cpp#L2070-L2084)).

Cost:
O(links) for the in-degrees and O(nodes log nodes + links) for the heap, with both scratch vectors kept between rebuilds so a rebuild allocates nothing once warm.
It runs lazily, only when `StructureVersion` differs from the version the cache was built for, so a value edit and every read between structural edits cost nothing.
The heap, and not a plain queue, is what makes the order depend only on which nodes and links exist: a queue's order follows the order links were added, which differs after an undo.
The material compiler walks this order, so the instruction order of its IR is the same for the same graph.
Kahn's algorithm was chosen over a depth-first sort because it produces the cycle evidence for free, and its steps are a chain of dependent updates that does not split across workers (the benchmark [GraphParallelBench.cpp](../../Source/Graph/Bench/GraphParallelBench.cpp#L11-L18) tries a level-synchronous variant, which gives up the smallest-slot order).

Follow-up, not measured on this page: no file in [Docs/Benchmarks](../Benchmarks) holds numbers for `engine_graph_bench` or `engine_graph_dod_parallel_bench`.
A table of insert, delete, validate and cold order times at 1k, 10k and 100k nodes needs a Release run of both targets with the timing lock held.


## Tests

`engine_graph_tests` (CTest) runs [api_tests.cpp](../../Source/Graph/Tests/api_tests.cpp), [SupportTests.cpp](../../Source/Graph/Tests/SupportTests.cpp), [LevelTests.cpp](../../Source/Graph/Tests/LevelTests.cpp), [PruneTests.cpp](../../Source/Graph/Tests/PruneTests.cpp) (the step and byte limits of the history) and [GraphPropertyTests.cpp](../../Source/Graph/Tests/GraphPropertyTests.cpp) (random edits keep the graph an acyclic, consistent DAG).
The API tests cover:

- stale handles after removal and after slot reuse
- every type-rule and link error
- cycle rejection, also self loops, with the graph left unchanged
- links removed with their node
- topological order valid on a random 300-node DAG
- cache rebuilt only on structural change
- deterministic order (twin graph, undo)
- undo/redo of every command type restoring the exact rows and handles (snapshot per step)
- a new edit after an undo keeps the undone branch; jumping across branches restores the same handles
- `ClearHistory` releasing the retired rows of every branch
- command groups
- a cancelled group leaving the state, the undo count and the redo stack as before
- every `Validate` error
- no-history mode
- table growth from capacity 1 to 2000 nodes

```
cmake --preset msvc && cmake --build --preset msvc --target engine_graph_tests && ctest --preset msvc -R graph
```

## Benchmarks

`engine_graph_bench` measures insert, delete, validate and topological sort of layered DAGs (1k, 10k and 100k nodes).
`engine_graph_dod_parallel_bench` measures what `jobs::ParallelFor` gives the read-only passes (options `--repeat N`, `--nodes N`, `--width W,W,...`).
Configure with `-DENGINE_GRAPH_BENCH=ON`, then run the Release build: `build/<preset>/bin/Release/engine_graph_bench` (options `--repeat N`, `--sizes 1000,10000`).
A list option (`--sizes`, `--width`) that is not whole numbers above 0 separated by commas is refused.
