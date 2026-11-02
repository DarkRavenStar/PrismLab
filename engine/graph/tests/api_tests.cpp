// engine/graph/tests/api_tests.cpp
// Graph API tests: plain functions over snapshots (vectors of records), no classes.
// What they pin: handle validity and stale detection, type and one-link rules, cycle rejection, node removal taking
// its links, a topological order that is valid / cached / deterministic, undo and redo restoring the exact state (same
// handles, same values), groups, redo clearing, Validate for each error kind, slot reuse without history, and table growth.
#include <algorithm>
#include <vector>

#include <doctest/doctest.h>
#include <graph/graph.h>

namespace
{
using graph::Direction;
using graph::Error;
using graph::LinkHandle;
using graph::NodeHandle;
using graph::SocketHandle;
using graph::TypeId;

constexpr TypeId FLOAT = 0;
constexpr TypeId VEC3 = 1;
constexpr TypeId COLOR = 2;
constexpr u32 TYPE_COUNT = 3;

constexpr TypeId ONE_FLOAT[] = { FLOAT };
constexpr TypeId TWO_FLOATS[] = { FLOAT, FLOAT };

graph::TypeRules MakeRules(bool oneLinkPerInput = true)
{
    graph::TypeRules rules = graph::TypeRulesCreate(TYPE_COUNT, oneLinkPerInput);
    graph::TypeRulesAllowConversion(rules, FLOAT, VEC3);  // broadcast a scalar
    graph::TypeRulesAllowConversion(rules, COLOR, VEC3);
    return rules;
}

graph::Graph MakeGraph(bool oneLinkPerInput = true, bool recordHistory = true, u32 capacity = 8)
{
    graph::GraphDesc desc;
    desc.nodeCapacity = capacity;
    desc.socketCapacity = capacity;
    desc.linkCapacity = capacity;
    desc.rules = MakeRules(oneLinkPerInput);
    desc.recordHistory = recordHistory;
    return graph::GraphCreate(desc);
}

// A "math" node: two float inputs, one float output.
NodeHandle AddMath(graph::Graph& g, u32 kind = 1, f32 param = 0.0f)
{
    NodeHandle node;
    const graph::NodeDesc desc = { .kind = kind, .param = param, .inputs = TWO_FLOATS, .outputs = ONE_FLOAT };
    return graph::AddNode(g, desc, &node) == Error::NONE ? node : NodeHandle{};
}

SocketHandle Out(const graph::Graph& g, NodeHandle node, u32 slot = 0)
{
    return graph::FindSocket(g, node, Direction::OUTPUT, slot);
}

SocketHandle In(const graph::Graph& g, NodeHandle node, u32 slot = 0)
{
    return graph::FindSocket(g, node, Direction::INPUT, slot);
}

Error Link(graph::Graph& g, NodeHandle from, NodeHandle to, u32 inputSlot = 0, LinkHandle* out = nullptr)
{
    return graph::AddLink(g, Out(g, from), In(g, to, inputSlot), out);
}

// Snapshot / Take / Same compare two graph states through the public API only.
// Full observable state: every live row with its handle and column values, in ascending index order.
struct Snapshot
{
    std::vector<graph::NodeRecord> nodes;
    std::vector<graph::SocketRecord> sockets;
    std::vector<graph::LinkRecord> links;
};

Snapshot Take(const graph::Graph& g)
{
    Snapshot snapshot;
    std::vector<NodeHandle> nodes;
    std::vector<SocketHandle> sockets;
    std::vector<LinkHandle> links;
    graph::ListNodes(g, nodes);
    graph::ListSockets(g, sockets);
    graph::ListLinks(g, links);
    for (NodeHandle node : nodes)
    {
        graph::GetNode(g, node, &snapshot.nodes.emplace_back());
    }
    for (SocketHandle socket : sockets)
    {
        graph::GetSocket(g, socket, &snapshot.sockets.emplace_back());
    }
    for (LinkHandle link : links)
    {
        graph::GetLink(g, link, &snapshot.links.emplace_back());
    }
    return snapshot;
}

bool Same(const Snapshot& a, const Snapshot& b)
{
    if (a.nodes.size() != b.nodes.size() || a.sockets.size() != b.sockets.size() || a.links.size() != b.links.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.nodes.size(); ++i)
    {
        const graph::NodeRecord& x = a.nodes[i];
        const graph::NodeRecord& y = b.nodes[i];
        if (x.node != y.node || x.kind != y.kind || x.param != y.param)
        {
            return false;
        }
    }
    for (size_t i = 0; i < a.sockets.size(); ++i)
    {
        const graph::SocketRecord& x = a.sockets[i];
        const graph::SocketRecord& y = b.sockets[i];
        if (x.socket != y.socket || x.node != y.node || x.type != y.type || x.direction != y.direction ||
            x.slot != y.slot)
        {
            return false;
        }
    }
    for (size_t i = 0; i < a.links.size(); ++i)
    {
        const graph::LinkRecord& x = a.links[i];
        const graph::LinkRecord& y = b.links[i];
        if (x.link != y.link || x.from != y.from || x.to != y.to)
        {
            return false;
        }
    }
    return true;
}

// Every link goes from an earlier to a later node in `order`, and every live node appears exactly once.
bool OrderIsTopological(const graph::Graph& g, std::span<const NodeHandle> order)
{
    if (order.size() != graph::NodeCount(g))
    {
        return false;
    }
    std::vector<NodeHandle> nodes(order.begin(), order.end());
    std::vector<LinkHandle> links;
    graph::ListLinks(g, links);
    for (LinkHandle link : links)
    {
        graph::LinkRecord record;
        graph::SocketRecord from;
        graph::SocketRecord to;
        graph::GetLink(g, link, &record);
        if (graph::GetSocket(g, record.from, &from) != Error::NONE || graph::GetSocket(g, record.to, &to) != Error::NONE)
        {
            return false;
        }
        const auto fromAt = std::find(nodes.begin(), nodes.end(), from.node);
        const auto toAt = std::find(nodes.begin(), nodes.end(), to.node);
        if (fromAt == nodes.end() || toAt == nodes.end() || fromAt >= toAt)
        {
            return false;
        }
    }
    return true;
}

// Seeded xorshift so random graphs are the same on every run and compiler.
struct Rng
{
    u32 state = 0x9e3779b9u;
};

u32 Next(Rng& rng)
{
    rng.state ^= rng.state << 13;
    rng.state ^= rng.state >> 17;
    rng.state ^= rng.state << 5;
    return rng.state;
}

// Random DAG: node i may take inputs only from nodes before it, so it is acyclic by construction.
std::vector<NodeHandle> BuildRandomDag(graph::Graph& g, u32 count, u32 seed)
{
    Rng rng = { seed };
    std::vector<NodeHandle> nodes;
    for (u32 i = 0; i < count; ++i)
    {
        nodes.push_back(AddMath(g, i));
        for (u32 slot = 0; slot < 2 && i > 0; ++slot)
        {
            if (Next(rng) % 3 != 0)
            {
                Link(g, nodes[Next(rng) % i], nodes[i], slot);
            }
        }
    }
    return nodes;
}
}  // namespace

TEST_CASE("AddNodeAndQuery")
{
    graph::Graph g = MakeGraph();
    const TypeId inputs[] = { FLOAT, VEC3 };
    const TypeId outputs[] = { COLOR };
    NodeHandle node;
    REQUIRE(
        graph::AddNode(g, { .kind = 7, .param = 0.5f, .inputs = inputs, .outputs = outputs }, &node) == Error::NONE
    );
    CHECK(graph::IsValid(g, node));
    CHECK((graph::NodeCount(g) == 1 && graph::SocketCount(g) == 3 && graph::LinkCount(g) == 0));
    graph::NodeRecord record;
    REQUIRE(graph::GetNode(g, node, &record) == Error::NONE);
    CHECK((record.kind == 7 && record.param == 0.5f));
    graph::SocketRecord socket;
    REQUIRE(graph::GetSocket(g, In(g, node, 1), &socket) == Error::NONE);
    CHECK((socket.node == node && socket.type == VEC3 && socket.direction == Direction::INPUT && socket.slot == 1));
    REQUIRE(graph::GetSocket(g, Out(g, node), &socket) == Error::NONE);
    CHECK((socket.type == COLOR && socket.direction == Direction::OUTPUT && socket.slot == 0));
    CHECK(core::HandleIsNull(In(g, node, 2)));
    // An unknown socket type is rejected up front.
    const TypeId bad[] = { 9 };
    CHECK(graph::AddNode(g, { .inputs = bad }, nullptr) == Error::INVALID_ARGUMENT);
    // AddSocket appends with the next slot index of its direction.
    SocketHandle extra;
    REQUIRE(graph::AddSocket(g, node, Direction::INPUT, COLOR, &extra) == Error::NONE);
    CHECK((In(g, node, 2) == extra && graph::SocketCount(g) == 4));
    graph::GraphDestroy(g);
}

TEST_CASE("StaleHandlesAreDetected")
{
    graph::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    const SocketHandle aOut = Out(g, a);
    LinkHandle link;
    REQUIRE(Link(g, a, b, 0, &link) == Error::NONE);
    REQUIRE(graph::RemoveNode(g, a) == Error::NONE);
    CHECK((!graph::IsValid(g, a) && !graph::IsValid(g, aOut) && !graph::IsValid(g, link)));
    graph::NodeRecord record;
    CHECK(graph::GetNode(g, a, &record) == Error::STALE_HANDLE);
    CHECK(graph::RemoveNode(g, a) == Error::STALE_HANDLE);
    CHECK(graph::RemoveLink(g, link) == Error::STALE_HANDLE);
    CHECK(graph::SetNodeParam(g, a, 1.0f) == Error::STALE_HANDLE);
    CHECK(graph::AddLink(g, aOut, In(g, b), nullptr) == Error::STALE_HANDLE);
    CHECK(graph::AddSocket(g, a, Direction::INPUT, FLOAT, nullptr) == Error::STALE_HANDLE);
    CHECK((!graph::IsValid(g, NodeHandle{}) && !graph::IsValid(g, SocketHandle{})));
    // Once the history is gone the slot is reused: the new node must not answer to the old handle.
    graph::ClearHistory(g);
    std::vector<NodeHandle> added;
    for (u32 i = 0; i < 8; ++i)
    {
        added.push_back(AddMath(g));
    }
    CHECK(!graph::IsValid(g, a));
    for (NodeHandle node : added)
    {
        CHECK((node != a && graph::IsValid(g, node)));
    }
    graph::GraphDestroy(g);
}

TEST_CASE("TypeRulesAndInputRule")
{
    graph::Graph g = MakeGraph();
    const TypeId floatOut[] = { FLOAT };
    const TypeId vec3Out[] = { VEC3 };
    const TypeId vec3In[] = { VEC3 };
    const TypeId floatIn[] = { FLOAT };
    NodeHandle f, v, sinkVec, sinkFloat;
    graph::AddNode(g, { .outputs = floatOut }, &f);
    graph::AddNode(g, { .outputs = vec3Out }, &v);
    graph::AddNode(g, { .inputs = vec3In }, &sinkVec);
    graph::AddNode(g, { .inputs = floatIn }, &sinkFloat);
    CHECK((graph::TypeRulesCanConnect(g.rules, FLOAT, VEC3) && !graph::TypeRulesCanConnect(g.rules, VEC3, FLOAT)));
    CHECK(graph::AddLink(g, Out(g, v), In(g, sinkFloat), nullptr) == Error::TYPE_MISMATCH);  // no narrowing
    CHECK(graph::AddLink(g, In(g, sinkFloat), Out(g, f), nullptr) == Error::DIRECTION_MISMATCH);
    CHECK(graph::AddLink(g, Out(g, f), In(g, sinkVec), nullptr) == Error::NONE);  // allowed conversion
    CHECK(graph::AddLink(g, Out(g, v), In(g, sinkVec), nullptr) == Error::INPUT_OCCUPIED);
    CHECK(graph::LinkCount(g) == 1);
    graph::GraphDestroy(g);

    // Multi-input rule: a second link is fine, the same pair twice is not.
    graph::Graph multi = MakeGraph(false);
    graph::AddNode(multi, { .outputs = floatOut }, &f);
    graph::AddNode(multi, { .outputs = vec3Out }, &v);
    graph::AddNode(multi, { .inputs = vec3In }, &sinkVec);
    CHECK(graph::AddLink(multi, Out(multi, f), In(multi, sinkVec), nullptr) == Error::NONE);
    CHECK(graph::AddLink(multi, Out(multi, v), In(multi, sinkVec), nullptr) == Error::NONE);
    CHECK(graph::AddLink(multi, Out(multi, f), In(multi, sinkVec), nullptr) == Error::LINK_EXISTS);
    CHECK(graph::LinkCount(multi) == 2);
    graph::GraphDestroy(multi);
}

TEST_CASE("CyclesAreRejected")
{
    graph::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    const NodeHandle c = AddMath(g);
    REQUIRE(Link(g, a, b) == Error::NONE);
    REQUIRE(Link(g, b, c) == Error::NONE);
    const u64 version = graph::StructureVersion(g);
    CHECK(Link(g, c, a) == Error::CYCLE);     // closes a -> b -> c -> a
    CHECK(Link(g, b, b, 1) == Error::CYCLE);  // self loop
    CHECK(Link(g, a, c, 1) == Error::NONE);   // a shortcut is still acyclic
    CHECK(graph::CanLink(g, Out(g, c), In(g, a, 1)) == Error::CYCLE);
    CHECK((graph::LinkCount(g) == 3 && graph::StructureVersion(g) == version + 1));  // rejected links changed nothing
    graph::GraphDestroy(g);
}

TEST_CASE("RemoveNodeRemovesItsLinks")
{
    graph::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    const NodeHandle c = AddMath(g);
    LinkHandle ab, bc, ac;
    Link(g, a, b, 0, &ab);
    Link(g, b, c, 0, &bc);
    Link(g, a, c, 1, &ac);
    REQUIRE(graph::RemoveNode(g, b) == Error::NONE);
    CHECK((!graph::IsValid(g, ab) && !graph::IsValid(g, bc) && graph::IsValid(g, ac)));
    CHECK((graph::NodeCount(g) == 2 && graph::SocketCount(g) == 6 && graph::LinkCount(g) == 1));
    // The freed input of c accepts a new link (its list no longer holds the removed one).
    CHECK(Link(g, a, c, 0) == Error::NONE);
    CHECK(graph::Validate(g, nullptr, 0) == 0);
    graph::GraphDestroy(g);
}

// Version-counter test: no structural change means no rebuild (TopoRebuildCount stays), a data edit bumps only
// DataVersion, a structural edit rebuilds exactly once.
TEST_CASE("TopoOrderIsValidCachedAndDeterministic")
{
    graph::Graph g = MakeGraph(true, true, 4);
    BuildRandomDag(g, 300, 12345);
    std::span<const NodeHandle> order;
    REQUIRE(graph::TopoOrder(g, &order) == Error::NONE);
    CHECK(OrderIsTopological(g, order));
    CHECK(graph::TopoRebuildCount(g) == 1);
    const std::vector<NodeHandle> first(order.begin(), order.end());

    // Cached: no structural change, no rebuild. A parameter edit bumps only the data version.
    REQUIRE(graph::TopoOrder(g, &order) == Error::NONE);
    const u64 structure = graph::StructureVersion(g);
    const u64 data = graph::DataVersion(g);
    REQUIRE(graph::SetNodeParam(g, first[10], 3.0f) == Error::NONE);
    CHECK((graph::StructureVersion(g) == structure && graph::DataVersion(g) == data + 1));
    REQUIRE(graph::TopoOrder(g, &order) == Error::NONE);
    CHECK(graph::TopoRebuildCount(g) == 1);

    // A structural edit invalidates the cache; the next query rebuilds once.
    const NodeHandle extra = AddMath(g);
    CHECK(graph::StructureVersion(g) == structure + 1);
    REQUIRE(graph::TopoOrder(g, &order) == Error::NONE);
    CHECK((graph::TopoRebuildCount(g) == 2 && order.size() == first.size() + 1));
    CHECK(OrderIsTopological(g, order));
    REQUIRE(graph::TopoOrder(g, &order) == Error::NONE);
    CHECK(graph::TopoRebuildCount(g) == 2);

    // Undoing that edit gives back exactly the first order (order depends on content, not history).
    REQUIRE(graph::Undo(g) == Error::NONE);
    CHECK(!graph::IsValid(g, extra));
    REQUIRE(graph::TopoOrder(g, &order) == Error::NONE);
    CHECK(std::equal(order.begin(), order.end(), first.begin(), first.end()));

    // The same construction in a second graph yields the same order.
    graph::Graph twin = MakeGraph(true, true, 4);
    BuildRandomDag(twin, 300, 12345);
    std::span<const NodeHandle> twinOrder;
    REQUIRE(graph::TopoOrder(twin, &twinOrder) == Error::NONE);
    CHECK(std::equal(twinOrder.begin(), twinOrder.end(), first.begin(), first.end()));
    graph::GraphDestroy(twin);
    graph::GraphDestroy(g);
}

// The key undo test: after every command type, undo restores the previous state exactly and redo the next one; the
// retired-row machinery is what keeps the handles identical.
TEST_CASE("UndoRedoRestoresExactState")
{
    graph::Graph g = MakeGraph(true, true, 2);
    std::vector<NodeHandle> nodes = BuildRandomDag(g, 40, 777);
    std::vector<Snapshot> states = { Take(g) };
    const size_t base = states.size();
    const u32 baseCommands = static_cast<u32>(g.history.commands.size());

    // A mix of every command type, snapshot after each.
    REQUIRE(graph::RemoveNode(g, nodes[5]) == Error::NONE);
    states.push_back(Take(g));
    REQUIRE(graph::SetNodeKind(g, nodes[6], 99) == Error::NONE);
    states.push_back(Take(g));
    REQUIRE(graph::SetNodeParam(g, nodes[6], -2.5f) == Error::NONE);
    states.push_back(Take(g));
    const NodeHandle added = AddMath(g, 42);
    states.push_back(Take(g));
    REQUIRE(Link(g, nodes[39], added, 1) == Error::NONE);
    states.push_back(Take(g));
    std::vector<LinkHandle> links;
    graph::ListLinks(g, links);
    REQUIRE(graph::RemoveLink(g, links[links.size() / 2]) == Error::NONE);
    states.push_back(Take(g));
    REQUIRE(graph::AddSocket(g, added, Direction::OUTPUT, VEC3, nullptr) == Error::NONE);
    states.push_back(Take(g));
    REQUIRE(graph::RemoveNode(g, nodes[0]) == Error::NONE);
    states.push_back(Take(g));
    REQUIRE(graph::RemoveNode(g, added) == Error::NONE);
    states.push_back(Take(g));

    for (size_t i = states.size() - 1; i >= base; --i)
    {
        REQUIRE(graph::Undo(g) == Error::NONE);
        CHECK_MESSAGE(Same(Take(g), states[i - 1]), "undo must restore the previous state exactly");
    }
    CHECK(g.history.undoCount == baseCommands);
    for (size_t i = base; i < states.size(); ++i)
    {
        REQUIRE(graph::Redo(g) == Error::NONE);
        CHECK_MESSAGE(Same(Take(g), states[i]), "redo must restore the next state exactly");
    }
    CHECK(graph::Redo(g) == Error::NOTHING_TO_REDO);
    CHECK(graph::Validate(g, nullptr, 0) == 0);

    // Undo everything, including the construction: the graph is empty, and redo brings back the same handles.
    while (graph::CanUndo(g))
    {
        graph::Undo(g);
    }
    CHECK((graph::NodeCount(g) == 0 && graph::SocketCount(g) == 0 && graph::LinkCount(g) == 0));
    CHECK(graph::Undo(g) == Error::NOTHING_TO_UNDO);
    while (graph::CanRedo(g))
    {
        graph::Redo(g);
    }
    CHECK(Same(Take(g), states.back()));
    graph::GraphDestroy(g);
}

TEST_CASE("NewCommandClearsRedo")
{
    graph::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    REQUIRE(graph::Undo(g) == Error::NONE);
    CHECK((!graph::IsValid(g, b) && graph::CanRedo(g)));
    const NodeHandle c = AddMath(g);
    CHECK((!graph::CanRedo(g) && graph::Redo(g) == Error::NOTHING_TO_REDO));
    CHECK((graph::IsValid(g, a) && graph::IsValid(g, c) && !graph::IsValid(g, b) && c != b));
    CHECK(graph::NodeCount(g) == 2);
    graph::GraphDestroy(g);
}

TEST_CASE("CommandGroupUndoesAsOneStep")
{
    graph::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    LinkHandle old;
    REQUIRE(Link(g, a, b, 0, &old) == Error::NONE);
    const Snapshot before = Take(g);
    // "Replace the link into b": remove + add, one undo step.
    const NodeHandle c = AddMath(g);
    graph::BeginCommandGroup(g);
    REQUIRE(graph::RemoveLink(g, old) == Error::NONE);
    REQUIRE(Link(g, c, b) == Error::NONE);
    CHECK(graph::EndCommandGroup(g) == Error::NONE);
    CHECK(graph::EndCommandGroup(g) == Error::INVALID_ARGUMENT);
    REQUIRE(graph::Undo(g) == Error::NONE);  // the group
    CHECK((graph::IsValid(g, old) && graph::IsValid(g, c) && graph::LinkCount(g) == 1));
    REQUIRE(graph::Undo(g) == Error::NONE);  // AddMath(c)
    CHECK(Same(Take(g), before));
    graph::GraphDestroy(g);
}

TEST_CASE("ValidateReportsEachError")
{
    graph::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    REQUIRE(Link(g, a, b) == Error::NONE);
    CHECK(graph::Validate(g, nullptr, 0) == 0);

    // The loader path skips the checks; Validate finds what it let through.
    graph::ValidationIssue issues[8];
    LinkHandle back;
    REQUIRE(graph::AddLinkUnchecked(g, Out(g, b), In(g, a), &back) == Error::NONE);  // b -> a closes a cycle
    std::span<const NodeHandle> order;
    CHECK((graph::TopoOrder(g, &order) == Error::CYCLE && order.empty()));
    u32 count = graph::Validate(g, issues, 8);
    REQUIRE(count == 1);
    CHECK((issues[0].error == Error::CYCLE && (issues[0].node == a || issues[0].node == b)));
    REQUIRE(graph::RemoveLink(g, back) == Error::NONE);
    CHECK(graph::Validate(g, nullptr, 0) == 0);

    // Dangling: the far end is a socket of a removed node.
    const NodeHandle gone = AddMath(g);
    const SocketHandle goneIn = In(g, gone);
    graph::RemoveNode(g, gone);
    LinkHandle dangling;
    graph::AddLinkUnchecked(g, Out(g, b), goneIn, &dangling);
    // Reversed direction, and a second link into an occupied input.
    LinkHandle reversed, second;
    const NodeHandle c = AddMath(g);
    graph::AddLinkUnchecked(g, In(g, c, 1), Out(g, a), &reversed);
    graph::AddLinkUnchecked(g, Out(g, a), In(g, b), &second);
    count = graph::Validate(g, issues, 8);
    REQUIRE(count == 3);
    bool sawDangling = false, sawReversed = false, sawOccupied = false;
    for (u32 i = 0; i < count; ++i)
    {
        sawDangling |= issues[i].error == Error::DANGLING_LINK && issues[i].link == dangling;
        sawReversed |= issues[i].error == Error::DIRECTION_MISMATCH && issues[i].link == reversed;
        sawOccupied |= issues[i].error == Error::INPUT_OCCUPIED && issues[i].node == b;
    }
    CHECK((sawDangling && sawReversed && sawOccupied));
    // Capacity smaller than the issue count: the count is still the total.
    CHECK(graph::Validate(g, issues, 1) == 3);
    graph::RemoveLink(g, dangling);
    graph::RemoveLink(g, reversed);
    graph::RemoveLink(g, second);
    CHECK(graph::Validate(g, nullptr, 0) == 0);

    // Tightened type rules turn an existing link into a type mismatch.
    const TypeId colorOut[] = { COLOR };
    const TypeId vec3In[] = { VEC3 };
    NodeHandle colorNode, vecNode;
    graph::AddNode(g, { .outputs = colorOut }, &colorNode);
    graph::AddNode(g, { .inputs = vec3In }, &vecNode);
    REQUIRE(graph::AddLink(g, Out(g, colorNode), In(g, vecNode), nullptr) == Error::NONE);
    graph::SetTypeRules(g, graph::TypeRulesCreate(TYPE_COUNT));
    count = graph::Validate(g, issues, 8);
    CHECK((count == 1 && issues[0].error == Error::TYPE_MISMATCH));
    graph::GraphDestroy(g);
}

TEST_CASE("WithoutHistorySlotsAreReusedAtOnce")
{
    graph::Graph g = MakeGraph(true, false);
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    REQUIRE(Link(g, a, b) == Error::NONE);
    CHECK((!graph::CanUndo(g) && graph::Undo(g) == Error::NOTHING_TO_UNDO));
    REQUIRE(graph::RemoveNode(g, a) == Error::NONE);
    CHECK((graph::LinkCount(g) == 0 && graph::NodeCount(g) == 1));
    const NodeHandle again = AddMath(g);
    CHECK((graph::IsValid(g, again) && !graph::IsValid(g, a) && again != a));
    graph::GraphDestroy(g);
}

TEST_CASE("TablesGrowAndKeepHandles")
{
    graph::Graph g = MakeGraph(true, true, 1);
    std::vector<NodeHandle> nodes = BuildRandomDag(g, 2000, 99);
    CHECK((graph::NodeCount(g) == 2000 && graph::SocketCount(g) == 6000));
    for (u32 i = 0; i < nodes.size(); i += 97)
    {
        graph::NodeRecord record;
        CHECK((graph::GetNode(g, nodes[i], &record) == Error::NONE && record.kind == i));
    }
    std::span<const NodeHandle> order;
    REQUIRE(graph::TopoOrder(g, &order) == Error::NONE);
    CHECK(OrderIsTopological(g, order));
    CHECK(graph::Validate(g, nullptr, 0) == 0);
    graph::GraphDestroy(g);
}
